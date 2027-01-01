// Render thread only.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyNative.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "Utils/Zones.h"

#include "Features/CloudShadows.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneDepth.h"

#include <algorithm>
#include <format>
#include <utility>

namespace DCLF::Features::Sky
{
	namespace
	{
		const char* NameOf(View a_view) { return a_view == View::Main ? "main" : a_view == View::Face ? "face" :
		                                                                     a_view == View::Glare    ? "sun glare" :
		                                                                                                "sun occlusion"; }

		Family::RefusalLog& SunSkips()
		{
			static Family::RefusalLog log("[DCLF] sky: a sun occlusion draw is skipped, the last answer stays");
			return log;
		}

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] sky: the sky is not drawn");
			return log;
		}

		/** @brief Reads the main batch's targets at its RenderWorld point. */
		bool ReadMain(Native::BatchInputs& a_inputs)
		{
			// The targets are the driver's, not the shadow state's.
			const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
			a_inputs.depthFormat = Family::DepthFormat(static_cast<std::uint32_t>(world.depth));
			bool formats = a_inputs.depthFormat != 0;
			for (std::size_t i = 0; i < a_inputs.colourFormats.size(); ++i) {
				a_inputs.colourFormats[i] = Family::ColourFormat(static_cast<std::uint32_t>(world.colours[i]));
				formats = formats && a_inputs.colourFormats[i];
			}
			if (!formats) {
				Refusals().Report("a main batch with a target that has no format");
				return false;
			}
			return true;
		}

		/** @brief Resolves a batch's headers, Physical Sky's handles and, with a_sceneDepthIndex, the scene depth where it is not the copy the client imports. */
		bool ReadInputs(View a_view, std::array<std::uint32_t, 4>& a_headerIndices, Integrations::PhysicalSky::LatchedHandles& a_physSky, Family::Owners& a_owners,
			std::uint32_t* a_sceneDepthIndex = nullptr)
		{
			DCLF_ZONE("CS.DCLF.Sky.ReadInputs");
			const auto read = SkyDraws::Clients().Reader(a_view);
			const auto batch = std::format("a {} batch", NameOf(a_view));
			if (!Family::ResolveHeaders(kHeaderRegisters, kHeaderKinds, a_headerIndices, read, Refusals(), batch))
				return false;
			if (const auto id = a_sceneDepthIndex ? SceneDepth::Id() : SceneDepth::kDepthCopyId; id != SceneDepth::kDepthCopyId)
				if (std::string why; !read(id, *a_sceneDepthIndex, why)) {
					Refusals().Report(std::format("{} whose t17 holds '{}'", batch, id), why);
					return false;
				}
			std::string why;
			if (!Integrations::PhysicalSky::ResolveLatchedHandles(a_physSky, a_owners, read, why, a_view == View::Face)) {
				Refusals().Report(batch, why);
				return false;
			}
			return true;
		}

		/** @brief The sun and the glare draw into kMAIN. */
		bool ReadMainFormats(View a_view, Native::BatchInputs& a_inputs)
		{
			a_inputs.view = a_view;
			a_inputs.colourFormats = { Family::ColourFormat(RE::RENDER_TARGETS::kMAIN), 0u, 0u };
			a_inputs.depthFormat = Family::DepthFormat(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			return a_inputs.colourFormats[0] && a_inputs.depthFormat;
		}

		/** @brief The sun's occlusion draw (AE 106604). Whether it was submitted. */
		bool DrawSun(const Native::PassObject& a_object)
		{
			if (!SkyDraws::Clients().CanTake(View::Sun))
				return false;
			auto run = std::make_shared<Run>();
			run->view = View::Sun;
			Native::BatchInputs inputs;
			std::string why;
			if (!ReadMainFormats(View::Sun, inputs)) {
				SunSkips().Report("a target format cannot be read");
				return false;
			}
			inputs.physSky = run->physSky;
			if (const auto built = Native::BuildSun(a_object, inputs, run->draws.emplace_back(), run->owners, why); built != Native::PassResult::Drawn) {
				SunSkips().Report(built, built == Native::PassResult::LeftOut ? "its program or its texture is not ready" : "its draw cannot be computed", why);
				SkyDraws::Clients().Keep(std::move(run->owners));
				return false;
			}
			return SkyDraws::Submit(std::move(run));
		}
	}

	void MainBatch()
	{
		const ::RenderGraph::Engine::Native::WorldPass::Scope world(::RenderGraph::Engine::Native::WorldPass::Point::SkyBatch);
		if (!SkyDraws::Clients().CanTake(View::Main))
			return;
		auto run = std::make_shared<Run>();
		run->view = View::Main;
		Native::BatchInputs inputs;
		if (!ReadMain(inputs) || !ReadInputs(View::Main, run->headerIndices, run->physSky, run->owners, &run->sceneDepthIndex)) {
			SkyDraws::Clients().Keep(std::move(run->owners));
			return;
		}
		inputs.physSky = run->physSky;
		std::string why;
		if (!Native::BuildMain(inputs, run->draws, run->owners, why)) {
			Refusals().Report("a main batch", why);
			SkyDraws::Clients().Keep(std::move(run->owners));
			return;
		}
		if (run->draws.empty())
			SkyDraws::Clients().Keep(std::move(run->owners));
		else
			SkyDraws::Submit(std::move(run));
	}

	void SubmitSunQuery(std::uint64_t a_snapshot)
	{
		SkyDraws::PollSun();
		// The game reads an answer once for each snapshot, so more queries would give it nothing.
		static std::uint64_t drawn = ~0ull;
		const auto* sun = Native::TicketSunPass();
		if (!sun || drawn == a_snapshot)
			return;
		const ::RenderGraph::Engine::Native::WorldPass::Scope world(::RenderGraph::Engine::Native::WorldPass::Point::SunQuery);
		if (DrawSun(*sun))
			drawn = a_snapshot;
	}

	namespace
	{
		Family::RefusalLog& GlareSkips()
		{
			static Family::RefusalLog log("[DCLF] sky: the sun glare is not drawn");
			return log;
		}

		/** @brief A glare run with its inputs read. Null, reported, when it cannot be drawn now. */
		std::shared_ptr<Run> GlareRun(Native::BatchInputs& a_inputs)
		{
			if (!SkyDraws::Clients().CanTake(View::Glare))
				return nullptr;
			auto run = std::make_shared<Run>();
			run->view = View::Glare;
			// t17 is the Z-prepass copy, because kMAIN is the depth target.
			if (!ReadInputs(View::Glare, run->headerIndices, run->physSky, run->owners)) {
				SkyDraws::Clients().Keep(std::move(run->owners));
				return nullptr;
			}
			ReadMainFormats(View::Glare, a_inputs);
			a_inputs.physSky = run->physSky;
			return run;
		}
	}

	void SubmitGlare()
	{
		if (!Native::GlareVisible())
			return;
		Native::BatchInputs inputs;
		auto run = GlareRun(inputs);
		if (!run)
			return;
		std::string why;
		const auto built = Native::BuildGlare(inputs, run->draws.emplace_back(), run->owners, why);
		if (built != Native::PassResult::Drawn) {
			GlareSkips().Report(built, built == Native::PassResult::LeftOut ? "its program is still building or a texture is still streaming in" : "its draw cannot be computed", why);
			SkyDraws::Clients().Keep(std::move(run->owners));
			return;
		}
		SkyDraws::Submit(std::move(run));
	}

	FaceInputs ReadFaceInputs()
	{
		DCLF_ZONE("CS.DCLF.Sky.ReadFaceInputs");
		FaceInputs inputs;
		inputs.readable = ReadInputs(View::Face, inputs.headerIndices, inputs.physSky, inputs.owners);
		if (!inputs.readable)
			SkyDraws::Clients().Keep(std::move(inputs.owners));
		return inputs;
	}

	Family::PassResult DrawFace(const FaceView& a_view, const FaceInputs& a_inputs, std::string& a_why)
	{
		using Family::PassResult;
		DCLF_ZONE("CS.DCLF.Sky.DrawFace");
		if (!SkyDraws::Clients().CanTake(View::Face)) {
			a_why = "the faces' client is not ready";
			return PassResult::Failed;
		}
		auto run = std::make_shared<Run>();
		run->view = View::Face;
		run->face = a_view.face;
		run->rect = a_view.rect;
		const auto refuse = [&](PassResult a_result) {
			SkyDraws::Clients().Keep(std::move(run->owners));
			return a_result;
		};
		if (!a_view.noSky) {
			const Native::BatchInputs inputs{ View::Face,
				{ Family::TargetFormat(::RenderGraph::Engine::Targets::Cubemap(RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS)), 0u, 0u },
				Family::DepthFormat(RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS), a_inputs.physSky };
			if (!inputs.colourFormats[0] || !inputs.depthFormat) {
				a_why = "the reflection cube or its depth has no format";
				return PassResult::Failed;
			}
			if (!Native::BuildFace(a_view, inputs, run->draws, run->owners, a_why))
				return refuse(PassResult::Failed);
			// A sky whose draws all wait would leave a cleared face, and one with only its clouds would show them on the clear colour.
			if (!a_why.empty() && std::ranges::all_of(run->draws, &Draw::occlusion))
				return refuse(PassResult::LeftOut);
		}
		if (run->draws.empty()) {
			run->clear = a_view.clear;
		} else {
			if (!a_inputs.readable) {
				a_why = "what the reflection prepasses bound cannot be read";
				return refuse(PassResult::Failed);
			}
			run->headerIndices = a_inputs.headerIndices;
			run->physSky = a_inputs.physSky;
			run->owners.insert(run->owners.end(), a_inputs.owners.begin(), a_inputs.owners.end());
		}
		std::uint32_t cloudLayers = 0;
		for (const auto& draw : run->draws)
			if (draw.occlusion)
				cloudLayers |= 1u << draw.layer;
		if (!SkyDraws::Submit(std::move(run))) {
			a_why = "its run was not submitted";
			return PassResult::Failed;
		}
		// A cloud that only waits for its program or texture leaves the face's last clouds.
		if (cloudLayers || a_why.empty())
			globals::features::cloudShadows.NoteFaceClouds(a_view.face, cloudLayers);
		return PassResult::Drawn;
	}
}
