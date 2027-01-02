// The pre-depth stage's water effects as CS passes. The number of simulation steps differs from frame to frame. The
// simulation is a sequence in which each step reads what the one before it wrote, so its passes are a row of slots
// (DisplacementSlotTarget) that NativeStart.cpp fills in order. Unused passes stay closed in the run gate.

#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "State.h"

#include <array>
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
		static_assert(2 + 3 * kDisplacementSlots <= kGateEntries);

		/** @brief None while the engine has no displacement pair. */
		template <class Values>
		std::optional<StartKey> StartKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape || !shape->displacementSize)
				return std::nullopt;
			return StartKey{ shape->displacementSize, shape->effects, shape->states,
				a_values.Get(Frame::Vars::DisplaySize()) };
		}

		void BuildStartSteps(StartBuild& a_build)
		{
			auto& state = IS();
			const auto& a_key = a_build.key;
			const auto& table = a_build.table;
			auto& part = table->parts[0];
			using E = Effects;
			using T = RE::RENDER_TARGET;
			const auto engine = [](std::int32_t a_target) { return StepTexture::Engine(a_target); };
			constexpr StepSampler kPoint{ 0, 0 }, kLinear{ 0, 1 };
			std::vector<KeyedStep> steps;
			const auto add = [&](WorldScope a_scope, E::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, StepDesc a_desc) {
				a_desc.effect = a_effect;
				steps.push_back({ { a_scope, a_effect, a_variant }, std::move(a_desc) });
			};
			// The restart (Native/WaterEffects.h): the engine clears kWATER_DISPLACEMENT to 0.5. Before every slot, since the passes run in the order
			// they are added.
			add(WorldScope::WaterDisplacement, E::ISWaterDisplacementClearSimulation, {},
				StepDesc{ .name = "water.clear", .output = engine(static_cast<std::int32_t>(T::kWATER_DISPLACEMENT)) });
			for (std::uint32_t s = 0; s < kDisplacementSlots; ++s) {
				const auto out = DisplacementSlotTarget(s), in = DisplacementSlotTarget(s + 1);
				StepDesc offset{ .name = fmt::format("water.texoffset.{}", s), .output = engine(out) };
				offset.Read(0, engine(in), kPoint);
				add(WorldScope::WaterDisplacement, E::ISWaterDisplacementTexOffset, { .index = s }, std::move(offset));
				add(WorldScope::WaterDisplacement, E::ISWaterDisplacementWadingRipple, { .index = s },
					StepDesc{ .name = fmt::format("water.ripple.{}", s), .output = engine(out) });
				StepDesc heightmap{ .name = fmt::format("water.heightmap.{}", s), .output = engine(out) };
				heightmap.Read(0, engine(in), kLinear);
				add(WorldScope::WaterDisplacement, E::ISWaterWadingHeightmap, { .index = s }, std::move(heightmap));
			}
			// One draw of the game half's quad (StageGeometry), reading nothing.
			add(WorldScope::UnderwaterMask, E::ISUnderwaterMask, {},
				StepDesc{ .name = "water.underwater-mask", .output = engine(static_cast<std::int32_t>(T::kUNDERWATER_MASK)) });

			auto& client = state.post[static_cast<std::size_t>(PostPart::Start)];
			client.batch.clear();
			std::vector<FrameAnchors::PassDesc> passes;
			// Recorded at execution, so unused instances skip and fold their barriers.
			for (const auto& step : steps)
				if (auto pass = AddStepPass(table, 0, step, client, "start"))
					passes.push_back(std::move(*pass));
			auto desc = PartClientDesc(static_cast<std::size_t>(PostPart::Start), std::move(passes));
			desc.rows = [rows = std::shared_ptr<const StepTable<1>>(table)](std::array<std::uint64_t, 4>& a_rows) { AllRows(rows->parts[0], a_rows); };
			// Each water update taps its own instances.
			desc.repeats = true;
			if (!desc.passes.empty())
				a_build.descs[0] = std::move(desc);
			logger::info(
				"[ORG] ImageSpace: the water effects are pre-depth stage passes: {} passes ({} displacement slots, "
				"the underwater mask), displacement {}x{}, built for the revision starting now",
				part.count, kDisplacementSlots, a_key.displacementSize, a_key.displacementSize);
		}

		/** @brief Writes a geometry step's buffer refs into the PerFrame words for its vertex stage. Returns why not, or empty. */
		std::string StageGeometry(const NativeSteps::Sprite& a_sprite, Pending& a_pending)
		{
			SceneRenderer::Family::Geometry geometry;
			auto owners = std::make_shared<SceneRenderer::Family::Owners>();
			if (auto why = LatchShape(a_sprite, geometry, *owners); !why.empty())
				return why;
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

	StartSteps& Start()
	{
		static StartSteps start;
		return start;
	}

	void DeclareStartSteps()
	{
		Start().group.Declare({ PostPart::Start }, Frame::DependsOn(Frame::Vars::EngineImageSpace(), Frame::Vars::EngineTargetShapes(), Frame::Vars::DisplaySize()), [](const Frame::Inputs& a_in) { return StartKeyOf(a_in); }, [](StartBuild& a_build) { BuildStartSteps(a_build); });
	}

	StartOutcome TakeStartStep(const StepKey& a_key, const StepInput& a_input, std::uint32_t a_quads)
	{
		using E = Effects;
		const auto& group = Start().group;
		const auto id = a_key.effect;
		const auto effect = NativePost::EffectIndex(id);
		constexpr auto segment = Frame::SegmentId::PreDepth;
		const auto what = [&] { return fmt::format("water step {}{}", kEffects[effect].effectName, VariantText(a_key.variant)); };
		// Every row is on.
		const auto find = group.Take(a_key, segment, what, "in the water effects", [] { return true; });
		if (!find)
			return StartOutcome::Waits;
		const auto entry = find->at.entry;
		const auto& part = find->Part();
		auto& client = group.ClientOf(*find);
		StageStep(client, entry, part.SpecOf(entry), effect, a_input);
		auto& pending = client.batch.back();
		if (id == E::ISWaterDisplacementWadingRipple || id == E::ISUnderwaterMask) {
			auto why = StageGeometry(a_input.sprite, pending);
			if (id == E::ISWaterDisplacementWadingRipple) {
				// ISWaterDisplacement.hlsl draws the quad's six indices once a ripple.
				if (why.empty() && pending.vertices != 6)
					why = fmt::format("a ripple's quad has {} indices, not 6", pending.vertices);
				pending.vertices *= a_quads;
			}
			if (!why.empty()) {
				client.batch.pop_back();
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment, fmt::format("{}'s geometry could not be staged: {}", kEffects[effect].effectName, why));
				return StartOutcome::Dropped;
			}
		}
		return StartOutcome::Staged;
	}
}
