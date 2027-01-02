// Stages the water work the game side planned (Native/WaterEffects.h) as start steps.

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/DisplacementSlots.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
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

			/** @brief The effect's PS rows with every id the param holds, in id order. */
			NativeSteps::Rows RowsOf(const Step& a_step, std::size_t a_effect)
			{
				auto rows = NativePost::RowsOf(a_effect);
				for (std::uint32_t id = 0; id < a_step.count; ++id)
					NativePost::SetId(rows, id, a_step.ids[id][0], a_step.ids[id][1], a_step.ids[id][2], a_step.ids[id][3]);
				return rows;
			}

			/** @brief One draw's rows are one Constants::Upload (4 KiB): an unused first row and two a ripple. */
			constexpr std::size_t kRipplesPerDraw = (4096 / 16 - 1) / 2;

			/** @brief TranslationMatrix0 and 1 (ISWaterDisplacement.hlsl) of each ripple, from c1 on. */
			Constants::Location RippleRows(std::span<const Step> a_ripples)
			{
				std::vector<std::array<float, 4>> rows(1 + 2 * a_ripples.size());
				for (std::size_t r = 0; r < a_ripples.size(); ++r) {
					rows[1 + 2 * r] = a_ripples[r].ids[0];
					rows[2 + 2 * r] = a_ripples[r].ids[1];
				}
				auto at = Constants::Upload(std::as_bytes(std::span(rows)));
				if (!at)
					RenderGraph::Fatal("ISWaterDisplacementWadingRipple", "its computed constants could not be uploaded");
				return at;
			}

			DisplacementPass PassOf(Step::Kind a_kind)
			{
				return a_kind == Step::Kind::TexOffset ? DisplacementPass::TexOffset : a_kind == Step::Kind::Ripple ? DisplacementPass::Ripple :
				                                                                                                      DisplacementPass::Heightmap;
			}

			/** @brief Past this the oldest go: a simulation further behind would catch up too late. */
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
			* @brief The waiting steps in order. A quad step reads the pair's newest state and writes the other texture. The ripples draw onto the
			* newest. What the build has no pass or slot for waits for the next render.
			*/
			void StageDisplacement(Native::WaterEffects::Simulation& a_simulation)
			{
				auto& start = Start();
				auto& waiting = a_simulation.waiting;
				if (!start.group.Held(0)) {
					Frame::Driver::NoteStepLag(Frame::SegmentId::PreDepth, IS().post[static_cast<std::size_t>(PostPart::Start)].id, "the water displacement");
					return;
				}
				EnterScope();
				Native::WaterEffects::Simulation::Staged staged{ .taken = { .rippleGeometry = waiting.rippleGeometry }, .newest = a_simulation.newest };
				const auto submitted = a_simulation.staged.Submitted();
				bool any = false;
				if (waiting.clear) {
					constexpr auto effect = Effects::ISWaterDisplacementClearSimulation;
					const auto outcome = TakeStartStep({ WorldScope::WaterDisplacement, effect }, { .rows = NativePost::RowsOf(NativePost::EffectIndex(effect)), .submitted = submitted });
					if (outcome != StartOutcome::Waits) {
						any = outcome == StartOutcome::Staged;
						staged.taken.clear = true;
						waiting.clear = false;
						a_simulation.newest = RE::RENDER_TARGET::kWATER_DISPLACEMENT;
					}
				}
				SlotCursor cursor{ .slots = kDisplacementSlots };
				const std::span<const Step> steps = waiting.steps;
				std::size_t taken = 0;
				while (!waiting.clear && taken < steps.size()) {
					const auto& step = steps[taken];
					const bool ripple = step.kind == Step::Kind::Ripple;
					const std::int32_t target = ripple ? a_simulation.newest :
					                                     static_cast<std::int32_t>(RE::RENDER_TARGET::kWATER_DISPLACEMENT) + RE::RENDER_TARGET::kWATER_DISPLACEMENT_SWAP - a_simulation.newest;
					if (!cursor.Take(PassOf(step.kind), target == RE::RENDER_TARGET::kWATER_DISPLACEMENT_SWAP))
						break;
					std::size_t count = 1;
					const auto effect = EffectOf(step.kind);
					StepInput input{ .submitted = submitted };
					if (ripple) {
						while (count < kRipplesPerDraw && taken + count < steps.size() && steps[taken + count].kind == Step::Kind::Ripple)
							++count;
						input.rowsAt = RippleRows(steps.subspan(taken, count));
						if (const char* why = NativeSteps::BuildShape(waiting.rippleGeometry, input.sprite)) {
							Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::PreDepth, fmt::format("a native water ripple has no quad: {}", why));
							taken += count;
							continue;
						}
					} else
						input.rows = RowsOf(step, NativePost::EffectIndex(effect));
					const auto outcome = TakeStartStep({ WorldScope::WaterDisplacement, effect, { .index = cursor.slot } }, input, static_cast<std::uint32_t>(count));
					if (outcome == StartOutcome::Waits)
						break;
					any |= outcome == StartOutcome::Staged;
					if (outcome == StartOutcome::Staged && !ripple)
						a_simulation.newest = target;
					taken += count;
				}
				const auto rest = waiting.steps.begin() + static_cast<std::ptrdiff_t>(taken);
				staged.taken.steps.assign(waiting.steps.begin(), rest);
				waiting.steps.erase(waiting.steps.begin(), rest);
				if (any)
					a_simulation.staged.Keep(std::move(staged));
				LeaveScope();
			}

			/** @brief ISUnderwaterMask over the game side's quad, into kUNDERWATER_MASK. */
			void StageUnderwaterMask(const Native::WaterEffects::UnderwaterMask& a_mask)
			{
				EnterScope();
				constexpr auto effect = Effects::ISUnderwaterMask;
				StepInput input{ .rows = NativePost::RowsOf(NativePost::EffectIndex(effect)) };
				if (const char* why = NativeSteps::BuildShape(a_mask.quad.get(), input.sprite))
					Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::PreDepth, fmt::format("the native underwater mask has no quad: {}", why));
				else
					Start().maskDrawn |= TakeStartStep({ WorldScope::UnderwaterMask, effect }, input) == StartOutcome::Staged;
				LeaveScope();
			}
		}
	}

	void StageNativeWater(const Native::WaterEffects::Work& a_work, Native::WaterEffects::Simulation& a_simulation)
	{
		using namespace NativeStart;
		ZoneScopedN("CS.PostNative.Water");
		a_simulation.TakeBackLost();
		auto& waiting = a_simulation.waiting;
		BoundWaiting(waiting.steps);
		if (!Usable() || !IS().on || !Start().group.Registered() || !FrameAnchors::IsRenderOwner()) {
			static Util::ReasonLog log("[ORG native] water effects: the water work is not staged");
			log.Report(!IS().on ? "the ImageSpace steps are off" : !Start().group.Registered() ? "the start steps are not registered" :
																								 "not the render owner");
			return;
		}
		// A change of the pair in the shape is an event.
		const auto raised = RaisedShape();
		auto water = raised;
		WaterShapeNow(water);
		if (!(water == raised))
			RaiseShape("ImageSpace: the water update's textures changed");
		if (waiting.clear || !waiting.steps.empty())
			StageDisplacement(a_simulation);
		if (a_work.mask && a_work.mask->quad)
			StageUnderwaterMask(*a_work.mask);
	}
}
