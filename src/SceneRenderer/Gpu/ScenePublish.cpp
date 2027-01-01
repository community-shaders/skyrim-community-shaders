#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/SceneLightLane.h"
#include "SceneRenderer/Gpu/SceneTable.h"
#include "SceneRenderer/Gpu/SceneTreeLane.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"

#include "Globals.h"
#include "SceneRenderer/EngineAccess/Capture/AlwaysRender.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Simulation/Publication.h"

#include <ORGModuleServices/Async/ThreadLogs.h>

namespace SceneRenderer::ScenePublish
{
	void NoteUpdate(const SceneCapture::Update& a_update)
	{
		using NodeField = SceneCapture::NodeRecord::Field;
		using PropertyField = SceneCapture::PropertyRecord::Field;
		using GeometryField = SceneCapture::GeometryRecord::Field;
		const auto fields = a_update.fields;
		if (const auto* node = std::get_if<SceneCapture::NodeRecord>(&a_update.record)) {
			const bool flags = fields & (NodeField::kHidden | NodeField::kFlags);
			if (flags)
				LightLane::Written(node->key);
			constexpr auto kFade = NodeField::kFadeCurrent | NodeField::kFadeLevel | NodeField::kFadeDoor | NodeField::kFadeNear | NodeField::kFadeFar | NodeField::kFade109 | NodeField::kFadeType;
			// Of the flags only kIgnoreFade is kept, a fade node's.
			if (node->key && ((fields & kFade) || flags))
				ValueLane::PublishIfFade(node->key);
		} else if (const auto* property = std::get_if<SceneCapture::PropertyRecord>(&a_update.record); property && property->key) {
			const auto& live = *static_cast<const RE::BSShaderProperty*>(property->key);
			if (fields & (PropertyField::kFlags | PropertyField::kFadeNode))
				ValueLane::PublishFlags(live);
			if (fields & (PropertyField::kMaterial | PropertyField::kMaterialAlpha))
				ValueLane::PublishMaterialAlpha(live);
		} else if (const auto* alpha = std::get_if<SceneCapture::AlphaRecord>(&a_update.record); alpha && alpha->key) {
			if (fields & SceneCapture::AlphaRecord::kFlags)
				ValueLane::PublishAlpha(*static_cast<const RE::NiAlphaProperty*>(alpha->key));
		} else if (const auto* geometry = std::get_if<SceneCapture::GeometryRecord>(&a_update.record); geometry && geometry->key) {
			if (fields & (GeometryField::kProperty | GeometryField::kAlpha | GeometryField::kLayer))
				ValueLane::PublishPointers(*static_cast<const RE::BSGeometry*>(geometry->key));
		}
	}

	namespace
	{
		struct ParticleKey
		{
			const void* key = nullptr;
			bool alone = false;  // the object's own bound, else what answers to the key
			auto operator<=>(const ParticleKey&) const = default;
			void Publish() const
			{
				if (!alone) {
					PublishBounds(key);
					return;
				}
				ValueLane::PublishObject(key);
			}
		};

		// The keys that the Particles job's system updates named, published at its end.
		std::atomic<std::uint32_t> g_inParticlesJob{ 0 };
		struct ParticleTag;
		using ParticleLogs = org::async::ThreadLogs<ParticleTag, ParticleKey>;

		/**
		 * @brief What a particle system's update wrote: the bounds of its reference's objects or, without one, its own and those of the nodes
		 * above it. Under a root outside the world it is the particle manager's, which updates all that the root holds.
		 */
		void ParticleKeys(const RE::NiAVObject& a_system, std::vector<ParticleKey>& a_out)
		{
			const auto from = a_out.size();
			a_out.push_back({ &a_system });
			const RE::NiAVObject* top = nullptr;
			for (const RE::NiAVObject* at = &a_system; at; at = at->parent) {  // lifetime-ok: in a_system's update
				top = at;
				if (const void* owner = at->GetUserData()) {
					a_out.resize(from);
					a_out.push_back({ owner });
					return;
				}
				if (at != &a_system)
					a_out.push_back({ at, true });
			}
			if (top != SceneCapture::WorldRoot()) {
				a_out.resize(from);
				a_out.push_back({ top });
			}
		}

		void OnParticlesJob(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (SceneWriter::IsPre(a_event)) {
				g_inParticlesJob.fetch_add(1, std::memory_order_acq_rel);
				return;
			}
			if (g_inParticlesJob.fetch_sub(1, std::memory_order_acq_rel) != 1)
				return;
			std::vector<ParticleKey> keys;
			// TakeAll allows one collector, and two jobs can't overlap: the engine starts an update's job lists only after the last update's all ended
			// (the lane's join is that wait), and Particles is one job of one list.
			(void)ParticleLogs::TakeAll([&](const ParticleKey& a_key, std::span<const std::byte>) { keys.push_back(a_key); });
			std::ranges::sort(keys);
			keys.erase(std::ranges::unique(keys).begin(), keys.end());
			for (const auto& key : keys)
				key.Publish();
		}
	}

	void NoteParticleSystem(const RE::NiAVObject* a_system)
	{
		if (!a_system)
			return;
		thread_local std::vector<ParticleKey> t_keys;
		t_keys.clear();
		ParticleKeys(*a_system, t_keys);
		if (g_inParticlesJob.load(std::memory_order_acquire)) {
			for (const auto& key : t_keys)
				(void)ParticleLogs::Append(key);
			// The job may have taken its keys before these were in: then they are published here too. A read-modify-write, so that the job's end
			// either comes later and sees the keys, or is seen here.
			if (g_inParticlesJob.fetch_add(0, std::memory_order_acq_rel))
				return;
		}
		for (const auto& key : t_keys)
			key.Publish();
	}

	namespace
	{
		bool MainScene(const void* a_node)
		{
			const auto* state = globals::game::smState;
			return a_node && state && state->shadowSceneNode[0] == a_node;
		}

		/** @brief SWF_HOOK_PROPERTIES_SET_FADE_NODE's POST: an arrow that sticks in an actor takes the actor's fade node. Taken on the writing thread. */
		void OnPropertiesSetFadeNode(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* object = SceneWriter::Arg<RE::NiAVObject*>(a_event, 1);
			if (!object)
				return;
			Engine::ForEachLive(object, [](RE::NiAVObject& a_object, std::uint32_t) {
				const auto* geometry = a_object.AsGeometry();
				if (const auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr)
					ValueLane::PublishFlags(*property);
			});
		}

		/** @brief SWF_HOOK_PROCESS_QUEUED_LIGHTS' POST, once a drawn frame. */
		void OnProcessQueuedLights(const SWF_EventHeader*, std::uintptr_t*, void*) { LightLane::QueuesApplied(); }

		/** @brief SWF_HOOK_CELL_LIGHT_COLORS' POST, on the cell job's thread. */
		void OnCellLightColors(const SWF_EventHeader* a_event, std::uintptr_t*, void*) { LightLane::CellColours(SceneWriter::Arg<void*>(a_event, 0)); }

		/** @brief ShadowSceneNode::AddLight (NiLight, params). */
		void OnAddLight(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (!MainScene(SceneWriter::Arg<void*>(a_event, 0)))
				return;
			LightLane::Track(reinterpret_cast<RE::BSLight*>(reinterpret_cast<const SWF_CallEvent*>(a_event)->result));
		}

		/** @brief ShadowSceneNode::AddLight (BSLight). */
		void OnAddBSLight(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (MainScene(SceneWriter::Arg<void*>(a_event, 0)))
				LightLane::Track(SceneWriter::Arg<RE::BSLight*>(a_event, 1));
		}

		/** @brief ShadowSceneNode::RemoveLight (BSLight): PRE notes whether the node takes removals now (allowLightRemoveQueues). */
		void OnRemoveLight(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* node = SceneWriter::Arg<std::byte*>(a_event, 0);
			if (SceneWriter::IsPre(a_event)) {
				a_scratch[0] = MainScene(node) && *reinterpret_cast<const std::uint8_t*>(node + 0x300) != 0;
				return;
			}
			const auto* light = SceneWriter::Arg<const RE::NiPointer<RE::BSLight>*>(a_event, 1);
			if (a_scratch[0] && light && light->get())
				LightLane::Forget(light->get());
		}
	}

	void SubscribeWriters()
	{
		constexpr std::uint32_t kBoth = SWF_PHASE_PRE | SWF_PHASE_POST;
		SceneWriter::FollowCall(SWF_HOOK_PARTICLES_JOB, &OnParticlesJob, kBoth);
		SceneWriter::FollowCall(SWF_HOOK_ADD_LIGHT, &OnAddLight, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_ADD_BSLIGHT, &OnAddBSLight, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_REMOVE_LIGHT, &OnRemoveLight, kBoth);
		SceneWriter::FollowCall(SWF_HOOK_PROPERTIES_SET_FADE_NODE, &OnPropertiesSetFadeNode, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_PROCESS_QUEUED_LIGHTS, &OnProcessQueuedLights, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_CELL_LIGHT_COLORS, &OnCellLightColors, SWF_PHASE_POST);
	}

	void NoteLightWritten(const void* a_niLight)
	{
		if (!a_niLight)
			return;
		LightLane::Written(a_niLight);
	}

	void PublishBounds(const void* a_key, PlacesRead* a_read)
	{
		if (!a_key)
			return;
		ValueLane::PublishKey(a_key, false, a_read);
		LightLane::Refresh(a_key);
	}

	void PublishPlacementsUnder(const void* a_node)
	{
		if (!a_node)
			return;
		// These hooks' reads are on the writer's thread.
		ValueLane::PublishKey(a_node, true);
		LightLane::Refresh(a_node);
	}

	namespace
	{
		// The listed child that this thread's detach takes from its parent.
		thread_local const RE::NiAVObject* t_listedLeaves = nullptr;
	}

	void NoteDetaching(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld)
	{
		if (!a_child)
			return;
		// The engine draws a child in a portal graph's always-render list from there, so it stays in the world without a parent.
		const bool listed = AlwaysRender::Listed(a_child);
		t_listedLeaves = listed ? a_child : nullptr;
		// A child in a_parent's array that has another parent keeps that one. The particle manager's masters have none.
		if (const auto* parent = a_child->parent; !parent || parent == a_parent)  // lifetime-ok: in the detach's hook
			TreeLane::Leaving(*a_child, listed && a_inWorld);
	}

	void NoteAttached(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, std::uint64_t a_ticket,
		const std::shared_ptr<SceneCapture::Records>& a_captured, std::uint32_t a_slot)
	{
		if (!a_child)
			return;
		LightLane::Rekey(a_child);
		// BSParticleSystemManager's AttachChild sets no parent, so a master particle system it takes looks out of the world at its attach, though it
		// is drawn as the world's and its detach is seen in the world.
		static const REL::Relocation<const RE::NiRTTI*> managerRtti{ RE::BSParticleSystemManager::Ni_RTTI };
		if (!a_inWorld && a_parent && const_cast<RE::NiAVObject*>(a_parent)->GetRTTI() == managerRtti.get())
			a_inWorld = true;
		if (!a_inWorld)
			return;
		const std::shared_ptr<const SceneCapture::Records> records = a_captured ? a_captured : TreeLane::Capture(*a_child);
		auto values = ValueLane::ReadAttached(*a_child, a_ticket, records);
		if (const auto* parent = a_child->parent)  // lifetime-ok: in the attach's hook
			TreeLane::Attached(*a_child, parent, a_slot, a_ticket, records, std::move(values));
		else
			TreeLane::Attached(*a_child, AlwaysRender::Listed(a_child) || GeometryRoots::Listed(a_child) ? TreeLane::Root::Listed : TreeLane::Root::Particles, a_ticket, records,
				std::move(values));
	}

	void NoteSlots(const RE::NiNode& a_node)
	{
		if (SceneCapture::InWorld(&a_node))
			TreeLane::Slots(a_node);
	}

	void NoteWorldRoot(const RE::NiAVObject& a_root, const std::shared_ptr<SceneCapture::Records>& a_captured)
	{
		TreeLane::Attached(a_root, TreeLane::Root::World, a_captured->sequence, a_captured, ValueLane::ReadAttached(a_root, a_captured->sequence, a_captured));
		// Never freed, and nothing attaches it.
		if (const auto* shared = static_cast<const RE::NiAVObject*>(Engine::EmptyFadeNode())) {
			const auto number = SceneCapture::NextSequence();
			const auto records = TreeLane::Capture(*shared);
			TreeLane::Attached(*shared, TreeLane::Root::Shared, number, records, ValueLane::ReadAttached(*shared, number, records));
		}
	}

	void NoteDetached(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent)
	{
		TreeLane::Left(a_child, a_parent);
		// Only the list draws it now. Its subtree came into the world with this when the parent was out of it, and an attach above on another
		// thread may have captured it under the parent since this detach began.
		if (std::exchange(t_listedLeaves, nullptr) == &a_child)
			NoteAlwaysRender(a_child, true);
	}

	void NoteAlwaysRender(const RE::NiAVObject& a_root, bool a_listed)
	{
		// A root with a parent joins and leaves the world by its child edits: a cell's category nodes, or a reference whose detach from its room is
		// still queued (NoteDetaching keeps it in the world at that detach).
		if (a_root.parent)  // lifetime-ok: in the list writer's event, which holds the root
			return;
		if (!a_listed) {
			TreeLane::Leaving(a_root, false);
			return;
		}
		SceneCapture::HoldSequence("a listed root's capture", &a_root, [&] {
			const auto ticket = SceneCapture::NextSequence();
			const auto records = TreeLane::Capture(a_root);
			TreeLane::Attached(a_root, TreeLane::Root::Listed, ticket, records, ValueLane::ReadAttached(a_root, ticket, records));
		});
	}

	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out)
	{
		const auto step = Simulation::Publication::Newest();
		const auto* scene = step ? step->Table<SceneStep>() : nullptr;
		const auto* lights = scene ? scene->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneStep::Lights::const_iterator{};
		if (!lights || it == lights->end()) {
			// A light queued after the seal takes the newest values its events left (the tracked record), not the engine's.
			if (const auto* record = LightLane::Newest(&a_light); record && !record->mainOwned) {
				a_out = *record;
				return true;
			}
			LightLane::g_counts.missing.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (it->second.mainOwned)
			return false;
		a_out = it->second;
		LightLane::Compare(a_light, a_out);
		return true;
	}
}
