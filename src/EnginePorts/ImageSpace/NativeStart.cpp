// Native's water work as start steps: the displacement simulation, the flow copies and the underwater mask the game side planned
// (Native/WaterEffects.h), staged with CS's rows and no engine call.

#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/StepSource.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativeStart
	{
		namespace
		{
			using Step = Native::WaterEffects::DisplacementStep;

			Effects::ImageSpaceEffectEnum EffectOf(Step::Kind a_kind)
			{
				switch (a_kind) {
				case Step::Kind::TexOffset:
					return Effects::ISWaterDisplacementTexOffset;
				case Step::Kind::Ripple:
					return Effects::ISWaterDisplacementWadingRipple;
				default:
					return Effects::ISWaterWadingHeightmap;
				}
			}

			/** @brief A quad step's rows: the effect's PS rows with every id the param holds, in id order, as BuildRows copies the param. */
			NativeSteps::Rows RowsOf(const Step& a_step, std::size_t a_effect)
			{
				auto rows = NativePost::RowsOf(a_effect);
				for (std::uint32_t id = 0; id < a_step.count; ++id)
					NativePost::SetId(rows, id, a_step.ids[id][0], a_step.ids[id][1], a_step.ids[id][2], a_step.ids[id][3]);
				return rows;
			}

			/** @brief The ripples one draw takes: its rows go up in one Constants::Upload (4 KiB), an unused first row and two a ripple. */
			constexpr std::size_t kRipplesPerDraw = (4096 / 16 - 1) / 2;

			/**
			* @brief Sets the rows of a ripple draw: each ripple's two vertex rows (TranslationMatrix0 and 1, ISWaterDisplacement.hlsl) from
			* c1 on, which the vertex stage reads by ripple.
			*/
			void SetRippleRows(std::span<const Step> a_ripples)
			{
				StepSource::SetRows({});
				std::vector<std::array<float, 4>> rows(1 + 2 * a_ripples.size());
				for (std::size_t r = 0; r < a_ripples.size(); ++r) {
					rows[1 + 2 * r] = a_ripples[r].ids[0];
					rows[2 + 2 * r] = a_ripples[r].ids[1];
				}
				const auto bytes = std::as_bytes(std::span(rows));
				auto& native = NativeSteps::Get();
				native.rowsAt = Constants::Upload(bytes);
				if (!native.rowsAt.owner)
					RenderGraph::Fatal("ISWaterDisplacementWadingRipple", "its computed constants have no ring chunk");
				native.rows.size = static_cast<std::uint32_t>(bytes.size());
			}

			/** @brief The displacement slots the frame's steps took so far. */
			struct SlotCursor
			{
				std::uint32_t slots = 0;  // the build's
				std::uint32_t slot = 0;
				int pass = -1;  // the slot's last pass taken, in the slot's order (PassOf), or -1

				static int PassOf(Step::Kind a_kind) { return a_kind == Step::Kind::TexOffset ? 0 : a_kind == Step::Kind::Ripple ? 1 : 2; }

				/** @brief Moves to the next pass of a_kind into a_target. False when the build has none left. */
				bool Take(Step::Kind a_kind, std::int32_t a_target)
				{
					const int wanted = PassOf(a_kind);
					auto at = slot;
					if (DisplacementSlotTarget(at) != a_target)
						++at;
					else if (pass >= wanted)
						at += 2;
					if (at >= slots)
						return false;
					slot = at;
					pass = wanted;
					return true;
				}
			};

			/** @brief The most quad steps that wait for a frame. Past it the oldest go: a simulation further behind would catch up too late. */
			constexpr std::size_t kMostWaiting = 64;

			void BoundWaiting(std::vector<Step>& a_steps)
			{
				auto quads = static_cast<std::size_t>(std::ranges::count_if(a_steps, [](const Step& a_step) { return a_step.kind != Step::Kind::Ripple; }));
				std::size_t dropped = 0;
				while (quads > kMostWaiting)
					quads -= a_steps[dropped++].kind != Step::Kind::Ripple ? 1 : 0;
				a_steps.erase(a_steps.begin(), a_steps.begin() + static_cast<std::ptrdiff_t>(dropped));
			}

			/**
			* @brief The simulation's waiting steps in order: the restart's clear, then the steps. A quad step writes the texture of the pair that
			* does not hold the newest state, which it reads, and then does; the ripples draw onto the newest. What the frame's build has no
			* pass or slot for waits for the next render.
			*/
			void StageDisplacement(Native::WaterEffects::Simulation& a_simulation)
			{
				auto& start = Start();
				auto& waiting = a_simulation.waiting;
				const auto held = start.group.Held(0);
				if (!held) {
					Frame::Driver::NoteStepLag(Frame::SegmentId::PreDepth, IS().post[static_cast<std::size_t>(PostPart::Start)].id, "the water displacement");
					return;
				}
				EnterScope(ScopeKind::Water);
				start.scope = WorldScope::WaterDisplacement;
				start.quads = 1;
				if (waiting.clear) {
					const auto effect = NativePost::EffectIndex(Effects::ISWaterDisplacementClearSimulation);
					StepSource::SetRows(NativePost::RowsOf(effect));
					const ArmedStep armed(effect, ShaderOf(effect));
					TakeStartStep(effect, false, {});
					if (start.outcome != StartOutcome::Waits) {
						waiting.clear = false;
						a_simulation.newest = RE::RENDER_TARGET::kWATER_DISPLACEMENT;
					}
				}
				SlotCursor cursor{ .slots = held->key.slots };
				const std::span<const Step> steps = waiting.steps;
				std::size_t taken = 0;
				while (!waiting.clear && taken < steps.size()) {
					const auto& step = steps[taken];
					const bool ripple = step.kind == Step::Kind::Ripple;
					const std::int32_t target = ripple ? a_simulation.newest :
					                                     static_cast<std::int32_t>(RE::RENDER_TARGET::kWATER_DISPLACEMENT) + RE::RENDER_TARGET::kWATER_DISPLACEMENT_SWAP - a_simulation.newest;
					if (!cursor.Take(step.kind, target))
						break;
					start.slot = cursor.slot;
					std::size_t count = 1;
					const auto effect = NativePost::EffectIndex(EffectOf(step.kind));
					if (ripple) {
						while (count < kRipplesPerDraw && taken + count < steps.size() && steps[taken + count].kind == Step::Kind::Ripple)
							++count;
						SetRippleRows(steps.subspan(taken, count));
					} else
						StepSource::SetRows(RowsOf(step, effect));
					start.quads = static_cast<std::uint32_t>(count);
					const ArmedStep armed(effect, ShaderOf(effect));
					if (ripple) {
						if (const char* why = NativeSteps::BuildShape(waiting.rippleGeometry, NativeSteps::Get().sprite)) {
							Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::PreDepth, fmt::format("a native water ripple has no quad: {}", why));
							taken += count;
							continue;
						}
					}
					TakeStartStep(effect, false, {});
					if (start.outcome == StartOutcome::Waits)
						break;
					if (start.outcome == StartOutcome::Staged && !ripple)
						a_simulation.newest = target;
					taken += count;
				}
				waiting.steps.erase(waiting.steps.begin(), waiting.steps.begin() + static_cast<std::ptrdiff_t>(taken));
				start.scope = WorldScope::None;
				LeaveScope();
			}

			/** @brief The flow copies (ISCopySubRegionCS): the CS b0 block is the region, one group per 8x8 pixels. */
			void StageFlowCopies(const std::vector<Native::WaterEffects::FlowCopy>& a_copies)
			{
				auto& start = Start();
				EnterScope(ScopeKind::FlowMap);
				start.scope = WorldScope::FlowCopy;
				const auto effect = NativePost::EffectIndex(Effects::ISCopySubRegionCS);
				for (const auto& copy : a_copies) {
					auto rows = NativePost::ExplicitRows(2);
					for (std::uint32_t i = 0; i < 8; ++i)
						NativePost::SetBits(rows, i / 4, i % 4, copy.region[i]);
					StepSource::SetRows(rows);
					const ArmedStep armed(effect, ShaderOf(effect), true);
					NativeSteps::Get().flowSource = copy.source.get();
					TakeStartStep(effect, true, { (copy.region[2] + 7) >> 3, (copy.region[3] + 7) >> 3, 1 });
				}
				start.scope = WorldScope::None;
				LeaveScope();
			}

			/** @brief The underwater mask (ISUnderwaterMask) over the quad the game half made, into kUNDERWATER_MASK, as the mask render draws it. */
			void StageUnderwaterMask(const Native::WaterEffects::UnderwaterMask& a_mask)
			{
				auto& start = Start();
				EnterScope(ScopeKind::Water);
				start.scope = WorldScope::UnderwaterMask;
				const auto effect = NativePost::EffectIndex(Effects::ISUnderwaterMask);
				StepSource::SetRows(NativePost::RowsOf(effect));
				{
					const ArmedStep armed(effect, ShaderOf(effect));
					if (const char* why = NativeSteps::BuildShape(a_mask.quad.get(), NativeSteps::Get().sprite))
						Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::PreDepth, fmt::format("the native underwater mask has no quad: {}", why));
					else {
						TakeStartStep(effect, false, {});
						start.maskDrawn |= start.outcome == StartOutcome::Staged;
					}
				}
				start.scope = WorldScope::None;
				LeaveScope();
			}
		}
	}

	namespace NativeStart
	{
		void Stage(const Native::WaterEffects::Work& a_work, Native::WaterEffects::Simulation& a_simulation)
		{
			ZoneScopedN("CS.PostNative.Water");
			auto& waiting = a_simulation.waiting;
			BoundWaiting(waiting.steps);
			if (!Usable() || !IS().on || !Start().group.Registered() || !FrameAnchors::IsRenderOwner()) {
				static Util::ReasonLog log("[ORG native] water effects: the water work is not staged");
				log.Report(!IS().on ? "the ImageSpace steps are off" : !Start().group.Registered() ? "the start steps are not registered" :
																									 "not the render owner");
				return;
			}
			// The water update reads the displacement pair, the flow map and the timer the shape holds. Their change is an event.
			const auto raised = RaisedShape();
			auto water = raised;
			WaterShapeNow(water);
			if (!(water == raised))
				RaiseShape("ImageSpace: the water update's textures or timer changed");
			if (waiting.clear || !waiting.steps.empty())
				StageDisplacement(a_simulation);
			if (!a_work.copies.empty())
				StageFlowCopies(a_work.copies);
			if (a_work.mask && a_work.mask->quad)
				StageUnderwaterMask(*a_work.mask);
		}
	}
}
