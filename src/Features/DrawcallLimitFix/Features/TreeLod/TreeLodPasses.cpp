// Tree LOD's passes: the cull in the depth segment's two phases, before each phase's depth draw, and the counts' readback.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodTables.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	struct TreeLodCullBindings
	{
		org::DeclaredViewToken shapes, instances, draw, visible, hzb;
	};

	struct TreeLodCullPrepared
	{
		std::shared_ptr<const ComputeProgram> program;
		DCLF::Features::TreeLod::TreeLodCullConstants constants{};
		std::shared_ptr<const org::LatchBlock> latch;
		std::uint32_t groups = 0;
		bool occlusion = false;  // the HZB test: its view is bound
	};

	/**
	 * @brief Tree LOD's cull in the depth segment's two phases. Phase 1 tests every instance against the frustum and last frame's HZB.
	 * Phase 2 retests phase 1's occluded instances against this frame's HZB.
	 */
	class TreeLodCullPass final : public org::TypedRenderGraphPass<TreeLodCullPass, TreeLodCullPrepared, TreeLodCullBindings>
	{
	public:
		TreeLodCullPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<const DCLF::Features::TreeLod::TreeLodTables> a_tables, std::uint32_t a_phase,
			RenderGraphRuntime::Segment a_segment, const GraphConditions& a_conditions) :
			resources(std::move(a_resources)), tables(std::move(a_tables)), phase(a_phase), segment(a_segment), conditions(a_conditions) {}

		TreeLodCullBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			TreeLodCullBindings bindings{};
			bindings.shapes = a_builder.ShaderResource(*tables->shapes).View();
			bindings.instances = a_builder.ShaderResource(*tables->instances).View();
			bindings.draw = a_builder.ShaderResource(tables->draw).View();
			bindings.visible = a_builder.UnorderedAccess(*tables->visible).View();
			if (resources->hzb)
				bindings.hzb = a_builder.ShaderResource(resources->hzb).View();
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		TreeLodCullPrepared Prepare(const TreeLodCullBindings&, const org::PassPrepareContext& a_preparation) const
		{
			TreeLodCullPrepared prepared{};
			const auto frame = CurrentFrame(a_preparation, segment);
			const std::uint64_t shapes = std::min({ NamedUnitsOf(a_preparation, tables->shapes), NamedUnitsOf(a_preparation, tables->instances),
				NamedUnitsOf(a_preparation, tables->visible) });
			if (!tables->cull || !shapes || !frame || !frame->latch)
				return prepared;
			prepared.program = tables->cull;
			prepared.latch = frame->latch;
			auto& constants = prepared.constants;
			constants.phase = phase;
			const std::uint64_t records = shapes * DCLF::TreeInstances::kMaxGroupInstances;
			constants.retestOffset = static_cast<std::uint32_t>(sizeof(DCLF::TreeInstances::VisibleHeader) + records * sizeof(std::uint32_t));
			if (Draws::OcclusionTested(conditions, *resources, *frame)) {
				prepared.occlusion = true;
				constants.hzbSizePacked = (resources->hzbWidth & 0xFFFF) | (resources->hzbHeight << 16);
				constants.hzbMips = resources->hzbMips;
			}
			// Dispatched for full capacity; the shader stops at the real counts.
			prepared.groups = static_cast<std::uint32_t>((records + DCLF::Features::TreeLod::kTreeLodCullGroup - 1) / DCLF::Features::TreeLod::kTreeLodCullGroup);
			return prepared;
		}

		static void Record(const TreeLodCullBindings& a_bindings, const TreeLodCullPrepared& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.program || !a_frame.groups || !a_frame.latch)
				return;
			auto constants = a_frame.constants;
			constants.shapesIndex = a_recording.Index(a_bindings.shapes);
			constants.instancesIndex = a_recording.Index(a_bindings.instances);
			constants.drawIndex = a_recording.Index(a_bindings.draw);
			constants.visibleIndex = a_recording.Index(a_bindings.visible);
			if (a_frame.occlusion)
				constants.hzbIndex = a_recording.Index(a_bindings.hzb);
			SetLatchWords(constants, *a_frame.latch, a_recording.Run());
			auto& commands = a_recording.Commands();
			commands.BindLayout(a_frame.program->layout->GetHandle());
			commands.BindPipeline(a_frame.program->Pipeline(a_recording));
			commands.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, DCLF::Features::TreeLod::kTreeLodCullConstantWords, reinterpret_cast<const std::uint32_t*>(&constants));
			commands.Dispatch(a_frame.groups, 1, 1);
		}

	private:
		std::shared_ptr<Resources> resources;
		std::shared_ptr<const DCLF::Features::TreeLod::TreeLodTables> tables;
		std::uint32_t phase = 1;
		RenderGraphRuntime::Segment segment;
		GraphConditions conditions;  // the build's
	};

	struct TreeLodReadbackBindings
	{
		org::ResourceBindingToken visible;
	};

	struct TreeLodReadbackPrepared
	{
		std::shared_ptr<DCLF::Features::TreeLod::TreeLodCounts> counts;
		std::shared_ptr<org::Buffer> stages;  // CS_DCLF_TREE_LOD_STAGES
	};

	/** @brief Judges each stamped frame once, older than the newest, and logs each stage that did not stamp it. */
	void JudgeTreeLodStages(DCLF::Features::TreeLod::TreeLodCounts& a_counts, const std::uint32_t* a_words)
	{
		using namespace DCLF::TreeInstances;
		std::uint32_t newest = 0;
		for (std::uint32_t s = 0; s < kStageSlots; ++s)
			newest = std::max(newest, a_words[s * kStageWords + kStageDepthVS]);
		std::array<std::uint32_t, kStageSlots> order{};
		for (std::uint32_t s = 0; s < kStageSlots; ++s)
			order[s] = s;
		std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return a_words[a * kStageWords] < a_words[b * kStageWords]; });
		for (const std::uint32_t s : order) {
			const std::uint32_t* w = a_words + s * kStageWords;
			const std::uint32_t frame = w[kStageDepthVS];
			if (!frame || frame >= newest || frame <= a_counts.stagesJudged)
				continue;
			a_counts.stagesJudged = frame;
			++a_counts.stageFrames;
			const bool missed = w[kStageDepthPS] != frame || w[kStageColourVS] != frame || w[kStageColourPS] != frame;
			const auto probe = [&](std::uint32_t a_word) {
				const std::uint32_t* p = w + a_word;
				return fmt::format("texture {} sampler {} {}x{} mips {} ref {} alpha {}", p[0], p[1], p[2], p[3], p[4], std::bit_cast<float>(p[5]),
					std::bit_cast<float>(p[6]));
			};
			const bool probesDiffer = w[kStageColourEntry] == frame && w[kStageDepthEntry] == frame &&
			                          std::memcmp(w + kStageColourProbe, w + kStageDepthProbe, 4 * (kStageProbeWords - 1)) != 0;
			if (probesDiffer && ++a_counts.probeLogged <= 100)
				logger::info("[DCLF] tree LOD stages, frame {}: the textures differ: depth {}, colour {} <- PROBE DIFFERS", frame, probe(kStageDepthProbe),
					probe(kStageColourProbe));
			const auto clip = [&](std::uint32_t a_word) {
				return fmt::format("({} {} {} {})", std::bit_cast<float>(w[a_word]), std::bit_cast<float>(w[a_word + 1]), std::bit_cast<float>(w[a_word + 2]),
					std::bit_cast<float>(w[a_word + 3]));
			};
			// The colour pass tests EQUAL against depth, so the first vertex's clip position must match.
			const bool clipDiffers = w[kStageColourVS] == frame && std::memcmp(w + 8, w + 12, 16) != 0;
			a_counts.clipDiffers += clipDiffers ? 1 : 0;
			if (clipDiffers && ++a_counts.clipLogged <= 100)
				logger::info("[DCLF] tree LOD stages, frame {}: the first vertex's clip position differs: depth {}, colour {}{} <- CLIP DIFFERS", frame, clip(8), clip(12),
					missed ? " (a stage missed)" : "");
			if (!missed && (frame % 120) == 0)
				logger::info("[DCLF] tree LOD stages, frame {}: all stages; clip depth {}, colour {}; depth {}; colour {}", frame, clip(8), clip(12),
					probe(kStageDepthProbe), probe(kStageColourProbe));
			if (!missed)
				continue;
			++a_counts.stageMisses;
			if (++a_counts.stageLogged <= 400)
				logger::info("[DCLF] tree LOD stages, frame {}: depth VS {}, phase 2 VS {}, depth PS entry {} kept {}, colour VS {}, colour PS entry {} kept {}; the colour VS saw phase 1 {}, phase 2 {}, colour {}; clip depth {}, colour {}; depth {}; colour {} <- MISSED",
					frame, w[kStageDepthVS], w[kStagePhaseTwoVS], w[kStageDepthEntry], w[kStageDepthPS], w[kStageColourVS], w[kStageColourEntry], w[kStageColourPS],
					w[kStageColourSawPhaseOne], w[kStageColourSawPhaseTwo], w[kStageColourSawColour], clip(8), clip(12), probe(kStageDepthProbe), probe(kStageColourProbe));
		}
		if (a_counts.stageFrames && a_counts.stageFrames % 600 == 0)
			logger::info("[DCLF] tree LOD stages: {} frames judged, {} with a stage missing, {} with the clip positions differing", a_counts.stageFrames,
				a_counts.stageMisses, a_counts.clipDiffers);
	}

	class TreeLodReadbackPass final : public org::TypedRenderGraphPass<TreeLodReadbackPass, TreeLodReadbackPrepared, TreeLodReadbackBindings>
	{
	public:
		explicit TreeLodReadbackPass(std::shared_ptr<const DCLF::Features::TreeLod::TreeLodTables> a_tables) :
			tables(std::move(a_tables)) {}

		TreeLodReadbackBindings Declare(org::PassBuilder& a_builder)
		{
			return { a_builder.CopySource(*tables->visible) };
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		TreeLodReadbackPrepared Prepare(const TreeLodReadbackBindings&, const org::PassPrepareContext&) const
		{
			return { tables->counts, tables->stages };
		}

		static void Record(const TreeLodReadbackBindings& a_bindings, const TreeLodReadbackPrepared& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.counts)
				return;
			auto& counts = *a_frame.counts;
			// The region's last copy is done, since its lease retired before it recorded again.
			const std::uint32_t region = counts.readback->RegionOf(a_recording.Run());
			if (region >= counts.filled.size())
				return;
			if (counts.filled[region]) {
				counts.readback->ReadRegion(region, [&](const std::byte* a_bytes) {
					DCLF::TreeInstances::VisibleHeader header;
					std::memcpy(&header, a_bytes, sizeof(header));
					counts.frames.fetch_add(1, std::memory_order_relaxed);
					counts.phaseOne.fetch_add(header.phaseOne[1], std::memory_order_relaxed);
					counts.retests.fetch_add(header.retests, std::memory_order_relaxed);
					counts.phaseTwo.fetch_add(header.phaseTwo[1], std::memory_order_relaxed);
					if (a_frame.stages)
						JudgeTreeLodStages(counts, reinterpret_cast<const std::uint32_t*>(a_bytes + sizeof(header)));
				});
			}
			auto& commands = a_recording.Commands();
			counts.readback->RecordCopy(commands, region, 0, a_recording.Resolve(a_bindings.visible).GetHandle(), 0, sizeof(DCLF::TreeInstances::VisibleHeader));
			if (a_frame.stages)
				counts.readback->RecordCopy(commands, region, sizeof(DCLF::TreeInstances::VisibleHeader), a_frame.stages->GetAPIResource().GetHandle(), 0,
					DCLF::TreeInstances::kStageSlots * DCLF::TreeInstances::kStageWords * 4);
			counts.filled[region] = 1;
		}

	private:
		std::shared_ptr<const DCLF::Features::TreeLod::TreeLodTables> tables;
	};
}

namespace DCLF::Features::TreeLod
{
	namespace
	{
		std::shared_ptr<const void> CullSetup(const Api::PassSetup& a_setup)
		{
			return SharedTablesOf(a_setup.scene);
		}

		std::shared_ptr<const void> CountsSetup(const Api::PassSetup& a_setup)
		{
			auto tables = SharedTablesOf(a_setup.scene);
			if (!tables || !tables->counts)
				return nullptr;
			return tables;
		}

		std::shared_ptr<org::RenderPass> MakeCullPhaseOne(const Api::PassContext& a_context)
		{
			if (a_context.Interior())  // no tree LOD in an interior: its passes are left out
				return nullptr;
			return std::make_shared<Draws::TreeLodCullPass>(a_context.Main(), a_context.State<TreeLodTables>(), 1, a_context.segment, a_context.Conditions());
		}

		// Phase 2's retest only runs with the HZB rebuilt this frame.
		std::shared_ptr<org::RenderPass> MakeCullPhaseTwo(const Api::PassContext& a_context)
		{
			if (a_context.Interior())
				return nullptr;
			if (!a_context.PhaseTwo())
				return nullptr;
			return std::make_shared<Draws::TreeLodCullPass>(a_context.Main(), a_context.State<TreeLodTables>(), 2, a_context.segment, a_context.Conditions());
		}

		std::shared_ptr<org::RenderPass> MakeCounts(const Api::PassContext& a_context)
		{
			if (a_context.Interior())
				return nullptr;
			return std::make_shared<Draws::TreeLodReadbackPass>(a_context.State<TreeLodTables>());
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "tree-lod.cull", .passName = "cs.dclf.z.tree-lod-cull", .make = &MakeCullPhaseOne, .setup = &CullSetup, .cpuPipeline = true });
		a_context.RegisterPass({ .key = "tree-lod.cull-phase2", .passName = "cs.dclf.tree-lod-cull-phase2", .make = &MakeCullPhaseTwo, .setup = &CullSetup });
		a_context.RegisterPass({ .key = "tree-lod.counts", .passName = "cs.dclf.z.tree-lod-counts", .kind = Api::PassKind::Copy,
			.make = &MakeCounts, .setup = &CountsSetup });
	}
}
