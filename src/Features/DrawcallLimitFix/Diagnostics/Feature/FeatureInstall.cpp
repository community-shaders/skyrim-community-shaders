// Observers of the frame events, all on the render thread. The capture parity and the leak count.
#include "Features/DrawcallLimitFix/Diagnostics/Install.h"

#include "Deferred.h"
#include "Features/DrawcallLimitFix/Core/Handoff/PassCapture.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Diagnostics/Hooks.h"
#include "Features/DrawcallLimitFix/Diagnostics/Observation.h"
#include "Features/DrawcallLimitFix/Diagnostics/ParityCounter.h"
#include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "Features/DrawcallLimitFix/Diagnostics/Policy.h"
#include "Features/DrawcallLimitFix/Diagnostics/Reports/Schedule.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/CaptureParity.h"
#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include <cmath>

namespace DCLF::Reports
{
	LeakStats& Leaks()
	{
		static LeakStats leaks;
		return leaks;
	}
}

namespace DCLF::Diagnostics
{
	namespace
	{
		/**
		 * @brief A main-view native pass of a frame set member is a leak, since its registration should have withheld it. It is a tap
		 * error where it is found. Skipped when the engine draws all.
		 */
		void NoteLeak(const NativePassOffered& a_offered)
		{
			const auto* pass = a_offered.pass;
			if (!pass || !pass->geometry || !Policy::WithholdFromEngine())
				return;
			if (!a_offered.inDepthPass && !globals::deferred->deferredPass)
				return;  // shadows, reflections and cubemaps are not main views
			auto& leaks = Reports::Leaks();
			++leaks.offered;
			const auto set = Scene::FrameView::Get().FrameClaims();
			if (!set || !(set->PhasesOf(pass->geometry) & kSetMain))
				return;
			++(a_offered.inDepthPass ? leaks.leakedInDepth : leaks.leakedInOpaque);
			// The engine drew what DCLF draws too: fatal in development builds. Release counts it and the reports keep their samples.
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::EngineLeak, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("'{}' ({} pass, technique {:08X}, hint {})", pass->geometry->name.c_str() ? pass->geometry->name.c_str() : "?",
					a_offered.inDepthPass ? "depth" : "opaque", a_offered.technique, static_cast<std::uint32_t>(pass->accumulationHint)));
			// For the compatibility monitor, keyed by the geometry's reference, since another plugin's registration is the likely cause.
			if (PlayerParity::Active()) {
				std::uint32_t form = 0;
				for (const RE::NiAVObject* at = pass->geometry; at && !form; at = at->parent)
					if (const auto* reference = at->GetUserData())
						form = reference->GetFormID();
				PlayerParity::NoteLeak(form, fmt::format("'{}' ({} pass, technique {:08X})", pass->geometry->name.c_str() ? pass->geometry->name.c_str() : "?",
												 a_offered.inDepthPass ? "depth" : "opaque", a_offered.technique));
			}
			if (leaks.samples.size() < 8)
				leaks.samples.push_back(fmt::format("'{}' ({}, hint {}, technique {:08X})", pass->geometry->name.c_str() ? pass->geometry->name.c_str() : "?",
					a_offered.inDepthPass ? "depth" : "opaque", static_cast<std::uint32_t>(pass->accumulationHint), a_offered.technique));
		}
	}

	namespace
	{
		/**
		 * @brief The camera CS builds against the engine's per-frame block, where the engine drives the frame. A standing camera must be the
		 * same in both. A moving one differs: CS's is placed between two updates of the game, the engine's at the newest. So only its
		 * distance is reported.
		 */
		class CameraParity
		{
		public:
			void Check()
			{
				const auto* built = Snapshot::FrameCamera::BuiltMain();
				if (!built)
					return;
				const auto& ours = built->data;
				const auto& engine = CS_ENGINE_READ(BoundState, BoundState, globals::game::frameBufferCached).data;
				const auto rows = [](const auto& a_member) { return reinterpret_cast<const float*>(&a_member); };
				// The largest difference of two matrices, relative to the larger element where that is over 1.
				const auto apart = [&](const auto& a_a, const auto& a_b) {
					const float *a = rows(a_a), *b = rows(a_b);
					float most = 0.0f;
					for (std::size_t i = 0; i < sizeof(a_a) / sizeof(float); ++i)
						most = (std::max)(most, std::abs(a[i] - b[i]) / (std::max)({ 1.0f, std::abs(a[i]), std::abs(b[i]) }));
					return most;
				};
				const std::array<std::pair<const char*, float>, 6> differences{ {
					{ "view", apart(ours.CameraView, engine.CameraView) },
					{ "projection", apart(ours.CameraProjUnjittered, engine.CameraProjUnjittered) },
					{ "view-projection", apart(ours.CameraViewProjUnjittered, engine.CameraViewProjUnjittered) },
					{ "previous view-projection", apart(ours.CameraPreviousViewProjUnjittered, engine.CameraPreviousViewProjUnjittered) },
					{ "eye", apart(ours.CameraPosAdjust, engine.CameraPosAdjust) },
					{ "previous eye", apart(ours.CameraPreviousPosAdjust, engine.CameraPreviousPosAdjust) },
				} };
				// Standing: both blocks hold the camera of the last frames, long enough for the blend to have reached the newest update.
				const bool still = apart(ours.CameraViewProjUnjittered, ours.CameraPreviousViewProjUnjittered) == 0.0f &&
				                   apart(ours.CameraPosAdjust, ours.CameraPreviousPosAdjust) == 0.0f &&
				                   apart(engine.CameraViewProjUnjittered, engine.CameraPreviousViewProjUnjittered) == 0.0f &&
				                   apart(engine.CameraPosAdjust, engine.CameraPreviousPosAdjust) == 0.0f;
				stillFrames = still ? stillFrames + 1 : 0;
				if (stillFrames > kSettled) {
					for (const auto& [name, difference] : differences)
						standing.Check(difference <= kTolerance, [&] { return fmt::format("{} by {}", name, difference); });
				} else {
					++moving;
					const auto &a = ours.CameraPosAdjust, &b = engine.CameraPosAdjust;
					farthest = (std::max)(farthest, std::hypot(a.x - b.x, a.y - b.y, a.z - b.z));
				}
				if (++frames % kReportFrames == 0) {
					logger::info("[DCLF] frame camera parity: {} standing checks, {} differ{}; {} moving frames, eyes up to {:.2f} units apart", standing.checks,
						standing.mismatches, standing.Verdict(true), moving, farthest);
					standing.Reset();
					moving = 0;
					farthest = 0.0f;
				}
			}

		private:
			static constexpr std::uint32_t kSettled = 8, kReportFrames = 300;
			static constexpr float kTolerance = 1e-5f;
			ParityCounter standing;
			std::uint64_t frames = 0, moving = 0;
			std::uint32_t stillFrames = 0;
			float farthest = 0.0f;
		};
	}

	void InstallFeature()
	{
		const auto& o = Observe();
		if (o.capture)
			Subscribe<FramePoint::PrepassEnd>([](const On<FramePoint::PrepassEnd>&) { CaptureParity::Get().Report(Scene::FrameView::Get().SceneStep(), 300); });
		if (o.capture)
			Subscribe<NativeLightingDraw>([](const NativeLightingDraw& a_event) {
				// Inside a reflection face render.
				if (PassCapture::Get().OwnViewRendering())
					CaptureParity::Get().OnFaceLightingDraw(a_event.pass, a_event.renderFlags);
				else
					CaptureParity::Get().OnNativeLightingDraw(a_event.pass, a_event.renderFlags);
			});
		Subscribe<NativePassOffered>(&NoteLeak);
		if (o.parity && !::RenderGraph::Engine::DrivesFrame())
			Subscribe<FramePoint::PrepassEnd>([](const On<FramePoint::PrepassEnd>&) {
				static CameraParity parity;
				parity.Check();
			});
	}
}
