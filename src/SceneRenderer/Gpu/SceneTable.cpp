#include "SceneRenderer/Gpu/SceneTable.h"
#include "SceneRenderer/Gpu/SceneLightLane.h"
#include "SceneRenderer/Gpu/SceneSteps.h"
#include "SceneRenderer/Gpu/SceneTreeLane.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Gpu/SceneValues.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Simulation/Lane/Lane.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Retire.h"
#include "Utils/AtomicStats.h"
#include "Utils/Clocks.h"
#include "Utils/MenuState.h"
#include "Utils/Switches.h"

#include <ORGModuleServices/Async/InboxQueue.h>
#include <ORGModuleServices/Async/LatestSlot.h>

namespace SceneRenderer::ScenePublish
{
	namespace
	{
		using Simulation::Publication::Family;

		// For the [SimPub] line.
		struct
		{
			std::atomic<std::uint64_t> passes{ 0 }, passNs{ 0 }, passMaxNs{ 0 };
			std::atomic<std::uint64_t> cuts{ 0 }, tableNs{ 0 }, tableMaxNs{ 0 };
			std::array<std::atomic<std::uint64_t>, 3> readMissing{};  // by ReadKind: rows without another half
		} g_stats;
	}

	struct GeometryInputs
	{
		GeometryValues pointers;
		SortPlace place;
	};

	struct SceneValues : KeyedValues<NodeValues, PropertyValues, AlphaValues, GeometryInputs, PlacementEntry, std::array<float, 3>>
	{
		enum Kind : std::size_t
		{
			kNodes,
			kProperties,
			kAlphas,
			kGeometries,
			kPlacements,
			kColours  // that external emittance points at
		};
	};

	namespace
	{
		// ---- Composing an entry's other half, without engine reads ----

		/** @brief By role, the keys an entry's other half reads. */
		struct EntryKeys
		{
			enum Role : std::size_t
			{
				kGeometry,
				kRoot,
				kProperty,
				kAlpha,
				kLayer,
				kFade,
				kLayerFade,
				kSort,
				kRoles
			};
			std::array<const void*, kRoles> keys{};
			bool operator==(const EntryKeys&) const = default;
		};

		// All that Compose reads of these three values (Changes::ComposesAlike).
		bool Fades(const NodeValues& a_node) { return a_node.currentFade < 1.0f; }
		bool Fades(const PropertyValues& a_property) { return a_property.material.alpha < 1.0f; }
		bool Blends(const AlphaValues& a_alpha) { return (a_alpha.flags & 1) != 0; }

		/** @brief The parts of one object come together and ask for the same few nodes. */
		struct NodeReads
		{
			const SceneValues& values;
			std::array<std::pair<const void*, const NodeValues*>, 4> last{};
			const NodeValues* Find(const void* a_key)
			{
				for (const auto& [key, value] : last)
					if (key == a_key)
						return value;
				const auto* found = values.Find<SceneValues::kNodes>(a_key);
				last[next++ % last.size()] = { a_key, found };
				return found;
			}
			std::size_t next = 0;
		};

		/** @brief LodFadeNodeOf's row. False when the fade node has no values. */
		bool FadeRow(NodeReads& a_nodes, const PropertyValues* a_property, float (&a_out)[4])
		{
			// The engine's readers treat its shared empty node as none.
			if (!a_property || !a_property->flags.fadeNode || a_property->flags.fadeNode == Engine::EmptyFadeNode()) {
				const auto none = a_property ? LodFadeNodeRow(a_property->flags.flags, nullptr, 0, false, a_property->flags.lighting != 0) :
				                               LodFadeNodeRow(0, nullptr, 0, false, false);
				std::memcpy(a_out, none.data(), sizeof(a_out));
				return true;
			}
			const auto* fade = a_nodes.Find(a_property->flags.fadeNode);
			if (!fade)
				return false;
			const auto row = LodFadeNodeRow(a_property->flags.flags, fade->bound, fade->lodType, fade->ignoreFade, a_property->flags.lighting != 0);
			std::memcpy(a_out, row.data(), sizeof(a_out));
			return true;
		}

		/**
		 * @brief An entry's other half: false when a value it needs is missing. Mirrors FrameValues' StoreListedRoot, StoreFadeNode and
		 * StoreForwardSort, which read the engine for the first person. CS_DCLF_VALUE_CHECK=n compares the two at every n-th cut.
		 */
		bool Compose(const SceneValues& a_values, NodeReads& a_nodes, const void* a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out, EntryKeys& a_keys)
		{
			a_keys = {};
			a_keys.keys[EntryKeys::kGeometry] = a_geometry;
			a_keys.keys[EntryKeys::kRoot] = a_listedRoot;
			std::memset(&a_out, 0, sizeof(a_out));
			const auto* inputs = a_values.Find<SceneValues::kGeometries>(a_geometry);
			if (!inputs)
				return false;
			const auto& geometry = inputs->pointers;
			a_keys.keys[EntryKeys::kProperty] = geometry.property;
			a_keys.keys[EntryKeys::kAlpha] = geometry.alpha;
			const auto* root = a_listedRoot ? a_nodes.Find(a_listedRoot) : nullptr;
			if (a_listedRoot && !root)
				return false;
			if (root && root->bound[3] >= 0.0f)
				std::memcpy(a_out.half, root->bound, sizeof(root->bound));
			else
				std::ranges::copy(kUnboundedSunEntry, a_out.half);
			const auto* property = geometry.property ? a_values.Find<SceneValues::kProperties>(geometry.property) : nullptr;
			if (geometry.property && !property)
				return false;
			const void* fadeNode = property ? property->flags.fadeNode : nullptr;
			a_keys.keys[EntryKeys::kFade] = fadeNode;
			float fadeRow[4];
			if (!FadeRow(a_nodes, property, fadeRow))
				return false;
			std::memcpy(a_out.half + 4, fadeRow, sizeof(fadeRow));
			// A blended or fading part sorts at its ordered node's centre, or with its root's parts at the fade node's centre, last child first.
			bool blended = false;
			if (geometry.alpha) {
				const auto* alpha = a_values.Find<SceneValues::kAlphas>(geometry.alpha);
				if (!alpha)
					return false;
				blended = Blends(*alpha);
			}
			if (!blended && property && property->flags.lighting)
				blended = Fades(*property);
			std::uint32_t fadeIndex = kNotFound;
			bool fadeOnChain = false;
			for (const auto& [node, index] : inputs->place.fadeNodes)
				if (node == fadeNode) {
					fadeOnChain = true;
					fadeIndex = index;
				}
			bool fading = false;
			if (fadeOnChain) {
				const auto* fade = a_nodes.Find(fadeNode);
				if (!fade)
					return false;
				fading = Fades(*fade);
			}
			if (blended || fading) {
				const void* sort = inputs->place.ordered;
				if (!sort && fading)
					sort = fadeNode;
				const std::uint32_t index = inputs->place.ordered ? inputs->place.orderedIndex : fadeIndex;
				a_keys.keys[EntryKeys::kSort] = sort;
				if (sort && index != kNotFound) {
					const auto* node = a_nodes.Find(sort);
					if (!node)
						return false;
					a_out.half[8] = node->bound[0];
					a_out.half[9] = node->bound[1];
					a_out.half[10] = node->bound[2];
					a_out.half[11] = ForwardSortOrdinal(index, sort == fadeNode && !inputs->place.ordered);
				}
			} else
				a_keys.keys[EntryKeys::kSort] = inputs->place.ordered;
			if (a_layer && geometry.layer) {
				a_keys.keys[EntryKeys::kLayer] = geometry.layer;
				const auto* layer = a_values.Find<SceneValues::kProperties>(geometry.layer);
				if (!layer)
					return false;
				a_keys.keys[EntryKeys::kLayerFade] = layer->flags.fadeNode;
				if (!FadeRow(a_nodes, layer, a_out.layerFade))
					return false;
			} else if (a_layer) {
				a_out.layerFade[3] = -1.0f;
			}
			return true;
		}

		// ---- The lane's state: its copy of the values, and the kept set composed from it ----

		struct KeptEntry
		{
			EntryKey key;
			EntryKeys keys;
			OtherHalf value;
			std::uint64_t install = 0;  // the last set that had it, 0 for none
			bool layer = false;
			bool valid = false;
		};

		/** @brief The lane's own. Only its pass has one (ComposerPass) and hands it down. */
		struct State
		{
			ValueCopies<SceneValues> copies;
			std::shared_ptr<const SceneValues> sealed;
			std::shared_ptr<const Kept> kept;  // the installed set, which holds the objects its entries name
			// An entry that the next set has too keeps its place.
			std::vector<KeptEntry> entries;
			std::vector<std::uint32_t> free;
			ankerl::unordered_dense::map<EntryKey, std::uint32_t, EntryKeyHash> at;
			ankerl::unordered_dense::map<const void*, std::vector<std::uint32_t>> index;  // a value's key -> the entries that read it
			std::uint64_t installs = 0;
			ankerl::unordered_dense::set<const void*> changed;  // move keys of entries whose value changed since the last table
			std::uint64_t number = 0;                           // the last table's
			std::shared_ptr<const SceneTable> newest;
			ValueLane::Latest latest;
			std::vector<const void*> written;                                  // what latest changed that other halves read, not composed yet
			ankerl::unordered_dense::map<const void*, std::uint64_t> colours;  // Sky's, each with the order of its read
			std::vector<const void*> placed;                                   // geometries whose values came since their sort place was looked for
		};
		// Messages or values from the hooks wait.
		std::atomic<bool> g_dirtyPending{ false };
		// To the lane, from the sampling job. The other slot gives the main thread the newest table (NewestTable).
		org::async::LatestSlot<std::shared_ptr<const Kept>>& KeptSlot()
		{
			static auto* slot = new org::async::LatestSlot<std::shared_ptr<const Kept>>();
			return *slot;
		}
		org::async::LatestSlot<std::weak_ptr<const SceneTable>>& NewestSlot()
		{
			static auto* slot = new org::async::LatestSlot<std::weak_ptr<const SceneTable>>();
			return *slot;
		}

		void IndexEntry(State& a_state, std::uint32_t a_entry, const EntryKeys& a_keys, int a_delta)
		{
			for (std::size_t r = 0; r < a_keys.keys.size(); ++r) {
				const void* key = a_keys.keys[r];
				if (!key || std::find(a_keys.keys.begin(), a_keys.keys.begin() + r, key) != a_keys.keys.begin() + r)
					continue;
				if (a_delta > 0)
					a_state.index[key].push_back(a_entry);
				else if (const auto it = a_state.index.find(key); it != a_state.index.end()) {
					std::erase(it->second, a_entry);
					if (it->second.empty())
						a_state.index.erase(it);
				}
			}
		}

		struct Composed
		{
			OtherHalf value;
			EntryKeys keys;
			bool valid = false;
		};

		/**
		 * @brief True when the entry's value changed. One that can't be composed keeps its last value, as its rows do. A row with no last value was
		 * sampled with neutral ones meanwhile, so the next value counts as a change even when it equals the last.
		 */
		bool Apply(State& a_state, std::uint32_t a_entry, const Composed& a_composed)
		{
			auto& entry = a_state.entries[a_entry];
			if (!(entry.keys == a_composed.keys)) {
				IndexEntry(a_state, a_entry, entry.keys, -1);
				entry.keys = a_composed.keys;
				IndexEntry(a_state, a_entry, entry.keys, 1);
			}
			if (!a_composed.valid) {
				entry.valid = false;
				return false;
			}
			const bool changed = !std::exchange(entry.valid, true) || std::memcmp(&entry.value, &a_composed.value, sizeof(OtherHalf)) != 0;
			entry.value = a_composed.value;
			return changed;
		}

		/** @brief In parallel when many. a_changed(entry) for those whose value changed. */
		template <class Changed>
		void ComposeAll(State& a_state, const std::vector<std::uint32_t>& a_entries, Changed&& a_changed)
		{
			const auto& values = a_state.copies.Written();
			const auto compose = [&](NodeReads& a_nodes, std::uint32_t a_entry) {
				const auto& entry = a_state.entries[a_entry];
				Composed out;
				out.valid = Compose(values, a_nodes, entry.key.first, entry.key.second, entry.layer, out.value, out.keys);
				return out;
			};
			const auto apply = [&](std::uint32_t a_entry, const Composed& a_composed) {
				if (Apply(a_state, a_entry, a_composed))
					a_changed(a_state.entries[a_entry]);
			};
			// Below this, waking the others costs more than they save.
			constexpr std::size_t kMany = 1024;
			if (a_entries.size() < kMany) {
				NodeReads nodes{ values };
				for (const auto entry : a_entries)
					apply(entry, compose(nodes, entry));
				return;
			}
			std::vector<Composed> composed(a_entries.size());
			RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", a_entries.size(), 256, [&](std::size_t a_begin, std::size_t a_end) {
				NodeReads nodes{ values };
				for (std::size_t at = a_begin; at < a_end; ++at)
					composed[at] = compose(nodes, a_entries[at]);
			});
			for (std::size_t at = 0; at < a_entries.size(); ++at)
				apply(a_entries[at], composed[at]);
		}
		void ComposeAll(State& a_state, const std::vector<std::uint32_t>& a_entries)
		{
			ComposeAll(a_state, a_entries, [&](const KeptEntry& a_entry) {
				a_state.changed.insert(a_entry.key.first);
				if (a_entry.key.second)
					a_state.changed.insert(a_entry.key.second);
			});
		}

		void ComposeAgain(State& a_state, const std::vector<const void*>& a_keys)
		{
			static std::vector<std::uint32_t> entries;  // the lane's
			entries.clear();
			for (const void* key : a_keys)
				if (const auto it = a_state.index.find(key); it != a_state.index.end())
					entries.insert(entries.end(), it->second.begin(), it->second.end());
			std::ranges::sort(entries);
			entries.erase(std::ranges::unique(entries).begin(), entries.end());
			ComposeAll(a_state, entries);
		}

		/**
		 * @brief Installs a new kept set. An entry the last set held keeps its value unless a_keys has one of its records. The others count as
		 * changed: their rows may have been sampled from a table before this one.
		 */
		void Install(State& a_state, std::shared_ptr<const Kept> a_kept, const std::vector<const void*>& a_keys)
		{
			ComposeAgain(a_state, a_keys);
			// Kept until the entries this set drops are gone: it holds what they name.
			const auto last = std::exchange(a_state.kept, std::move(a_kept));
			const auto install = ++a_state.installs;
			std::vector<std::uint32_t> fresh;
			for (const auto& kept : a_state.kept->entries) {
				const EntryKey key{ kept.geometry.get(), kept.listedRoot.get() };
				const auto [it, added] = a_state.at.try_emplace(key, 0u);
				if (added) {
					if (a_state.free.empty()) {
						it->second = static_cast<std::uint32_t>(a_state.entries.size());
						a_state.entries.emplace_back();
					} else {
						it->second = a_state.free.back();
						a_state.free.pop_back();
					}
					a_state.entries[it->second] = { .key = key };
				}
				auto& entry = a_state.entries[it->second];
				// Kept twice under the same listed root: the first one stands.
				if (std::exchange(entry.install, install) == install)
					continue;
				if (added || entry.layer != kept.layer) {
					entry.layer = kept.layer;
					entry.valid = false;
					fresh.push_back(it->second);
				}
			}
			for (std::uint32_t at = 0; at < a_state.entries.size(); ++at)
				if (auto& entry = a_state.entries[at]; entry.install && entry.install != install) {
					IndexEntry(a_state, at, entry.keys, -1);
					a_state.at.erase(entry.key);
					entry = {};
					a_state.free.push_back(at);
				}
			ComposeAll(a_state, fresh);
		}

		// ---- The lane: composes what reads the hooks' messages and values, and makes the tables, off the main thread ----

		std::atomic<bool> g_woken{ false };
		// Writes within kPassGapNs of the last pass's start wait for a later write or the next cut, so a burst makes a few passes.
		std::atomic<std::int64_t> g_lastPassNs{ 0 };
		constexpr std::int64_t kPassGapNs = 250'000;

		void ComposerPass();

		org::async::SerializedTaskPump& ComposerLane()
		{
			// Never destroyed: writers may still wake it while the process tears down.
			static auto& lane = RenderGraph::Frame::MakeLane({ "CS.SimPub.Scene composer", RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu },
				[] { ComposerPass(); });
			return lane;
		}

		/** @brief A pass for what waits, whatever the gap. */
		void WakeWaiting()
		{
			if (g_dirtyPending.load(std::memory_order_acquire) && !g_woken.exchange(true, std::memory_order_acq_rel))
				(void)ComposerLane().Notify();
		}

		// Posted for the gap's end, so the last writes of a burst are composed then, not at the next cut.
		std::atomic<bool> g_delayedWake{ false };
		// Posted while the scene tree keeps objects that left the world.
		std::atomic<bool> g_tidyWake{ false };

		/** @brief Any thread, after a hook sent a message or logged a value. */
		void Wake()
		{
			// Pairs with TakeWrites': either the lane finds what was sent before this, or the flag is seen down and goes up again.
			std::atomic_thread_fence(std::memory_order_seq_cst);
			if (!g_dirtyPending.load(std::memory_order_relaxed))
				g_dirtyPending.store(true, std::memory_order_seq_cst);
			if (g_woken.load(std::memory_order_seq_cst))
				return;
			const auto since = Util::ClockNs() - g_lastPassNs.load(std::memory_order_relaxed);
			if (since < kPassGapNs) {
				if (!g_delayedWake.exchange(true, std::memory_order_acq_rel))
					RenderGraph::Frame::DetachAfter(std::chrono::nanoseconds(kPassGapNs - since), RenderGraph::Frame::Executor::Preparation, "CS.SimPub.Scene wake", [] {
						// Down before the look for writes: a hook that still finds it up has raised its flag, and this finds that.
						(void)g_delayedWake.exchange(false, std::memory_order_seq_cst);
						WakeWaiting();
					});
				return;
			}
			if (!g_woken.exchange(true, std::memory_order_acq_rel))
				(void)ComposerLane().Notify();
		}

		struct Cut
		{
			std::vector<TableReader> readers;
			std::int64_t sentNs = 0;
		};
		org::async::InboxQueue<Cut>& Cuts()
		{
			static auto* cuts = new org::async::InboxQueue<Cut>();
			return *cuts;
		}
		// Sent and not taken by the lane yet: its long work stops for them.
		std::atomic<std::uint32_t> g_cutsWaiting{ 0 };
		bool CutsWait() { return g_cutsWaiting.load(std::memory_order_relaxed) != 0; }

		/** @brief Writes the newest values' changes into the copies the tables are made of. */
		struct Changes
		{
			State& state;
			template <std::size_t Kind, class V, class W>
			void Write(const void* a_key, const V& a_value, const W& a_write, std::span<const std::byte> a_bytes)
			{
				auto& copies = state.copies;
				bool composes = Kind != SceneValues::kPlacements;
				if constexpr (Kind == SceneValues::kGeometries) {
					const auto* held = copies.Written().Find<Kind>(a_key);
					if (!held)
						state.placed.push_back(a_key);
					auto inputs = held ? *held : GeometryInputs{};
					inputs.pointers = a_value;
					copies.Write<Kind>(a_key, std::move(inputs));
				} else if constexpr (Kind == SceneValues::kPlacements)
					copies.Write<Kind>(a_key, PlacementEntry(a_write, a_bytes));
				else {
					if (const auto* held = copies.Written().Find<Kind>(a_key))
						composes = !ComposesAlike(*held, a_value);
					copies.Write<Kind>(a_key, a_value);
				}
				Note<Kind>(a_key, composes);
			}
			template <std::size_t Kind>
			void Remove(const void* a_key)
			{
				state.copies.Remove<Kind>(a_key);
				Note<Kind>(a_key, Kind != SceneValues::kPlacements);
			}

		private:
			/** @brief Whether Compose makes the same of both. A fade or an alpha that changes every update seldom does more. */
			static bool ComposesAlike(const NodeValues& a_one, const NodeValues& a_two)
			{
				return !std::memcmp(a_one.bound, a_two.bound, sizeof(a_one.bound)) && a_one.lodType == a_two.lodType && a_one.ignoreFade == a_two.ignoreFade && Fades(a_one) == Fades(a_two);
			}
			static bool ComposesAlike(const PropertyValues& a_one, const PropertyValues& a_two)
			{
				return ValueTypes::Equal(a_one.flags, a_two.flags) && Fades(a_one) == Fades(a_two);
			}
			static bool ComposesAlike(const AlphaValues& a_one, const AlphaValues& a_two) { return Blends(a_one) == Blends(a_two); }
			template <std::size_t Kind>
			void Note(const void* a_key, bool a_composes)
			{
				if (a_composes)
					state.written.push_back(a_key);
			}
		};

		/** @brief Sort places of the geometries that moved, or whose values came, since the last call. One that left keeps its place. */
		void TakeSortPlaces(State& a_state)
		{
			auto& tree = TreeLane::LaneTree();
			auto moved = tree.TakeMoved();
			moved.insert(moved.end(), a_state.placed.begin(), a_state.placed.end());
			a_state.placed.clear();
			if (moved.empty())
				return;
			auto& copies = a_state.copies;
			tree.Last().SortPlaces(moved, [&](const void* a_geometry, const SortPlace& a_place) {
				const auto* held = copies.Written().Find<SceneValues::kGeometries>(a_geometry);
				if (!held || held->place == a_place)
					return;
				copies.Write<SceneValues::kGeometries>(a_geometry, GeometryInputs{ held->pointers, a_place });
				a_state.written.push_back(a_geometry);
			});
		}

		void TakeEmittanceColours(State& a_state)
		{
			ValueLane::TakeColours([&](const ValueLane::ColourWrite& a_write) {
				auto& order = a_state.colours[a_write.key];
				if (a_write.order < order)
					return;
				order = a_write.order;
				if (const auto* held = a_state.copies.Written().Find<SceneValues::kColours>(a_write.key); !held || *held != a_write.colour)
					a_state.copies.Write<SceneValues::kColours>(a_write.key, a_write.colour);
			});
		}

		/** @brief Takes the messages and values that came, while a_more(). False with messages left. a_tidy: as TreeLane::Pass. */
		bool TakeWrites(State& a_state, const std::function<bool()>& a_more, bool a_tidy)
		{
			g_dirtyPending.store(false, std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_seq_cst);  // see Wake
			Changes changes{ a_state };
			auto& tree = TreeLane::LaneTree();
			const bool done = TakeHookWrites(
				[] { return SceneCapture::SequenceFloor(); }, [] { ValueLane::Logs::Mark(); },
				[&](std::uint64_t a_floor) {
					return TreeLane::Pass(a_floor, a_more, [&](const AttachValues& a_values) { ValueLane::Seed(a_state.latest, a_values, changes); }, a_tidy);
				},
				[&] {
					for (const void* key : tree.TakeApart())
						a_state.latest.Gone(key, changes);
				},
				[&](std::uint64_t a_floor) {
					TakeHookLogs<ValueLane::Logs>(a_state.latest, tree, a_floor, changes);
					ValueLane::SendOwed(a_state.latest.TakeOwed());
					ValueLane::Check(a_state.latest, tree, [&](const void* a_key) { return a_state.copies.Written().Find<SceneValues::kPlacements>(a_key); });
				});
			ValueLane::NoteCounts(a_state.latest);
			TakeSortPlaces(a_state);
			TakeEmittanceColours(a_state);
			return done;
		}

		void ComposeWritten(State& a_state)
		{
			std::ranges::sort(a_state.written);
			a_state.written.erase(std::ranges::unique(a_state.written).begin(), a_state.written.end());
			if (auto kept = KeptSlot().Take(); kept && *kept != a_state.kept)
				Install(a_state, std::move(*kept), a_state.written);
			else if (a_state.kept)
				ComposeAgain(a_state, a_state.written);
			a_state.written.clear();
		}

		void MakeTables(State& a_state);

		/** @brief The tables of the cuts that wait, then what the hooks sent since. */
		void ComposerPass()
		{
			// Never destroyed: nothing may release engine objects at the process's end.
			static auto& state = *new State();
			const auto start = Util::ClockNs();
			// Before the work is looked for: what comes later wakes another pass.
			g_woken.store(false, std::memory_order_seq_cst);
			MakeTables(state);
			// A waiting cut has a pass of its own coming, which takes everything.
			if (!CutsWait() && g_dirtyPending.load(std::memory_order_seq_cst)) {
				g_lastPassNs.store(start, std::memory_order_relaxed);
				const bool done = TakeWrites(state, [] { return !CutsWait(); }, true);
				if (!CutsWait())
					ComposeWritten(state);
				// A hook that wrote meanwhile posted a wake of its own, for the gap's end.
				if (!done) {
					g_dirtyPending.store(true, std::memory_order_release);
					WakeWaiting();
				}
			}
			// What left the world is let go of only by a pass, a level of each subtree at a time (SceneTree::TidyKept), and out of the world nothing
			// sends. So the lane wakes itself while the tree keeps anything, or the menu keeps the world's objects.
			if (const auto& tree = TreeLane::LaneTree(); (tree.Kept() || tree.Ending() || tree.Waiting()) && !g_tidyWake.exchange(true, std::memory_order_acq_rel))
				RenderGraph::Frame::DetachAfter(std::chrono::milliseconds(TreeLane::Types::kRound), RenderGraph::Frame::Executor::Preparation, "CS.SimPub.Scene tidy", [] {
					g_tidyWake.store(false, std::memory_order_release);
					Wake();
				});
			const auto ns = Util::ClockNs() - start;
			g_stats.passes.fetch_add(1, std::memory_order_relaxed);
			g_stats.passNs.fetch_add(ns, std::memory_order_relaxed);
			Util::AtomicMax(g_stats.passMaxNs, ns);
		}

		std::shared_ptr<const SceneTable> MakeTable(State& a_state)
		{
			(void)TakeWrites(a_state, [] { return true; }, false);
			// What the tree has in the world below the floor has its values here: they came with its message.
			auto table = std::make_shared<SceneTable>();
			table->floor = TreeLane::Applied();
			ComposeWritten(a_state);
			const auto& last = a_state.newest;
			if (!last || a_state.copies.Changed() || !a_state.changed.empty()) {
				auto [values, written] = a_state.copies.Seal();
				a_state.sealed = std::move(values);
				++a_state.number;
				table->placed = { written, &written->keys[SceneValues::kPlacements] };
				table->changed = std::make_shared<const std::vector<const void*>>(std::exchange(a_state.changed, {}).extract());
			} else {
				table->placed = last->placed;
				table->changed = last->changed;
			}
			table->values = a_state.sealed;
			table->number = a_state.number;
			// Before the last one goes. NewestTable may still find neither, and returns null then.
			NewestSlot().Post(std::make_unique<std::weak_ptr<const SceneTable>>(table));
			a_state.newest = table;
			return table;
		}

		std::uint64_t g_checkValuesEvery = 0;  // CS_DCLF_VALUE_CHECK: at every so many seals

		/** @brief One table for the cuts that wait. Their readers start from here. */
		void MakeTables(State& a_state)
		{
			(void)ShareTable(Cuts(), [&](const std::vector<Cut>& a_cuts) {
				g_cutsWaiting.fetch_sub(static_cast<std::uint32_t>(a_cuts.size()), std::memory_order_relaxed);
				auto table = MakeTable(a_state);
				const auto now = Util::ClockNs();
				for (const auto& cut : a_cuts) {
					g_stats.tableNs.fetch_add(now - cut.sentNs, std::memory_order_relaxed);
					Util::AtomicMax(g_stats.tableMaxNs, now - cut.sentNs);
				}
				g_stats.cuts.fetch_add(a_cuts.size(), std::memory_order_relaxed);
				return table;
			});
		}

		/**
		 * @brief Main thread, at a take. Paused, or with its time frozen: no step comes that would seal, and none is out whose writers may be at the
		 * lights. Not under a loading screen, where other threads build the scene.
		 */
		bool StandsStill()
		{
			auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
			auto* main = CS_ENGINE_READ(Timer, RE::Main::GetSingleton());
			return ui && main && !Util::MenuState::Open(Util::MenuState::Menu::Loading) && (ui->GameIsPaused() || main->GetRuntimeData().freezeTime) && !Simulation::Lane::StepUnsealed();
		}

		/**
		 * @brief The family's part of a step (Publication::Hooks::take): the lights. Main thread, at the lane's seal and at the takes between. While
		 * the game stands still each take seals them, since a plugin's menu can change a light there.
		 */
		std::shared_ptr<const void> Take(bool a_seal, [[maybe_unused]] std::uint64_t a_step)
		{
			if (a_seal) {
				(void)LightLane::Seal();
				static std::uint64_t seals = 0;
				if (g_checkValuesEvery) {
					const bool reads = ++seals % g_checkValuesEvery == 0;
					LightLane::Check(reads);
					if (reads)
						ValueLane::ReadToCheck();
				}
			} else if (StandsStill()) {
				(void)LightLane::Seal();
			}
			auto step = std::make_shared<SceneStep>();
			step->lights = LightLane::Sealed();
			return step;
		}
	}

	Kept::~Kept()
	{
		if (entries.empty())
			return;
		// The last step holding the set may go on any thread: the references go to the engine lane.
		std::vector<RE::NiPointer<RE::NiRefObject>> references;
		references.reserve(entries.size());
		for (auto& entry : entries) {
			if (entry.geometry)
				references.emplace_back(std::move(entry.geometry));
			if (entry.listedRoot)
				references.emplace_back(std::move(entry.listedRoot));
		}
		Snapshot::Retire::ReleaseAll(std::move(references));
	}

	ChainState SceneTable::Missing(const void* a_object) const
	{
		const auto tree = TreeLane::Read();
		const auto* entry = tree ? tree->Find(a_object) : nullptr;
		if (!entry)
			return ChainState::Unknown;
		return entry->link >= floor || !tree->InWorld(*entry) ? ChainState::OutOfWorld : ChainState::Unknown;
	}

	ChainState SceneTable::Compose(const void* a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out) const
	{
		EntryKeys keys;
		NodeReads nodes{ *values };
		if (ScenePublish::Compose(*values, nodes, a_geometry, a_listedRoot, a_layer, a_out, keys))
			return ChainState::Known;
		if (Missing(a_geometry) == ChainState::OutOfWorld)
			return ChainState::OutOfWorld;
		// The geometry hangs elsewhere now and its old root left: the next plan names the new one.
		return a_listedRoot && !values->Find<SceneValues::kNodes>(a_listedRoot) ? Missing(a_listedRoot) : ChainState::Unknown;
	}

	namespace
	{
		std::string ExplainPlace(const SceneTable& a_table, const void* a_object)
		{
			const auto tree = TreeLane::Read();
			const auto* entry = tree ? tree->Find(a_object) : nullptr;
			return fmt::format("table {}", a_table.number) + (!entry ? std::string(", not in the tree") : fmt::format(", {} the world, its link {} against {}", tree->InWorld(*entry) ? "in" : "out of", entry->link, a_table.floor));
		}
	}

	std::string SceneTable::ExplainBound(const void* a_node) const
	{
		const auto* node = values->Find<SceneValues::kNodes>(a_node);
		const auto tree = TreeLane::Read();
		const auto* entry = tree ? tree->Find(a_node) : nullptr;
		return ExplainPlace(*this, a_node) + fmt::format(", {} (the tree {} it)", node ? "no bound yet" : "no values", entry && tree->Watched(*entry) ? "watches" : "doesn't watch");
	}

	std::string SceneTable::ExplainCompose(const void* a_geometry, const void* a_listedRoot) const
	{
		std::string out = ExplainPlace(*this, a_geometry);
		const auto* geometry = values->Find<SceneValues::kGeometries>(a_geometry);
		if (!geometry)
			return out + ", no geometry values";
		if (a_listedRoot && !values->Find<SceneValues::kNodes>(a_listedRoot))
			out += fmt::format(", no values of the listed root {:p}", a_listedRoot);
		for (const void* key : { geometry->pointers.property, geometry->pointers.layer }) {
			if (!key)
				continue;
			const auto* property = values->Find<SceneValues::kProperties>(key);
			if (!property)
				out += fmt::format(", no values of the property {:p}", key);
			else if (const void* fadeNode = property->flags.fadeNode; fadeNode && !values->Find<SceneValues::kNodes>(fadeNode))  // lifetime-ok: CS's record, a key
				out += fmt::format(", no values of the fade node {:p}", fadeNode);
		}
		if (geometry->pointers.alpha && !values->Find<SceneValues::kAlphas>(geometry->pointers.alpha))
			out += ", no alpha values";
		return out;
	}

	ChainState SceneTable::PlacementOf(const void* a_geometry, const Placement*& a_out) const
	{
		a_out = nullptr;
		const auto* placement = values->Find<SceneValues::kPlacements>(a_geometry);
		if (!placement)
			return Missing(a_geometry);
		// Seeded before the world update: its transform is the one it was loaded with or an earlier place, so nothing is drawn from it.
		if (!placement->worldUpdated)
			return ChainState::Pending;
		a_out = &placement->values;
		return ChainState::Known;
	}

	ChainState SceneTable::ShadingOf(const void* a_property, const void* a_geometry, LightingShadingInputs& a_out) const
	{
		const auto* property = values->Find<SceneValues::kProperties>(a_property);
		if (!property || !property->shading.read)
			return a_geometry ? Missing(a_geometry) : ChainState::Unknown;
		a_out = property->shading;
		if (a_out.emissiveKey)
			if (const auto* colour = values->Find<SceneValues::kColours>(a_out.emissiveKey))
				std::copy(colour->begin(), colour->end(), a_out.emissive);
		return ChainState::Known;
	}

	ChainState SceneTable::BoundOf(const void* a_node, float (&a_out)[4]) const
	{
		const auto* node = values->Find<SceneValues::kNodes>(a_node);
		if (!node || node->bound[3] < 0.0f)
			return Missing(a_node);
		std::copy(std::begin(node->bound), std::end(node->bound), a_out);
		return ChainState::Known;
	}

	std::shared_ptr<const SceneTable> NewestTable()
	{
		static std::weak_ptr<const SceneTable> newest;
		(void)NewestSlot().TakeInto(newest);
		return newest.lock();
	}

	namespace
	{
		// Written at install, read by the main thread's cuts.
		std::vector<CutFollower>& CutFollowers()
		{
			static std::vector<CutFollower> followers;
			return followers;
		}
	}

	void FollowCuts(CutFollower a_follower) { CutFollowers().push_back(a_follower); }

	void SendCut(TableReader a_reader)
	{
		std::vector<TableReader> readers;
		readers.reserve(1 + CutFollowers().size());
		readers.push_back(std::move(a_reader));
		for (const auto follower : CutFollowers())
			if (auto reader = follower())
				readers.push_back(std::move(reader));
		ValueLane::PublishOwed();
		NoteCut(SceneCapture::NextSequence());
		g_cutsWaiting.fetch_add(1, std::memory_order_relaxed);
		Cuts().Push({ std::move(readers), Util::ClockNs() });
		// Frame-critical, as the job that waits for the table: the lane's own wakes are Preparation jobs, which can wait behind long ones.
		if (!RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(::RenderGraph::Frame::DetachedScope(), "CS.SimPub.Scene cut", [](const auto&) { RunLaneNow(ComposerLane()); }))
			RenderGraph::Fatal("scene publication", "the scene table's cut was refused by the executor");
	}

	namespace
	{
		/** @brief The [SimPub] scene part. */
		std::string Stats()
		{
			const auto load = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
			const auto mean = [](std::uint64_t a_ns, std::uint64_t a_count) { return a_count ? a_ns / 1000.0 / a_count : 0.0; };
			const auto passes = load(g_stats.passes), cuts = load(g_stats.cuts);
			std::string out = fmt::format(
				"the lane: {} passes ({:.1f} us mean, {:.1f} us max); {} cuts, {:.1f} us mean until the table is there ({:.1f} us max); rows without another half: movers {}, "
				"written {}, roots' dependents {}; {} lights with no record",
				passes, mean(load(g_stats.passNs), passes), load(g_stats.passMaxNs) / 1000.0, cuts, mean(load(g_stats.tableNs), cuts), load(g_stats.tableMaxNs) / 1000.0,
				load(g_stats.readMissing[0]), load(g_stats.readMissing[1]), load(g_stats.readMissing[2]), load(LightLane::g_counts.missing));
			out += ValueLane::Stats();
			if (const auto checked = load(LightLane::g_counts.checked))
				out += fmt::format("; {} lights checked, {} changed with no hook", checked, load(LightLane::g_counts.unreported));
			if (const auto doubted = load(LightLane::g_counts.doubted))
				out += fmt::format("; {} reads of lights whose values changed with no hook", doubted);
			out += "; " + Engine::LiveReads::Line();
			return out;
		}
	}

	void InstallScene()
	{
		g_checkValuesEvery = Switches::Number("CS_DCLF_VALUE_CHECK");
		ValueLane::Install(&Wake);
		TreeLane::Install(&Wake);
		Simulation::Publication::RegisterFamily(Family::Scene, { .take = &Take, .beforeSeal = nullptr, .stats = &Stats });
		logger::info(
			"[SimPub] scene: the placement rows' other half (sun entry, fade node, forward sort) of FrameValues' kept geometries, kept from DCLF's "
			"scene events and the writers' publishes, in a table a lane makes for each sampling job");
	}

	void Keep(std::shared_ptr<const Kept> a_kept)
	{
		if (!a_kept)
			return;
		KeptSlot().Post(std::make_unique<std::shared_ptr<const Kept>>(std::move(a_kept)));
		Wake();
	}

	void NoteMissing(ReadKind a_kind) noexcept
	{
		g_stats.readMissing[static_cast<std::size_t>(a_kind)].fetch_add(1, std::memory_order_relaxed);
	}
}
