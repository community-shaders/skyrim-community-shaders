// The test runner's "ied" command: drives Immersive Equipment Displays through its Papyrus API (IED.psc) on the player or the nearest
// NPC, and watches one node. IED stores a display's placement straight into the node's local transform, so the watch logs, per change,
// the engine's local and world values beside the row DCLF's actor family published for the same geometry, and the Havok world and
// motion type of the rigid body that drives the node (a ragdoll's shield or loose display).
// Release builds (CS_RELEASE_PROFILE) have none of it.
#include "Testing/Internal.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "SceneRenderer/Gpu/WriterPublish.h"
#	include "Simulation/Publication.h"

#	include <cmath>
#	include <cstdio>
#	include <unordered_map>

namespace Testing
{
	namespace
	{
		// IED takes a loaded plugin's name as the key, other than its own and the base game's masters (Skyrim.esm, Update.esm and the DLCs).
		constexpr const char* kKey = "Helios.esp";
		constexpr const char* kName = "probe";

		struct Watch
		{
			std::string name;  // the first node whose name starts with it
			bool npc = false;  // the nearest other actor (dead ones too) instead of the player
			std::uint32_t framesLeft = 0;
			std::uint32_t frame = 0;
			float last[9]{};
			bool any = false;
		};
		Watch g_watch;  // render thread arms it, main-thread tasks read and write it after
		bool g_targetNpc = false;  // "target": create and pos act on the nearest NPC instead of the player. Main thread.

		RE::Actor* NearestNpc();

		/** @brief Logs what a Papyrus call returned, once the VM ran it. */
		class LogResult final : public RE::BSScript::IStackCallbackFunctor
		{
		public:
			explicit LogResult(std::string a_function) :
				function(std::move(a_function)) {}
			void operator()(RE::BSScript::Variable a_result) override
			{
				logger::info("[TEST] ied: {} returned {}", function, a_result.IsBool() ? (a_result.GetBool() ? "true" : "false") : "a non-bool");
			}
			void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

		private:
			std::string function;
		};

		/**
		 * @brief Calls IED.<a_function> on the player's item, in the config of the player's sex. IED keeps a male and a female config of
		 * every item and shows the one of the actor's sex.
		 */
		template <class... Args>
		void CallForPlayer(const char* a_function, Args... a_args)
		{
			RE::Actor* target = g_targetNpc ? NearestNpc() : RE::PlayerCharacter::GetSingleton();
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			auto* base = target ? target->GetActorBase() : nullptr;
			if (!base || !vm) {
				logger::info("[TEST] ied: {}: no player or VM", a_function);
				return;
			}
			const bool female = base->GetSex() == RE::SEX::kFemale;
			RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> result(new LogResult(a_function));
			RE::Actor* actor = target;
			const bool queued = vm->DispatchStaticCall("IED", a_function,
				RE::MakeFunctionArguments(std::move(actor), RE::BSFixedString(kKey), RE::BSFixedString(kName), bool(female), Args(a_args)...), result);
			logger::info("[TEST] ied: {} on {:08X} ({}) {}", a_function, target->GetFormID(), female ? "female" : "male", queued ? "queued" : "not found");
		}

		RE::BSGeometry* FirstGeometry(RE::NiAVObject* a_object)
		{
			// Hidden shapes (a sword's scabbard on a display) aren't drawn, so DCLF holds no row for them.
			if (!a_object || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return nullptr;
			if (auto* geometry = a_object->AsGeometry())
				return geometry;
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					if (auto* found = FirstGeometry(child.get()))
						return found;
			return nullptr;
		}

		RE::NiAVObject* FindByPrefix(RE::NiAVObject* a_object, std::string_view a_prefix)
		{
			if (!a_object)
				return nullptr;
			if (std::string_view(a_object->name.c_str()).starts_with(a_prefix))
				return a_object;
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					if (auto* found = FindByPrefix(child.get(), a_prefix))
						return found;
			return nullptr;
		}

		/** @brief The nearest actor other than the player in the high process, dead ones included. Main thread. */
		RE::Actor* NearestNpc()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists)
				return nullptr;
			RE::Actor* best = nullptr;
			float bestDistance = 0.0f;
			for (auto& handle : lists->highActorHandles)
				if (auto actor = handle.get(); actor && actor.get() != player) {
					const float distance = actor->GetPosition().GetDistance(player->GetPosition());
					if (!best || distance < bestDistance)
						best = actor.get(), bestDistance = distance;
				}
			return best;
		}

		/** @brief The rigid body behind a node's collision object, or null. */
		RE::hkpRigidBody* BodyOf(RE::NiAVObject* a_object)
		{
			auto* collision = a_object && a_object->collisionObject ? netimmerse_cast<RE::bhkNiCollisionObject*>(a_object->collisionObject.get()) : nullptr;
			return collision && collision->body ? static_cast<RE::hkpRigidBody*>(collision->body->referencedObject.get()) : nullptr;
		}

		/** @brief Logs when the watched node's body (its own or its nearest ancestor's) enters or leaves a Havok world or changes motion type. */
		void SampleBody(RE::NiAVObject* a_node, std::uint32_t a_frame)
		{
			static std::uintptr_t s_last = ~0ull;
			RE::hkpRigidBody* body = nullptr;
			for (auto* at = a_node; at && !body; at = at->parent)
				body = BodyOf(at);
			const std::uintptr_t state = body ? (body->world ? 0x100 : 0) | static_cast<std::uintptr_t>(body->motion.type.get()) : 0x200;
			if (state == s_last)
				return;
			s_last = state;
			logger::info("[TEST] ied body {}: body {} world {} motion {}", a_frame, fmt::ptr(body), body ? fmt::ptr(body->world) : nullptr,
				body ? static_cast<int>(body->motion.type.get()) : -1);
		}

		/** @brief Main thread: one sample of the watched node, logged when anything moved since the last. */
		void Sample()
		{
			auto& w = g_watch;
			++w.frame;
			RE::Actor* actor = w.npc ? NearestNpc() : RE::PlayerCharacter::GetSingleton();
			auto* root = actor ? actor->Get3D(false) : nullptr;
			auto* node = FindByPrefix(root, w.name);
			if (!node) {
				if (w.frame % 60 == 1)
					logger::info("[TEST] ied watch {}: no node '{}*' under {}'s third-person 3D", w.frame, w.name, actor ? actor->GetDisplayFullName() : "no actor");
				return;
			}
			SampleBody(node, w.frame);
			auto* geometry = FirstGeometry(node);
			const auto& local = node->local.translate;
			const RE::NiPoint3 world = geometry ? geometry->world.translate : RE::NiPoint3{};
			float row[3]{ NAN, NAN, NAN };
			std::uint64_t seq = 0;
			int source = -1;
			if (const auto step = Simulation::Publication::Newest(); step && geometry)
				if (const auto* table = SceneRenderer::WriterPublish::ReadActors(step.get())) {
					const SceneRenderer::WriterPublish::ActorRecord* record = nullptr;
					if (const auto* published = table->Find(geometry, &record)) {
						row[0] = published->transform[3];
						row[1] = published->transform[7];
						row[2] = published->transform[11];
						seq = record ? record->seq : 0;
						source = record ? static_cast<int>(record->source) : -1;
					}
				}
			const float now[9]{ local.x, local.y, local.z, world.x, world.y, world.z, row[0], row[1], row[2] };
			bool changed = !w.any;
			for (int i = 0; i < 9; ++i)
				if (!(std::fabs(now[i] - w.last[i]) < 0.01f) && !(std::isnan(now[i]) && std::isnan(w.last[i])))
					changed = true;
			if (changed || w.frame % 120 == 0) {
				// The record's row is relative to nothing: it is the world DCLF draws. world - row is the error on screen.
				logger::info("[TEST] ied watch {}: local ({:.2f} {:.2f} {:.2f}) world ({:.2f} {:.2f} {:.2f}) row ({:.2f} {:.2f} {:.2f}) "
							 "row-world ({:.2f} {:.2f} {:.2f}) seq {} source {} node '{}' parent '{}' actor {:08X}{}",
					w.frame, now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], now[8], now[6] - now[3], now[7] - now[4], now[8] - now[5], seq,
					source, node->name.c_str(), node->parent ? node->parent->name.c_str() : "", actor->GetFormID(), actor->IsDead() ? " dead" : "");
				std::memcpy(w.last, now, sizeof(now));
				w.any = true;
			}
		}

		/** @brief DCLF's published world translation of a_geometry (the actor family's newest record), or NaN. */
		RE::NiPoint3 PublishedTranslation(const RE::BSGeometry* a_geometry)
		{
			RE::NiPoint3 out{ NAN, NAN, NAN };
			if (const auto step = Simulation::Publication::Newest(); step && a_geometry)
				if (const auto* table = SceneRenderer::WriterPublish::ReadActors(step.get()))
					if (const auto* published = table->Find(a_geometry))
						out = { published->transform[3], published->transform[7], published->transform[11] };
			return out;
		}

		/** @brief Logs every IED node ("OBJECT ...") under a_object with its first geometry's engine world and DCLF row. */
		void DumpObjects(RE::NiAVObject* a_object, const RE::Actor& a_actor)
		{
			if (!a_object)
				return;
			if (std::string_view(a_object->name.c_str()).starts_with("OBJECT ")) {
				const auto* geometry = FirstGeometry(a_object);
				const auto world = geometry ? geometry->world.translate : a_object->world.translate;
				const auto row = PublishedTranslation(geometry);
				logger::info("[TEST] ied dump {:08X}{}: '{}' parent '{}' hidden {} world ({:.1f} {:.1f} {:.1f}) row ({:.1f} {:.1f} {:.1f}) root ({:.1f} {:.1f} {:.1f})",
					a_actor.GetFormID(), a_actor.IsDead() ? " dead" : "", a_object->name.c_str(), a_object->parent ? a_object->parent->name.c_str() : "",
					a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden), world.x, world.y, world.z, row.x, row.y, row.z,
					a_actor.Get3D(false) ? a_actor.Get3D(false)->world.translate.x : 0.0f, a_actor.Get3D(false) ? a_actor.Get3D(false)->world.translate.y : 0.0f,
					a_actor.Get3D(false) ? a_actor.Get3D(false)->world.translate.z : 0.0f);
				return;
			}
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					DumpObjects(child.get(), a_actor);
		}

		void CollectGeometries(RE::NiAVObject* a_object, std::unordered_map<const void*, RE::NiAVObject*>& a_out)
		{
			if (!a_object)
				return;
			if (a_object->AsGeometry())
				a_out.emplace(a_object, a_object);
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					CollectGeometries(child.get(), a_out);
		}

		/**
		 * @brief Logs each geometry of a_actor's newest DCLF record that is no longer under the actor's 3D, with its row: a geometry
		 * DCLF still lists after the engine or a plugin took it out. Record geometries are keys: only compared, never followed.
		 */
		void DumpRecordStrays(const RE::Actor& a_actor)
		{
			const auto step = Simulation::Publication::Newest();
			const auto* table = step ? SceneRenderer::WriterPublish::ReadActors(step.get()) : nullptr;
			const auto* record = table ? table->Record(&a_actor) : nullptr;
			if (!record)
				return;
			std::unordered_map<const void*, RE::NiAVObject*> attached;
			CollectGeometries(a_actor.Get3D(false), attached);
			CollectGeometries(a_actor.Get3D(true), attached);
			std::size_t strays = 0;
			for (const auto& g : record->geometries) {
				if (const auto it = attached.find(g.geometry); it != attached.end()) {
					const auto& w = it->second->world.translate;
					const float dx = g.transform[3] - w.x, dy = g.transform[7] - w.y, dz = g.transform[11] - w.z;
					logger::info("[TEST] ied row {:08X}{}: '{}' parent '{}' world ({:.1f} {:.1f} {:.1f}) row-world ({:.1f} {:.1f} {:.1f}) rows {} skin {}",
						a_actor.GetFormID(), a_actor.IsDead() ? " dead" : "", it->second->name.c_str(), it->second->parent ? it->second->parent->name.c_str() : "",
						w.x, w.y, w.z, dx, dy, dz, g.rows, g.paletteRows != 0);
				}
				if (!attached.contains(g.geometry)) {
					++strays;
					logger::info("[TEST] ied stray {:08X}{}: record seq {} geometry {} not under the actor's 3D, row ({:.1f} {:.1f} {:.1f}) rows {}",
						a_actor.GetFormID(), a_actor.IsDead() ? " dead" : "", record->seq, fmt::ptr(g.geometry), g.transform[3], g.transform[7], g.transform[11],
						g.rows);
				}
			}
			logger::info("[TEST] ied record {:08X}{}: {} geometries, {} not under the actor's 3D, seq {} source {}", a_actor.GetFormID(),
				a_actor.IsDead() ? " dead" : "", record->geometries.size(), strays, record->seq, static_cast<int>(record->source));
		}

		bool Ied(const std::string& a_arg, std::string& a_error)
		{
			char verb[16]{};
			std::sscanf(a_arg.c_str(), "%15[^,]", verb);
			const std::string rest = a_arg.size() > std::strlen(verb) ? a_arg.substr(std::strlen(verb) + 1) : std::string{};
			const std::string_view v(verb);
			if (v == "create") {
				// create,<form id hex>,<target node>: a custom item on the player, attached to the node (IED's node names, "NPC Head [Head]").
				char node[128]{};
				RE::FormID form = 0;
				if (std::sscanf(rest.c_str(), "%x,%127[^\n]", &form, node) != 2) {
					a_error = fmt::format("'{}' is not create,<form>,<node>", a_arg);
					return false;
				}
				AddTask([form, nodeName = std::string(node)] {
					auto* object = RE::TESForm::LookupByID(form);
					if (!object) {
						logger::info("[TEST] ied: no form {:08X}", form);
						return;
					}
					// IED creates the item disabled.
					CallForPlayer("CreateItemActor", object, false, RE::BSFixedString(nodeName));
					CallForPlayer("SetItemEnabledActor", true);
				});
				return true;
			}
			if (v == "pos") {
				// pos,<x>,<y>,<z>: the item's position relative to its node.
				float x = 0, y = 0, z = 0;
				if (std::sscanf(rest.c_str(), "%f,%f,%f", &x, &y, &z) != 3) {
					a_error = fmt::format("'{}' is not pos,<x>,<y>,<z>", a_arg);
					return false;
				}
				AddTask([x, y, z] { CallForPlayer("SetItemPositionActor", std::vector<float>{ x, y, z }); });
				return true;
			}
			if (v == "enabled" || v == "invisible") {
				// enabled,<0|1>: the item switched off or on through IED. invisible,<0|1>: the store IED's "Invisible" option makes, which
				// has no Papyrus function: the hidden bit of the display's own node, with no engine setter.
				if (rest != "0" && rest != "1") {
					a_error = fmt::format("'{}' is not {},<0|1>", a_arg, v);
					return false;
				}
				AddTask([on = rest == "1", enabled = v == "enabled"] {
					if (enabled) {
						CallForPlayer("SetItemEnabledActor", bool(on));
						return;
					}
					auto* actor = g_targetNpc ? NearestNpc() : RE::PlayerCharacter::GetSingleton();
					auto* node = actor ? FindByPrefix(actor->Get3D(false), "OBJECT ") : nullptr;
					if (node)
						node->SetAppCulled(on);
					logger::info("[TEST] ied: invisible {} on '{}'", on, node ? node->name.c_str() : "no display");
				});
				return true;
			}
			if (v == "watch") {
				// watch,<frames>,<player|npc>,<node name prefix>: samples the node each step frame for that many frames.
				char who[16]{};
				char name[128]{};
				std::uint32_t frames = 0;
				if (std::sscanf(rest.c_str(), "%u,%15[^,],%127[^\n]", &frames, who, name) != 3) {
					a_error = fmt::format("'{}' is not watch,<frames>,<player|npc>,<node name prefix>", a_arg);
					return false;
				}
				AddTask([frames, npc = std::string_view(who) == "npc", n = std::string(name)] {
					g_watch = {};
					g_watch.name = n;
					g_watch.npc = npc;
					g_watch.framesLeft = frames;
				});
				return true;
			}
			if (v == "target") {
				// target,<player|npc>: the actor create and pos act on.
				AddTask([npc = rest == "npc"] { g_targetNpc = npc; });
				return true;
			}
			if (v == "chain") {
				// chain,<name prefix>: the nearest NPC's node of that name and each of its parents up to the root, with their flags.
				AddTask([name = rest] {
					auto* actor = NearestNpc();
					auto* object = actor ? FindByPrefix(actor->Get3D(false), name) : nullptr;
					if (!object) {
						logger::info("[TEST] ied chain: no '{}'", name);
						return;
					}
					for (auto* at = object; at; at = at->parent) {
						const auto& w = at->world.translate;
						logger::info("[TEST] ied chain: '{}' flags {:08X} world ({:.1f} {:.1f} {:.1f})", at->name.c_str(), at->GetFlags().underlying(), w.x, w.y, w.z);
						// A node with collision: its rigid body's world, motion type and position (Havok units scaled to the game's).
						if (auto* body = BodyOf(at)) {
							const auto* t = reinterpret_cast<const float*>(&body->motion.motionState.transform.translation);
							const float scale = RE::bhkWorld::GetWorldScaleInverse();
							logger::info("[TEST] ied chain:   body {} world {} motion {} at ({:.1f} {:.1f} {:.1f})", fmt::ptr(body), fmt::ptr(body->world),
								static_cast<int>(body->motion.type.get()), t[0] * scale, t[1] * scale, t[2] * scale);
						}
					}
				});
				return true;
			}
			if (v == "dump") {
				// dump: every IED node on the player and the actors in the high process.
				AddTask([] {
					auto* player = RE::PlayerCharacter::GetSingleton();
					auto* lists = RE::ProcessLists::GetSingleton();
					if (player)
						DumpObjects(player->Get3D(false), *player);
					if (lists)
						for (auto& handle : lists->highActorHandles)
							if (auto actor = handle.get(); actor && actor.get() != player) {
								DumpObjects(actor->Get3D(false), *actor);
								DumpRecordStrays(*actor);
							}
				});
				return true;
			}
			a_error = fmt::format("'{}': ied takes create, pos, enabled, invisible, target, watch, chain or dump", a_arg);
			return false;
		}
	}

	void RegisterIedProbeCommands()
	{
		RegisterCommand("ied", Ied);
	}

	void TickIedProbe()
	{
		// framesLeft is only written on the main thread; a stale read here costs one queued task that does nothing.
		if (std::atomic_ref(g_watch.framesLeft).load(std::memory_order_relaxed) == 0)
			return;
		AddTask([] {
			if (g_watch.framesLeft == 0)
				return;
			--g_watch.framesLeft;
			Sample();
		});
	}
}

#endif
