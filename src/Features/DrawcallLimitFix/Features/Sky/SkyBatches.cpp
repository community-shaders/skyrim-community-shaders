// The sky family's runs (docs/development/engine/sky.md): the main pass's sky batch, the sun's occlusion query draw and the sun glare
// at the driver's points inside RenderWorld, and the water reflection faces, which PrepareFace and SubmitFace draw. The draws are
// computed in SkyNative.cpp. Render thread only.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Native/WorldPass.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameBindings.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Registry.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyNative.h"
#include "RenderGraph/Engine/Engine.h"
#include "Snapshot/EngineReads.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Globals.h"
#include "RenderGraph/Engine/Queries/OcclusionQueries.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/PublishedResources.h"
#include "Utils/D3D.h"

#include <rhi_helpers.h>

#include <format>
#include <utility>

namespace DCLF::Features::Sky
{
	namespace
	{
		using ::RenderGraph::Engine::Tripwire::Unwrap;

		// The most draws one run holds (SkyDraws' kMaxDraws).
		constexpr std::size_t kMaxRunDraws = 128;

		const char* NameOf(View a_view) { return a_view == View::Main ? "main" : a_view == View::Face ? "face" : a_view == View::Glare ? "sun glare" : "sun occlusion"; }

		namespace Queries = ::RenderGraph::Engine::OcclusionQueries;

		/** @brief Why a sun occlusion draw was skipped, each logged once. */
		Family::RefusalLog& SunSkips()
		{
			static Family::RefusalLog log("[DCLF] sky: a sun occlusion draw is skipped, its query answers its last count");
			return log;
		}

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] sky: the sky is not drawn");
			return log;
		}

		/** @brief The formats of the batch's targets. */
		struct TargetFormats
		{
			std::array<std::uint32_t, 3> colours{};  // the main pass's targets, or the face's (one)
			std::uint32_t depth = 0;
		};

		/** @brief The face draws that could not be submitted, each reason logged once. */
		Family::RefusalLog& FaceFailures()
		{
			static Family::RefusalLog log("[DCLF] sky: a native reflection face's sky is not drawn");
			return log;
		}

		std::uint32_t FormatOf(ID3D11RenderTargetView* a_rtv)
		{
			if (!a_rtv)
				return 0;
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_rtv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		std::uint32_t FormatOf(ID3D11DepthStencilView* a_dsv)
		{
			if (!a_dsv)
				return 0;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_dsv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		bool IsTarget(std::int32_t a_target) { return a_target >= 0 && a_target < static_cast<std::int32_t>(RE::RENDER_TARGETS::kTOTAL); }
		bool IsDepth(std::int32_t a_depth) { return a_depth >= 0 && a_depth < static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL); }

		/** @brief The engine depth target whose depth SRV is a_view, or -1. */
		std::int32_t DepthOfView(ID3D11ShaderResourceView* a_view)
		{
			const auto& depths = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetDepthStencilData().depthStencils;
			for (std::int32_t d = 0; d < static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL); ++d)
				if (a_view && Unwrap(depths[d].depthSRV) == a_view)
					return d;
			return -1;
		}

		/** @brief The published ids a batch's headers and t17 export. */
		struct PublishedInputIds
		{
			std::array<std::string, kHeaderRegisters.size()> headers;
			std::string sceneDepth;
		};

		/**
		 * @brief The view the feature that owns a_register binds there now (its DCLF frame texture: IBL's t76 and t77, Dynamic
		 * Cubemaps' t30 and t31), or null when it binds nothing.
		 */
		ID3D11ShaderResourceView* FeatureView(std::uint32_t a_register)
		{
			const auto at = Extensions::FrameTextureIndices()[a_register];
			if (at == Extensions::kNoFrameTexture)
				return nullptr;
			const auto& texture = Extensions::RegisteredFrameTextures()[at];
			return texture.view ? static_cast<ID3D11ShaderResourceView*>(texture.view()) : nullptr;
		}

		/** @brief The header textures (kHeaderRegisters), as imports or published ids. False when one cannot be read. */
		bool ResolveHeaders(std::array<std::uint32_t, 4>& a_indices, Family::Owners& a_owners, PublishedInputIds& a_published)
		{
			DCLF_ZONE("CS.DCLF.Sky.ResolveHeaders");
			for (std::size_t h = 0; h < kHeaderRegisters.size(); ++h) {
				Family::Header header;
				GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
				auto* view = FeatureView(kHeaderRegisters[h]);
				const auto result = Family::ResolveHeaderView(view, kHeaderKinds[h], GpuTextures::Tag(GpuTextures::Source::FamilyHeader, static_cast<std::uint32_t>(h)), header,
					a_owners, &failure);
				if (result != Family::HeaderResult::Ok) {
					Refusals().Report(std::format("a batch whose t{} cannot be read", kHeaderRegisters[h]),
						result == Family::HeaderResult::Buffer ? "a D3D11 buffer" : GpuTextures::DescribeFailure(view, kHeaderRegisters[h], failure));
					return false;
				}
				a_published.headers[h] = std::move(header.publishedId);
				a_indices[h] = header.index;
			}
			return true;
		}

		/** @brief Reads the main batch's targets and inputs at its RenderWorld point. False, logged, when the graph cannot take it. */
		bool MainShape(Shape& a_shape, Run& a_run, PublishedInputIds& a_published, TargetFormats& a_formats)
		{
			// The targets are the driver's, not the shadow state's.
			const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
			auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
			const auto& depths = renderer->GetDepthStencilData().depthStencils;
			auto& cloudShadows = globals::features::cloudShadows;
			// The sky's pixel stages read Cloud Shadows' occlusion (t25), which the graph has only on its ORG path.
			if (cloudShadows.loaded && !ORGCloudShadows::Get().IsActive()) {
				Refusals().Report("a batch while Cloud Shadows runs on D3D11", "its occlusion (t25) is not on the graph");
				return false;
			}
			a_shape.cloudShadows = cloudShadows.loaded;
			if (!ResolveHeaders(a_run.headerIndices, a_run.owners, a_published))
				return false;
			a_shape.depth = world.depth;
			if (!IsDepth(a_shape.depth))
				return false;
			a_formats.colours = {};
			a_formats.depth = FormatOf(depths[a_shape.depth].views[0]);

			// CS's deferred pass binds the targets the batch draws into.
			if (!globals::deferred || !globals::deferred->deferredPass)
				return false;
			a_shape.view = View::Main;
			const auto& targets = renderer->GetRuntimeData().renderTargets;
			for (std::size_t i = 0; i < a_shape.colours.size(); ++i) {
				a_shape.colours[i] = world.colours[i];
				if (!IsTarget(a_shape.colours[i]))
					return false;
				a_formats.colours[i] = FormatOf(targets[a_shape.colours[i]].RTV);
				if (!a_formats.colours[i])
					return false;
			}
			// t17 is the scene depth CS binds. Any engine depth other than the prepass copy, the depth target or Terrain Blending's is refused.
			auto* sceneDepth = Util::GetCurrentSceneDepthSRV(true);
			const auto engineDepth = DepthOfView(sceneDepth);
			if (engineDepth == static_cast<std::int32_t>(kSceneDepth))
				return a_formats.depth != 0;
			if (engineDepth >= 0) {
				if (engineDepth != a_shape.depth) {
					Refusals().Report(std::format("a main batch whose scene depth (t17) is engine depth {}", engineDepth), "the client imports the Z-prepass copy");
					return false;
				}
				a_run.sceneDepthNull = true;
				return a_formats.depth != 0;
			}
			if (!sceneDepth) {
				a_run.sceneDepthNull = true;
				return a_formats.depth != 0;
			}
			a_published.sceneDepth = PublishedResources::ExportedId(sceneDepth);
			// Terrain Blending's D3D11 depth is read by heap index. Without it the sun's depth test read zero and hid the sun.
			if (a_published.sceneDepth.empty()) {
				GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
				auto binding = GpuTextures::Get().ResolveBinding(sceneDepth, GpuTextures::Tag(GpuTextures::Source::FrameSlot, 17), &failure);
				if (binding.index == GpuTextures::kInvalid) {
					Refusals().Report("a main batch whose scene depth (t17) cannot be read", GpuTextures::DescribeFailure(sceneDepth, 17, failure));
					return false;
				}
				a_run.sceneDepthIndex = binding.index;
				a_run.owners.push_back(std::move(binding.owner));
			}
			return a_formats.depth != 0;
		}

		/**
		 * @brief Reads a batch's published inputs by id and Physical Sky's handles. False when the client cannot read one, and the batch
		 * is not drawn.
		 */
		bool ReadInputs(View a_view, const PublishedInputIds& a_published, std::array<std::uint32_t, 4>& a_headerIndices, std::uint32_t& a_sceneDepthIndex,
			Integrations::PhysicalSky::OrgHandles& a_physSky, Family::Owners& a_owners)
		{
			DCLF_ZONE("CS.DCLF.Sky.ReadInputs");
			const auto read = [&](std::uint32_t a_register, const std::string& a_id, std::uint32_t& a_index) {
				if (a_id.empty())
					return true;
				const auto result = SkyDraws::ReadPublished(a_view, a_id, a_index);
				if (result == Family::InputResult::Graph)
					return true;
				Refusals().Report(std::format("a {} batch whose t{} holds '{}'", NameOf(a_view), a_register, a_id), Family::ReasonOf(result));
				return false;
			};
			for (std::size_t h = 0; h < kHeaderRegisters.size(); ++h)
				if (!read(kHeaderRegisters[h], a_published.headers[h], a_headerIndices[h]))
					return false;
			if (!read(17, a_published.sceneDepth, a_sceneDepthIndex))
				return false;
			// Physical Sky's resources, which the sky's pixel stages read through the draw's latch.
			const auto readPhysSky = [a_view](std::string_view a_id, std::uint32_t& a_index, std::string& a_why) {
				const auto result = SkyDraws::ReadPublished(a_view, a_id, a_index);
				a_why = Family::ReasonOf(result);
				return result == Family::InputResult::Graph;
			};
			std::string why;
			if (!Integrations::PhysicalSky::ResolveOrgHandles(a_physSky, a_owners, readPhysSky, why, a_view == View::Face)) {
				Refusals().Report(std::format("a {} batch", NameOf(a_view)), why);
				return false;
			}
			return true;
		}

		/** @brief Submits a batch's run, or keeps its imports and leases when it has no draws. */
		void SubmitRun(std::shared_ptr<Run> a_run)
		{
			if (!a_run)
				return;
			if (a_run->draws.empty()) {
				SkyDraws::Keep(std::move(a_run->owners));
				return;
			}
			SkyDraws::Submit(std::move(a_run));
		}

		/** @brief The sun occlusion draw's targets, the driver's at its RenderWorld point. Returns null when taken, else why not. */
		const char* SunShape(Native::BatchInputs& a_inputs, Run& a_run)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
			constexpr auto kMain = static_cast<std::int32_t>(RE::RENDER_TARGETS::kMAIN);
			const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
			if (world.colours[0] != kMain)
				return "its first target is not kMAIN";
			const auto depth = world.depth;
			if (depth == static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN))
				a_run.sunCopyDepth = false;
			else if (depth == static_cast<std::int32_t>(kSceneDepth))
				a_run.sunCopyDepth = true;
			else
				return "its depth target is neither kMAIN's nor the Z-prepass copy";
			a_inputs.view = View::Sun;
			a_inputs.colourFormats = { FormatOf(renderer->GetRuntimeData().renderTargets[kMain].RTV), 0, 0 };
			a_inputs.depthFormat = FormatOf(renderer->GetDepthStencilData().depthStencils[depth].views[0]);
			return a_inputs.colourFormats[0] && a_inputs.depthFormat ? nullptr : "a target format cannot be read";
		}

		/** @brief The sun query's targets, or why the graph cannot take its draw now (logged once each). */
		const char* SunRefusal(Native::BatchInputs& a_inputs, Run& a_run)
		{
			const char* refusal = SunShape(a_inputs, a_run);
			if (!refusal && (!FrameAnchors::IsRenderOwner() || !SkyDraws::Available()))
				refusal = "the graph cannot draw now";
			if (!refusal && !SkyDraws::CanTakeSun())
				refusal = "its anchor cannot run now";
			if (refusal)
				SunSkips().Report(refusal);
			return refusal;
		}

		/** @brief The sun's occlusion draw into the query a_bracket began, as FUN_1414b4c00 draws it. A draw that cannot run skips the bracket. */
		void DrawSun(const Native::PassObject& a_object, Queries::Bracket& a_bracket)
		{
			Family::BeginBatch();
			auto run = std::make_shared<Run>();
			run->view = View::Sun;
			Native::BatchInputs inputs;
			std::string why;
			const char* skip = SunRefusal(inputs, *run);
			if (!skip) {
				inputs.physSky = run->physSky;
				const auto built = Native::BuildSun(a_object, inputs, run->draws.emplace_back(), run->owners, why);
				if (built != Native::PassResult::Drawn) {
					skip = built == Native::PassResult::LeftOut ? "its program is still building or a texture is still streaming in" : "its draw cannot be computed";
					SunSkips().Report(skip, why);
				}
			}
			if (skip) {
				SkyDraws::Keep(std::move(run->owners));
				a_bracket.Skip(skip);
				return;
			}
			run->query = a_bracket.Slot();
			if (!SkyDraws::Submit(std::move(run)))
				a_bracket.Skip("its run was not submitted");
		}
	}

	void MainBatch()
	{
		const ::RenderGraph::Engine::Native::WorldPass::Scope world(::RenderGraph::Engine::Native::WorldPass::Point::SkyBatch);
		const auto notDrawn = [] { Refusals().Report("a main batch in native's RenderWorld", "not drawn"); };
		if (!FrameAnchors::IsRenderOwner() || !SkyDraws::Available())
			return notDrawn();
		Family::BeginBatch();
		Shape shape;
		auto run = std::make_shared<Run>();
		run->view = View::Main;
		PublishedInputIds published;
		TargetFormats formats;
		if (!MainShape(shape, *run, published, formats) || !SkyDraws::CanTake(shape) ||
			!ReadInputs(View::Main, published, run->headerIndices, run->sceneDepthIndex, run->physSky, run->owners)) {
			SkyDraws::Keep(std::move(run->owners));
			return notDrawn();
		}
		const Native::BatchInputs inputs{ View::Main, formats.colours, formats.depth, run->physSky };
		std::string why;
		// The leases go straight to the run: a failed build's leases are only held a frame longer.
		if (!Native::BuildMain(inputs, run->draws, run->owners, why) || run->draws.size() > kMaxRunDraws) {
			Refusals().Report("a main batch", why.empty() ? std::string("more draws than one run holds") : why);
			SkyDraws::Keep(std::move(run->owners));
			return notDrawn();
		}
		SubmitRun(std::move(run));
	}

	void SubmitSunQuery(const SunQueryBlock& a_block, std::uint64_t a_tag)
	{
		if (!Queries::Active() || !SkyDraws::HasSunClient()) {
			SunSkips().Report("the graph does not answer the sun's occlusion query");
			return;
		}
		// The ticket's sun while it is still the block's query geometry. As the engine does, nothing is drawn while the game has not read
		// the last answer.
		const auto* sun = a_block.submit ? Native::TicketSunPass(a_block.geometry) : nullptr;
		if (!sun || Queries::Pending(Queries::kSunSlot))
			return;
		const ::RenderGraph::Engine::Native::WorldPass::Scope world(::RenderGraph::Engine::Native::WorldPass::Point::SunQuery);
		Queries::Bracket bracket(Queries::kSunSlot, a_tag);
		DrawSun(*sun, bracket);
	}

	namespace
	{
		Family::RefusalLog& GlareSkips()
		{
			static Family::RefusalLog log("[DCLF] sky: the sun glare is not drawn");
			return log;
		}

		/**
		 * @brief A glare run with its inputs read, and the inputs its draw is built with. Null, logged, when its client cannot draw now
		 * or an input cannot be read.
		 */
		std::shared_ptr<Run> GlareRun(Native::BatchInputs& a_inputs)
		{
			if (!FrameAnchors::IsRenderOwner() || !SkyDraws::Available() || !SkyDraws::CanTakeGlare()) {
				GlareSkips().Report("its client cannot draw now");
				return nullptr;
			}
			Family::BeginBatch();
			auto run = std::make_shared<Run>();
			run->view = View::Glare;
			// The glare's pixel stage reads Physical Sky's resources and the header textures as the main batch's do. Its t17 is the
			// Z-prepass copy, as VanillaBinding binds it while kMAIN is the depth target.
			PublishedInputIds published;
			std::uint32_t sceneDepth = GpuTextures::kInvalid;
			if (!ResolveHeaders(run->headerIndices, run->owners, published) ||
				!ReadInputs(View::Glare, published, run->headerIndices, sceneDepth, run->physSky, run->owners)) {
				GlareSkips().Report("its inputs cannot be read", "see the sky's refusals");
				SkyDraws::Keep(std::move(run->owners));
				return nullptr;
			}
			auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
			constexpr auto kMain = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN);
			a_inputs.view = View::Glare;
			a_inputs.colourFormats = { FormatOf(renderer->GetRuntimeData().renderTargets[kMain].RTV), 0u, 0u };
			a_inputs.depthFormat = FormatOf(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0]);
			a_inputs.physSky = run->physSky;
			return run;
		}
	}

	void SubmitGlare()
	{
		// Nothing to draw while the glare's node is hidden, as the engine's batch would hold no glare pass.
		if (!Native::GlareVisible())
			return;
		Native::BatchInputs inputs;
		auto run = GlareRun(inputs);
		if (!run)
			return;
		std::string why;
		const auto built = Native::BuildGlare(inputs, run->draws.emplace_back(), run->owners, why);
		if (built != Native::PassResult::Drawn) {
			GlareSkips().Report(built == Native::PassResult::LeftOut ? "its program is still building or a texture is still streaming in" : "its draw cannot be computed", why);
			SkyDraws::Keep(std::move(run->owners));
			return;
		}
		SkyDraws::Submit(std::move(run));
	}

	namespace
	{
		/** @brief The reflection cube's and its depth's formats, read again only when their views change. */
		struct FaceTargets
		{
			ID3D11RenderTargetView* rtv = nullptr;
			ID3D11DepthStencilView* dsv = nullptr;
			std::uint32_t colourFormat = 0, depthFormat = 0;

			void Read()
			{
				auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
				auto* nextRtv = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS].cubeSideRTV[0];
				auto* nextDsv = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS].views[0];
				if (nextRtv != rtv) {
					rtv = nextRtv;
					colourFormat = FormatOf(rtv);
				}
				if (nextDsv != dsv) {
					dsv = nextDsv;
					depthFormat = FormatOf(dsv);
				}
			}
		};
	}

	std::shared_ptr<Run> PrepareFace(const FaceView& a_view, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Sky.PrepareFace");
		if (!FrameAnchors::IsRenderOwner() || !SkyDraws::Available()) {
			a_why = "the sky family does not draw now";
			return nullptr;
		}
		auto& cloudShadows = globals::features::cloudShadows;
		if (cloudShadows.loaded && !ORGCloudShadows::Get().IsActive()) {
			a_why = "Cloud Shadows runs on D3D11";
			return nullptr;
		}
		Family::BeginBatch();
		Shape shape;
		shape.view = View::Face;
		shape.depth = static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS);
		shape.cloudShadows = cloudShadows.loaded;
		if (!SkyDraws::CanTake(shape)) {
			a_why = "the faces' client does not take a face now";
			return nullptr;
		}
		static FaceTargets targets;
		targets.Read();
		const Native::BatchInputs inputs{ View::Face, { targets.colourFormat, 0u, 0u }, targets.depthFormat };
		if (!inputs.colourFormats[0] || !inputs.depthFormat) {
			a_why = "the reflection cube or its depth has no view";
			return nullptr;
		}
		auto run = std::make_shared<Run>();
		run->view = View::Face;
		run->face = a_view.face;
		if (!Native::BuildFace(a_view, inputs, run->draws, run->owners, a_why) || run->draws.size() > kMaxRunDraws) {
			if (a_why.empty())
				a_why = "more draws than one run holds";
			SkyDraws::Keep(std::move(run->owners));
			return nullptr;
		}
		// The sky pass's first draw clears the face and its depth, so a face needs one.
		if (run->draws.empty()) {
			a_why = "a face without sky draws";
			SkyDraws::Keep(std::move(run->owners));
			return nullptr;
		}
		return run;
	}

	FaceInputs ReadFaceInputs()
	{
		// What CS's reflection prepasses bound: the header textures, the published inputs and Physical Sky's resources.
		DCLF_ZONE("CS.DCLF.Sky.ReadFaceInputs");
		FaceInputs inputs;
		PublishedInputIds published;
		std::uint32_t sceneDepth = GpuTextures::kInvalid;
		inputs.readable = ResolveHeaders(inputs.headerIndices, inputs.owners, published) &&
		                  ReadInputs(View::Face, published, inputs.headerIndices, sceneDepth, inputs.physSky, inputs.owners);
		if (!inputs.readable) {
			FaceFailures().Report("its inputs cannot be read", "see the sky's refusals");
			SkyDraws::Keep(std::move(inputs.owners));
		}
		return inputs;
	}

	bool SubmitFace(std::shared_ptr<Run> a_run, const FaceInputs& a_inputs)
	{
		DCLF_ZONE("CS.DCLF.Sky.SubmitFace");
		if (!a_inputs.readable) {
			SkyDraws::Keep(std::move(a_run->owners));
			return false;
		}
		a_run->headerIndices = a_inputs.headerIndices;
		a_run->physSky = a_inputs.physSky;
		a_run->owners.insert(a_run->owners.end(), a_inputs.owners.begin(), a_inputs.owners.end());
		auto& cloudShadows = globals::features::cloudShadows;
		for (auto& draw : a_run->draws) {
			draw.constants.physSky = a_inputs.physSky;
			if (draw.occlusion)
				cloudShadows.NoteGraphCloudLayer(static_cast<int>(a_run->face), draw.layer);
		}
		return SkyDraws::Submit(std::move(a_run));
	}
}
