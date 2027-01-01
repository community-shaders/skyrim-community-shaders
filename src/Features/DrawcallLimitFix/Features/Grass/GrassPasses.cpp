// Grass's compute passes, in the order they run: the index pass, the cull and draw arguments before each depth phase's draw, then the
// lighting and the resolve.

#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "RenderGraph/AnchorPasses.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/FrameSlots.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/LinearDispatch.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	namespace
	{
		using DCLF::Features::Grass::GrassTables;

		std::uint32_t GroupsOf(std::uint64_t a_threads, std::uint32_t a_group) { return static_cast<std::uint32_t>((a_threads + a_group - 1) / a_group); }

		std::shared_ptr<org::RenderPass> MakeGrassCullPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<const GrassTables> a_tables, std::uint32_t a_phase,
			RenderGraphRuntime::Segment a_segment, const GraphConditions& a_conditions)
		{
			using Constants = DCLF::Features::Grass::GrassCullConstants;
			org::services::DispatchPassDesc<Constants> desc;
			desc.declare = [resources = a_resources, tables = a_tables](org::PassBuilder& a_builder, auto& a_views) {
				a_views.Bind(&Constants::drawIndex, a_builder.ShaderResource(tables->draw).View());
				a_views.Bind(&Constants::instancesIndex, a_builder.ShaderResource(*tables->instances).View());
				a_views.Bind(&Constants::ownersIndex, a_builder.ShaderResource(*tables->owners).View());
				a_views.Bind(&Constants::shapesIndex, a_builder.ShaderResource(*tables->shapes).View());
				a_views.Bind(&Constants::bucketsIndex, a_builder.ShaderResource(tables->buckets).View());
				a_views.Bind(&Constants::frameIndex, a_builder.UnorderedAccess(*tables->frame).View());
				a_views.Bind(&Constants::visibleIndex, a_builder.UnorderedAccess(*tables->visible).View());
				a_views.Bind(&Constants::drawsIndex, a_builder.UnorderedAccess(tables->draws).View());
				a_views.Bind(&Constants::lightIndex, a_builder.UnorderedAccess(tables->light).View());
				// By its place, before or after the HZB build.
				if (resources->hzb)
					a_views.Bind(&Constants::hzbIndex, a_builder.ShaderResource(resources->hzb).View());
				static constexpr std::string_view kCollisionIds[] = { GrassShared::kCollisionTileMaskGraphId };
				Extensions::DeclareGraphTextures(a_builder, kCollisionIds);
			};
			// a_conditions is the build's.
			desc.prepare = [resources = std::move(a_resources), tables = std::move(a_tables), a_phase, a_segment, conditions = a_conditions](const org::PassPrepareContext& a_preparation) {
				org::services::Dispatch<Constants> dispatch;
				const auto frame = CurrentFrame(a_preparation, a_segment);
				const std::uint64_t slots = std::min({ NamedUnitsOf(a_preparation, tables->instances), NamedUnitsOf(a_preparation, tables->owners),
					NamedUnitsOf(a_preparation, tables->frame), NamedUnitsOf(a_preparation, tables->visible) });
				if (!slots || !frame || !frame->latch)
					return dispatch;
				dispatch.kernel = tables->cull;
				dispatch.latch = frame->latch;
				auto& constants = dispatch.constants;
				constants.phase = a_phase;
				constants.retestOffset = static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, tables->visible) * DCLF::GrassInstances::kRetestOffsetPerUnit);
				if (Draws::OcclusionTested(conditions, *resources, *frame)) {
					constants.hzbSizePacked = (resources->hzbWidth & 0xFFFF) | (resources->hzbHeight << 16);
					constants.hzbMips = resources->hzbMips;
				} else {
					dispatch.LeaveOut(&Constants::hzbIndex);
				}
				// For the full capacity: the shader stops at the live slot count or the retest count.
				dispatch.Groups(::RenderGraph::LinearGroups(GroupsOf(slots, DCLF::Features::Grass::kGrassCullGroup)));
				return dispatch;
			};
			return org::services::MakeDispatchPass(std::move(desc));
		}

		std::shared_ptr<org::RenderPass> MakeGrassArgsPass(std::shared_ptr<const GrassTables> a_tables, std::uint32_t a_mode)
		{
			using Constants = DCLF::Features::Grass::GrassArgsConstants;
			org::services::DispatchPassDesc<Constants> desc;
			desc.declare = [tables = a_tables](org::PassBuilder& a_builder, auto& a_views) {
				a_views.Bind(&Constants::drawIndex, a_builder.ShaderResource(tables->draw).View());
				a_views.Bind(&Constants::bucketsIndex, a_builder.ShaderResource(tables->buckets).View());
				a_views.Bind(&Constants::meshesIndex, a_builder.ShaderResource(*tables->meshes).View());
				a_views.Bind(&Constants::drawsIndex, a_builder.UnorderedAccess(tables->draws).View());
			};
			desc.prepare = [tables = std::move(a_tables), a_mode](const org::PassPrepareContext&) {
				org::services::Dispatch<Constants> dispatch;
				dispatch.kernel = tables->args;
				dispatch.constants.mode = a_mode;
				dispatch.constants.drawSlots = DCLF::GrassInstances::kMaxDrawSlots;
				dispatch.Groups(::RenderGraph::LinearGroups(GroupsOf(dispatch.constants.drawSlots, DCLF::Features::Grass::kGrassArgsGroup)));
				return dispatch;
			};
			return org::services::MakeDispatchPass(std::move(desc));
		}

		/** @brief Copies all meshes' indices every frame, so the pass needs no record of what changed. */
		std::shared_ptr<org::RenderPass> MakeGrassIndicesPass(std::shared_ptr<const GrassTables> a_tables)
		{
			using Constants = DCLF::Features::Grass::GrassIndicesConstants;
			org::services::DispatchPassDesc<Constants> desc;
			desc.declare = [tables = a_tables](org::PassBuilder& a_builder, auto& a_views) {
				a_views.Bind(&Constants::meshesIndex, a_builder.ShaderResource(*tables->meshes).View());
				a_views.Bind(&Constants::drawIndex, a_builder.ShaderResource(tables->draw).View());
				a_views.Bind(&Constants::arenaIndex, a_builder.UnorderedAccess(*tables->indexArena).View());
			};
			desc.prepare = [tables = std::move(a_tables)](const org::PassPrepareContext& a_preparation) {
				org::services::Dispatch<Constants> dispatch;
				dispatch.kernel = tables->copyIndices;
				dispatch.Groups(::RenderGraph::LinearGroups(static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, tables->meshes))));
				return dispatch;
			};
			return org::services::MakeDispatchPass(std::move(desc));
		}
	}

	struct GrassResolveBindings
	{
		std::array<org::DeclaredViewToken, kColorTargets> targets;
		org::DeclaredViewToken ids, depth;
		org::ResourceBindingToken draws;
	};

	struct GrassResolvePrepared
	{
		std::shared_ptr<const PassFrame> frame;
		std::shared_ptr<const FamilyPipelines> pipelines;
		RenderGraph::BufferRef row;
		std::array<std::uint32_t, kFramePushWords> framePushWords{};
		std::shared_ptr<FrameTextureTables> frameTextures;  // PushFrameWords
		std::uint32_t targetCount = 0;
	};

	struct GrassLightingBindings
	{
		org::ResourceBindingToken draws;
		org::DeclaredViewToken light;
	};

	struct GrassLightingPrepared
	{
		std::shared_ptr<const ComputeProgram> program;
		DCLF::Features::Grass::GrassLightingConstants constants{};
	};

	/**
	 * @brief Lights each visible instance once for all its pixels. Right before the resolve, because the culls run in the depth segment, before
	 * the frame's skylighting probes and cloud shadows are made.
	 */
	class GrassLightingPass final : public org::TypedRenderGraphPass<GrassLightingPass, GrassLightingPrepared, GrassLightingBindings>
	{
	public:
		GrassLightingPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<const DCLF::Features::Grass::GrassTables> a_tables, RenderGraphRuntime::Segment a_segment) :
			resources(std::move(a_resources)), tables(std::move(a_tables)), segment(a_segment) {}

		GrassLightingBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
			GrassLightingBindings bindings{};
			bindings.draws = a_builder.ShaderResource(tables->draws).Resource();
			bindings.light = a_builder.UnorderedAccess(tables->light).View();
			for (const auto& table : { tables->instances, tables->owners, tables->frame, tables->shapes })
				a_builder.ShaderResource(*table, noViews);
			a_builder.ShaderResource(tables->buckets, noViews);
			a_builder.ShaderResource(tables->draw, noViews);
			DeclareFrameBuffers(a_builder, *resources, FrameRecordKind::Colour);
			a_builder.ShaderResource(resources->frameConstants, noViews);
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		GrassLightingPrepared Prepare(const GrassLightingBindings&, const org::PassPrepareContext& a_preparation) const
		{
			GrassLightingPrepared prepared{};
			const auto frame = CurrentFrame(a_preparation, segment);
			if (!frame || !frame->indirect.valid || !resources->frameBlocks)
				return prepared;
			auto view = [&](std::uint32_t a_register) { return resources->frameBlocks->indices[FrameBlockOrdinal(true, a_register)]; };
			auto& constants = prepared.constants;
			constants.frameBuffer = view(kPerFrameVertexRegister);
			constants.sharedData = view(kSharedDataRegister);
			constants.featureData = view(kFeatureDataRegister);
			constants.record = resources->frameConstantsRef + std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes;
			constants.draw = tables->drawRef;
			prepared.program = tables->lighting;
			return prepared;
		}

		static void Record(const GrassLightingBindings& a_bindings, const GrassLightingPrepared& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.program)
				return;
			auto constants = a_prepared.constants;
			constants.draws = RecordingBufferRef(a_recording, a_bindings.draws);
			constants.lightIndex = a_recording.Index(a_bindings.light);
			constexpr std::uint32_t groups = DCLF::GrassInstances::kLitInstances / DCLF::Features::Grass::kGrassLightingGroup;
			RecordDispatch(a_recording, *a_prepared.program, constants, groups);
		}

	private:
		std::shared_ptr<Resources> resources;
		std::shared_ptr<const DCLF::Features::Grass::GrassTables> tables;
		RenderGraphRuntime::Segment segment;
	};

	/**
	 * @brief Shades the grass the Z-prepass left visible, once per pixel. Each program's fullscreen draw rebuilds a pixel's triangle from its ID
	 * and leaves the other program's pixels. It runs before the colour draws: a pixel whose ID is no longer its depth's owner, but as near as
	 * the ID test can tell, is then drawn over by the owner's EQUAL draw.
	 */
	class GrassResolvePass final : public org::TypedRenderGraphPass<GrassResolvePass, GrassResolvePrepared, GrassResolveBindings>
	{
	public:
		GrassResolvePass(std::shared_ptr<Resources> a_resources, std::shared_ptr<const DCLF::Features::Grass::GrassTables> a_tables, RenderGraphRuntime::Segment a_segment) :
			resources(std::move(a_resources)), tables(std::move(a_tables)), segment(a_segment) {}

		GrassResolveBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
			GrassResolveBindings bindings{};
			for (std::uint32_t i = 0; i < resources->targetCount; ++i)
				bindings.targets[i] = a_builder.RenderTarget(resources->native[i]).View();
			bindings.ids = a_builder.ShaderResource(::RenderGraph::AnchorPasses::TextureOf(*resources->scene->drawIds)).View();
			bindings.depth = a_builder.ShaderResource(resources->nativeDepth).View();
			a_builder.ShaderResource(*tables->indexArena, noViews);
			bindings.draws = a_builder.ShaderResource(tables->draws).Resource();
			for (const auto& table : { tables->instances, tables->owners, tables->frame, tables->visible, tables->shapes, tables->meshes })
				a_builder.ShaderResource(*table, noViews);
			a_builder.ShaderResource(tables->buckets, noViews);
			a_builder.ShaderResource(tables->draw, noViews);
			a_builder.ShaderResource(tables->light, noViews);
			static constexpr std::string_view kCollisionIds[] = { GrassShared::kCollisionGraphId };
			Extensions::DeclareGraphTextures(a_builder, kCollisionIds);
			Extensions::DeclareGraphTextures(a_builder, Extensions::ShadowMaskGraphTextureIds());
			DeclareFrameBuffers(a_builder, *resources, FrameRecordKind::Colour);
			a_builder.ShaderResource(resources->frameConstants, noViews);  // the frame record's slots, by address
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		GrassResolvePrepared Prepare(const GrassResolveBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			GrassResolvePrepared prepared{};
			// The depth draws wrote no IDs then.
			if (!HasIdTarget(a_preparation, a_bindings.ids))
				return prepared;
			auto frame = CurrentFrame(a_preparation, segment);
			if (!frame || !frame->indirect.valid)
				return prepared;
			auto pipelines = std::static_pointer_cast<const FamilyPipelines>(std::shared_ptr<const void>(frame->families[static_cast<std::size_t>(Api::DrawFamily::Grass)]));
			if (!pipelines)
				return prepared;
			prepared.pipelines = std::move(pipelines);
			prepared.row = tables->drawRef;
			prepared.framePushWords = MainFramePushWords(resources->frameConstantsAddress, resources->frameConstantsRef, resources->frameBlocks.get());
			prepared.frameTextures = resources->frameBlocks ? resources->frameBlocks->textures : nullptr;
			prepared.targetCount = resources->targetCount;
			prepared.frame = std::move(frame);
			return prepared;
		}

		static void Record(const GrassResolveBindings& a_bindings, const GrassResolvePrepared& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.frame)
				return;
			const auto& frame = *a_prepared.frame;
			auto& commands = a_recording.Commands();
			commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
			auto colours = LoadedColours(a_recording, a_bindings.targets, a_prepared.targetCount);
			rhi::PassBeginInfo begin{};
			begin.width = frame.width;
			begin.height = frame.height;
			begin.colors = { colours.data(), a_prepared.targetCount };
			begin.debugName = "DCLF grass resolve";
			commands.BeginPass(begin);
			commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
			commands.BindLayout(frame.indirect.zLayout);
			PushFrameWords(commands, a_prepared.framePushWords, a_prepared.frameTextures.get(), a_recording.Run());
			const auto draws = RecordingBufferRef(a_recording, a_bindings.draws);
			for (std::uint32_t program = 0; program < 2; ++program) {
				commands.BindPipeline(program ? a_prepared.pipelines->colour2 : a_prepared.pipelines->colour);
				// DCLFGrassPush in RunGrass.hlsl.
				const std::uint32_t words[kDrawPushWords]{ a_prepared.row.viewSlot, a_prepared.row.byteOffset, program, 0u, a_recording.Index(a_bindings.ids),
					a_recording.Index(a_bindings.depth), draws.viewSlot, draws.byteOffset,
					std::bit_cast<std::uint32_t>(1.0f / static_cast<float>(frame.width)), std::bit_cast<std::uint32_t>(1.0f / static_cast<float>(frame.height)),
					std::bit_cast<std::uint32_t>(frame.minDepth), std::bit_cast<std::uint32_t>(frame.maxDepth), a_prepared.pipelines->frontCCW };
				commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, words);
				commands.Draw(3, 1, 0, 0);
			}
			commands.EndPass();
		}

	private:
		std::shared_ptr<Resources> resources;
		std::shared_ptr<const DCLF::Features::Grass::GrassTables> tables;
		RenderGraphRuntime::Segment segment;
	};
}

namespace DCLF::Features::Grass
{
	namespace
	{
		std::shared_ptr<const void> TablesSetup(const Api::PassSetup& a_setup)
		{
			return SharedTablesOf(a_setup.scene);
		}

		// Interiors have no grass, and phase two runs only when the HZB is rebuilt this frame.
		bool Runs(const Api::PassContext& a_context, bool a_phaseTwo = false) { return !a_context.Interior() && (!a_phaseTwo || a_context.PhaseTwo()); }

		std::shared_ptr<org::RenderPass> MakeIndices(const Api::PassContext& a_context)
		{
			return Runs(a_context) ? Draws::MakeGrassIndicesPass(a_context.State<GrassTables>()) : nullptr;
		}

		template <std::uint32_t kPhase>
		std::shared_ptr<org::RenderPass> MakeCull(const Api::PassContext& a_context)
		{
			if (!Runs(a_context, kPhase == 2))
				return nullptr;
			return Draws::MakeGrassCullPass(a_context.Main(), a_context.State<GrassTables>(), kPhase, a_context.segment, a_context.Conditions());
		}

		template <std::uint32_t kMode>
		std::shared_ptr<org::RenderPass> MakeArgs(const Api::PassContext& a_context)
		{
			return Runs(a_context, kMode == kArgsPhaseTwo) ? Draws::MakeGrassArgsPass(a_context.State<GrassTables>(), kMode) : nullptr;
		}

		/** @brief The lighting or the resolve. */
		template <class Pass>
		std::shared_ptr<org::RenderPass> MakeShading(const Api::PassContext& a_context)
		{
			return Runs(a_context) ? std::make_shared<Pass>(a_context.Main(), a_context.State<GrassTables>(), a_context.segment) : nullptr;
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "grass.indices", .passName = "cs.dclf.z.grass-indices", .make = &MakeIndices, .setup = &TablesSetup, .cpuPipeline = true });
		a_context.RegisterPass({ .key = "grass.cull", .passName = "cs.dclf.z.grass-cull", .make = &MakeCull<1>, .setup = &TablesSetup, .cpuPipeline = true });
		a_context.RegisterPass({ .key = "grass.args", .passName = "cs.dclf.z.grass-args", .make = &MakeArgs<kArgsPhaseOne>, .setup = &TablesSetup, .cpuPipeline = true });
		a_context.RegisterPass({ .key = "grass.cull-phase2", .passName = "cs.dclf.grass-cull-phase2", .make = &MakeCull<2>, .setup = &TablesSetup });
		a_context.RegisterPass({ .key = "grass.args-phase2", .passName = "cs.dclf.grass-args-phase2", .make = &MakeArgs<kArgsPhaseTwo>, .setup = &TablesSetup });
		a_context.RegisterPass({ .key = "grass.lighting", .passName = "cs.dclf.grass-lighting", .make = &MakeShading<Draws::GrassLightingPass>, .setup = &TablesSetup, .cpuPipeline = true });
		a_context.RegisterPass({ .key = "grass.resolve", .passName = "cs.dclf.grass-resolve", .kind = Api::PassKind::Render, .make = &MakeShading<Draws::GrassResolvePass>, .setup = &TablesSetup, .cpuPipeline = true });
	}
}
