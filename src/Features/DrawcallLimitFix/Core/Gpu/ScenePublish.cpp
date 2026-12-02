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
		} g_lights;

		// Fade nodes whose fade changed since the last seal. Any thread pushes; the main thread takes them.
		std::mutex g_fadeLock;
		std::vector<const void*> g_fades;

		std::mutex g_examplesLock;
		std::uint32_t g_examples = 0;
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
			// The main thread's entries and the fade index follow the kept set: made once per set.
			std::vector<std::uint8_t> player(sameSet ? 0 : count, 0);
			std::vector<const void*> fadeNode(sameSet ? 0 : count, nullptr);
			RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", count, 128, [&](std::size_t a_begin, std::size_t a_end) {
				for (std::size_t i = a_begin; i < a_end; ++i) {
					const auto& entry = kept->entries[i];
					if (!entry.geometry)
						continue;
					g_sampler(entry, (*values)[i]);
					if (sameSet)
						continue;
					player[i] = MainOwned(entry.geometry.get()) ? 1 : 0;
					if (const auto* property = entry.geometry->GetGeometryRuntimeData().shaderProperty.get())
						fadeNode[i] = property->fadeNode;
				}
			});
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
					if (player[i])
						mains->push_back(static_cast<std::uint32_t>(i));
					if (fadeNode[i])
						(*fadeIndex)[fadeNode[i]].push_back(static_cast<std::uint32_t>(i));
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
			}
			if (!current || !current->kept || !current->values)
				return current;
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
			for (const auto i : entries) {
				const auto& entry = kept.entries[i];
				if (!entry.geometry)
					continue;
				OtherHalf value;
				g_sampler(entry, value);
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
		std::unique_lock lock(g_examplesLock, std::try_to_lock);
		if (!lock || g_examples >= kMaxExamples)
			return;
		++g_examples;
		std::string fields;
		for (std::size_t f = 0; f < kFields; ++f)
			if (differs[f])
				fields += fmt::format("{}{}", fields.empty() ? "" : ",", kFieldNames[f]);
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
			out += fmt::format(", read {} other halves from records and {} live (no record)", load(g_stats.readRecord), load(g_stats.readLive));
		if (Simulation::Publication::Observes(Family::Scene)) {
			static constexpr std::array<const char*, 2> kSites{ "items", "root dependents" };
			for (std::size_t site = 0; site < 2; ++site)
				out += fmt::format("; observe {}: lane passes {} checked, {} no record, {} differ; main-only passes {} checked, {} no record, {} differ", kSites[site],
					load(g_stats.checked[site][0]), load(g_stats.noRecord[site][0]), load(g_stats.mismatched[site][0]), load(g_stats.checked[site][1]),
					load(g_stats.noRecord[site][1]), load(g_stats.mismatched[site][1]));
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
