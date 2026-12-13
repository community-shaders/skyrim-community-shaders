// The CPU port of the fade OnVisible. The port itself is pure and runs on any thread.
// Node reads and writes, frame sampling and the parity check are render thread only.

#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesAddresses.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Snapshot/Publication.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>

namespace DCLF::FadeState
{
	namespace
	{
		using Engine::At;
		using Engine::Global;

		constexpr Engine::Offset kTreeRtti{ { 414565 }, { 527636 } };  // NiRTTI of BSTreeNode
		constexpr Engine::Offset kLogf{ { 109730 }, { 102274 } };      // the engine's CRT logf (its jmp [IAT] thunk)
		constexpr Engine::Offset kPowf{ { 109717 }, { 102262 } };      // ... and powf
		using Engine::kOnVisibleSlot;
		// The world scene graph's main camera. The camera setup in Main::Draw takes the tree height base from it.
		constexpr std::size_t kSceneGraphCamera = 0x128;
		constexpr std::size_t kCameraLodAdjust = 0x184;

		/** @brief The ticket's fade inputs (TicketPart::Fades), taken in the game half. */
		struct TicketFades
		{
			std::array<float, 4> eye{};
			std::array<float, 2> treeHeight{ 0.0f, std::numeric_limits<float>::infinity() };
			FadeFrame frame{};  // the engine's values, the step for one update; no camera, no tree height
		};

		// The newest TicketFades::eye. Its readers run beside the frame start, and one that mixes two frames' floats is as good as either.
		std::array<std::atomic<float>, 4> gameEye{};

		/** @brief The rendered ticket's fade inputs, or null before the first ticket. */
		const TicketFades* Ticketed()
		{
			return static_cast<const TicketFades*>(TicketPartOf(TicketPart::Fades));
		}

		/** @brief The world scene graph's main camera, read now. Null when there is none. */
		const RE::NiCamera* MainCameraNow()
		{
			const auto* sceneGraph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
			return sceneGraph ? At<const RE::NiCamera*>(sceneGraph, kSceneGraphCamera) : nullptr;
		}

		/** @brief MINSS a, b: a when a < b, else b (b when either is NaN). */
		float MinSS(float a_a, float a_b) { return a_a < a_b ? a_a : a_b; }
		/** @brief MAXSS a, b: a when a > b, else b. */
		float MaxSS(float a_a, float a_b) { return a_a > a_b ? a_a : a_b; }
		/** @brief UCOMISS's ZF: equal, or unordered. */
		bool UnorderedEqual(float a_a, float a_b) { return !(a_a < a_b) && !(a_a > a_b); }

		std::uint32_t TypeOf(const FadeNodeState& a_state) { return (a_state.levels >> 8) & 0xFu; }

		/** @brief Frames since last visible, with the engine's 32-bit wraparound. */
		std::int32_t SinceVisible(const FadeNodeState& a_state, const FadeFrame& a_frame)
		{
			return static_cast<std::int32_t>(static_cast<std::uint32_t>(a_frame.counter) - static_cast<std::uint32_t>(a_state.lastVisible));
		}
		bool LongUnseen(const FadeNodeState& a_state, const FadeFrame& a_frame)
		{
			return a_state.lastVisible < static_cast<std::int32_t>(static_cast<std::uint32_t>(a_frame.counter) - 20u);
		}

		/** @brief FUN_14147b110: the fade value; writes the LOD metric and the unscaled distance. */
		float FadeValue(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame, float& a_distance)
		{
			const std::uint32_t type = TypeOf(a_state);
			const float divisor = a_frame.divisors[type];
			float scale;
			if (divisor > 0.0f) {
				scale = a_frame.lodAdjust / divisor;
			} else {
				scale = a_frame.defaultScale;
				if (type != 6) {
					a_state.flags |= kFadeFlagFadedIn;
					a_state.currentFade = 1.0f;
				}
			}
			const float dy = a_centre[1] - a_frame.eye[1];
			const float dx = a_centre[0] - a_frame.eye[0];
			const float dz = a_centre[2] - a_frame.eye[2];
			const float sum = (dy * dy + dx * dx) + dz * dz;
			const float distance = std::sqrt(sum);
			a_distance = distance;
			const float x = distance * scale;
			const float nearDistance = a_frame.distanceMult * a_root.nearDistance;
			float value = a_frame.one;
			if (x > nearDistance && a_frame.lodUpdates)
				value = a_frame.one - (x - nearDistance) / (a_frame.distanceMult * a_root.farDistance - nearDistance);
			a_state.previousMetric = a_state.metric;
			a_state.metric = x * a_frame.metricScale;
			if (a_frame.overridden)
				a_state.metric = a_frame.metricOverride;
			return value;
		}

		/** @brief FUN_14147a430: the LOD level and its cross-fade. */
		void LodStep(FadeNodeState& a_state, const FadeRootStatic& a_root, float a_distance, const FadeFrame& a_frame)
		{
			std::uint8_t l152 = static_cast<std::uint8_t>(a_state.levels);
			std::uint8_t l153 = static_cast<std::uint8_t>(a_state.levels >> 8);
			std::uint8_t level = l152 & 0xF;
			l152 = static_cast<std::uint8_t>((l152 & 0xF) | (l152 << 4));
			l153 &= 0x7F;
			if (((l153 & 0xF0) == 0x20 && UnorderedEqual(a_frame.one, a_state.currentFade)) || !a_frame.lodUpdates) {
				const float scale = a_root.lodScale;
				const bool tree = (l153 & 0xF) == 4 && (a_root.bits & kFadeRootTreeThresholds);
				const float farThreshold = tree ? a_frame.treeLodFar : a_frame.lodFar;
				const float nearThreshold = tree ? a_frame.treeLodNear : a_frame.lodNear;
				float farDistance = farThreshold * scale;
				if (farThreshold > 0.0f)
					farDistance = MaxSS(a_frame.lodMinimum, farDistance);
				float nearDistance = nearThreshold * scale;
				if (nearThreshold > 0.0f)
					nearDistance = MaxSS(a_frame.lodMinimum, nearDistance);
				level = a_distance > farDistance ? 1 : (a_distance <= nearDistance ? 3 : 2);
			}
			if (LongUnseen(a_state, a_frame) || !a_frame.lodUpdates) {
				l152 = static_cast<std::uint8_t>((l152 & 0xF0) | level);
				l153 = static_cast<std::uint8_t>((l153 & 0xAF) | 0x20);
			} else {
				std::uint8_t state = l153;
				const std::uint8_t transition = state & 0x70;
				if (transition > 0x20) {
					state = static_cast<std::uint8_t>((state & 0xBF) | 0x30);
					a_state.blend = MinSS(a_frame.deltaTime / a_frame.blendTime + a_state.blend, a_frame.one);
					if (UnorderedEqual(a_state.blend, a_frame.one)) {
						l152 = static_cast<std::uint8_t>((l152 & 0xF0) | ((l152 + 1) & 0xF));
						state = static_cast<std::uint8_t>((state & 0x2F) | 0x80);
					}
				} else if (transition < 0x20) {
					state = static_cast<std::uint8_t>((state & 0x9F) | 0x10);
					a_state.blend = MaxSS(a_state.blend - a_frame.deltaTime / a_frame.blendTime, 0.0f);
					if (UnorderedEqual(a_state.blend, 0.0f))
						state = static_cast<std::uint8_t>((state & 0x0F) | 0xA0);
				} else {
					const std::uint8_t previous = l152 >> 4;
					if (previous < level) {
						a_state.blend = 0.0f;
						state = static_cast<std::uint8_t>((state & 0x0F) | 0xC0);
					} else if (previous > level) {
						a_state.blend = 1.0f;
						state = static_cast<std::uint8_t>((state & 0x0F) | 0x80);
						l152 = static_cast<std::uint8_t>((l152 & 0xF0) | level);
					}
				}
				l153 = state;
			}
			a_state.levels = (a_state.levels & 0xFFFF0000u) | l152 | (std::uint32_t(l153) << 8);
		}

		/** @brief FUN_14147a160: the fade state machine. */
		void FadeUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], float a_amount, const FadeFrame& a_frame)
		{
			float distance = 0.0f;
			const float value = FadeValue(a_state, a_root, a_centre, a_frame, distance);
			if (a_state.flags & kFadeFlagLodInUpdate)
				LodStep(a_state, a_root, distance, a_frame);
			const std::uint32_t type = TypeOf(a_state);
			if (type != 8 && LongUnseen(a_state, a_frame) && a_frame.snapRadiusLimit > a_state.snapRadius) {
				if (value > a_frame.fadeInAbove || ((a_state.flags & kFadeFlagFadedIn) && value > a_frame.fadeOutBelow)) {
					a_state.flags |= kFadeFlagFadedIn;
					a_state.currentFade = 1.0f;
				} else {
					a_state.currentFade = 0.0f;
					a_state.flags &= ~kFadeFlagFadedIn;
				}
			}
			const bool alwaysOut = ((a_root.bits >> kFadeRootBitsShift) & 1u) != 0;
			const float one = a_frame.one;
			bool fadeOut = false;
			if (!alwaysOut) {
				const bool fadedIn = (a_state.flags & kFadeFlagFadedIn) != 0;
				if (fadedIn && (!UnorderedEqual(a_amount, one) || !UnorderedEqual(one, a_state.amountFade))) {
					// Toward fadeAmount (a script's fade), or past the snap threshold.
					const float step = MinSS(a_frame.deltaTime / a_frame.amountTime, a_frame.stepMax);
					float fade;
					if (a_amount > a_frame.amountSnapAbove) {
						fade = a_amount - a_frame.amountSnapOffset;
					} else {
						const float last = a_state.amountFade;
						fade = a_amount >= last ? MinSS(last + step, a_amount) : MaxSS(last - step, a_amount);
					}
					a_state.currentFade = fade;
					a_state.amountFade = fade;
					return;
				}
				const float current = a_state.currentFade;
				const bool fadeIn = (!fadedIn && value > a_frame.fadeInAbove) || (current > 0.0f && current < one && value > a_frame.fadeOutBelow);
				if (fadeIn) {
					if (SinceVisible(a_state, a_frame) > 1 && type != 8) {
						a_state.currentFade = 1.0f;
						a_state.flags |= kFadeFlagFadedIn;
						return;
					}
					const float fade = MinSS(MinSS(a_frame.deltaTime / a_frame.fadeInTime, a_frame.stepMax) + a_state.currentFade, one);
					a_state.currentFade = fade;
					if (fade < one)
						return;
					a_state.flags |= kFadeFlagFadedIn;
					return;
				}
			}
			// 0x14147a36a: fading out, or nothing.
			if ((a_state.flags & kFadeFlagFadedIn) && (alwaysOut || value < a_frame.fadeOutBelow)) {
				fadeOut = true;
			} else {
				const float current = a_state.currentFade;
				if (!(current > 0.0f) || !(current < one))
					return;
				if (!alwaysOut && !(value < a_frame.fadeInAbove))
					return;
				fadeOut = true;
			}
			if (fadeOut) {
				if (SinceVisible(a_state, a_frame) > 1 && type != 8) {
					a_state.currentFade = 0.0f;
				} else {
					const float fade = MaxSS(a_state.currentFade - MinSS(a_frame.deltaTime / a_frame.fadeOutTime, a_frame.stepMax), 0.0f);
					a_state.currentFade = fade;
					if (fade > 0.0f)
						return;
				}
				a_state.flags &= ~kFadeFlagFadedIn;
			}
		}

		/** @brief BSFadeNode::OnVisible for a process with cameraRelatedUpdates: whether it goes on into the children. */
		bool FadeNodeOnVisible(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame)
		{
			const float amount = a_root.fadeAmount;
			if (!a_frame.fadesOn)
				return true;
			if ((a_state.flags & kFadeFlagSettled) && UnorderedEqual(a_frame.one, amount) && UnorderedEqual(a_frame.one, a_state.currentFade))
				return true;
			if (TypeOf(a_state) == 6 && !a_frame.overridden) {
				float distance = 0.0f;
				FadeValue(a_state, a_root, a_centre, a_frame, distance);
				if (!a_frame.lodUpdates) {
					a_state.flags |= kFadeFlagFadedIn;
					a_state.currentFade = 1.0f;
				}
				if (!(a_state.flags & kFadeFlagFadedIn)) {
					if (SinceVisible(a_state, a_frame) > 1) {
						a_state.currentFade = 1.0f;
						a_state.flags |= kFadeFlagFadedIn;
					} else {
						const float fade = MinSS(MinSS(a_frame.deltaTime / a_frame.fadeInTime, a_frame.stepMax) + a_state.currentFade, a_frame.one);
						a_state.currentFade = fade;
						if (!(fade < a_frame.one))
							a_state.flags |= kFadeFlagFadedIn;
					}
				}
				a_state.lastVisible = a_frame.counter;
				return true;
			}
			FadeUpdate(a_state, a_root, a_centre, amount, a_frame);
			a_state.lastVisible = a_frame.counter;
			return a_state.currentFade > 0.0f && !UnorderedEqual(amount, 0.0f);
		}
	}

	void AnimatedUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame, std::uint32_t a_updates)
	{
		FadeFrame frame = a_frame;
		std::copy_n(a_frame.animEye, 3, frame.eye);
		frame.lodAdjust = a_frame.animLodAdjust;
		frame.counter = a_frame.animCounter;
		frame.deltaTime = a_frame.animDeltaTime;
		for (std::uint32_t u = 0; u < a_updates; ++u)
			FadeUpdate(a_state, a_root, a_centre, a_root.fadeAmount, frame);
	}

	std::uint32_t OnVisible(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame)
	{
		std::uint32_t verdict = kFadeVerdictInView;
		const std::uint32_t plan = a_root.bits & kFadeRootPlanMask;
		if (plan == kFadeRootOther)
			return verdict | kFadeVerdictDrawn;
		// BSTreeNode::OnVisible: nothing at all above the height limit.
		if (plan == kFadeRootTree && a_centre[2] - a_frame.treeHeightBase > a_frame.treeHeightLimit)
			return verdict | kFadeVerdictAboveLimit;
		verdict |= kFadeVerdictServiced;
		// BSLeafAnimNode::OnVisible: its LOD step first.
		if ((plan == kFadeRootLeaf || plan == kFadeRootTree) && a_frame.lodUpdates) {
			float distance = 0.0f;
			FadeValue(a_state, a_root, a_centre, a_frame, distance);
			LodStep(a_state, a_root, distance, a_frame);
			a_state.lastVisible = a_frame.counter;
		}
		const bool drawn = FadeNodeOnVisible(a_state, a_root, a_centre, a_frame);
		// BSTreeNode::OnVisible's LOD fix-up.
		if (plan == kFadeRootTree && (a_root.bits & kFadeRootTreeLod)) {
			a_state.levels = (a_state.levels & ~0xFF00u) | ((((a_state.levels >> 8) & 0xAFu) | 0x20u) << 8);
			a_state.blend = 0.0f;
		}
		return verdict | (drawn ? kFadeVerdictDrawn : 0u);
	}

	namespace
	{
		/** @brief The engine's fade values, read now: the step for one update, no camera and no tree height. */
		FadeFrame EngineFrame()
		{
			FadeFrame frame;
			frame.counter = Global<std::int32_t>(Features::Fades::Address::kFadeFrameCounter);
			frame.deltaTime = Global<float>(Features::Fades::Address::kFadeStepTime);
			frame.fadesOn = Global<std::uint8_t>(Engine::Address::kFadesOn) ? 1u : 0u;
			frame.lodUpdates = Global<std::uint8_t>(Engine::Address::kFadeLodUpdates) ? 1u : 0u;
			frame.fadeInTime = Global<float>(Features::Fades::Address::kFadeStepDivisor);
			frame.fadeOutTime = Global<float>(Features::Fades::Address::kFadeOutTime);
			frame.fadeInAbove = Global<float>(Features::Fades::Address::kFadeInAbove);
			frame.fadeOutBelow = Global<float>(Engine::Address::kFadeOutThreshold);
			frame.blendTime = Global<float>(Features::Fades::Address::kFadeBlendTime);
			frame.distanceMult = Global<float>(Engine::Address::kFadeDistanceMult);
			frame.stepMax = Global<float>(Features::Fades::Address::kFadeStepMax);
			frame.amountTime = Global<float>(Features::Fades::Address::kFadeAmountTime);
			frame.metricScale = Global<float>(Engine::Address::kMetricScale);
			frame.defaultScale = Global<float>(Engine::Address::kFadeDefaultScale);
			frame.metricOverride = Global<float>(Engine::Address::kFadeSpecialA);
			frame.overridden = UnorderedEqual(Global<float>(Engine::Address::kFadeSpecialA), Global<float>(Engine::Address::kFadeSpecialB)) ? 0u : 1u;
			frame.lodFar = Global<float>(Features::Fades::Address::kLodFadeFar);
			frame.lodNear = Global<float>(Features::Fades::Address::kLodFadeNear);
			frame.treeLodFar = Global<float>(Features::Fades::Address::kTreeLodFadeFar);
			frame.treeLodNear = Global<float>(Features::Fades::Address::kTreeLodFadeNear);
			frame.lodMinimum = Global<float>(Features::Fades::Address::kLodFadeMinimum);
			frame.one = Global<float>(Features::Fades::Address::kFloatOne);
			frame.amountSnapAbove = Global<float>(Features::Fades::Address::kFadeAmountSnapAbove);
			frame.amountSnapOffset = Global<float>(Features::Fades::Address::kFadeAmountSnapOffset);
			frame.snapRadiusLimit = Global<float>(Features::Fades::Address::kFadeSnapRadiusLimit);
			for (std::uint32_t type = 0; type < 16; ++type)
				frame.divisors[type] = Global<float>(Engine::Address::kFadeTypeDivisors + type * 4);
			return frame;
		}
	}

	FadeFrame SampleFrame(const RE::NiCamera* a_camera)
	{
		// Only the ticket is read: before the first one a zero LOD factor updates nothing.
		const auto* ticket = Ticketed();
		FadeFrame frame = ticket ? ticket->frame : FadeFrame{};
		if (a_camera) {
			frame.eye[0] = a_camera->world.translate.x;
			frame.eye[1] = a_camera->world.translate.y;
			frame.eye[2] = a_camera->world.translate.z;
			frame.lodAdjust = At<float>(a_camera, 0x184);
		}
		// The engine steps a visible root's fade once per game update by that update's step. The render steps it once by the sum of
		// the updates the adopted snapshot stands for, and not at all on a repeated render (the cadence test mode's drop and repeat).
		const auto& snapshot = Snapshot::Current();
		const float updates = !snapshot ? 1.0f : Snapshot::Render().repeat ? 0.0f :
		                                                                     static_cast<float>(snapshot->events.gameUpdates);
		frame.deltaTime *= updates;
		frame.stepMax *= updates;  // each update's step is clamped on its own
		const auto treeHeight = TreeHeightTest();
		frame.treeHeightBase = treeHeight[0];
		frame.treeHeightLimit = treeHeight[1];
		return frame;
	}

	FadeFrame FrameNow()
	{
		FadeFrame frame = EngineFrame();
		if (const auto* camera = MainCameraNow()) {
			frame.eye[0] = camera->world.translate.x;
			frame.eye[1] = camera->world.translate.y;
			frame.eye[2] = camera->world.translate.z;
			frame.lodAdjust = At<float>(camera, kCameraLodAdjust);
		}
		return frame;
	}

	bool FirstUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame)
	{
		// OnVisible on a copy, which keeps the metric and LOD fields out.
		if (!a_frame.fadesOn || a_frame.lodAdjust == 0.0f)
			return false;
		FadeNodeState next = a_state;
		OnVisible(next, a_root, a_centre, a_frame);
		const bool changed = std::bit_cast<std::uint32_t>(next.currentFade) != std::bit_cast<std::uint32_t>(a_state.currentFade) ||
		                     ((next.flags ^ a_state.flags) & kFadeFlagFadedIn) != 0;
		a_state.currentFade = next.currentFade;
		a_state.flags = (a_state.flags & ~kFadeFlagFadedIn) | (next.flags & kFadeFlagFadedIn);
		return changed;
	}

	std::shared_ptr<const void> TakeTicketPart()
	{
		auto t = std::make_shared<TicketFades>();
		if (const auto* camera = MainCameraNow()) {
			t->eye = { camera->world.translate.x, camera->world.translate.y, camera->world.translate.z, At<float>(camera, kCameraLodAdjust) };
			for (std::size_t i = 0; i < gameEye.size(); ++i)
				gameEye[i].store(t->eye[i], std::memory_order_relaxed);
		}
		// Match the list processes' height test. Their +0x121 byte is only written by constructors, so it is 0.
		const std::uint32_t count = Global<std::uint32_t>(Engine::Address::kSceneListCount);
		auto** processes = Global<RE::NiCullingProcess**>(Engine::Address::kListProcesses);
		const bool heightTest = processes && count && processes[0] && At<std::uint8_t>(processes[0], Features::Fades::Address::kProcessTreeHeightTest) &&
		                        Global<std::uint8_t>(Features::Fades::Address::kTreeHeightTestOn);
		t->treeHeight = { Global<float>(Features::Fades::Address::kTreeHeightBase),
			heightTest ? Global<float>(Features::Fades::Address::kTreeHeightLimit) : std::numeric_limits<float>::infinity() };
		t->frame = EngineFrame();
		return t;
	}

	std::array<float, 4> FadeEye()
	{
		const auto* ticket = Ticketed();
		return ticket ? ticket->eye : std::array<float, 4>{};
	}

	std::array<float, 2> TreeHeightTest()
	{
		const auto* ticket = Ticketed();
		return ticket ? ticket->treeHeight : TicketFades{}.treeHeight;
	}

	void LatchGlobals(float (&a_eye)[4], float (&a_treeHeight)[2])
	{
		const auto eye = FadeEye();
		const auto treeHeight = TreeHeightTest();
		std::copy(eye.begin(), eye.end(), a_eye);
		a_treeHeight[0] = treeHeight[0];
		a_treeHeight[1] = treeHeight[1];
	}

	bool MainCameraFrustum(ShadowCameras::Planes& a_out)
	{
		// The camera the render frame is drawn with.
		return Portals::DrawnPlanes(a_out);
	}

	float MetricNow(const RE::NiAVObject& a_node)
	{
		const float lodAdjust = gameEye[3].load(std::memory_order_relaxed);
		if (lodAdjust == 0.0f)
			return At<float>(&a_node, 0x144);
		const float special = Global<float>(Engine::Address::kFadeSpecialA);
		if (!UnorderedEqual(special, Global<float>(Engine::Address::kFadeSpecialB)))
			return special;
		const float divisor = Global<float>(Engine::Address::kFadeTypeDivisors + (At<std::uint8_t>(&a_node, 0x153) & 0xFu) * 4);
		const float scale = divisor > 0.0f ? lodAdjust / divisor : Global<float>(Engine::Address::kFadeDefaultScale);
		const RE::NiPoint3 eye{ gameEye[0].load(std::memory_order_relaxed), gameEye[1].load(std::memory_order_relaxed), gameEye[2].load(std::memory_order_relaxed) };
		return a_node.worldBound.center.GetDistance(eye) * scale * Global<float>(Engine::Address::kMetricScale);
	}

	FadeNodeState ReadNode(const RE::NiAVObject& a_node)
	{
		FadeNodeState state;
		state.flags = At<std::uint32_t>(&a_node, 0xF4) & kFadeFlagMask;
		state.currentFade = At<float>(&a_node, 0x130);
		state.snapRadius = At<float>(&a_node, 0x134);
		state.lastVisible = At<std::int32_t>(&a_node, 0x13C);
		state.amountFade = At<float>(&a_node, 0x140);
		state.metric = At<float>(&a_node, 0x144);
		state.previousMetric = At<float>(&a_node, 0x148);
		state.blend = At<float>(&a_node, 0x14C);
		state.levels = At<std::uint8_t>(&a_node, 0x152) | (std::uint32_t(At<std::uint8_t>(&a_node, 0x153)) << 8);
		return state;
	}

	bool WriteNode(RE::NiAVObject& a_node, const FadeNodeState& a_state)
	{
		const float fadeBefore = At<float>(&a_node, 0x130);
		const std::uint8_t levelBefore = At<std::uint8_t>(&a_node, 0x152) & 0xF;
		std::atomic_ref<std::uint32_t> flags(At<std::uint32_t>(&a_node, 0xF4));
		if (a_state.flags & kFadeFlagFadedIn)
			flags.fetch_or(kFadeFlagFadedIn, std::memory_order_relaxed);
		else
			flags.fetch_and(~kFadeFlagFadedIn, std::memory_order_relaxed);
		At<float>(&a_node, 0x130) = a_state.currentFade;
		At<float>(&a_node, 0x134) = a_state.snapRadius;
		At<std::int32_t>(&a_node, 0x13C) = a_state.lastVisible;
		At<float>(&a_node, 0x140) = a_state.amountFade;
		At<float>(&a_node, 0x144) = a_state.metric;
		At<float>(&a_node, 0x148) = a_state.previousMetric;
		At<float>(&a_node, 0x14C) = a_state.blend;
		At<std::uint8_t>(&a_node, 0x152) = static_cast<std::uint8_t>(a_state.levels);
		At<std::uint8_t>(&a_node, 0x153) = static_cast<std::uint8_t>(a_state.levels >> 8);
		return a_state.currentFade != fadeBefore || (a_state.levels & 0xF) != levelBefore;
	}

	std::size_t NodeBytes(std::uint32_t a_plan)
	{
		return a_plan == kFadeRootTree ? 0x1B8 : a_plan == kFadeRootLeaf ? 0x170 : 0x158;
	}

	std::uint32_t PlanOf(const RE::NiAVObject& a_node)
	{
		const auto base = REL::Module::get().base();
		const auto onVisible = (*reinterpret_cast<const std::uintptr_t* const*>(&a_node))[kOnVisibleSlot];
		return onVisible == base + Features::Fades::Address::kFadeOnVisible ? kFadeRootFade :
		       onVisible == base + Features::Fades::Address::kLeafOnVisible ? kFadeRootLeaf :
		       onVisible == base + Engine::Address::kTreeOnVisible ? kFadeRootTree : kFadeRootOther;
	}

	bool TreeLodSelected(const RE::NiAVObject& a_node)
	{
		const auto* lod = Engine::TreeLodSwitch(a_node);
		return lod && At<std::int32_t>(lod, 0x12C) > 0;
	}

	FadeRootStatic StaticOf(const RE::NiAVObject& a_node, bool a_treeLod)
	{
		using Logf = float (*)(float);
		using Powf = float (*)(float, float);
		const auto base = REL::Module::get().base();
		FadeRootStatic row;
		row.initial = ReadNode(a_node);
		row.radius = At<float>(&a_node, 0xF0);
		row.fadeAmount = At<float>(&a_node, 0x100);
		row.nearDistance = At<float>(&a_node, 0x128);
		row.farDistance = At<float>(&a_node, 0x12C);
		row.object = 0;
		const std::uint8_t flags109 = At<std::uint8_t>(&a_node, 0x109);
		const bool tree = a_node.GetRTTI() == reinterpret_cast<const RE::NiRTTI*>(base + kTreeRtti);
		row.bits = PlanOf(a_node) | (std::uint32_t(flags109) << kFadeRootBitsShift) | (a_treeLod ? kFadeRootTreeLod : 0u) |
		           (tree ? kFadeRootTreeThresholds : 0u);
		const std::uint32_t objectFlags = At<std::uint32_t>(&a_node, 0xF4);
		row.bits |= ((objectFlags & (1u << 11)) ? kFadeRootAlwaysDraw : 0u) | ((objectFlags & (1u << 12)) ? kFadeRootPreprocessed : 0u) |
		            ((objectFlags & (1u << 20)) ? kFadeRootPreprocessHidden : 0u);
		// The LOD step's scale. Uses the engine's own CRT logf and powf, in its order, to match bit for bit.
		row.lodScale = 1.0f;
		if (flags109 & 2) {
			const auto& g = FrameGlobals::Current();
			const float exponent = reinterpret_cast<Logf>(base + kLogf)(row.radius / g.lodRadiusBase) * g.lodExponentScale;
			row.lodScale = reinterpret_cast<Powf>(base + kPowf)(g.lodPowBase, exponent);
		}
		return row;
	}
}
