// The pre-depth stage's water effects as CS passes, in graph mode.
//
// Main::RenderWaterEffects runs the displacement simulation, the flow copies and the underwater mask inside the pre-depth stage's window.
// How many simulation steps and flow copies a frame makes is the engine's late decision. So a flow copy is a set of instances, all on,
// and the k-th copy is instance k. The displacement simulation is a sequence in which each step reads what the one before it wrote, so
// its passes are a row of slots (DisplacementSlotTarget) that NativeStart fills in order. Unused passes stay closed in the run gate.
// The slot count follows the engine's bound of heightmap steps from its timer settings (HeightmapStepBound), part of the shape.

#include "EnginePorts/ImageSpace/StartSteps.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StepSource.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/** @brief Instances of each repeated water step a frame. More in one frame is a mismatch. */
		constexpr std::uint16_t kFlowInstances = 32;
		constexpr std::uint16_t kUnderwaterMaskInstances = 16;  // the water shapes the mask draws in a frame

		/** @brief The water update's heightmap step in seconds (0x3ccccccd, set by ImageSpaceEffectWaterDisplacement's Render). */
		constexpr double kHeightmapStep = 0.025;

		/**
		* @brief Displacement slots for a_heightmaps, the most heightmap steps of one update: these, its texture offset, the first slot when the
		* pair's newest state is in that slot's texture, and room for updates no render drew. What does not fit waits for the next render,
		* so the count bounds the work of a frame, not of the simulation.
		*/
		std::uint32_t DisplacementSlots(std::uint32_t a_heightmaps)
		{
			constexpr std::uint32_t kMost = 64;
			static_assert(1 + 3 * kMost + kFlowInstances + kUnderwaterMaskInstances <= kGateEntries);
			return std::min(a_heightmaps + 4, kMost);
		}

		/** @brief The start steps' key at a revision's values, or none while the engine has no displacement pair. */
		template <class Values>
		std::optional<StartKey> StartKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape || !IS().on || !shape->displacementSize)
				return std::nullopt;
			return StartKey{ shape->displacementSize, shape->flowCopySize, shape->flowMap, shape->effects, shape->states, DisplacementSlots(shape->heightmapSteps),
				a_values.Get(Frame::Vars::DisplaySize()) };
		}

		void BuildStartSteps(StartBuild& a_build);

		/** @brief All on. Each pass only works where the engine opens its gate entry. */
		void StartRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows)
		{
			for (std::uint32_t entry = 0; entry < a_part.count; ++entry)
				if (const auto row = a_part.RowOf(entry); row < 256)
					a_rows[row / 64] |= 1ull << (row % 64);
		}

		/**
		* @brief The start client's registration for a_build's key. Its declaration registers it when the revision starts, and the
		* revision switches its build in. Render thread.
		*/
		void BuildStartSteps(StartBuild& a_build)
		{
			auto& state = IS();
			const auto& a_key = a_build.key;
			const auto& table = a_build.table;
			auto& part = table->parts[0];
			using E = Effects;
			using T = RE::RENDER_TARGET;
			a_build.displacementSize = a_key.displacementSize;
			a_build.flowSize = a_key.flowCopySize;
			// The water draws are ordered after the copies by the published id, which names the map made at setup.
			if (a_key.flowCopySize && a_key.flowMap != reinterpret_cast<std::uint64_t>(state.publishedFlowMap))
				RenderGraph::Fatal("ImageSpace",
					state.publishedFlowMap ? "another texture with a UAV took the flow map's slot after it was published" :
											 "the flow map's slot holds a texture with a UAV, but no flow map was published");
			const auto engine = [](std::int32_t a_target) { return StepTexture::Engine(a_target); };
			constexpr StepSampler kPoint{ 0, 0 }, kLinear{ 0, 1 };
			struct Pending
			{
				StepKey key;
				StepDesc desc;
			};
			std::vector<Pending> steps;
			const auto add = [&](WorldScope a_scope, E::ImageSpaceEffectEnum a_effect, std::uint16_t a_variant, StepDesc a_desc) {
				a_desc.effect = a_effect;
				steps.push_back({ { a_scope, a_effect, a_variant }, std::move(a_desc) });
			};
			// The displacement's restart (Native/WaterEffects.h): the engine clears kWATER_DISPLACEMENT to 0.5, what ClearSimulation draws.
			// Before every slot, since the passes run in the order they are added.
			add(WorldScope::WaterDisplacement, E::ISWaterDisplacementClearSimulation, 0,
				StepDesc{ .name = "water.clear", .output = engine(static_cast<std::int32_t>(T::kWATER_DISPLACEMENT)) });
			for (std::uint32_t s = 0; s < a_key.slots; ++s) {
				const auto out = DisplacementSlotTarget(s), in = DisplacementSlotTarget(s + 1);
				StepDesc offset{ .name = fmt::format("water.texoffset.{}", s), .output = engine(out) };
				offset.inputs[0] = engine(in);
				offset.samplers[0] = kPoint;
				add(WorldScope::WaterDisplacement, E::ISWaterDisplacementTexOffset, Variant::Displacement(s), std::move(offset));
				add(WorldScope::WaterDisplacement, E::ISWaterDisplacementWadingRipple, Variant::Displacement(s),
					StepDesc{ .name = fmt::format("water.ripple.{}", s), .output = engine(out) });
				StepDesc heightmap{ .name = fmt::format("water.heightmap.{}", s), .output = engine(out) };
				heightmap.inputs[0] = engine(in);
				heightmap.samplers[0] = kLinear;
				add(WorldScope::WaterDisplacement, E::ISWaterWadingHeightmap, Variant::Displacement(s), std::move(heightmap));
			}
			// Each reads its loaded texture by heap index, with no declared input.
			if (a_build.flowSize)
				for (std::uint16_t k = 0; k < kFlowInstances; ++k)
					add(WorldScope::FlowCopy, E::ISCopySubRegionCS, k, StepDesc{ .name = fmt::format("flow.copy.{}", k), .output = engine(kFlowMapOutput) });
			// The underwater mask: one draw per water shape, of the engine's geometry (StageGeometry), reading nothing.
			for (std::uint16_t k = 0; k < kUnderwaterMaskInstances; ++k)
				add(WorldScope::UnderwaterMask, E::ISUnderwaterMask, k,
					StepDesc{ .name = fmt::format("water.underwater-mask.{}", k), .output = engine(static_cast<std::int32_t>(T::kUNDERWATER_MASK)) });

			auto& client = state.post[static_cast<std::size_t>(PostPart::Start)];
			client.batch.clear();
			std::vector<FrameAnchors::PassDesc> passes;
			for (auto& step : steps) {
				if (part.count >= kGateEntries) {
					logger::error("[ORG] ImageSpace: the start steps do not fit the gate's {} entries ({} displacement slots); {} and later have no pass",
						kGateEntries, a_key.slots, step.desc.name);
					break;
				}
				std::string error;
				auto spec = MakeStepSpec(step.desc, part.count, error);
				if (!spec) {
					logger::info("[ORG] ImageSpace: start step {} has no pass ({})", step.desc.name, error);
					continue;
				}
				// Most instances are empty most frames, so they record at execution and unused ones skip and fold their barriers.
				const auto entry = AddStep(*table, 0, step.key, spec);
				passes.push_back(StepPassDesc(table, 0, entry, client, spec));
			}
			auto desc = PartClientDesc(static_cast<std::size_t>(PostPart::Start), std::move(passes));
			desc.rows = [rows = std::shared_ptr<const StepTable<1>>(table)](std::array<std::uint64_t, 4>& a_rows) { StartRows(rows->parts[0], a_rows); };
			// Each water update and flow copy taps its own instances, and the frame's taps add up.
			desc.repeats = true;
			desc.segmentOnly = true;
			// An empty client is no client. Its declaration then registers none.
			if (!desc.passes.empty())
				a_build.descs[0] = std::move(desc);
			logger::info("[ORG] ImageSpace: the water effects are pre-depth stage passes: {} passes ({} displacement slots, {} flow copies, "
						 "{} underwater mask draws), displacement {}x{}, flow map {}x{}, built for the revision starting now",
				part.count, a_key.slots, a_build.flowSize ? kFlowInstances : 0, kUnderwaterMaskInstances, a_build.displacementSize,
				a_build.displacementSize, a_build.flowSize, a_build.flowSize);
		}

		/** @brief Writes a geometry step's buffer refs (a ripple's quad, a water shape the underwater mask draws) into the PerFrame words for its vertex stage. Returns why not, or empty. */
		std::string StageGeometry(Pending& a_pending)
		{
			const auto draw = StepSource::DrawGeometry();
			const auto* shape = static_cast<const SceneRenderer::Family::TriShape*>(draw.shape);
			SceneRenderer::Family::Geometry geometry;
			auto owners = std::make_shared<SceneRenderer::Family::Owners>();
			std::string detail;
			const auto result = SceneRenderer::Family::LatchGeometry(shape, 0, draw.triangles, ~std::uint64_t(0), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, geometry, *owners, &detail);
			if (result != SceneRenderer::Family::GeometryResult::Ok)
				return fmt::format("{} ({})", SceneRenderer::Family::ReasonOf(result), detail);
			if (geometry.firstIndex > 0xFFFF || geometry.stride > 0xFFFF)
				return "its first index or stride does not fit the latch's 16-bit fields";
			a_pending.at.frameSrv = geometry.vertexRef.viewSlot;
			a_pending.at.frameOffset = geometry.vertexRef.byteOffset;
			a_pending.at.frameSize = geometry.indexRef.viewSlot;
			a_pending.at.source = geometry.indexRef.byteOffset;
			a_pending.at.padding = geometry.stride | (geometry.firstIndex << 16);
			a_pending.vertices = geometry.indexCount;
			a_pending.source = std::move(owners);
			return {};
		}
	}

	std::uint32_t HeightmapStepBound()
	{
		const auto* timer = RE::BSTimer::GetSingleton();
		const double sample = timer->clamp > 0.0f ? static_cast<double>(timer->clamp) * 0.001 : 1.0 / 6.0;
		double delta = sample;
		const std::uint32_t history = timer->smoothingSampleCount;
		if (history >= 3)
			delta = ((history - 1) * sample - std::min(sample, 0.05)) / (history - 2);
		// The game only slows time. A faster multiplier counts as its next whole multiple, so ramps do not change the bound.
		const float multiplier = std::max({ 1.0f, RE::BSTimer::QGlobalTimeMultiplier(), RE::BSTimer::QGlobalTimeMultiplierTarget() });
		delta *= std::ceil(static_cast<double>(multiplier));
		// Past the gate's entries the build reports it. The clamp only keeps the cast defined.
		const double steps = std::min(std::ceil(delta / kHeightmapStep) + 1.0, static_cast<double>(kGateEntries));
		return static_cast<std::uint32_t>(steps);
	}

	StartSteps& Start()
	{
		static StartSteps start;
		return start;
	}

	void DeclareStartSteps()
	{
		Start().group.Declare({ PostPart::Start }, Frame::DependsOn(Frame::Vars::EngineImageSpace(), Frame::Vars::DisplaySize()), [](const Frame::Inputs& a_in) { return StartKeyOf(a_in); }, [](StartBuild& a_build) { BuildStartSteps(a_build); });
	}

	WorldScope StartStepScope()
	{
		const auto& start = Start();
		if (!IS().on || !start.group.Registered())
			return WorldScope::None;
		// The underwater mask has no scope of its own: its effect is the step, wherever Main::RenderWaterEffects draws it.
		if (start.scope == WorldScope::None && IS().current && kEffects[IS().current->effect].id == Effects::ISUnderwaterMask)
			return WorldScope::UnderwaterMask;
		return start.scope;
	}

	bool TakeStartStep(std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups)
	{
		auto& state = IS();
		auto& start = Start();
		const auto id = kEffects[a_effect].id;
		using E = Effects;
		const auto segment = Frame::SegmentId::PreDepth;
		const auto frame = Frame::Driver::Current().frame;
		if (start.frame != frame) {
			start.frame = frame;
			start.flows = 0;
			start.masks = 0;
		}
		const auto scope = StartStepScope();
		start.outcome = StartOutcome::Waits;
		std::uint16_t variant = 0;
		std::uint16_t limit = 1;
		std::uint16_t instance = 0;
		if (start.scope == WorldScope::WaterDisplacement) {
			if (id != E::ISWaterDisplacementClearSimulation)
				variant = Variant::Displacement(start.slot);
		} else if (scope == WorldScope::FlowCopy) {
			instance = start.flows++;
			limit = kFlowInstances;
			variant = instance;
		} else if (scope == WorldScope::UnderwaterMask) {
			instance = start.masks++;
			limit = kUnderwaterMaskInstances;
			variant = instance;
		}
		auto& client = state.post[static_cast<std::size_t>(PostPart::Start)];
		const auto what = [&] { return fmt::format("water step {} (variant {:#x})", kEffects[a_effect].effectName, variant); };
		if (instance >= limit) {
			if (!start.group.Held(0)) {
				Frame::Driver::NoteStepLag(segment, client.id, what());
				return true;
			}
			start.outcome = StartOutcome::Dropped;
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment,
				fmt::format("{} instance {} of the frame is past the pre-depth stage's {} instances; it draws nothing", kEffects[a_effect].effectName, instance, limit));
			return true;
		}
		const StepKey key{ scope, id, variant };
		const auto find = start.group.Find(key);
		if (!start.group.Draws(find, segment, what, "in the water effects"))
			return true;
		const auto entry = find.at.entry;
		const auto& part = find.Part();
		// Every row is on, so a row off is a build the key left it out of. A pass not made was left out by its graph build (MakePass).
		if (!RowOn(segment, part.RowOf(entry)) || !part.Made(entry)) {
			Frame::Driver::NoteStepLag(segment, client.id, what());
			return true;
		}
		start.outcome = StartOutcome::Dropped;
		const auto before = client.batch.size();
		StageStep(client, entry, part.SpecOf(entry), a_effect, a_compute, a_groups);
		if (client.batch.size() == before)
			return true;
		auto& pending = client.batch.back();
		if (id == E::ISWaterDisplacementWadingRipple || id == E::ISUnderwaterMask) {
			auto why = StageGeometry(pending);
			if (id == E::ISWaterDisplacementWadingRipple) {
				// The ripples' vertex stage draws the quad's six indices once a ripple (ISWaterDisplacement.hlsl).
				if (why.empty() && pending.vertices != 6)
					why = fmt::format("a ripple's quad has {} indices, not 6", pending.vertices);
				pending.vertices *= start.quads;
			}
			if (!why.empty()) {
				client.batch.pop_back();
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment, fmt::format("{}'s geometry could not be staged: {}", kEffects[a_effect].effectName, why));
				return true;
			}
		} else if (id == E::ISCopySubRegionCS) {
			// BGSAutoWater loads these and never writes them, so the graph exempts them from declarations. Held until the run retires.
			auto* view = StepSource::FlowSource();
			::DCLF::GpuTextures::Binding binding;
			if (const auto outcome = ::DCLF::GpuTextures::Get().ResolveBinding(view, kImageSpaceTag).Take(binding); !outcome.Ready()) {
				client.batch.pop_back();
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment,
					fmt::format("a flow copy's source texture has no heap index: {}", ::DCLF::GpuTextures::DescribeFailure(view, 0, outcome)));
				return true;
			}
			pending.at.source = binding.index;
			pending.source = std::move(binding.owner);
		}
		start.outcome = StartOutcome::Staged;
		return true;
	}
}
