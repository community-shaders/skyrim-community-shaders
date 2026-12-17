// Turns SceneWriterFramework's kHidden stores into mirror updates, pushed on the storing thread when the bit changes, and plugins'
// reports of hidden stores they made themselves (NotifyWritten with SWF_FIELD_HIDDEN). Hair's stores are also read back after their function.
// The LOD show stores go through the show veto as SWF's show filter.

#include "Features/DrawcallLimitFix/Features/HiddenNodes/HiddenNodes.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneEvents.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Extensions/EngineEvents.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Registry.h"

namespace DCLF::Features::HiddenNodes
{
	namespace
	{
		// Fixed for the session. Set before any event arrives.
		const Api::ShowVeto* showVeto = nullptr;
		// The site id for plugins' writes through SWF. It comes right after SWF's own stores.
		std::uint32_t writeSite = 0;
		// InstallStores ran, so the hair detour goes in once the data has loaded.
		bool storesInstalled = false;

		void OnHidden(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_HiddenEvent*>(a_event);
			Scene::PushHiddenUpdate(event.object, event.site);
		}

		void OnSceneWrite(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& write = *reinterpret_cast<const SWF_SceneWriteEvent*>(a_event);
			if (write.kind == SWF_WRITE_HIDDEN)
				Scene::PushHiddenUpdate(write.object, writeSite);
		}

		// A plugin's report of a hidden store it already made (NotifyWritten with SWF_FIELD_HIDDEN). Write fires nothing for a bit
		// the object already holds, so a store made first is reported this way.
		void OnWritten(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& written = *reinterpret_cast<const SWF_WrittenEvent*>(a_event);
			if ((written.fields & SWF_FIELD_HIDDEN) && written.object)
				Scene::PushHiddenUpdate(written.object, writeSite);
		}

		/**
		 * @brief SE 24220 / AE 24724 (BipedAnim*, TESObjectREFR*, face node or null for the reference's own): shows or hides an actor's
		 * hair for the worn headgear's slots. Hair Suppression Fix replaces the code around its two kHidden stores and writes the hair
		 * and its extra parts itself, so SWF's events for those stores never come. The parts whose bit changed are reported here,
		 * whichever code wrote it.
		 */
		struct HairVisibility
		{
			static void thunk(void* a_biped, RE::TESObjectREFR* a_reference, RE::NiAVObject* a_face)
			{
				RE::NiPointer<RE::NiAVObject> face(a_face);
				if (!face && a_reference)
					face.reset(a_reference->GetFaceNodeSkinned());
				std::vector<std::pair<const RE::BSGeometry*, bool>> before;
				const auto visit = [&](auto&& a_visit) {
					if (face)
						RE::BSVisit::TraverseScenegraphGeometries(face.get(), [&](RE::BSGeometry* a_geometry) {
							a_visit(a_geometry, a_geometry->GetFlags().any(RE::NiAVObject::Flag::kHidden));
							return RE::BSVisit::BSVisitControl::kContinue;
						});
				};
				visit([&](const RE::BSGeometry* a_geometry, bool a_hidden) { before.emplace_back(a_geometry, a_hidden); });
				func(a_biped, a_reference, a_face);
				visit([&](const RE::BSGeometry* a_geometry, bool a_hidden) {
					if (std::ranges::find(before, std::pair{ a_geometry, !a_hidden }) != before.end())
						Scene::PushHiddenUpdate(a_geometry, writeSite);
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// A vetoed store does not run and sends no event, so the object stays hidden.
		// The open word keeps the common case to a single load.
		std::int32_t VetoShow(const SWF_EventHeader* a_event, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_ShowFilterEvent*>(a_event);
			return showVeto->open->load(std::memory_order_relaxed) != 0 && showVeto->vetoes(event.object) ? 1 : 0;
		}
	}

	void InstallStores()
	{
		// The cells must be set before the first event, because the filter reads them.
		showVeto = &Extensions::RegisteredShowVeto();
		writeSite = SceneWriter::Api()->SiteCount(SWF_EVENT_HIDDEN);
		Extensions::NoteHiddenSourceSites(writeSite + 1);
		SceneWriter::AddFilter(SWF_FILTER_SHOW, &VetoShow);
		SceneWriter::Follow(SWF_EVENT_HIDDEN, &OnHidden);
		SceneWriter::Follow(SWF_EVENT_SCENE_WRITE, &OnSceneWrite);
		SceneWriter::Follow(SWF_EVENT_WRITTEN, &OnWritten);
		storesInstalled = true;
		logger::info("[DCLF] hidden events: {} SceneWriterFramework stores", writeSite);
	}

	void InstallHairVisibility()
	{
		if (!storesInstalled)
			return;
		auto* tasks = SKSE::GetTaskInterface();
		if (!tasks) {
			logger::warn("[DCLF] hidden events: no SKSE task interface, so hair hidden by Hair Suppression Fix is not reported");
			return;
		}
		// Other plugins hook this function's prologue at kDataLoaded too, and some copy its first bytes into their own trampoline
		// as they are (po3's FEC copies 8). A rel32 jump copied that way leads nowhere, so CS's detour must come after theirs:
		// SKSE runs this task on the main thread once every plugin has handled kDataLoaded. Detours relocates a jump it finds there.
		tasks->AddTask([] {
			stl::detour_thunk<HairVisibility>(REL::RelocationID(24220, 24724));
			if (HairVisibility::func.address())
				HookSites::NoteDetour("hair visibility for worn headgear (Hair Suppression Fix)", HairVisibility::func.address());
		});
	}
}
