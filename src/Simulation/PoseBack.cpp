// The NPC pose back copy (B4's measuring slice). See PoseBack.h and docs/development/plans/rw-b4.md.

#include "Simulation/PoseBack.h"

#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Switches.h"
#include "Testing/Testing.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <vector>

namespace Simulation::PoseBack
{
	namespace
	{
		enum class Mode
		{
			Off,
			Capture,
			Redirect
		};

		Mode GetMode()
		{
			static const Mode mode = [] {
				const auto value = Switches::Value("CS_POSE_BACK");
				if (value == "capture")
					return Mode::Capture;
				if (value == "redirect")
					return Mode::Redirect;
				if (!value.empty() && value != "off")
					logger::warn("[PoseBack] CS_POSE_BACK={} is not off, capture or redirect; it stays off", value);
				return Mode::Off;
			}();
			return mode;
		}

		bool Probing()
		{
			static const bool on = Switches::On("CS_POSE_BACK_PROBE");
			return on;
		}

		// What the pose write stores: a 3x3 rotation and a translation, 12 floats, at a node's local (+0x48) or at a flattened
		// bone tree entry without a node. Its scale (+0x78) is never written.
		constexpr std::size_t kLocalBytes = 48;
		static_assert(offsetof(RE::NiAVObject, local) == 0x48);
		static_assert(offsetof(RE::NiAVObject, world) == 0x7C);
		static_assert(sizeof(RE::NiTransform) == 0x34);

		struct LocalRecord
		{
			std::byte* target = nullptr;               // the bytes the pose write wrote
			const RE::NiAVObject* object = nullptr;    // the node, or the flattened tree that holds the entry
			std::int32_t entry = -1;                   // the tree's entry, or -1 for a node
			std::array<std::byte, kLocalBytes> value;  // what the writer wrote
			std::array<std::byte, kLocalBytes> left;   // redirect: the live bytes put back after the write
		};

		struct WorldRecord
		{
			const RE::NiAVObject* object = nullptr;
			std::int32_t entry = -1;  // a flattened tree's entry, or -1 for the object's own world
			RE::NiTransform world;
		};

		struct ActorBack
		{
			std::mutex lock;
			std::uint64_t update = 0;  // the update the records belong to
			std::vector<LocalRecord> locals;
			ankerl::unordered_dense::map<const std::byte*, std::uint32_t> localSlot;
			std::vector<WorldRecord> worlds;
			const RE::NiAVObject* root = nullptr;
			bool passed = false;   // the world pass ran this update
			bool pending = false;  // redirect: locals not yet in the live skeleton
		};

		struct Shard
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const RE::Actor*, std::unique_ptr<ActorBack>> actors;
		};
		constexpr std::size_t kShards = 32;
		std::array<Shard, kShards> shards;

		Shard& ShardOf(const RE::Actor* a_actor)
		{
			return shards[(reinterpret_cast<std::uintptr_t>(a_actor) >> 8) % kShards];
		}

		std::atomic<std::uint64_t> g_update{ 1 };

		ActorBack& BackOf(const RE::Actor* a_actor)
		{
			auto& shard = ShardOf(a_actor);
			std::scoped_lock guard(shard.lock);
			auto& slot = shard.actors[a_actor];
			if (!slot)
				slot = std::make_unique<ActorBack>();
			return *slot;
		}

		// Caller holds the lock. Records from an earlier update are dropped.
		void Freshen(ActorBack& a_back)
		{
			const auto now = g_update.load(std::memory_order_relaxed);
			if (a_back.update == now)
				return;
			a_back.update = now;
			a_back.locals.clear();
			a_back.localSlot.clear();
			a_back.worlds.clear();
			a_back.root = nullptr;
			a_back.passed = false;
			a_back.pending = false;
		}

		const RE::Actor* NpcOf(const RE::NiAVObject* a_object)
		{
			const auto* owner = a_object ? a_object->GetUserData() : nullptr;
			if (!owner || owner->GetFormType() != RE::FormType::ActorCharacter || owner->IsPlayerRef())
				return nullptr;
			return static_cast<const RE::Actor*>(owner);
		}

		std::uint64_t Now()
		{
			return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
		}

		// Counters. "window" counters are reset at each periodic line; the others are cumulative.
		struct Totals
		{
			std::atomic<std::uint64_t> poseWrites{ 0 }, poseWriteBytes{ 0 }, poseWriteNs{ 0 }, passes{ 0 }, passObjects{ 0 }, passNs{ 0 }, passEngineNs{ 0 };
			std::atomic<std::uint64_t> syncs{ 0 }, syncActors{ 0 }, syncNodes{ 0 }, syncLocals{ 0 }, validateNs{ 0 }, copyNs{ 0 }, localsNs{ 0 }, syncNs{ 0 }, syncMaxNs{ 0 };
		};
		Totals total, window;
		std::atomic<std::uint64_t> windowUpdates{ 0 };

		void Add(std::atomic<std::uint64_t> Totals::* a_field, std::uint64_t a_value)
		{
			(total.*a_field).fetch_add(a_value, std::memory_order_relaxed);
			(window.*a_field).fetch_add(a_value, std::memory_order_relaxed);
		}

		// Identity counters, cumulative.
		std::atomic<std::uint64_t> worldMatch{ 0 }, worldMismatch{ 0 }, localMatch{ 0 }, localMismatch{ 0 }, localUnseen{ 0 }, rootChanged{ 0 }, structureChanged{ 0 },
			noPass{ 0 }, foreignLocal{ 0 }, appliedAtPass{ 0 }, appliedAtSync{ 0 }, appliedUnseen{ 0 }, unknownOwner{ 0 };

		std::mutex namesLock;
		ankerl::unordered_dense::map<std::string, std::uint64_t> names;
		std::uint32_t examples = 0;

		void Note(const char* a_what, const RE::Actor* a_actor, const RE::NiAVObject* a_object, std::int32_t a_entry)
		{
			const auto* base = a_actor ? a_actor->GetBaseObject() : nullptr;
			const char* actorName = base ? base->GetName() : nullptr;
			const char* node = a_object && a_object->name.c_str() && *a_object->name.c_str() ? a_object->name.c_str() : "(unnamed)";
			auto name = fmt::format("{}: {} / {}{}", a_what, actorName && *actorName ? actorName : "(unnamed)", node, a_entry >= 0 ? fmt::format(" entry {}", a_entry) : "");
			std::scoped_lock guard(namesLock);
			if (examples < 12) {
				++examples;
				logger::info("[PoseBack] {}", name);
			}
			if (auto it = names.find(name); it != names.end())
				++it->second;
			else if (names.size() < 256)
				names.emplace(std::move(name), 1);
			else
				++names["(more)"];
		}

		// The live subtree in a fixed order: each object, then a flattened tree's entries. Main thread or the pass's thread.
		void Walk(const RE::NiAVObject* a_object, std::vector<WorldRecord>& a_out)
		{
			if (!a_object)
				return;
			a_out.push_back({ a_object, -1, a_object->world });
			if (const auto* tree = netimmerse_cast<const RE::BSFlattenedBoneTree*>(a_object)) {
				const auto& data = tree->GetRuntimeData();
				for (std::uint32_t i = 0; data.boneEntries && i < data.numBones; ++i)
					a_out.push_back({ a_object, static_cast<std::int32_t>(i), data.boneEntries[i].world });
			}
			if (const auto* node = const_cast<RE::NiAVObject*>(a_object)->AsNode())
				for (const auto& child : node->GetChildren())
					Walk(child.get(), a_out);
		}

		std::byte* EntryBytes(const RE::NiAVObject* a_tree, std::int32_t a_entry)
		{
			const auto* tree = static_cast<const RE::BSFlattenedBoneTree*>(a_tree);
			return reinterpret_cast<std::byte*>(&tree->GetRuntimeData().boneEntries[a_entry]);
		}

		RE::NiTransform& WorldOf(const WorldRecord& a_record)
		{
			if (a_record.entry < 0)
				return const_cast<RE::NiAVObject*>(a_record.object)->world;
			return reinterpret_cast<RE::BSFlattenedBoneTree::BoneEntry*>(EntryBytes(a_record.object, a_record.entry))->world;
		}

		// Whether a pose-write record still names a live object of a_sorted (a sorted walk of the actor's subtree).
		bool Live(const LocalRecord& a_record, const std::vector<const RE::NiAVObject*>& a_sorted)
		{
			if (!std::binary_search(a_sorted.begin(), a_sorted.end(), a_record.object))
				return false;
			if (a_record.entry < 0)
				return a_record.target == reinterpret_cast<const std::byte*>(a_record.object) + offsetof(RE::NiAVObject, local);
			const auto& data = static_cast<const RE::BSFlattenedBoneTree*>(a_record.object)->GetRuntimeData();
			if (!data.boneEntries || static_cast<std::uint32_t>(a_record.entry) >= data.numBones)
				return false;
			const auto& entry = data.boneEntries[a_record.entry];
			const auto* bytes = entry.node ? reinterpret_cast<const std::byte*>(entry.node) + offsetof(RE::NiAVObject, local) : reinterpret_cast<const std::byte*>(&entry);
			return bytes == a_record.target;
		}

		void SortedObjects(const std::vector<WorldRecord>& a_walk, std::vector<const RE::NiAVObject*>& a_out)
		{
			a_out.clear();
			for (const auto& record : a_walk)
				if (record.entry < 0)
					a_out.push_back(record.object);
			// A flattened tree entry's node is a pose-write object too.
			for (const auto& record : a_walk)
				if (record.entry >= 0)
					if (const auto* node = static_cast<const RE::BSFlattenedBoneTree*>(record.object)->GetRuntimeData().boneEntries[record.entry].node)
						a_out.push_back(node);
			std::sort(a_out.begin(), a_out.end());
			a_out.erase(std::unique(a_out.begin(), a_out.end()), a_out.end());
		}

		/** Redirect: the back locals into the live skeleton. Caller holds the back's lock. */
		void Apply(ActorBack& a_back, const RE::Actor* a_actor, const std::vector<const RE::NiAVObject*>& a_sorted, std::atomic<std::uint64_t>& a_count)
		{
			for (auto& record : a_back.locals) {
				if (!Live(record, a_sorted)) {
					appliedUnseen.fetch_add(1, std::memory_order_relaxed);
					continue;
				}
				// The bytes left behind must still be there. Anything else is another writer's after the pose write (a 3D load or attach
				// resetting the node), and today the later write wins, so it is kept and the back's value dropped.
				if (std::memcmp(record.target, record.left.data(), kLocalBytes) != 0) {
					foreignLocal.fetch_add(1, std::memory_order_relaxed);
					Note("foreign local write", a_actor, record.entry < 0 ? record.object : static_cast<const RE::BSFlattenedBoneTree*>(record.object)->GetRuntimeData().boneEntries[record.entry].node, record.entry);
					std::memcpy(record.value.data(), record.target, kLocalBytes);
					continue;
				}
				std::memcpy(record.target, record.value.data(), kLocalBytes);
				a_count.fetch_add(1, std::memory_order_relaxed);
			}
			a_back.pending = false;
		}

		thread_local std::vector<std::byte*> t_targets;
		thread_local std::vector<const RE::NiAVObject*> t_objects;
		thread_local std::vector<std::int32_t> t_entries;
		thread_local std::vector<std::array<std::byte, kLocalBytes>> t_before;
		thread_local std::vector<WorldRecord> t_walk;
		thread_local std::vector<const RE::NiAVObject*> t_sorted;

		struct BoneArray
		{
			struct Entry
			{
				RE::NiAVObject* object;
				std::int32_t index;
				std::int32_t pad;
			};
			Entry* data;
			std::uint64_t capacity;
			std::int32_t count;
		};

		/** The pose write into bone locals (SE 62933 / AE 63856): (pose, the graph's bone array at +0x160, bone count). */
		struct PoseWrite
		{
			static void thunk(const void* a_pose, BoneArray* a_bones, std::int32_t a_count)
			{
				const auto count = (a_count < 0 || a_count > a_bones->count) ? a_bones->count : a_count;
				const RE::Actor* actor = nullptr;
				for (std::int32_t i = 0; i < count && !actor; ++i)
					if (a_bones->data[i].object)
						actor = NpcOf(a_bones->data[i].object);
				if (!actor) {
					func(a_pose, a_bones, a_count);
					return;
				}
				const auto start = Now();
				// The bytes the engine writes, found as it finds them.
				t_targets.clear();
				t_objects.clear();
				t_entries.clear();
				for (std::int32_t i = 0; i < count; ++i) {
					auto* object = a_bones->data[i].object;
					if (!object)
						continue;
					const auto index = a_bones->data[i].index;
					if (index < 0) {
						t_targets.push_back(reinterpret_cast<std::byte*>(object) + offsetof(RE::NiAVObject, local));
						t_objects.push_back(object);
						t_entries.push_back(-1);
						continue;
					}
					auto* entry = reinterpret_cast<RE::BSFlattenedBoneTree::BoneEntry*>(EntryBytes(object, index));
					t_targets.push_back(entry->node ? reinterpret_cast<std::byte*>(entry->node) + offsetof(RE::NiAVObject, local) : reinterpret_cast<std::byte*>(entry));
					t_objects.push_back(object);
					t_entries.push_back(index);
				}
				const bool redirect = GetMode() == Mode::Redirect;
				if (redirect) {
					t_before.resize(t_targets.size());
					for (std::size_t i = 0; i < t_targets.size(); ++i)
						std::memcpy(t_before[i].data(), t_targets[i], kLocalBytes);
				}
				func(a_pose, a_bones, a_count);
				auto& back = BackOf(actor);
				{
					std::scoped_lock guard(back.lock);
					Freshen(back);
					for (std::size_t i = 0; i < t_targets.size(); ++i) {
						auto [it, inserted] = back.localSlot.try_emplace(t_targets[i], static_cast<std::uint32_t>(back.locals.size()));
						if (inserted)
							back.locals.emplace_back();
						auto& record = back.locals[it->second];
						record.target = t_targets[i];
						record.object = t_objects[i];
						record.entry = t_entries[i];
						std::memcpy(record.value.data(), t_targets[i], kLocalBytes);
						if (redirect) {
							// A target written twice keeps the bytes from before the first write.
							if (inserted || !back.pending)
								record.left = t_before[i];
						}
					}
					if (redirect) {
						// Put the live bytes back, last write first, so a repeated target ends with its first value.
						for (std::size_t i = t_targets.size(); i-- > 0;)
							std::memcpy(t_targets[i], t_before[i].data(), kLocalBytes);
						back.pending = true;
					}
				}
				Add(&Totals::poseWrites, 1);
				Add(&Totals::poseWriteBytes, t_targets.size() * kLocalBytes);
				Add(&Totals::poseWriteNs, Now() - start);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::int32_t* g_passCounter = nullptr;

		// The pass's own test (SE 36951 / AE 37976): it updates the 3D only while Non render-safe AI's counter is raised or a save loads;
		// otherwise it only flags the actor for that job.
		bool PassRuns()
		{
			if (*g_passCounter != 0)
				return true;
			const auto* saveLoad = RE::BGSSaveLoadGame::GetSingleton();
			return saveLoad && ((*reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(saveLoad) + 0x340) >> 1) & 1);
		}

		/** The per-actor world pass (SE 36951 / AE 37976). */
		struct WorldPass
		{
			static void thunk(RE::Actor* a_actor)
			{
				if (!a_actor || a_actor->IsPlayerRef() || !PassRuns()) {
					func(a_actor);
					return;
				}
				auto start = Now();
				auto& back = BackOf(a_actor);
				// Not held across the pass: the lock is the back copy's, never the engine's.
				{
					std::scoped_lock guard(back.lock);
					Freshen(back);
					if (GetMode() == Mode::Redirect && back.pending) {
						t_walk.clear();
						Walk(a_actor->Get3D2(), t_walk);
						SortedObjects(t_walk, t_sorted);
						Apply(back, a_actor, t_sorted, appliedAtPass);
					}
				}
				auto spent = Now() - start;
				const auto engine = Now();
				func(a_actor);
				start = Now();
				Add(&Totals::passEngineNs, start - engine);
				std::scoped_lock guard(back.lock);
				Freshen(back);
				back.root = a_actor->Get3D2();
				back.worlds.clear();
				Walk(back.root, back.worlds);
				back.passed = true;
				spent += Now() - start;
				Add(&Totals::passes, 1);
				Add(&Totals::passObjects, back.worlds.size());
				Add(&Totals::passNs, spent);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The probe (Q10): keyframed bodies against their bones.
		struct Probe
		{
			std::atomic<std::uint64_t> blendObjects{ 0 }, keyframed{ 0 }, dynamic{ 0 }, blendOne{ 0 }, blendZero{ 0 }, blendBetween{ 0 }, moving{ 0 }, nearerPrevious{ 0 },
				nearerCurrent{ 0 }, targetNearer{ 0 };
			std::atomic<std::uint64_t> sumNowMilli{ 0 }, sumPrevMilli{ 0 }, sumTargetMilli{ 0 };
		} probe;
		float* g_havokDelta = nullptr;

		float Distance(const float (&a)[3], const RE::NiPoint3& b)
		{
			const float x = a[0] - b.x, y = a[1] - b.y, z = a[2] - b.z;
			return std::sqrt(x * x + y * y + z * z);
		}

		void ProbeObject(const RE::NiAVObject& a_object)
		{
			const auto* collision = a_object.collisionObject.get();
			if (!collision || *reinterpret_cast<const std::uintptr_t*>(collision) != RE::VTABLE_bhkBlendCollisionObject[0].address())
				return;
			const auto* bytes = reinterpret_cast<const std::byte*>(collision);
			auto* body = *reinterpret_cast<RE::bhkRigidBody* const*>(bytes + 0x20);
			const float blend = *reinterpret_cast<const float*>(bytes + 0x28);
			if (!body)
				return;
			const auto* hkp = *reinterpret_cast<const std::byte* const*>(reinterpret_cast<const std::byte*>(body) + 0x10);
			if (!hkp)
				return;
			probe.blendObjects.fetch_add(1, std::memory_order_relaxed);
			(blend >= 1.0f ? probe.blendOne : blend <= 0.0f ? probe.blendZero : probe.blendBetween).fetch_add(1, std::memory_order_relaxed);
			const auto motion = *reinterpret_cast<const std::uint8_t*>(hkp + 0x160);
			if (motion != 4) {
				probe.dynamic.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			probe.keyframed.fetch_add(1, std::memory_order_relaxed);
			const auto& now = a_object.world.translate;
			const auto& prev = a_object.previousWorld.translate;
			const float dx = now.x - prev.x, dy = now.y - prev.y, dz = now.z - prev.z;
			if (dx * dx + dy * dy + dz * dz < 0.01f)
				return;  // the bone did not move this update: the test cannot tell the two apart
			probe.moving.fetch_add(1, std::memory_order_relaxed);
			RE::hkVector4 position;
			body->GetPosition(position);
			const float inv = RE::bhkWorld::GetWorldScaleInverse();
			float p[4];
			_mm_storeu_ps(p, position.quad);
			const float game[3]{ p[0] * inv, p[1] * inv, p[2] * inv };
			float v[4];
			_mm_storeu_ps(v, _mm_loadu_ps(reinterpret_cast<const float*>(hkp + 0x230)));
			const float dt = g_havokDelta ? *g_havokDelta : 0.0f;
			const float target[3]{ game[0] + v[0] * dt * inv, game[1] + v[1] * dt * inv, game[2] + v[2] * dt * inv };
			const float dNow = Distance(game, now), dPrev = Distance(game, prev), dTarget = Distance(target, now);
			(dPrev < dNow ? probe.nearerPrevious : probe.nearerCurrent).fetch_add(1, std::memory_order_relaxed);
			if (dTarget < dNow)
				probe.targetNearer.fetch_add(1, std::memory_order_relaxed);
			probe.sumNowMilli.fetch_add(static_cast<std::uint64_t>(dNow * 1000.0f), std::memory_order_relaxed);
			probe.sumPrevMilli.fetch_add(static_cast<std::uint64_t>(dPrev * 1000.0f), std::memory_order_relaxed);
			probe.sumTargetMilli.fetch_add(static_cast<std::uint64_t>(dTarget * 1000.0f), std::memory_order_relaxed);
		}

		std::string ProbeLine()
		{
			const auto get = [](const std::atomic<std::uint64_t>& a) { return a.load(std::memory_order_relaxed); };
			const auto moving = get(probe.moving);
			const auto mean = [&](const std::atomic<std::uint64_t>& a) { return moving ? static_cast<double>(get(a)) / 1000.0 / static_cast<double>(moving) : 0.0; };
			return fmt::format(
				"[PoseBack] probe: blend collision objects {} (blend 1: {}, 0: {}, between: {}); keyframed bodies {}, other motion {}; moving keyframed bones {}: body nearer last update's bone world {}, nearer this update's {}; "
				"mean distance to this update's world {:.3f}, to last update's {:.3f}, body plus velocity x step to this update's {:.3f} (nearer than the body: {})",
				get(probe.blendObjects), get(probe.blendOne), get(probe.blendZero), get(probe.blendBetween), get(probe.keyframed), get(probe.dynamic), moving, get(probe.nearerPrevious),
				get(probe.nearerCurrent), mean(probe.sumNowMilli), mean(probe.sumPrevMilli), mean(probe.sumTargetMilli), get(probe.targetNearer));
		}

		// CBPC's bones (its CBPCMasterConfig.txt): a pose-write target among them would overwrite CBPC's locals.
		std::atomic<std::uint64_t> cbpcBoneLocals{ 0 };
		void NoteCbpcBone(const LocalRecord& a_record)
		{
			const RE::NiAVObject* node = a_record.entry < 0 ? a_record.object : static_cast<const RE::BSFlattenedBoneTree*>(a_record.object)->GetRuntimeData().boneEntries[a_record.entry].node;
			const char* name = node ? node->name.c_str() : nullptr;
			if (!name)
				return;
			const std::string_view view(name);
			for (const std::string_view prefix : { "NPC L Breast", "NPC R Breast", "NPC L Butt", "NPC R Butt", "HDT Belly" })
				if (view.starts_with(prefix)) {
					cbpcBoneLocals.fetch_add(1, std::memory_order_relaxed);
					return;
				}
		}

		// The readers' probe: game-logic readers of NPC bone worlds, by thread and by which pose they read.
		DWORD g_mainThread = 0;
		struct ReaderCounts
		{
			std::atomic<std::uint64_t> mainCurrent{ 0 }, mainPrevious{ 0 }, otherCurrent{ 0 }, otherPrevious{ 0 }, untracked{ 0 };
		};
		std::array<ReaderCounts, 2> readers;
		constexpr std::array<const char*, 2> kReaderNames{ "CalculateLOSLocation (SE 36755 / AE 37771)", "GetLookingAtLocation (SE 36597 / AE 37605)" };
		constexpr std::size_t kSites = 64;
		std::array<std::atomic<std::uintptr_t>, kSites> siteKeys{};
		std::array<std::atomic<std::uint64_t>, kSites> siteCounts{};

		void NoteSite(std::uintptr_t a_key)
		{
			for (std::size_t i = (a_key >> 2) % kSites, n = 0; n < kSites; ++n, i = (i + 1) % kSites) {
				auto seen = siteKeys[i].load(std::memory_order_relaxed);
				if (seen == 0 && siteKeys[i].compare_exchange_strong(seen, a_key, std::memory_order_relaxed))
					seen = a_key;
				if (seen == a_key) {
					siteCounts[i].fetch_add(1, std::memory_order_relaxed);
					return;
				}
			}
		}

		// A caller outside the game's image (a plugin): its module, logged once.
		void NoteModule(std::uintptr_t a_return)
		{
			static const auto [imageBase, imageEnd] = [] {
				const auto base = REL::Module::get().base();
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
				return std::pair{ base, base + nt->OptionalHeader.SizeOfImage };
			}();
			if (a_return >= imageBase && a_return < imageEnd)
				return;
			HMODULE module = nullptr;
			if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_return), &module) || !module ||
				reinterpret_cast<std::uintptr_t>(module) == REL::Module::get().base())
				return;
			static std::mutex lock;
			static std::vector<HMODULE> seen;
			std::scoped_lock guard(lock);
			if (std::ranges::find(seen, module) != seen.end())
				return;
			seen.push_back(module);
			wchar_t path[MAX_PATH]{};
			::GetModuleFileNameW(module, path, MAX_PATH);
			logger::info("[PoseBack] a bone reader is called from {} (+{:#x})", stl::utf16_to_utf8(path).value_or("?"), a_return - reinterpret_cast<std::uintptr_t>(module));
		}

		// Whether a_actor's world pass of this update has run: the reader sees this update's pose, else the last one's.
		void NoteRead(std::size_t a_reader, const RE::Actor* a_actor, std::uintptr_t a_return)
		{
			if (!a_actor || a_actor->IsPlayerRef())
				return;
			auto& c = readers[a_reader];
			const bool main = ::GetCurrentThreadId() == g_mainThread;
			NoteModule(a_return);
			NoteSite((a_return - REL::Module::get().base()) | (static_cast<std::uintptr_t>(a_reader) << 56) | (static_cast<std::uintptr_t>(main) << 60));
			auto& shard = ShardOf(a_actor);
			ActorBack* back = nullptr;
			{
				std::scoped_lock guard(shard.lock);
				if (const auto it = shard.actors.find(a_actor); it != shard.actors.end())
					back = it->second.get();
			}
			if (!back) {
				c.untracked.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			bool current;
			{
				std::scoped_lock guard(back->lock);
				current = back->update == g_update.load(std::memory_order_relaxed) && back->passed;
			}
			(main ? (current ? c.mainCurrent : c.mainPrevious) : (current ? c.otherCurrent : c.otherPrevious)).fetch_add(1, std::memory_order_relaxed);
		}

		/** Actor::CalculateLOSLocation (SE 36755 / AE 37771): (actor, the point out, which location). */
		struct LosLocation
		{
			static RE::NiPoint3* thunk(RE::Actor* a_actor, RE::NiPoint3* a_out, std::uint32_t a_location)
			{
				auto* result = func(a_actor, a_out, a_location);
				NoteRead(0, a_actor, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** Actor::GetLookingAtLocation (SE 36597 / AE 37605): (actor, the point out). */
		struct LookingAt
		{
			static RE::NiPoint3* thunk(RE::Actor* a_actor, RE::NiPoint3* a_out)
			{
				auto* result = func(a_actor, a_out);
				NoteRead(1, a_actor, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::string ReaderLines()
		{
			const auto get = [](const std::atomic<std::uint64_t>& a) { return a.load(std::memory_order_relaxed); };
			std::string out;
			for (std::size_t r = 0; r < readers.size(); ++r) {
				const auto& c = readers[r];
				out += fmt::format("\n[PoseBack] reader {}: main thread {} (this update's pose {}, the last update's {}), other threads {} (this update's {}, the last's {}), actor not tracked {}",
					kReaderNames[r], get(c.mainCurrent) + get(c.mainPrevious), get(c.mainCurrent), get(c.mainPrevious), get(c.otherCurrent) + get(c.otherPrevious), get(c.otherCurrent),
					get(c.otherPrevious), get(c.untracked));
			}
			std::vector<std::pair<std::uint64_t, std::uintptr_t>> sites;
			for (std::size_t i = 0; i < kSites; ++i)
				if (const auto key = siteKeys[i].load(std::memory_order_relaxed))
					sites.emplace_back(siteCounts[i].load(std::memory_order_relaxed), key);
			std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			out += "\n[PoseBack] reader call sites (reader, thread, return address as image offset):";
			for (std::size_t i = 0; i < std::min<std::size_t>(sites.size(), 16); ++i) {
				const auto key = sites[i].second;
				out += fmt::format(" {} {} +{:#x} x{};", (key >> 56) & 1 ? "looking-at" : "los", (key >> 60) & 1 ? "main" : "job", key & ((std::uintptr_t(1) << 56) - 1), sites[i].first);
			}
			return out;
		}

		void SyncActor(const RE::Actor* a_actor, ActorBack& a_back)
		{
			const auto t0 = Now();
			std::scoped_lock guard(a_back.lock);
			if (a_back.update != g_update.load(std::memory_order_relaxed))
				return;
			Add(&Totals::syncActors, 1);
			auto* root = a_actor->Get3D2();
			t_walk.clear();
			Walk(root, t_walk);
			SortedObjects(t_walk, t_sorted);
			const auto t1 = Now();
			Add(&Totals::validateNs, t1 - t0);
			if (GetMode() == Mode::Redirect && a_back.pending)
				Apply(a_back, a_actor, t_sorted, appliedAtSync);
			if (!a_back.passed)
				noPass.fetch_add(1, std::memory_order_relaxed);
			else if (root != a_back.root)
				rootChanged.fetch_add(1, std::memory_order_relaxed);
			else if (t_walk.size() != a_back.worlds.size() ||
					 !std::equal(t_walk.begin(), t_walk.end(), a_back.worlds.begin(), [](const WorldRecord& a, const WorldRecord& b) { return a.object == b.object && a.entry == b.entry; }))
				structureChanged.fetch_add(1, std::memory_order_relaxed);
			else {
				// Back to front: a match copies the same bytes; a mismatch is a write after the pass, left as it is.
				for (std::size_t i = 0; i < t_walk.size(); ++i) {
					auto& live = WorldOf(t_walk[i]);
					if (std::memcmp(&live, &a_back.worlds[i].world, sizeof(RE::NiTransform)) == 0) {
						std::memcpy(&live, &a_back.worlds[i].world, sizeof(RE::NiTransform));
						worldMatch.fetch_add(1, std::memory_order_relaxed);
					} else {
						worldMismatch.fetch_add(1, std::memory_order_relaxed);
						Note("world written after the pass", a_actor, t_walk[i].object, t_walk[i].entry);
					}
				}
				Add(&Totals::syncNodes, t_walk.size());
			}
			const auto t2 = Now();
			for (const auto& record : a_back.locals) {
				if (!Live(record, t_sorted)) {
					localUnseen.fetch_add(1, std::memory_order_relaxed);
					continue;
				}
				if (Probing())
					NoteCbpcBone(record);
				if (std::memcmp(record.target, record.value.data(), kLocalBytes) == 0) {
					std::memcpy(record.target, record.value.data(), kLocalBytes);
					localMatch.fetch_add(1, std::memory_order_relaxed);
				} else {
					localMismatch.fetch_add(1, std::memory_order_relaxed);
					Note("local written after the pose write", a_actor, record.entry < 0 ? record.object : static_cast<const RE::BSFlattenedBoneTree*>(record.object)->GetRuntimeData().boneEntries[record.entry].node,
						record.entry);
				}
			}
			Add(&Totals::syncLocals, a_back.locals.size());
			const auto t3 = Now();
			Add(&Totals::localsNs, t3 - t2);
			Add(&Totals::copyNs, t3 - t1);
			if (Probing())
				for (const auto& record : t_walk)
					if (record.entry < 0)
						ProbeObject(*record.object);
		}

		std::string WindowLine()
		{
			const auto get = [](const std::atomic<std::uint64_t>& a) { return a.load(std::memory_order_relaxed); };
			const auto updates = (std::max<std::uint64_t>)(windowUpdates.load(), 1);
			const auto actors = (std::max<std::uint64_t>)(get(window.syncActors), 1);
			const auto writes = (std::max<std::uint64_t>)(get(window.poseWrites), 1);
			const auto passes = (std::max<std::uint64_t>)(get(window.passes), 1);
			return fmt::format(
				"[PoseBack] window: {} updates, {:.1f} actors synced an update, {:.0f} objects and {:.0f} locals an actor; pose write capture {:.2f} us a write ({:.0f} bytes), pass capture {:.2f} us a pass, the pass itself {:.2f} us; "
				"sync {:.1f} us an update (max {:.1f}): validate {:.2f} us an actor, compare and copy {:.2f} us an actor (of it locals {:.2f})",
				windowUpdates.load(), static_cast<double>(get(window.syncActors)) / updates, static_cast<double>(get(window.syncNodes)) / actors,
				static_cast<double>(get(window.syncLocals)) / actors, get(window.poseWriteNs) / 1000.0 / writes, static_cast<double>(get(window.poseWriteBytes)) / writes,
				get(window.passNs) / 1000.0 / passes, get(window.passEngineNs) / 1000.0 / passes, get(window.syncNs) / 1000.0 / updates, get(window.syncMaxNs) / 1000.0, get(window.validateNs) / 1000.0 / actors,
				get(window.copyNs) / 1000.0 / actors, get(window.localsNs) / 1000.0 / actors);
		}

		void ResetWindow()
		{
			for (std::atomic<std::uint64_t> Totals::* field : { &Totals::poseWrites, &Totals::poseWriteBytes, &Totals::poseWriteNs, &Totals::passes, &Totals::passObjects, &Totals::passNs, &Totals::passEngineNs, &Totals::syncs,
					 &Totals::syncActors, &Totals::syncNodes, &Totals::syncLocals, &Totals::validateNs, &Totals::copyNs, &Totals::localsNs, &Totals::syncNs, &Totals::syncMaxNs })
				(window.*field).store(0, std::memory_order_relaxed);
			windowUpdates.store(0);
		}

		constexpr std::uint64_t kLineUpdates = 300;
		constexpr std::uint64_t kPruneAge = 600;

		/** The sync point: the main thread, after the frame-job wait. */
		void Sync()
		{
			const auto start = Now();
			if (auto* lists = RE::ProcessLists::GetSingleton()) {
				for (const auto& handle : lists->highActorHandles) {
					const auto actor = handle.get();
					if (!actor || actor->IsPlayerRef())
						continue;
					auto& shard = ShardOf(actor.get());
					ActorBack* back = nullptr;
					{
						std::scoped_lock guard(shard.lock);
						if (const auto it = shard.actors.find(actor.get()); it != shard.actors.end())
							back = it->second.get();
					}
					if (back)
						SyncActor(actor.get(), *back);
				}
			}
			const auto now = g_update.fetch_add(1, std::memory_order_relaxed) + 1;
			// Backs of actors that left the high list. Their keys are never read through.
			if (now % kPruneAge == 0)
				for (auto& shard : shards) {
					std::scoped_lock guard(shard.lock);
					std::erase_if(shard.actors, [&](const auto& a_pair) {
						std::scoped_lock inner(a_pair.second->lock);
						if (a_pair.second->pending)
							unknownOwner.fetch_add(1, std::memory_order_relaxed);
						return a_pair.second->update + kPruneAge < now;
					});
				}
			const auto ns = Now() - start;
			Add(&Totals::syncs, 1);
			Add(&Totals::syncNs, ns);
			for (auto* max : { &total.syncMaxNs, &window.syncMaxNs })
				for (auto seen = max->load(std::memory_order_relaxed); ns > seen && !max->compare_exchange_weak(seen, ns, std::memory_order_relaxed);) {}
			if (windowUpdates.fetch_add(1) + 1 >= kLineUpdates) {
				logger::info("{}", WindowLine());
				ResetWindow();
			}
		}
	}

	bool On()
	{
		return GetMode() != Mode::Off;
	}

	void Install()
	{
		if (!On() || REL::Module::IsVR())
			return;
		g_passCounter = reinterpret_cast<std::int32_t*>(REL::RelocationID(517635, 404167).address());
		g_havokDelta = reinterpret_cast<float*>(REL::RelocationID(512261, 389089).address());
		stl::detour_thunk<PoseWrite>(REL::RelocationID(62933, 63856));
		stl::detour_thunk<WorldPass>(REL::RelocationID(36951, 37976));
		if (!PoseWrite::func.address() || !WorldPass::func.address())
			SKSE::stl::report_and_fail("pose back: the pose write or the world pass could not be hooked");
		if (Probing()) {
			g_mainThread = ::GetCurrentThreadId();
			stl::detour_thunk<LosLocation>(REL::RelocationID(36755, 37771));
			stl::detour_thunk<LookingAt>(REL::RelocationID(36597, 37605));
		}
		if (!RenderGraph::Engine::MainTick::AddIdle("pose back sync", Sync))
			SKSE::stl::report_and_fail("pose back: the frame-job wait is not hooked");
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLines()); });
		logger::info("[PoseBack] on ({}), probe {}: the pose write (SE 62933 / AE 63856) and the world pass (SE 36951 / AE 37976) keep a back copy per NPC; the sync point compares and copies it after the frame-job wait",
			GetMode() == Mode::Redirect ? "redirect" : "capture", Probing());
	}

	std::string StatsLines()
	{
		if (!On())
			return {};
		const auto get = [](const std::atomic<std::uint64_t>& a) { return a.load(std::memory_order_relaxed); };
		const auto syncs = (std::max<std::uint64_t>)(get(total.syncs), 1);
		const auto actors = (std::max<std::uint64_t>)(get(total.syncActors), 1);
		auto out = fmt::format(
			"[PoseBack] totals: {} syncs, {} actor syncs, {} pose writes, {} passes; worlds match {} mismatch {}; locals match {} mismatch {} not in the live tree {}; root changed {}, "
			"structure changed {}, no pass {}; redirect: applied at the pass {}, at the sync {}, not in the live tree {}, foreign local writes {}, pruned pending {}; "
			"sync {:.1f} us an update (max {:.1f}), validate {:.2f} and compare and copy {:.2f} us an actor (locals {:.2f}); pose write capture {:.2f} us, pass capture {:.2f} us",
			get(total.syncs), get(total.syncActors), get(total.poseWrites), get(total.passes), get(worldMatch), get(worldMismatch), get(localMatch), get(localMismatch), get(localUnseen),
			get(rootChanged), get(structureChanged), get(noPass), get(appliedAtPass), get(appliedAtSync), get(appliedUnseen), get(foreignLocal), get(unknownOwner),
			get(total.syncNs) / 1000.0 / syncs, get(total.syncMaxNs) / 1000.0, get(total.validateNs) / 1000.0 / actors, get(total.copyNs) / 1000.0 / actors, get(total.localsNs) / 1000.0 / actors,
			get(total.poseWriteNs) / 1000.0 / (std::max<std::uint64_t>)(get(total.poseWrites), 1), get(total.passNs) / 1000.0 / (std::max<std::uint64_t>)(get(total.passes), 1));
		if (Probing())
			out += "\n" + ProbeLine() + fmt::format("; pose-write targets on CBPC's bones {}", cbpcBoneLocals.load(std::memory_order_relaxed)) + ReaderLines();
		std::scoped_lock guard(namesLock);
		if (!names.empty()) {
			std::vector<std::pair<std::uint64_t, std::string_view>> top;
			for (const auto& [name, count] : names)
				top.emplace_back(count, name);
			std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			out += fmt::format("\n[PoseBack] names ({}):", names.size());
			for (std::size_t i = 0; i < std::min<std::size_t>(top.size(), 12); ++i)
				out += fmt::format(" {} x{};", top[i].second, top[i].first);
		}
		return out;
	}
}
