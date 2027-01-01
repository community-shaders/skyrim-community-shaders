#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>

namespace DCLF::Features::Fades
{
	namespace
	{
		Api::SceneResourcesId sceneId;
		// A revision input, so a growth of the wanted event count triggers new requirements.
		constexpr std::uint32_t kEventsWantedInput = 0, kInputWords = 1;
		std::weak_ptr<FadeWriteBack> postedWriteBack;

		const SetupPrograms::Compute kFadeStateProgram{ "DCLF fade state",
			[] { return ComputeProgram::Desc{ .source = Draws::kFadeStateShader, .constantWords = Draws::kFadeStateConstantWords }; } };
		const SetupPrograms::Compute kPortalQueriesProgram{ "DCLF fade portal queries",
			[] { return ComputeProgram::Desc{ .source = Draws::kFadeStateShader, .entry = L"PreparePortalQueries", .constantWords = Draws::kFadeStateConstantWords }; } };

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			using org::services::GrowableContents;
			auto scene = std::make_shared<FadeScene>();
			scene->fadeState = kFadeStateProgram.Get();
			scene->portalBatch = Portals::CreateBatch(a_setup, "cs.dclf.portal");
			scene->portalQueries = kPortalQueriesProgram.Get();
			// By root slot. New state is seeded from the static rows.
			const std::uint32_t roots = Draws::kInitialFadeRoots;
			scene->fadeRoots = Draws::MakeVersioned(a_setup.StructuredBuffer(roots, sizeof(FadeRootStatic), "cs.dclf.fade-roots"),
				{ .extent = { 0, sizeof(FadeRootStatic), sizeof(FadeRootStatic) } });
			scene->fadeStates = Draws::MakeVersioned(a_setup.StructuredBuffer(roots, sizeof(FadeNodeState), "cs.dclf.fade-states", true),
				{ .extent = { 0, sizeof(FadeNodeState), sizeof(FadeNodeState) } });
			for (std::uint32_t h = 0; h < 2; ++h)
				scene->fadeStatesOut[h] = Draws::MakeVersioned(a_setup.StructuredBuffer(roots, sizeof(FadeNodeState), h ? "cs.dclf.fade-states-out1" : "cs.dclf.fade-states-out0", true),
					{ .extent = { 0, sizeof(FadeNodeState), sizeof(FadeNodeState) }, .contents = GrowableContents::Zero });
			scene->fadeFrameBuffer = a_setup.StructuredBuffer(1, sizeof(FadeFrame), "cs.dclf.fade-frame");
			scene->fadeRootPrograms = Draws::MakeVersioned(a_setup.StructuredBuffer(roots, sizeof(std::uint32_t), "cs.dclf.fade-root-programs"), { .extent = { 0, 4, 4 } });
			scene->fadeAnimated = Draws::MakeVersioned(a_setup.StructuredBuffer(roots, sizeof(std::uint32_t), "cs.dclf.fade-animated"), { .extent = { 0, 4, 4 } });
			if (RenderGraphRuntime::Get().Host()) {
				const std::uint32_t events = kInitialFadeEvents;
				scene->fadeEvents = Draws::MakeVersioned(Draws::CreateWords(FadeWriteBack::BytesFor(events) / 4, true, "cs.dclf.fade-events"),
					{ .extent = { kFadeEventHeaderWords * 4, kFadeEventWords * 4, 4 } });
				scene->fadeReported = Draws::MakeVersioned(a_setup.StructuredBuffer(roots, 2 * sizeof(std::uint32_t), "cs.dclf.fade-reported", true),
					{ .extent = { 0, 8, 8 }, .contents = GrowableContents::Zero });
				auto writeBack = std::make_shared<FadeWriteBack>();
				writeBack->list = Draws::MakeEventList("cs.dclf.fade-events-readback", sizeof(FadeEvent), events);
				writeBack->armed.Resize(writeBack->list->Regions());
				postedWriteBack = writeBack;
				AdoptWriteBack(writeBack);
				scene->fadeWriteBack = std::move(writeBack);
			}
			const auto& batch = *scene->portalBatch;
			a_setup.PerFamily(Api::RootStatesFamily(), { scene->fadeRoots, scene->fadeRootPrograms, scene->fadeAnimated, scene->fadeStates, scene->fadeReported,
														   scene->fadeStatesOut[0], scene->fadeStatesOut[1], batch.queries, batch.results });
			a_setup.Plain(scene->fadeFrameBuffer);
			return scene;
		}

		void Require(const Api::SceneResourcesRequirements& a_requirements)
		{
			const auto& s = a_requirements.State<FadeScene>();
			// The most a frame wanted. Roots that did not fit append again next frame.
			if (s.fadeEvents && s.fadeWriteBack)
				Draws::SceneBufferSet::Get().Require(a_requirements.build, s.fadeEvents, a_requirements.inputs[kEventsWantedInput]);
		}

		void PostInputs(std::span<std::uint32_t> a_words)
		{
			if (const auto writeBack = postedWriteBack.lock())
				a_words[kEventsWantedInput] = writeBack->list->Wanted();
		}

		// The staging set for the sealed capacity must exist before a pass uses it.
		void Sealed(const Api::SceneResourcesSealed& a_sealed)
		{
			if (const auto& fades = a_sealed.State<FadeScene>(); fades.fadeEvents && fades.fadeWriteBack)
				fades.fadeWriteBack->list->Grow(static_cast<std::uint32_t>(a_sealed.sealed.Of(fades.fadeEvents).units));
		}
	}

	FadeScene* SceneOf(const Draws::SceneBuffers& a_scene)
	{
		return Extensions::SceneResourcesOf<FadeScene>(a_scene, sceneId);
	}

	std::shared_ptr<FadeScene> SharedSceneOf(const Draws::SceneBuffers& a_scene)
	{
		return Extensions::SharedSceneResourcesOf<FadeScene>(a_scene, sceneId);
	}

	void RegisterResources(Api::InstallContext& a_context)
	{
		sceneId = a_context.RegisterSceneResources({ .name = "fade roots", .setup = &Setup, .require = &Require, .postInputs = &PostInputs, .inputWords = kInputWords, .sealed = &Sealed });
	}
}
