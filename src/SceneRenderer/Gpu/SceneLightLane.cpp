#include "SceneRenderer/Gpu/SceneLightLane.h"

#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Gpu/SceneLights.h"
#include "Snapshot/Retire.h"

#include <ORGModuleServices/Async/ThreadLogs.h>

namespace SceneRenderer::ScenePublish::LightLane
{
	Counters g_counts;

	namespace
	{
		struct Types
		{
			using Value = LightRecord;
			using Hold = std::shared_ptr<RE::BSLight>;
			/** @brief The BSLight holds its NiLight, whose count stays as it is: the engine's purge reads that. */
			static Hold Adopt(const void* a_light)
			{
				return Hold(static_cast<RE::BSLight*>(const_cast<void*>(a_light)), [](RE::BSLight* a_held) {  // lifetime-ok: the log's reference on it
					RE::NiPointer<RE::NiRefObject> reference(a_held);
					a_held->DecRefCount();  // not the last: reference has one
					Snapshot::Retire::Release(std::move(reference));
				});
			}
			static void KeepAbove(LightRecord& a_value, const LightRecord& a_from) { a_value.mainOwned = a_from.mainOwned; }
		};
		using Lights = SceneLights<Types>;
		struct LogTag;
		using Logs = org::async::ThreadLogs<LogTag, LightAdded, LightRemoved, LightRead<LightRecord>>;

		// Never destroyed: nothing may release engine objects at the process's end.
		Lights& Scene()
		{
			static auto* scene = new Lights();
			return *scene;
		}
		std::atomic<std::uint64_t> g_order{ 0 };    // of all lights' reads
		std::atomic<std::uint64_t> g_applied{ 0 };  // lights queued below this number are to be read again

		/** @brief Whether a_object's nearest reference is the player or a projectile, which the main thread writes between seals. */
		bool MainOwned(const RE::NiAVObject* a_object)
		{
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)  // lifetime-ok: a held light's node, whose parents live while they are its parents
				if (const auto* owner = Engine::Lifetime::ReferenceOf(*a_object))
					return MainOwner(owner, owner->GetFormType());
			return false;
		}

		/** @brief The move keys of WriterPublish's index (FrameValues' KeysOf): the node, its references or else the nodes above, and its ordered node. */
		void KeysOf(const RE::NiAVObject& a_node, std::vector<const void*>& a_out)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			a_out.clear();
			a_out.push_back(&a_node);
			for (const RE::NiAVObject* at = &a_node; at; at = at->parent)  // lifetime-ok: as in MainOwned
				if (const auto* owner = at->GetUserData())                 // lifetime-ok: in the event that names the node
					a_out.push_back(owner);
			if (a_out.size() == 1)
				for (const RE::NiAVObject* at = a_node.parent; at; at = at->parent)  // lifetime-ok: as in MainOwned
					a_out.push_back(at);
			for (const RE::NiAVObject* at = a_node.parent; at; at = at->parent)  // lifetime-ok: as in MainOwned
				if (at->GetRTTI() == orderedRtti.get()) {
					a_out.push_back(at);
					break;
				}
			std::sort(a_out.begin(), a_out.end());
			a_out.erase(std::unique(a_out.begin(), a_out.end()), a_out.end());
		}

		/**
		 * @brief a_take(read, keys then objects) with a_light's values now. a_keyed adds whose it is, its keys, its cell and the objects above it:
		 * only where no other thread detaches those, in the attach's own hook or at the seal.
		 */
		template <class Take>
		void ReadLight(const RE::BSLight& a_light, bool a_keyed, Take&& a_take)
		{
			const auto* node = a_light.light.get();
			if (!node)
				return;
			thread_local std::vector<const void*> t_keys;
			t_keys.clear();
			const auto read = ReadLightInOrder<LightRecord>(g_order, &a_light, a_keyed, [&](LightRead<LightRecord>& a_read) {
				a_read.value = RecordOf(*node);
				if (!a_keyed)
					return;
				a_read.value.mainOwned = MainOwned(node);
				KeysOf(*node, t_keys);
				a_read.keys = static_cast<std::uint32_t>(t_keys.size());
				for (const RE::NiAVObject* at = node->parent; at && t_keys.size() - a_read.keys < Engine::kMaxParentDepth; at = at->parent)  // lifetime-ok: as in MainOwned
					t_keys.push_back(at);
				if (const auto* owner = Engine::Lifetime::ReferenceOf(*node))
					a_read.cell = owner->GetParentCell();
			});
			a_take(read, std::span<const void* const>(t_keys));
		}
		void LogLight(const RE::BSLight& a_light, bool a_keyed)
		{
			ReadLight(a_light, a_keyed, [](const auto& a_read, std::span<const void* const> a_keys) { (void)Logs::Append(a_read, std::as_bytes(a_keys)); });
		}
		const RE::BSLight& At(const Lights::Light& a_light) { return *a_light.hold; }

		// Queued since the queues were last applied: their makers may write them after the queue call (Light Placer's bulbs).
		std::vector<LightAdded> g_fresh;

		void ReadAgain(const void* a_light, bool a_keyed)
		{
			ReadLight(*static_cast<const RE::BSLight*>(a_light), a_keyed, [](const auto& a_read, std::span<const void* const> a_keys) { Scene().Take(a_read, a_keys); });  // lifetime-ok: as above
		}

		/** @brief a_seal: the step's writers are done, so the lights new in an index are read again. */
		void TakeLogs(bool a_seal = false)
		{
			auto& scene = Scene();
			std::uint64_t applied = 0;
			static LightLogs<LightRecord> logs;
			scene.TakeLogs(
				logs, a_seal, [] { return SceneCapture::SequenceFloor(); },
				[&](LightLogs<LightRecord>& a_logs) {
					applied = g_applied.load(std::memory_order_acquire);
					(void)Logs::TakeAll([&](const auto& a_record, std::span<const std::byte> a_bytes) { a_logs.Add(a_record, a_bytes); });
				},
				[&](const LightLogs<LightRecord>& a_logs) {
					g_fresh.insert(g_fresh.end(), a_logs.added.begin(), a_logs.added.end());
					std::erase_if(g_fresh, [&](const LightAdded& a_one) {
						if (a_one.number > applied)
							return false;
						if (scene.Find(a_one.light))
							ReadAgain(a_one.light, false);
						return true;
					});
				},
				[](const void* a_light) { ReadAgain(a_light, true); });
			if (!a_seal)
				return;
			g_counts.doubted.fetch_add(scene.ReadDoubted([](const void* a_light) { ReadAgain(a_light, false); }), std::memory_order_relaxed);
		}

		/** @brief The engine's purge drops a light whose NiLight only the BSLight holds, without a removal call. */
		void Sweep()
		{
			(void)Scene().Sweep([](const Types::Hold& a_light) { return a_light->GetRefCount() == 1 && (!a_light->light || a_light->light->GetRefCount() == 1); });
		}

		std::shared_ptr<const SceneStep::Lights>& Table()
		{
			static auto* table = new std::shared_ptr<const SceneStep::Lights>();
			return *table;
		}
	}

	LightRecord RecordOf(const RE::NiLight& a_light)
	{
		LightRecord record{};
		const auto& data = const_cast<RE::NiLight&>(a_light).GetLightRuntimeData();
		record.position[0] = a_light.world.translate.x;
		record.position[1] = a_light.world.translate.y;
		record.position[2] = a_light.world.translate.z;
		record.radius = data.radius.x;
		record.fade = data.fade;
		record.diffuse[0] = data.diffuse.red;
		record.diffuse[1] = data.diffuse.green;
		record.diffuse[2] = data.diffuse.blue;
		record.hidden = a_light.GetFlags().any(RE::NiAVObject::Flag::kHidden);
		return record;
	}

	void Track(RE::BSLight* a_light)
	{
		const auto* node = a_light ? a_light->light.get() : nullptr;
		if (!node)
			return;
		SceneCapture::HoldSequence("a light's capture", node, [&] {
			a_light->IncRefCount();  // the log's (Adopt)
			(void)Logs::Append(LightAdded{ a_light, node, SceneCapture::NextSequence() });
			LogLight(*a_light, true);
		});
	}

	void Forget(const void* a_light)
	{
		const SceneCapture::SequenceHold hold;
		(void)Logs::Append(LightRemoved{ a_light, SceneCapture::NextSequence() });
	}

	namespace
	{
		/** @brief For a hook that reads the lights it finds there. The index's pin ends on every way out. */
		template <class Body>
		void WithIndex(Body&& a_body)
		{
			Util::WhileHeld([] { return Scene().Read(); },
				[&](const auto& a_index) {
					if (a_index)
						a_body(*a_index);
				});
		}
	}

	void Refresh(const void* a_key)
	{
		WithIndex([&](const auto& a_index) { a_index.Moved(a_key, [](const Lights::Light& a_light, bool a_keyed) { LogLight(At(a_light), a_keyed); }); });
	}

	void Rekey(const void* a_node)
	{
		WithIndex([&](const auto& a_index) { a_index.Attached(a_node, [](const Lights::Light& a_light, bool a_keyed) { LogLight(At(a_light), a_keyed); }); });
	}

	void Written(const void* a_light)
	{
		WithIndex([&](const auto& a_index) {
			a_index.In(a_index.keys, a_light, [&](const Lights::Light& a_one) {
				if (a_one.node == a_light)
					LogLight(At(a_one), false);
			});
		});
	}

	void Recheck(const RE::NiAVObject& a_object, bool a_hidden)
	{
		WithIndex([&](const auto& a_index) {
			a_index.In(a_index.keys, &a_object, [&](const Lights::Light& a_one) {
				if (a_one.node != &a_object)
					return;
				if (const auto* held = Scene().Find(a_one.light); held && held->hidden != a_hidden)
					LogLight(At(a_one), false);
			});
		});
	}

	void CellColours(const void* a_cell)
	{
		WithIndex([&](const auto& a_index) {
			for (const auto& light : a_index.lights)
				if (light.cell == a_cell)
					LogLight(At(light), false);
		});
	}

	void QueuesApplied()
	{
		const auto number = SceneCapture::NextSequence();
		auto at = g_applied.load(std::memory_order_relaxed);
		while (at < number && !g_applied.compare_exchange_weak(at, number, std::memory_order_release, std::memory_order_relaxed)) {}
		if (FrameAnchors::IsMainThread())
			TakeLogs();
	}

	std::shared_ptr<const SceneStep::Lights> Seal()
	{
		TakeLogs(true);
		auto& scene = Scene();
		static std::uint32_t seals = 0;
		if (++seals % 256 == 0)
			Sweep();
		auto& table = Table();
		if (scene.TakeChanged() || !table) {
			auto lights = std::make_shared<SceneStep::Lights>();
			lights->reserve(scene.Size());
			scene.ForEach([&](const void* a_light, const void*, const LightRecord& a_value) { lights->emplace(a_light, a_value); });
			table = std::move(lights);
		}
		return table;
	}

	void Check(bool a_read)
	{
		struct Found
		{
			LightRead<LightRecord> read;
			std::vector<const void*> keys;
			std::uint64_t order;  // of the read that the light had then
		};
		static std::vector<Found> differing;
		auto& scene = Scene();
		// One that was read since then was on its way.
		for (const auto& found : differing)
			if (scene.Differs(found.read, found.keys) == found.order) {
				const auto* light = static_cast<const RE::BSLight*>(found.read.light);  // lifetime-ok: Differs found it, so the scene still holds it
				const auto* held = scene.Find(light);
				const auto& live = found.read.value;
				if (g_counts.unreported.fetch_add(1, std::memory_order_relaxed) < 16)
					logger::error("[SimPub] light check: '{}' changed with no hook: {}", light->light->name.c_str(), *held == live ? fmt::format("its {}", scene.Unfound(found.read, found.keys)) : fmt::format("position ({} {} {}) / ({} {} {}), radius {}/{}, fade {}/{}, diffuse ({} {} {}) / ({} {} {}), hidden {}/{}, the main thread's {}/{}", held->position[0], held->position[1], held->position[2], live.position[0], live.position[1], live.position[2], held->radius, live.radius, held->fade, live.fade, held->diffuse[0], held->diffuse[1], held->diffuse[2], live.diffuse[0], live.diffuse[1], live.diffuse[2], held->hidden, live.hidden, held->mainOwned, live.mainOwned));
			}
		differing.clear();
		if (!a_read)
			return;
		scene.ForEach([&](const void* a_light, const void*, const LightRecord& a_held) {
			g_counts.checked.fetch_add(1, std::memory_order_relaxed);
			ReadLight(*static_cast<const RE::BSLight*>(a_light), true, [&](auto a_found, std::span<const void* const> a_keys) {  // lifetime-ok: the scene holds it
				// Nobody uses this one's values: they are read from the engine.
				if (a_found.value.mainOwned && a_held.mainOwned)
					a_found.value = a_held;
				if (const auto order = scene.Differs(a_found, a_keys))
					differing.push_back({ a_found, { a_keys.begin(), a_keys.end() }, order });
			});
		});
	}

	const std::shared_ptr<const SceneStep::Lights>& Sealed() { return Table(); }

	void Compare(const RE::BSLight& a_light, const LightRecord& a_held)
	{
		const auto* node = a_light.light.get();
		if (!node)
			return;
		const auto live = RecordOf(*node);
		// Moves and the hidden bit have hooks, and the bit has the sweep.
		if (live.radius != a_held.radius || live.fade != a_held.fade || !std::ranges::equal(live.diffuse, a_held.diffuse))
			Scene().Doubt(&a_light);
	}

	const LightRecord* Newest(const void* a_light)
	{
		TakeLogs();
		return Scene().Find(a_light);
	}
}
