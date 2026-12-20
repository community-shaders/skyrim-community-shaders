// The scene tree's messages from the engine hooks, and its passes on the composer's lane. See SceneTreeLane.h.

#include "SceneRenderer/Gpu/SceneTreeLane.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"

#include <ORGModuleServices/Async/SingleConsumerInbox.h>

#include <atomic>
#include <chrono>
#include <deque>

namespace SceneRenderer::ScenePublish::TreeLane
{
	namespace
	{
		struct Edit
		{
			TreeMessage message;
			std::shared_ptr<const SceneCapture::Records> records;
			std::shared_ptr<const AttachValues> values;
			std::vector<TreeGate> gates;
			RE::NiPointer<RE::NiRefObject> held;  // Left's root
		};

		struct Lane
		{
			org::async::SingleConsumerInbox<Edit> inbox;
			Tree tree;
			std::unique_ptr<PlainScene> plain;  // the check's
			std::uint64_t plainFloor = 0;       // the floor at the last Compare
			// The lane's.
			std::deque<Edit> waiting;
			struct
			{
				std::uint64_t objects = 0, messages = 0, readNs = 0, linkNs = 0, versionNs = 0;
			} update;  // since the last seal
		};
		Lane* g_lane = nullptr;  // set at install and never changed or destroyed: nothing may release engine objects at the process's end
		MainOwned g_mainOwned = nullptr;
		void (*g_wake)() = nullptr;
		std::atomic<std::uint64_t> g_applied{ 0 };
		char g_roots[static_cast<std::size_t>(Root::kCount)];  // the named roots' keys

		struct
		{
			std::atomic<std::uint64_t> attached{ 0 }, leaving{ 0 }, left{ 0 }, slots{ 0 }, last{ 0 }, hookNs{ 0 }, refused{ 0 };
			std::atomic<std::uint64_t> passes{ 0 }, readNs{ 0 }, linkNs{ 0 }, versionNs{ 0 }, versionMaxNs{ 0 }, collectNs{ 0 };
			// The message that took longest: its objects, and what reading its records and linking them took.
			std::atomic<std::uint64_t> longestObjects{ 0 }, longestReadNs{ 0 }, longestLinkNs{ 0 };
			// The update that brought the most objects, and the one that took longest.
			std::atomic<std::uint64_t> updateObjects{ 0 }, updateMessages{ 0 }, updateReadNs{ 0 }, updateLinkNs{ 0 }, updateVersionNs{ 0 }, updateMaxNs{ 0 };
			std::atomic<std::uint64_t> behindMax{ 0 }, versionBytes{ 0 }, bytes{ 0 }, entries{ 0 }, ending{ 0 }, kept{ 0 }, held{ 0 }, strangersNow{ 0 }, versionsWaiting{ 0 };
			// The tree's own counts, copied after each pass.
			std::atomic<std::uint64_t> objects{ 0 }, behind{ 0 }, leftOut{ 0 }, foundLeaving{ 0 }, slotsMoved{ 0 }, removed{ 0 }, strangers{ 0 }, versions{ 0 }, memberBuilds{ 0 },
				membersBuilt{ 0 }, longestMembers{ 0 };
		} g_stats;

		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		void Max(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			auto at = a_max.load(std::memory_order_relaxed);
			while (at < a_value && !a_max.compare_exchange_weak(at, a_value, std::memory_order_relaxed)) {}
		}

		void Send(Edit&& a_edit)
		{
			g_lane->inbox.Push(std::move(a_edit));
			g_wake();
		}

		/** @brief The gates of a_records as they act now. They have no write hook, so this is when their values are taken. */
		std::vector<TreeGate> GatesOf(const SceneCapture::Records& a_records)
		{
			std::vector<TreeGate> gates;
			for (std::uint32_t at = 0; at < a_records.nodes.size(); ++at)
				if (a_records.nodes[at].gate) {
					const auto values = ReadSeedNode(*static_cast<const RE::NiAVObject*>(a_records.nodes[at].key));  // lifetime-ok: in the attach's hook
					gates.push_back({ at, values.cullingMode, values.shape });
				}
			return gates;
		}

		void SendAttached(const RE::NiAVObject& a_root, const void* a_parent, std::uint32_t a_slot, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records>&& a_captured,
			std::shared_ptr<const AttachValues>&& a_values)
		{
			const auto start = NowNs();
			Edit edit;
			edit.gates = GatesOf(*a_captured);
			edit.records = std::move(a_captured);
			edit.values = std::move(a_values);
			edit.message.number = a_number;
			edit.message.root = &a_root;
			edit.message.parent = a_parent;
			edit.message.slot = a_slot;
			edit.message.thread = ThreadNumber();
			Send(std::move(edit));
			g_stats.attached.fetch_add(1, std::memory_order_relaxed);
			g_stats.hookNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
		}
	}

	void Install(MainOwned a_mainOwned, void (*a_wake)(), bool a_checked)
	{
		g_mainOwned = a_mainOwned;
		g_wake = a_wake;
		auto* lane = new Lane();
		if (a_checked)
			lane->plain = std::make_unique<PlainScene>();
		for (const auto& root : g_roots) {
			lane->tree.AddRoot(&root);
			if (a_checked)
				lane->plain->AddRoot(&root);
		}
		g_lane = lane;
	}

	std::shared_ptr<const SceneCapture::Records> Capture(const RE::NiAVObject& a_root)
	{
		auto records = std::make_unique<SceneCapture::Records>();
		Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
			records->nodes.push_back(SceneCapture::CaptureNode(a_object));
			records->pins.emplace_back(&a_object);
		});
		return Share(std::move(records));
	}

	void Attached(const RE::NiAVObject& a_root, const RE::NiAVObject& a_parent, std::uint32_t a_slot, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured,
		std::shared_ptr<const AttachValues> a_values)
	{
		SendAttached(a_root, &a_parent, a_slot, a_number, std::move(a_captured), std::move(a_values));
	}

	void Attached(const RE::NiAVObject& a_root, Root a_under, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured, std::shared_ptr<const AttachValues> a_values)
	{
		SendAttached(a_root, &g_roots[static_cast<std::size_t>(a_under)], 0, a_number, std::move(a_captured), std::move(a_values));
	}

	void Leaving(const RE::NiAVObject& a_child, bool a_listed)
	{
		// The list is a parent: no object goes as ended before this arrived.
		const SceneCapture::SequenceHold hold;
		Edit edit;
		edit.message.kind = TreeMessage::Kind::Leaving;
		edit.message.number = SceneCapture::NextSequence();
		edit.message.root = &a_child;
		edit.message.parent = a_listed ? &g_roots[static_cast<std::size_t>(Root::Listed)] : nullptr;
		Send(std::move(edit));
		g_stats.leaving.fetch_add(1, std::memory_order_relaxed);
	}

	void Left(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent)
	{
		Edit edit;
		edit.message.kind = TreeMessage::Kind::Left;
		edit.message.number = SceneCapture::NextSequence();
		edit.message.root = &a_child;
		edit.message.parent = &a_parent;
		// The caller's hold may end as the last one, and the engine's destructors would run in its hook.
		edit.held.reset(const_cast<RE::NiAVObject*>(&a_child));
		Send(std::move(edit));
		g_stats.left.fetch_add(1, std::memory_order_relaxed);
	}

	void Slots(const RE::NiNode& a_node)
	{
		// It names a parent, as an attach.
		const SceneCapture::SequenceHold hold;
		Edit edit;
		edit.message.kind = TreeMessage::Kind::Slots;
		edit.message.number = SceneCapture::NextSequence();
		edit.message.root = edit.message.parent = &a_node;
		const auto children = Engine::Children(a_node);
		for (std::uint32_t slot = 0; slot < children.size(); ++slot)
			if (const auto* child = children[slot].get(); child && child->parent == &a_node)  // lifetime-ok: in the writer's hook
				edit.message.objects.push_back({ .key = child, .slot = slot });
		Send(std::move(edit));
		g_stats.slots.fetch_add(1, std::memory_order_relaxed);
	}

	std::shared_ptr<SceneCapture::Records> Share(std::unique_ptr<SceneCapture::Records> a_records)
	{
		if (!a_records || !g_lane)
			return a_records;
		return { a_records.release(), [](SceneCapture::Records* a_last) {
					EngineReleases::PushReferences(std::move(a_last->pins));
					delete a_last;
				} };
	}

	bool Pass(std::uint64_t a_floor, const std::function<bool()>& a_more, const std::function<void(const AttachValues&)>& a_values, bool a_tidy)
	{
		auto& tree = g_lane->tree;
		auto& waiting = g_lane->waiting;
		std::vector<std::shared_ptr<const SceneCapture::Records>> applied;
		(void)g_lane->inbox.TakeAll([&](Edit&& a_edit) { waiting.push_back(std::move(a_edit)); });
		Max(g_stats.behindMax, waiting.size());
		g_stats.passes.fetch_add(1, std::memory_order_relaxed);
		for (; !waiting.empty() && a_more(); waiting.pop_front()) {
			auto& edit = waiting.front();
			const auto start = NowNs();
			if (edit.records && !TreeObjectsOf(edit.records->nodes, edit.gates, [](const void* a_reference, std::uint8_t a_type) { return g_mainOwned(a_reference, static_cast<RE::FormType>(a_type)); }, edit.message.objects)) {
				g_stats.refused.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
			const auto read = NowNs();
			const auto objects = edit.message.objects.size();
			tree.Apply(edit.message);
			if (g_lane->plain)
				g_lane->plain->Add(edit.message);
			const auto linked = NowNs();
			if (edit.values)
				a_values(*edit.values);
			applied.push_back(std::move(edit.records));
			if (edit.held && !Snapshot::Retire::ReleaseUnlessLast(edit.held)) {
				g_stats.last.fetch_add(1, std::memory_order_relaxed);
				EngineReleases::Push(std::move(edit.held));
			}
			auto& update = g_lane->update;
			update.objects += objects, ++update.messages, update.readNs += read - start, update.linkNs += linked - read;
			g_stats.readNs.fetch_add(read - start, std::memory_order_relaxed);
			g_stats.linkNs.fetch_add(linked - read, std::memory_order_relaxed);
			if (linked - start > g_stats.longestReadNs.load(std::memory_order_relaxed) + g_stats.longestLinkNs.load(std::memory_order_relaxed)) {
				g_stats.longestObjects.store(objects, std::memory_order_relaxed);
				g_stats.longestReadNs.store(read - start, std::memory_order_relaxed);
				g_stats.longestLinkNs.store(linked - read, std::memory_order_relaxed);
			}
		}
		const auto start = NowNs();
		// A share at a time: a cut waits for one.
		constexpr std::size_t kShare = 256;
		if (waiting.empty() && a_tidy) {
			while (!tree.Collect(a_floor, kShare, start / 1'000'000) && a_more()) {}
			// The rest of the kept objects' round. A share a pass would take minutes over a few thousand objects, and the subtrees that
			// left go a level a round.
			while (!tree.TidyKept(kShare, start / 1'000'000) && a_more()) {}
		}
		const auto collected = NowNs();
		std::vector<RE::NiPointer<RE::NiRefObject>> gone;
		tree.Publish([&](Types::Ref&& a_ref) { gone.emplace_back(std::move(a_ref)); });
		// Release: pairs with Applied's acquire, so whoever reads the floor finds this version or a newer one.
		if (waiting.empty())
			g_applied.store(a_floor, std::memory_order_release);
		applied.clear();
		EngineReleases::PushReferences(std::move(gone));
		const auto end = NowNs();
		g_lane->update.versionNs += end - start;
		g_stats.collectNs.fetch_add(collected - start, std::memory_order_relaxed);
		g_stats.versionNs.fetch_add(end - collected, std::memory_order_relaxed);
		Max(g_stats.versionMaxNs, end - collected);
		const auto keep = [](auto& a_stat, std::uint64_t a_value) { a_stat.store(a_value, std::memory_order_relaxed); };
		const auto& counts = tree.counts;
		keep(g_stats.objects, counts.objects), keep(g_stats.behind, counts.behind), keep(g_stats.leftOut, counts.leftOut), keep(g_stats.foundLeaving, counts.foundLeaving);
		keep(g_stats.slotsMoved, counts.slotsMoved), keep(g_stats.removed, counts.removed), keep(g_stats.strangers, counts.strangers), keep(g_stats.versions, counts.versions);
		keep(g_stats.memberBuilds, counts.memberBuilds), keep(g_stats.membersBuilt, counts.membersBuilt), keep(g_stats.longestMembers, counts.longest);
		keep(g_stats.versionBytes, tree.VersionBytes()), keep(g_stats.entries, tree.Size()), keep(g_stats.ending, tree.Ending()), keep(g_stats.kept, tree.Kept()), keep(g_stats.held, tree.Held()), keep(g_stats.strangersNow, tree.Strangers());
		Max(g_stats.bytes, tree.Bytes());
		Max(g_stats.versionsWaiting, tree.Waiting());
		return waiting.empty();
	}

	bool Compare(const std::function<const SortPlace*(const void*)>& a_place, TreeReport& a_report)
	{
		// An end may be numbered below the floor and not be here yet. One from before the last call is.
		g_lane->plain->Settle(std::exchange(g_lane->plainFloor, Applied()));
		return g_lane->plain->Compare(g_lane->tree.Last(), a_place, a_report);
	}

	void NoteSeal()
	{
		const auto update = std::exchange(g_lane->update, {});
		// What came before the first seal is the save's load, not an update.
		static bool sealed = false;
		if (!std::exchange(sealed, true))
			return;
		Max(g_stats.updateMaxNs, update.readNs + update.linkNs + update.versionNs);
		if (update.objects <= g_stats.updateObjects.load(std::memory_order_relaxed))
			return;
		g_stats.updateObjects.store(update.objects, std::memory_order_relaxed);
		g_stats.updateMessages.store(update.messages, std::memory_order_relaxed);
		g_stats.updateReadNs.store(update.readNs, std::memory_order_relaxed);
		g_stats.updateLinkNs.store(update.linkNs, std::memory_order_relaxed);
		g_stats.updateVersionNs.store(update.versionNs, std::memory_order_relaxed);
	}

	Tree& LaneTree() { return g_lane->tree; }
	Tree::Reader Read() { return g_lane->tree.Read(); }
	std::uint64_t Applied() { return g_applied.load(std::memory_order_acquire); }

	std::string Stats()
	{
		if (!g_lane)
			return {};
		const auto load = [](const auto& a_stat) { return a_stat.load(std::memory_order_relaxed); };
		const auto each = [](std::uint64_t a_ns, std::uint64_t a_count) { return a_count ? a_ns / 1000.0 / static_cast<double>(a_count) : 0.0; };
		const auto objects = load(g_stats.objects), messages = load(g_stats.attached);
		return fmt::format(
			"; tree: {} attaches ({} objects, {:.2f} us each in the hook), {} leaving, {} left ({} the last reference), {} lists with other slots; {} not a walk; {} passes, {} messages at most; by object {:.0f} ns to read and {:.0f} ns to link, "
			"the longest message {} objects in {:.1f} + {:.1f} us; the update with the most: {} objects in {} messages, {:.1f} us to read, {:.1f} us to link, {:.1f} us for versions and taking apart, the "
			"longest update {:.1f} us; {} versions ({:.1f} us mean, {:.1f} us max), {:.1f} ms taking apart; {} objects of older messages, {} left out of a capture, "
			"{} found while they left, {} slots moved, {} removed, {} strangers were parents, {} strangers, {} ends and {} that left now; {} objects, a version {:.1f} MB, {:.1f} MB with the old ones, {} versions waited for readers; "
			"{} member lists made ({} members, the longest {})",
			messages, objects, each(load(g_stats.hookNs), messages), load(g_stats.leaving), load(g_stats.left), load(g_stats.last), load(g_stats.slots), load(g_stats.refused), load(g_stats.passes), load(g_stats.behindMax),
			each(load(g_stats.readNs), objects) * 1000.0, each(load(g_stats.linkNs), objects) * 1000.0, load(g_stats.longestObjects), load(g_stats.longestReadNs) / 1000.0, load(g_stats.longestLinkNs) / 1000.0,
			load(g_stats.updateObjects), load(g_stats.updateMessages), load(g_stats.updateReadNs) / 1000.0, load(g_stats.updateLinkNs) / 1000.0, load(g_stats.updateVersionNs) / 1000.0,
			load(g_stats.updateMaxNs) / 1000.0,
			load(g_stats.versions), each(load(g_stats.versionNs), load(g_stats.versions)), load(g_stats.versionMaxNs) / 1000.0, load(g_stats.collectNs) / 1e6, load(g_stats.behind), load(g_stats.leftOut),
			load(g_stats.foundLeaving), load(g_stats.slotsMoved), load(g_stats.removed), load(g_stats.strangers), load(g_stats.strangersNow), load(g_stats.ending), load(g_stats.kept), load(g_stats.entries),
			load(g_stats.versionBytes) / 1048576.0, load(g_stats.bytes) / 1048576.0, load(g_stats.versionsWaiting), load(g_stats.memberBuilds), load(g_stats.membersBuilt), load(g_stats.longestMembers));
	}

	namespace
	{
		// As the tree lane's last pass left them. The lane wakes itself while it keeps anything, so out of the world they still move.
		[[maybe_unused]] const bool g_sceneTreeKeptHolders = Snapshot::Holders::Register({ .name = "DCLF.SceneTree.Kept", .bound = Snapshot::Holders::Bound::Process,
			.side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = g_stats.kept.load(std::memory_order_relaxed) }; },
			.limit = "what left the world in the last minute (kKeptFor): its key and the owner it had, for late names; no reference", .varies = "what left the world in the last minute",
			.holds = "an object that left the world and is still known by its key; the tree let go of its reference when it left" });
		[[maybe_unused]] const bool g_sceneTreeHeldHolders = Snapshot::Holders::Register({ .name = "DCLF.SceneTree.Held", .bound = Snapshot::Holders::Bound::Record,
			.side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = g_stats.held.load(std::memory_order_relaxed) }; },
			.holds = "an object in the world that a capture described, its reference held by the scene tree until it leaves" });
		[[maybe_unused]] const bool g_sceneTreeEntryHolders = Snapshot::Holders::Register({ .name = "DCLF.SceneTree.Entries", .bound = Snapshot::Holders::Bound::Process,
			.side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = g_stats.entries.load(std::memory_order_relaxed) }; },
			.limit = "the world's objects, and what left it in the last minute (kKeptFor)", .varies = "what left the world in the last minute",
			.holds = "a scene tree entry: an object in the world, or one that left it in the last minute, by its key" });
	}
}
