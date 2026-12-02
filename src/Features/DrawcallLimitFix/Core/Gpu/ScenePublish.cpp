// The simulation publication's scene family: the placement rows' other half, read at the lane's seal. See ScenePublish.h and
// docs/development/plans/snapscene.md.

#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Globals.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Async/Lanes.h"
#include "Simulation/Publication.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <mutex>

namespace DCLF::ScenePublish
{
	namespace
	{
		using Simulation::Publication::Family;

		Sampler g_sampler = nullptr;
		// The newest kept set the sampling job handed over. Never destroyed: nothing may release engine objects at the process's end.
		std::atomic<std::shared_ptr<const Kept>>& KeptSlot()
		{
			static auto* slot = new std::atomic<std::shared_ptr<const Kept>>();
			return *slot;
		}
		// Main thread: the last table made. Never destroyed, as above.
		std::shared_ptr<const SceneTable>& Current()
		{
			static auto* table = new std::shared_ptr<const SceneTable>();
			return *table;
		}
		std::uint64_t g_version = 0;

		// The row from sunEntry on: the sun entry, the fade node and the forward sort.
		constexpr std::size_t kSun = 0, kFade = 4, kSort = 8;

		enum Field : std::size_t
		{
			kSunBound,    // the sun entry: the listed root's bound
			kFadeCentre,  // the fade node's centre
			kFadeBits,    // the fade node's LOD bits and hold (w)
			kSortCentre,  // the forward sort's node centre
			kSortKey,     // the forward sort's ordinal (w)
			kLayerFade,   // the layer property's fade node
			kFields
		};
		constexpr std::array<const char*, kFields> kFieldNames{ "sun-entry", "fade-centre", "fade-bits", "sort-centre", "sort-key", "layer-fade" };

		struct Counters
		{
			std::atomic<std::uint64_t> keptSets{ 0 }, entries{ 0 }, duplicates{ 0 }, keptNs{ 0 }, keptMaxNs{ 0 };
			std::atomic<std::uint64_t> seals{ 0 }, sealNs{ 0 }, sealSampleNs{ 0 }, sealMaxNs{ 0 }, tablesMade{ 0 }, changed{ 0 };
			std::atomic<std::uint64_t> mainEntries{ 0 }, takes{ 0 }, takeNs{ 0 }, mainTables{ 0 }, mainChanged{ 0 };
			std::atomic<std::uint64_t> fadeNotes{ 0 }, fadeNotesOff{ 0 }, fadeRead{ 0 };  // fade events (off the main thread), entries read for them
			std::atomic<std::uint64_t> readRecord{ 0 }, readLive{ 0 };
			// Observe, by site and pass kind (lane pass, main-only pass).
			std::array<std::array<std::atomic<std::uint64_t>, 2>, 2> checked{}, noRecord{}, mismatched{};
			std::array<std::array<std::atomic<std::uint64_t>, 2>, kFields> fields{};
		} g_stats;

		enum LightField : std::size_t
		{
			kLightPosition,
			kLightRadius,
			kLightFade,
			kLightDiffuse,
			kLightDimmer,
			kLightHidden,
			kLightFields
		};
		constexpr std::array<const char*, kLightFields> kLightFieldNames{ "position", "radius", "fade", "diffuse", "lod-dimmer", "hidden" };
		enum LightOwner : std::size_t
		{
			kOwnerPlayer,
			kOwnerActor,
			kOwnerReference,
			kOwnerNone,
			kLightOwners
		};
		constexpr std::array<const char*, kLightOwners> kLightOwnerNames{ "player", "actor", "reference", "none" };
		struct LightStats
		{
			std::array<std::atomic<std::uint64_t>, kLightOwners> checked{}, noRecord{}, mismatched{};
			std::array<std::atomic<std::uint64_t>, kLightFields> fields{};
			std::atomic<std::uint64_t> sealed{ 0 };  // lights in the last sealed table
			std::atomic<std::uint64_t> readRecord{ 0 }, readMain{ 0 }, readNoRecord{ 0 };  // read mode: by where the values came from
		} g_lights;

		// Fade nodes whose fade changed since the last seal. Any thread pushes; the main thread takes them.
		std::mutex g_fadeLock;
		std::vector<const void*> g_fades;
		// Observe: the fade nodes noted since the last take, with the noting thread, so a fade field that differs from the step can be told
		// apart: a hooked writer after the take, or no event at all.
		ankerl::unordered_dense::map<const void*, std::uint32_t> g_notedSinceTake;
		// Observe: fade nodes a lane pass saw differ with no event yet, until their next event names its thread (at most 64 named).
		ankerl::unordered_dense::map<const void*, std::chrono::steady_clock::time_point> g_awaitingNote;
		std::uint32_t g_awaitNamed = 0;

		// Structural edits since the last seal: the edited child and the references above its parent. Any thread pushes; the seal takes them.
		std::mutex g_structureLock;
		std::vector<const void*> g_edited;

		/** @brief The kept set's entries' walks (EntryStructure), by entry. Main thread, and the seal's parallel reads one entry each. */
		struct Structures
		{
			std::shared_ptr<const Kept> kept;
			std::vector<EntryStructure> entries;
		};
		Structures& KeptStructures()
		{
			static auto* structures = new Structures();
			return *structures;
		}

		struct StructureStats
		{
			std::atomic<std::uint64_t> edits{ 0 }, walks{ 0 }, kept{ 0 }, unanchored{ 0 }, staleChecked{ 0 }, stale{ 0 };
			std::atomic<std::uint64_t> fadeLateHooked{ 0 }, fadeNoEvent{ 0 };
			std::atomic<std::uint64_t> groupEditsMain{ 0 }, groupEditsOther{ 0 };
		} g_structure;

		std::mutex g_examplesLock;
		std::uint32_t g_examples = 0, g_staleExamples = 0;
		constexpr std::uint32_t kMaxExamples = 40;

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			auto at = a_max.load(std::memory_order_relaxed);
			while (at < a_value && !a_max.compare_exchange_weak(at, a_value, std::memory_order_relaxed)) {}
		}

		bool Differs(const float* a_a, const float* a_b, std::size_t a_count)
		{
			return std::memcmp(a_a, a_b, a_count * sizeof(float)) != 0;
		}

		const char* NameOf(const RE::NiAVObject* a_object)
		{
			return a_object && a_object->name.c_str() ? a_object->name.c_str() : "";
		}

		/** @brief The reference above a_object, for the examples. */
		std::string OwnerOf(const RE::NiAVObject* a_object)
		{
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (auto* owner = a_object->GetUserData()) {
					const char* name = owner->GetName();
					return fmt::format("{:08X} {}", owner->GetFormID(), name ? name : "");
				}
			return "-";
		}

		LightRecord RecordOf(const RE::BSLight& a_light, const RE::NiLight& a_niLight)
		{
			LightRecord record{};
			const auto& data = const_cast<RE::NiLight&>(a_niLight).GetLightRuntimeData();
			record.position[0] = a_niLight.world.translate.x;
			record.position[1] = a_niLight.world.translate.y;
			record.position[2] = a_niLight.world.translate.z;
			record.radius = data.radius.x;
			record.fade = data.fade;
			record.diffuse[0] = data.diffuse.red;
			record.diffuse[1] = data.diffuse.green;
			record.diffuse[2] = data.diffuse.blue;
			record.lodDimmer = a_light.lodDimmer;
			record.hidden = a_niLight.GetFlags().any(RE::NiAVObject::Flag::kHidden);
			return record;
		}

		/** @brief The shadow scene node's active and shadow lights, now. Main thread, at the seal. */
		std::shared_ptr<const SceneTable::Lights> SealLights()
		{
			auto lights = std::make_shared<SceneTable::Lights>();
			auto* state = globals::game::smState;
			auto* node = state ? state->shadowSceneNode[0] : nullptr;
			if (!node)
				return lights;
			auto& data = node->GetRuntimeData();
			const auto add = [&](const RE::BSLight* a_light) {
				const auto* niLight = a_light ? a_light->light.get() : nullptr;
				if (niLight)
					lights->insert_or_assign(a_light, RecordOf(*a_light, *niLight));
			};
			for (const auto& light : data.activeLights)
				add(light.get());
			for (const auto& light : data.activeShadowLights)
				add(light.get());
			g_lights.sealed.store(lights->size(), std::memory_order_relaxed);
			return lights;
		}

		bool SameLights(const SceneTable::Lights* a_a, const SceneTable::Lights* a_b)
		{
			if (!a_a || !a_b || a_a->size() != a_b->size())
				return false;
			for (const auto& [light, record] : *a_a) {
				const auto it = a_b->find(light);
				if (it == a_b->end() || std::memcmp(&it->second, &record, sizeof(record)) != 0)
					return false;
			}
			return true;
		}

		/**
		* @brief Whether a_object's nearest reference is written on the main thread between seals when the lane is decoupled: the player
		* (Player3D at the main tick) or a projectile (Projectile::Update3D in Main::Update).
		*/
		bool MainOwned(const RE::NiAVObject* a_object)
		{
			static const void* const player = RE::PlayerCharacter::GetSingleton();
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (const auto* owner = a_object->GetUserData()) {
					const auto type = owner->GetFormType();
					return owner == player || (type >= RE::FormType::ProjectileMissile && type <= RE::FormType::ProjectileBarrier);
				}
			return false;
		}

		constexpr std::size_t kRewalkSeals = 32;

		/** @brief The nearest node at or above a_object that has a reference: its structural edits make the entry's walk stale. */
		const void* AnchorOf(const RE::NiAVObject* a_object)
		{
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (a_object->GetUserData())
					return a_object;
			return nullptr;
		}

		/** @brief The kept set's walks for a_kept: those of entries the previous set kept are carried over. Main thread. */
		void FollowKept(const std::shared_ptr<const Kept>& a_kept)
		{
			auto& structures = KeptStructures();
			if (structures.kept == a_kept)
				return;
			std::vector<EntryStructure> entries(a_kept->entries.size());
			if (const auto* previous = structures.kept.get())
				for (std::size_t i = 0; i < entries.size(); ++i) {
					const auto& entry = a_kept->entries[i];
					if (const auto it = previous->at.find(EntryKey{ entry.geometry.get(), entry.listedRoot.get() });
						it != previous->at.end() && it->second < structures.entries.size())
						entries[i] = structures.entries[it->second];
				}
			structures.kept = a_kept;
			structures.entries = std::move(entries);
		}

		/** @brief The structural edits since the last seal, as a set (taken: a_take, else copied). */
		ankerl::unordered_dense::set<const void*> EditedSince(bool a_take)
		{
			std::vector<const void*> edited;
			{
				const std::scoped_lock lock(g_structureLock);
				if (a_take)
					edited.swap(g_edited);
				else
					edited = g_edited;
			}
			return ankerl::unordered_dense::set<const void*>(edited.begin(), edited.end());
		}

		/** @brief Whether an entry's walk is stale after a_edited: its reference or the geometry itself was edited, or it has no reference. */
		bool Stale(const EntryStructure& a_structure, const Entry& a_entry, const ankerl::unordered_dense::set<const void*>& a_edited)
		{
			if (!a_structure.valid)
				return true;
			if (!a_structure.anchor)
				return !a_edited.empty();
			return a_edited.contains(a_structure.anchor) || a_edited.contains(a_entry.geometry.get());
		}

		/** @brief An entry's other half, its walk made first when stale. */
		void SampleEntry(const Entry& a_entry, EntryStructure& a_structure, OtherHalf& a_out)
		{
			if (!a_structure.valid) {
				a_structure.anchor = AnchorOf(a_entry.geometry.get());
				a_structure.mainOwned = MainOwned(a_entry.geometry.get());
				g_structure.walks.fetch_add(1, std::memory_order_relaxed);
			}
			g_sampler(a_entry, a_out, a_structure);
		}

		void AddKeys(const Entry& a_entry, std::vector<const void*>& a_changed)
		{
			a_changed.push_back(a_entry.geometry.get());
			if (a_entry.listedRoot)
				a_changed.push_back(a_entry.listedRoot.get());
		}

		/** @brief At a seal: every kept geometry's other half, read now. The step's writers are done and this is the main thread. */
		std::shared_ptr<const void> Seal()
		{
			auto& current = Current();
			const auto start = std::chrono::steady_clock::now();
			{
				// The seal reads every entry: fades noted before it are in its values.
				const std::scoped_lock lock(g_fadeLock);
				g_fades.clear();
			}
			auto lights = SealLights();
			auto kept = KeptSlot().load(std::memory_order_acquire);
			if (!kept) {
				if (current && SameLights(current->lights.get(), lights.get()))
					return current;
				auto table = current ? std::make_shared<SceneTable>(*current) : std::make_shared<SceneTable>();
				table->lights = std::move(lights);
				table->after = current ? current->version : 0;
				table->version = ++g_version;
				current = std::move(table);
				return current;
			}
			const std::size_t count = kept->entries.size();
			auto values = std::make_shared<std::vector<OtherHalf>>(count);
			const auto* previous = current.get();
			const bool sameSet = previous && previous->kept == kept && previous->values;
			// The entries' walks: kept across seals and sets, made again after a structural edit at their reference.
			FollowKept(kept);
			auto& structures = KeptStructures().entries;
			{
				const auto edited = EditedSince(true);
				std::uint64_t unanchored = 0;
				for (std::size_t i = 0; i < count; ++i) {
					auto& structure = structures[i];
					unanchored += structure.valid && !structure.anchor ? 1 : 0;
					if (Stale(structure, kept->entries[i], edited))
						structure.valid = false;
				}
				g_structure.unanchored.store(unanchored, std::memory_order_relaxed);
				// A slice is walked again at every seal whatever the edits say, so a walk an unseen edit made stale is right again within
				// kRewalkSeals seals.
				static std::size_t cursor = 0;
				const std::size_t slice = count / kRewalkSeals + 1;
				for (std::size_t n = 0; n < slice && count; ++n, cursor = (cursor + 1) % count)
					structures[cursor % count].valid = false;
			}
			const bool check = Simulation::Publication::Observes(Family::Scene);
			RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", count, 128, [&](std::size_t a_begin, std::size_t a_end) {
				std::uint64_t stale = 0;
				for (std::size_t i = a_begin; i < a_end; ++i) {
					const auto& entry = kept->entries[i];
					if (!entry.geometry)
						continue;
					SampleEntry(entry, structures[i], (*values)[i]);
					if (!check)
						continue;
					// Observe: the kept walk against a fresh one.
					EntryStructure fresh;
					OtherHalf value;
					g_sampler(entry, value, fresh);
					if (std::memcmp(&value, &(*values)[i], sizeof(value)) != 0) {
						++stale;
						const auto& kept_ = structures[i];
						std::unique_lock lock(g_examplesLock, std::try_to_lock);
						if (lock && g_staleExamples < 20) {
							++g_staleExamples;
							logger::info("[SimPub] scene observe: a kept walk is stale: '{}' ({}) kept ordered {} fade {} on chain {} index {:X}/{:X} anchor {}; fresh ordered {} fade {} on chain {} "
										 "index {:X}/{:X} anchor {}; kept sort ({:.2f} {:.2f} {:.2f} {:08X}) fresh ({:.2f} {:.2f} {:.2f} {:08X})",
								NameOf(entry.geometry.get()), OwnerOf(entry.geometry.get()), kept_.ordered, kept_.fadeNode, kept_.fadeOnChain, kept_.orderedIndex,
								kept_.fadeIndex, kept_.anchor, fresh.ordered, fresh.fadeNode, fresh.fadeOnChain, fresh.orderedIndex, fresh.fadeIndex,
								AnchorOf(entry.geometry.get()), (*values)[i].half[8], (*values)[i].half[9], (*values)[i].half[10],
								std::bit_cast<std::uint32_t>((*values)[i].half[11]), value.half[8], value.half[9], value.half[10], std::bit_cast<std::uint32_t>(value.half[11]));
						}
					}
				}
				if (check) {
					g_structure.staleChecked.fetch_add(a_end - a_begin, std::memory_order_relaxed);
					g_structure.stale.fetch_add(stale, std::memory_order_relaxed);
				}
			});
			g_structure.kept.store(count, std::memory_order_relaxed);
			const auto sampled = std::chrono::steady_clock::now();
			auto changed = std::make_shared<std::vector<const void*>>();
			std::shared_ptr<const std::vector<std::uint32_t>> mainEntries;
			std::shared_ptr<const SceneTable::FadeEntries> fadeEntries;
			if (sameSet) {
				mainEntries = previous->mainEntries;
				fadeEntries = previous->fadeEntries;
				for (std::size_t i = 0; i < count; ++i) {
					const OtherHalf* old = &(*previous->values)[i];
					if (previous->mainValues)
						if (const auto main = previous->mainValues->find(static_cast<std::uint32_t>(i)); main != previous->mainValues->end())
							old = &main->second;
					if (std::memcmp(old, &(*values)[i], sizeof(OtherHalf)) != 0)
						AddKeys(kept->entries[i], *changed);
				}
			} else {
				auto mains = std::make_shared<std::vector<std::uint32_t>>();
				auto fadeIndex = std::make_shared<SceneTable::FadeEntries>();
				for (std::size_t i = 0; i < count; ++i) {
					const auto& entry = kept->entries[i];
					if (structures[i].mainOwned)
						mains->push_back(static_cast<std::uint32_t>(i));
					if (structures[i].fadeNode)
						(*fadeIndex)[structures[i].fadeNode].push_back(static_cast<std::uint32_t>(i));
					const OtherHalf* old = previous ? previous->Find(entry.geometry.get(), entry.listedRoot.get()) : nullptr;
					if (old && std::memcmp(old, &(*values)[i], sizeof(OtherHalf)) == 0)
						continue;
					AddKeys(entry, *changed);
				}
				mainEntries = std::move(mains);
				fadeEntries = std::move(fadeIndex);
			}
			std::sort(changed->begin(), changed->end());
			changed->erase(std::unique(changed->begin(), changed->end()), changed->end());
			const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
			g_stats.seals.fetch_add(1, std::memory_order_relaxed);
			g_stats.sealNs.fetch_add(ns, std::memory_order_relaxed);
			g_stats.sealSampleNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(sampled - start).count()),
				std::memory_order_relaxed);
			AddMax(g_stats.sealMaxNs, ns);
			g_stats.mainEntries.store(mainEntries->size(), std::memory_order_relaxed);
			if (sameSet && changed->empty() && !previous->mainValues && SameLights(previous->lights.get(), lights.get()))
				return current;
			auto table = std::make_shared<SceneTable>();
			table->lights = std::move(lights);
			table->kept = std::move(kept);
			table->values = std::move(values);
			table->mainEntries = std::move(mainEntries);
			table->fadeEntries = std::move(fadeEntries);
			g_stats.changed.fetch_add(changed->size(), std::memory_order_relaxed);
			table->changed = std::move(changed);
			table->version = ++g_version;
			table->after = previous ? previous->version : 0;
			g_stats.tablesMade.fetch_add(1, std::memory_order_relaxed);
			current = std::move(table);
			return current;
		}

		/**
		* @brief At a take between seals: the player's kept geometries read again, into the table's main-thread overlay. The player's 3D is
		* the main thread's (Player3D at the main tick when decoupled), so this reads nothing a lane writer writes.
		*/
		std::shared_ptr<const void> TakeMain()
		{
			auto& current = Current();
			std::vector<const void*> fades;
			{
				const std::scoped_lock lock(g_fadeLock);
				fades.swap(g_fades);
				g_notedSinceTake.clear();
			}
			if (!current || !current->kept || !current->values)
				return current;
			FollowKept(current->kept);
			auto& structures = KeptStructures().entries;
			const auto start = std::chrono::steady_clock::now();
			// The main thread's entries and those under a fade node that changed, each once.
			std::vector<std::uint32_t> entries;
			if (current->mainEntries)
				entries = *current->mainEntries;
			if (current->fadeEntries && !fades.empty()) {
				std::sort(fades.begin(), fades.end());
				fades.erase(std::unique(fades.begin(), fades.end()), fades.end());
				const auto before = entries.size();
				for (const void* node : fades)
					if (const auto it = current->fadeEntries->find(node); it != current->fadeEntries->end())
						entries.insert(entries.end(), it->second.begin(), it->second.end());
				g_stats.fadeRead.fetch_add(entries.size() - before, std::memory_order_relaxed);
				std::sort(entries.begin(), entries.end());
				entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
			}
			if (entries.empty())
				return current;
			const auto& kept = *current->kept;
			// The overlay holds every entry read again since the seal.
			auto overlay = current->mainValues ? std::make_shared<SceneTable::MainValues>(*current->mainValues) : std::make_shared<SceneTable::MainValues>();
			std::vector<const void*> changed;
			// Edits since the seal stay for the next seal too.
			const auto edited = EditedSince(false);
			for (const auto i : entries) {
				const auto& entry = kept.entries[i];
				if (!entry.geometry)
					continue;
				auto& structure = structures[i];
				if (Stale(structure, entry, edited))
					structure.valid = false;
				OtherHalf value;
				SampleEntry(entry, structure, value);
				const OtherHalf* old = current->Find(entry.geometry.get(), entry.listedRoot.get());
				if (old && std::memcmp(old, &value, sizeof(value)) == 0)
					continue;
				AddKeys(entry, changed);
				if (std::memcmp(&(*current->values)[i], &value, sizeof(value)) != 0)
					overlay->insert_or_assign(i, value);
				else
					overlay->erase(i);
			}
			g_stats.takes.fetch_add(1, std::memory_order_relaxed);
			g_stats.takeNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
				std::memory_order_relaxed);
			if (changed.empty())
				return current;
			std::sort(changed.begin(), changed.end());
			changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
			auto table = std::make_shared<SceneTable>(*current);
			if (overlay->empty())
				table->mainValues = nullptr;
			else
				table->mainValues = std::move(overlay);
			g_stats.mainChanged.fetch_add(changed.size(), std::memory_order_relaxed);
			table->changed = std::make_shared<const std::vector<const void*>>(std::move(changed));
			table->after = current->version;
			table->version = ++g_version;
			g_stats.mainTables.fetch_add(1, std::memory_order_relaxed);
			current = std::move(table);
			return current;
		}

		/** @brief The family's table for a step (Publication::Hooks::take). */
		std::shared_ptr<const void> Take(bool a_seal, [[maybe_unused]] std::uint64_t a_step)
		{
			if (!g_sampler)
				return Current();
			return a_seal ? Seal() : TakeMain();
		}
	}

	Kept::~Kept()
	{
		if (entries.empty())
			return;
		// The last step holding the set may go on any thread: the references go to the engine lane.
		EngineReleases::PushOwner(std::make_shared<std::vector<Entry>>(std::move(entries)));
	}

	const OtherHalf* SceneTable::Find(const void* a_geometry, const void* a_listedRoot) const
	{
		if (!kept || !values)
			return nullptr;
		const auto it = kept->at.find(EntryKey{ a_geometry, a_listedRoot });
		if (it == kept->at.end())
			return nullptr;
		if (mainValues)
			if (const auto main = mainValues->find(it->second); main != mainValues->end())
				return &main->second;
		return &(*values)[it->second];
	}

	void SetSampler(Sampler a_sampler)
	{
		g_sampler = a_sampler;
	}

	bool Publishing() noexcept
	{
		return Simulation::Publication::Publishes(Family::Scene) && !REL::Module::IsVR();
	}

	void InstallScene()
	{
		if (!Publishing())
			return;
		Simulation::Publication::RegisterFamily(Family::Scene, { .take = &Take, .beforeSeal = nullptr, .stats = &Stats });
		logger::info("[SimPub] scene: the placement rows' other half (sun entry, fade node, forward sort) of FrameValues' kept geometries, read at the seal");
	}

	void Keep(std::shared_ptr<const Kept> a_kept)
	{
		if (!a_kept)
			return;
		g_stats.keptSets.fetch_add(1, std::memory_order_relaxed);
		g_stats.entries.store(a_kept->entries.size(), std::memory_order_relaxed);
		g_stats.duplicates.store(a_kept->duplicates, std::memory_order_relaxed);
		g_stats.keptNs.fetch_add(a_kept->buildNs, std::memory_order_relaxed);
		AddMax(g_stats.keptMaxNs, a_kept->buildNs);
		KeptSlot().store(std::move(a_kept), std::memory_order_release);
	}

	const SceneTable* Read(const Simulation::Publication::Step* a_step)
	{
		return a_step && Simulation::Publication::Reads(Family::Scene) ? a_step->Table<SceneTable>() : nullptr;
	}

	const SceneTable* Observed(const Simulation::Publication::Step* a_step)
	{
		return a_step && Simulation::Publication::Observes(Family::Scene) ? a_step->Table<SceneTable>() : nullptr;
	}

	void NoteRead(bool a_record) noexcept
	{
		(a_record ? g_stats.readRecord : g_stats.readLive).fetch_add(1, std::memory_order_relaxed);
	}

	void Observe(const SceneTable* a_table, Site a_site, const RE::BSGeometry& a_geometry, const void* a_listedRoot, const float* a_half,
		const float* a_layerFade, bool a_mainOnly)
	{
		const auto site = static_cast<std::size_t>(a_site);
		const std::size_t pass = a_mainOnly ? 1 : 0;
		g_stats.checked[site][pass].fetch_add(1, std::memory_order_relaxed);
		const auto* record = a_table ? a_table->Find(&a_geometry, a_listedRoot) : nullptr;
		if (!record) {
			g_stats.noRecord[site][pass].fetch_add(1, std::memory_order_relaxed);
			return;
		}
		std::array<bool, kFields> differs{};
		differs[kSunBound] = Differs(a_half + kSun, record->half + kSun, 4);
		differs[kFadeCentre] = Differs(a_half + kFade, record->half + kFade, 3);
		differs[kFadeBits] = Differs(a_half + kFade + 3, record->half + kFade + 3, 1);
		if (a_site == Site::Item) {
			differs[kSortCentre] = Differs(a_half + kSort, record->half + kSort, 3);
			differs[kSortKey] = Differs(a_half + kSort + 3, record->half + kSort + 3, 1);
		}
		if (a_layerFade)
			differs[kLayerFade] = Differs(a_layerFade, record->layerFade, 4);
		if (std::ranges::none_of(differs, [](bool a_differs) { return a_differs; }))
			return;
		g_stats.mismatched[site][pass].fetch_add(1, std::memory_order_relaxed);
		for (std::size_t f = 0; f < kFields; ++f)
			if (differs[f])
				g_stats.fields[f][pass].fetch_add(1, std::memory_order_relaxed);
		// A fade field: was its fade node noted after the take (a hooked writer the step could not hold yet) or not at all?
		const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
		const auto* fadeNode = property ? property->fadeNode : nullptr;
		std::uint32_t notedBy = 0;
		bool fadeField = differs[kFadeCentre] || differs[kFadeBits] || differs[kSortCentre] || differs[kSortKey];
		if (fadeField && fadeNode) {
			{
				const std::scoped_lock fadeLock(g_fadeLock);
				if (const auto it = g_notedSinceTake.find(fadeNode); it != g_notedSinceTake.end())
					notedBy = it->second;
			}
			(notedBy ? g_structure.fadeLateHooked : g_structure.fadeNoEvent).fetch_add(1, std::memory_order_relaxed);
			if (!notedBy && !a_mainOnly) {
				const std::scoped_lock fadeLock(g_fadeLock);
				if (g_awaitNamed < 64)
					g_awaitingNote.try_emplace(fadeNode, std::chrono::steady_clock::now());
			}
		}
		std::unique_lock lock(g_examplesLock, std::try_to_lock);
		if (!lock || g_examples >= kMaxExamples)
			return;
		++g_examples;
		std::string fields;
		for (std::size_t f = 0; f < kFields; ++f)
			if (differs[f])
				fields += fmt::format("{}{}", fields.empty() ? "" : ",", kFieldNames[f]);
		if (fadeField && fadeNode) {
			const auto* node = reinterpret_cast<const std::byte*>(fadeNode);
			logger::info("[SimPub] scene observe: fade node {} of '{}': currentFade {:.3f}, fadeAmount {:.3f}, +0x140 {:.3f}, LOD +0x152 {:02X} +0x153 {:02X}, door {}; {} (this thread {})",
				fmt::ptr(fadeNode), NameOf(&a_geometry), *reinterpret_cast<const float*>(node + 0x130), *reinterpret_cast<const float*>(node + 0x100),
				*reinterpret_cast<const float*>(node + 0x140), *reinterpret_cast<const std::uint8_t*>(node + 0x152), *reinterpret_cast<const std::uint8_t*>(node + 0x153),
				*reinterpret_cast<const std::uint8_t*>(node + 0x154), notedBy ? fmt::format("noted after the take by thread {}", notedBy) : std::string("no fade event since the take"),
				::GetCurrentThreadId());
		}
		logger::info("[SimPub] scene observe: {} '{}' under '{}' ({}) differs from the step in {} ({} pass): live sun ({:.3f} {:.3f} {:.3f} {:.3f}) fade ({:.3f} {:.3f} "
					 "{:.3f} {:.2f}) sort ({:.3f} {:.3f} {:.3f} {:08X}); record sun ({:.3f} {:.3f} {:.3f} {:.3f}) fade ({:.3f} {:.3f} {:.3f} {:.2f}) sort ({:.3f} "
					 "{:.3f} {:.3f} {:08X})",
			a_site == Site::Item ? "item" : "root dependent", NameOf(&a_geometry), NameOf(static_cast<const RE::NiAVObject*>(a_listedRoot)), OwnerOf(&a_geometry), fields,
			a_mainOnly ? "main-only" : "lane", a_half[0], a_half[1], a_half[2], a_half[3], a_half[4], a_half[5], a_half[6], a_half[7], a_half[8], a_half[9],
			a_half[10], std::bit_cast<std::uint32_t>(a_half[11]), record->half[0], record->half[1], record->half[2], record->half[3], record->half[4],
			record->half[5], record->half[6], record->half[7], record->half[8], record->half[9], record->half[10], std::bit_cast<std::uint32_t>(record->half[11]));
	}

	void NoteFade(const void* a_fadeNode)
	{
		if (!a_fadeNode || !Publishing())
			return;
		g_stats.fadeNotes.fetch_add(1, std::memory_order_relaxed);
		if (!FrameAnchors::IsMainThread())
			g_stats.fadeNotesOff.fetch_add(1, std::memory_order_relaxed);
		const std::scoped_lock lock(g_fadeLock);
		g_fades.push_back(a_fadeNode);
		if (Simulation::Publication::Observes(Family::Scene)) {
			g_notedSinceTake.insert_or_assign(a_fadeNode, static_cast<std::uint32_t>(::GetCurrentThreadId()));
			if (const auto it = g_awaitingNote.find(a_fadeNode); it != g_awaitingNote.end()) {
				++g_awaitNamed;
				logger::info("[SimPub] scene observe: fade node {} that a lane pass saw differ is noted {:.3f} ms later on thread {} ({}), currentFade {:.3f}",
					fmt::ptr(a_fadeNode), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - it->second).count(), ::GetCurrentThreadId(),
					FrameAnchors::IsMainThread() ? "main" : "not main", *reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(a_fadeNode) + 0x130));
				g_awaitingNote.erase(it);
			}
		}
	}

	void NoteGroupEdit(bool a_mainThread) noexcept
	{
		if (Publishing())
			(a_mainThread ? g_structure.groupEditsMain : g_structure.groupEditsOther).fetch_add(1, std::memory_order_relaxed);
	}

	void NoteStructure(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent)
	{
		if (!a_child || !Publishing())
			return;
		g_structure.edits.fetch_add(1, std::memory_order_relaxed);
		// The child and every reference above it: an entry's walk only reaches nodes below its reference.
		std::array<const void*, 16> edited{};
		std::size_t count = 0;
		edited[count++] = a_child;
		for (std::uint32_t depth = 0; a_parent && depth < 64 && count < edited.size(); ++depth, a_parent = a_parent->parent)
			if (a_parent->GetUserData())
				edited[count++] = a_parent;
		const std::scoped_lock lock(g_structureLock);
		g_edited.insert(g_edited.end(), edited.begin(), edited.begin() + count);
	}

	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out)
	{
		const auto* niLight = a_light.light.get();
		if (!niLight)
			return false;
		if (MainOwned(niLight)) {
			g_lights.readMain.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		const auto step = Simulation::Publication::Newest();
		const auto* table = step ? step->Table<SceneTable>() : nullptr;
		const auto* lights = table ? table->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneTable::Lights::const_iterator{};
		if (!lights || it == lights->end()) {
			g_lights.readNoRecord.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		a_out = it->second;
		g_lights.readRecord.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void ObserveLight(const RE::BSLight& a_light)
	{
		const auto* niLight = a_light.light.get();
		if (!niLight)
			return;
		LightOwner owner = kOwnerNone;
		for (const RE::NiAVObject* at = niLight; at; at = at->parent)
			if (auto* reference = at->GetUserData()) {
				owner = reference == RE::PlayerCharacter::GetSingleton() ? kOwnerPlayer : reference->Is(RE::FormType::ActorCharacter) ? kOwnerActor : kOwnerReference;
				break;
			}
		g_lights.checked[owner].fetch_add(1, std::memory_order_relaxed);
		const auto step = Simulation::Publication::Newest();
		const auto* table = step ? step->Table<SceneTable>() : nullptr;
		const auto* lights = table ? table->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneTable::Lights::const_iterator{};
		if (!lights || it == lights->end()) {
			g_lights.noRecord[owner].fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const auto& record = it->second;
		const auto live = RecordOf(a_light, *niLight);
		std::array<bool, kLightFields> differs{};
		differs[kLightPosition] = Differs(live.position, record.position, 3);
		differs[kLightRadius] = live.radius != record.radius;
		differs[kLightFade] = live.fade != record.fade;
		differs[kLightDiffuse] = Differs(live.diffuse, record.diffuse, 3);
		differs[kLightDimmer] = live.lodDimmer != record.lodDimmer;
		differs[kLightHidden] = live.hidden != record.hidden;
		if (std::ranges::none_of(differs, [](bool a_differs) { return a_differs; }))
			return;
		g_lights.mismatched[owner].fetch_add(1, std::memory_order_relaxed);
		for (std::size_t f = 0; f < kLightFields; ++f)
			if (differs[f])
				g_lights.fields[f].fetch_add(1, std::memory_order_relaxed);
		std::unique_lock lock(g_examplesLock, std::try_to_lock);
		if (!lock || g_examples >= kMaxExamples)
			return;
		++g_examples;
		std::string fields;
		for (std::size_t f = 0; f < kLightFields; ++f)
			if (differs[f])
				fields += fmt::format("{}{}", fields.empty() ? "" : ",", kLightFieldNames[f]);
		logger::info("[SimPub] scene observe: light '{}' ({} {}) differs from the step in {}: live pos ({:.2f} {:.2f} {:.2f}) radius {:.2f} fade {:.3f} dimmer {:.3f}; "
					 "record pos ({:.2f} {:.2f} {:.2f}) radius {:.2f} fade {:.3f} dimmer {:.3f}",
			NameOf(niLight), kLightOwnerNames[owner], OwnerOf(niLight), fields, live.position[0], live.position[1], live.position[2], live.radius, live.fade,
			live.lodDimmer, record.position[0], record.position[1], record.position[2], record.radius, record.fade, record.lodDimmer);
	}

	std::string Stats()
	{
		const auto load = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
		const auto seals = load(g_stats.seals);
		const auto keptSets = load(g_stats.keptSets);
		std::string out = fmt::format("{} kept sets handed over ({:.1f} us mean, {:.1f} us max to make; {} geometries in the last, {} kept twice), {} seals read ({:.1f} us mean, {:.1f} us of it reading, {:.1f} us max), {} tables "
									  "made, {} keys changed",
			keptSets, keptSets ? load(g_stats.keptNs) / 1000.0 / keptSets : 0.0, load(g_stats.keptMaxNs) / 1000.0, load(g_stats.entries), load(g_stats.duplicates), seals, seals ? load(g_stats.sealNs) / 1000.0 / seals : 0.0, seals ? load(g_stats.sealSampleNs) / 1000.0 / seals : 0.0,
			load(g_stats.sealMaxNs) / 1000.0, load(g_stats.tablesMade), load(g_stats.changed));
		const auto takes = load(g_stats.takes);
		out += fmt::format("; {} fade events ({} off the main thread), {} entries read again for them", load(g_stats.fadeNotes), load(g_stats.fadeNotesOff),
			load(g_stats.fadeRead));
		out += fmt::format("; the player's and projectiles' {} kept geometries read at {} takes ({:.1f} us mean), {} tables made there, {} keys changed", load(g_stats.mainEntries), takes,
			takes ? load(g_stats.takeNs) / 1000.0 / takes : 0.0, load(g_stats.mainTables), load(g_stats.mainChanged));
		if (Simulation::Publication::Reads(Family::Scene))
			out += fmt::format(", read {} other halves from records and {} live (no record); lights: {} from records, {} the main thread's read live, {} with no record read live",
				load(g_stats.readRecord), load(g_stats.readLive), load(g_lights.readRecord), load(g_lights.readMain), load(g_lights.readNoRecord));
		out += fmt::format("; walks: {} structural edits, {} entry walks made, {} kept entries ({} without a reference: walked at every seal with an edit)",
			load(g_structure.edits), load(g_structure.walks), load(g_structure.kept), load(g_structure.unanchored));
		out += fmt::format("; in-world attaches and detaches while an update's copy group ran: {} on the main thread, {} on others", load(g_structure.groupEditsMain),
			load(g_structure.groupEditsOther));
		if (Simulation::Publication::Observes(Family::Scene)) {
			static constexpr std::array<const char*, 2> kSites{ "items", "root dependents" };
			for (std::size_t site = 0; site < 2; ++site)
				out += fmt::format("; observe {}: lane passes {} checked, {} no record, {} differ; main-only passes {} checked, {} no record, {} differ", kSites[site],
					load(g_stats.checked[site][0]), load(g_stats.noRecord[site][0]), load(g_stats.mismatched[site][0]), load(g_stats.checked[site][1]),
					load(g_stats.noRecord[site][1]), load(g_stats.mismatched[site][1]));
			out += fmt::format("; kept walks checked {}, stale {}; fade fields differing: {} noted after the take, {} with no fade event", load(g_structure.staleChecked),
				load(g_structure.stale), load(g_structure.fadeLateHooked), load(g_structure.fadeNoEvent));
			out += "; fields differing (lane/main-only):";
			for (std::size_t f = 0; f < kFields; ++f)
				out += fmt::format(" {} {}/{}", kFieldNames[f], load(g_stats.fields[f][0]), load(g_stats.fields[f][1]));
			out += fmt::format("; lights: {} sealed; checked/no record/differ by owner:", load(g_lights.sealed));
			for (std::size_t o = 0; o < kLightOwners; ++o)
				out += fmt::format(" {} {}/{}/{}", kLightOwnerNames[o], load(g_lights.checked[o]), load(g_lights.noRecord[o]), load(g_lights.mismatched[o]));
			out += "; light fields differing:";
			for (std::size_t f = 0; f < kLightFields; ++f)
				out += fmt::format(" {} {}", kLightFieldNames[f], load(g_lights.fields[f]));
		}
		return out;
	}
}
