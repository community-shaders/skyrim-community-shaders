#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeNodeFields.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesAddresses.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramsCpu.h"  // the node bits

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Native/Native.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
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

		constexpr Engine::Offset kLogf{ { 109730 }, { 102274 } };  // the engine's CRT logf (its jmp [IAT] thunk)
		constexpr Engine::Offset kPowf{ { 109717 }, { 102262 } };  // ... and powf
		// Main::Draw's camera setup takes the tree height base from this camera.
		constexpr std::size_t kSceneGraphCamera = 0x128;
		constexpr std::size_t kCameraLodAdjust = 0x184;

		struct TicketFades
		{
			std::array<float, 4> eye{};
			std::array<float, 2> treeHeight{ 0.0f, std::numeric_limits<float>::infinity() };
			FadeFrame frame{};  // the engine's values, the step for one update; no camera, no tree height
		};

		// The newest TicketFades::eye. Readers run beside the frame start, and a mix of two frames' floats does no harm.
		std::array<std::atomic<float>, 4> gameEye{};

		/** @brief Null before the first ticket. */
		const TicketFades* Ticketed()
		{
			return static_cast<const TicketFades*>(TicketPartOf(TicketPart::Fades));
		}

		/** @brief Read now. Null when there is none. */
		const RE::NiCamera* MainCameraNow()
		{
			const auto* sceneGraph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
			return sceneGraph ? At<const RE::NiCamera*>(sceneGraph, kSceneGraphCamera) : nullptr;
		}

		/** @brief Read now: the step for one update, no camera and no tree height. */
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

		/** @brief BSTreeNode::OnVisible's height test, read now. The limit is infinite while the test is off. */
		std::array<float, 2> TreeHeightNow()
		{
			// As the list processes test it. Only constructors write their +0x121 byte.
			const std::uint32_t count = Global<std::uint32_t>(Engine::Address::kSceneListCount);
			auto** processes = Global<RE::NiCullingProcess**>(Engine::Address::kListProcesses);
			const bool heightTest = processes && count && processes[0] && At<std::uint8_t>(processes[0], Features::Fades::Address::kProcessTreeHeightTest) &&
			                        Global<std::uint8_t>(Features::Fades::Address::kTreeHeightTestOn);
			return { Global<float>(Features::Fades::Address::kTreeHeightBase),
				heightTest ? Global<float>(Features::Fades::Address::kTreeHeightLimit) : std::numeric_limits<float>::infinity() };
		}

		FadeNodeState ReadNode(const RE::NiAVObject& a_node)
		{
			namespace Field = Features::Fades::FadeNodeField;
			FadeNodeState state;
			state.flags = At<std::uint32_t>(&a_node, SceneRenderer::Engine::kObjectFlags) & kFadeFlagMask;
			state.currentFade = At<float>(&a_node, Field::kCurrentFade);
			state.snapRadius = At<float>(&a_node, Field::kSnapRadius);
			state.lastVisible = At<std::int32_t>(&a_node, Field::kLastVisible);
			state.amountFade = At<float>(&a_node, Field::kAmountFade);
			state.metric = At<float>(&a_node, Field::kLodMetric);
			state.previousMetric = At<float>(&a_node, Field::kPreviousMetric);
			state.blend = At<float>(&a_node, Field::kBlend);
			state.levels = At<std::uint8_t>(&a_node, Field::kLodLevel) | (std::uint32_t(At<std::uint8_t>(&a_node, Field::kLodType)) << 8);
			return state;
		}
	}

	FadeFrame SampleFrame()
	{
		// Before the first ticket the LOD factor is 0, which updates nothing.
		const auto* ticket = Ticketed();
		FadeFrame frame = ticket ? ticket->frame : FadeFrame{};
		const auto eye = FadeEye();
		std::copy_n(eye.data(), 3, frame.eye);
		frame.lodAdjust = eye[3];
		// The engine steps a visible root's fade once per game update. The render steps it once by the sum of the updates its snapshot stands
		// for, and not at all on a repeated render.
		const auto& snapshot = Snapshot::Current();
		const std::uint32_t covered = !snapshot ? 1u : Snapshot::Render().repeat ? 0u :
		                                                                           snapshot->events.gameUpdates;
		const float updates = static_cast<float>(covered);
		frame.updates = std::max(covered, 1u);
		frame.animStepMax = frame.stepMax;
		frame.deltaTime *= updates;
		frame.stepMax *= updates;  // each update's step is clamped on its own
		const auto treeHeight = TreeHeightTest();
		frame.treeHeightBase = treeHeight[0];
		frame.treeHeightLimit = treeHeight[1];
		frame.mapHides = Scene::FrameView::Get().MapHidesWorld() ? 1u : 0u;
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
		const auto treeHeight = TreeHeightNow();
		frame.treeHeightBase = treeHeight[0];
		frame.treeHeightLimit = treeHeight[1];
		return frame;
	}

	std::shared_ptr<const void> TakeTicketPart()
	{
		auto t = std::make_shared<TicketFades>();
		if (const auto* camera = MainCameraNow()) {
			t->eye = { camera->world.translate.x, camera->world.translate.y, camera->world.translate.z, At<float>(camera, kCameraLodAdjust) };
			for (std::size_t i = 0; i < gameEye.size(); ++i)
				gameEye[i].store(t->eye[i], std::memory_order_relaxed);
		}
		t->treeHeight = TreeHeightNow();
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
		std::ranges::copy(FadeEye(), a_eye);
		std::ranges::copy(TreeHeightTest(), a_treeHeight);
	}

	float MetricNow(const RE::NiAVObject& a_node)
	{
		const float lodAdjust = gameEye[3].load(std::memory_order_relaxed);
		if (lodAdjust == 0.0f)
			return At<float>(&a_node, Features::Fades::FadeNodeField::kLodMetric);
		const float special = Global<float>(Engine::Address::kFadeSpecialA);
		if (!UnorderedEqual(special, Global<float>(Engine::Address::kFadeSpecialB)))
			return special;
		const float divisor = Global<float>(Engine::Address::kFadeTypeDivisors + (At<std::uint8_t>(&a_node, Features::Fades::FadeNodeField::kLodType) & 0xFu) * 4);
		const float scale = divisor > 0.0f ? lodAdjust / divisor : Global<float>(Engine::Address::kFadeDefaultScale);
		const RE::NiPoint3 eye{ gameEye[0].load(std::memory_order_relaxed), gameEye[1].load(std::memory_order_relaxed), gameEye[2].load(std::memory_order_relaxed) };
		return a_node.worldBound.center.GetDistance(eye) * scale * Global<float>(Engine::Address::kMetricScale);
	}

	std::uint32_t PlanOf(const RE::NiAVObject& a_node)
	{
		static const auto* fade = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSFadeNode }.get();
		static const auto* leaf = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSLeafAnimNode }.get();
		const auto* rtti = a_node.GetRTTI();
		return rtti == fade               ? kFadeRootFade :
		       rtti == leaf               ? kFadeRootLeaf :
		       Engine::IsTreeNode(a_node) ? kFadeRootTree :
		                                    kFadeRootOther;
	}

	FadeRootStatic StaticOf(const RE::NiAVObject& a_node)
	{
		using Logf = float (*)(float);
		using Powf = float (*)(float, float);
		const auto base = REL::Module::get().base();
		FadeRootStatic row;
		row.initial = ReadNode(a_node);
		row.radius = At<float>(&a_node, 0xF0);
		row.fadeAmount = At<float>(&a_node, Features::Fades::FadeNodeField::kFadeAmount);
		row.nearDistance = At<float>(&a_node, Features::Fades::FadeNodeField::kNearDistance);
		row.farDistance = At<float>(&a_node, Features::Fades::FadeNodeField::kFarDistance);
		const std::uint8_t flags109 = At<std::uint8_t>(&a_node, 0x109);
		const auto* lodSwitch = Engine::TreeLodSwitch(a_node);
		const bool pastFirst = lodSwitch && At<std::int32_t>(lodSwitch, 0x12C) > 0;
		row.bits = PlanOf(a_node) | (std::uint32_t(flags109) << kFadeRootBitsShift) | (pastFirst ? kFadeRootTreeLod : 0u) |
		           (Engine::IsTreeNode(a_node) ? kFadeRootTreeThresholds : 0u);
		const std::uint32_t objectFlags = At<std::uint32_t>(&a_node, SceneRenderer::Engine::kObjectFlags);
		row.bits |= ((objectFlags & Portals::kPortalNodeAlwaysDraw) ? kFadeRootAlwaysDraw : 0u) | ((objectFlags & Portals::kPortalNodePreprocessed) ? kFadeRootPreprocessed : 0u) |
		            ((objectFlags & Portals::kPortalNodeNotVisible) ? kFadeRootPreprocessHidden : 0u);
		// The engine's own logf and powf, in its order, to match bit for bit.
		row.lodScale = 1.0f;
		if (flags109 & 2) {
			const auto& g = FrameGlobals::Current();
			const float exponent = reinterpret_cast<Logf>(base + kLogf)(row.radius / g.lodRadiusBase) * g.lodExponentScale;
			row.lodScale = reinterpret_cast<Powf>(base + kPowf)(g.lodPowBase, exponent);
		}
		return row;
	}
}
