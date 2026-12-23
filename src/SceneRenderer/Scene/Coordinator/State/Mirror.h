#pragma once

// The scene mirror and its reads: the mirror, the read counters, and the batch's pins.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace SceneRenderer::Scene
{
	struct CoordinatorMirror
	{
		enum class MirrorRead : std::uint8_t
		{
			CategoryNode,
			Subtree,
			SwitchEvent,
			NodeEvent,
			HiddenChain,
			MoveKey,
			SunEntry,
			Reference,  // a geometry the mirror's walk found with no pin
			kCount
		};
		static constexpr std::array<const char*, static_cast<std::size_t>(MirrorRead::kCount)> kMirrorReadNames{ "category node", "subtree", "switch event", "node event",
			"hidden chain", "move key", "sun entry", "unpinned geometry" };
		struct MirrorReadStats
		{
			std::array<std::uint64_t, static_cast<std::size_t>(MirrorRead::kCount)> reads{}, unmirrored{};
		};
		mutable MirrorReadStats mirrorReads;
		static inline thread_local MirrorReadStats* mirrorReadSink = nullptr;
		std::vector<SceneMirror::Prepared> mirrorPreps;
		static constexpr std::size_t kMirrorFanoutRecords = 256;
		/** @brief The applied batch's pins by key, valid while it is applied. */
		ankerl::unordered_dense::map<const void*, RE::NiRefObject*> batchPins;
		// By key, a pin of every object the mirror records that an attach or a leaf update brought. The mirror's let-go of the record is
		// the only release, so a record never outlives its pin and its key cannot name a newer object at the same address. A cell's content
		// attaches before its category nodes join the category set, and the world's end drops every category while the worldspace's LOD
		// stays attached; a category's walk takes its references from here either way. The tracked geometries hold theirs too.
		ankerl::unordered_dense::map<const void*, RE::NiPointer<RE::NiRefObject>> recordPins;
		// Every switch node in the world, held from its attach's pin until the mirror lets go of its record (ListSwitchCatchUps).
		ankerl::unordered_dense::map<const void*, RE::NiPointer<RE::NiAVObject>> worldSwitches;
		// Set while the appearing categories' walk runs (TrackAppearedCategories), the only reader of the record pins through PinOf.
		// Elsewhere a key the batch did not name can be an object that has since moved, which only the batch's own pins rule out.
		bool categoryWalkOpen = false;
		struct ReferenceStats
		{
			std::uint64_t pins = 0, pinned = 0, live = 0, refused = 0;
			std::uint64_t recordPins = 0;  // the record pins held
			std::uint64_t properties = 0, propertiesRefused = 0;  // a tracked geometry's properties held anew, and with no pin
			std::uint64_t fadeNodes = 0, fadeNodesRefused = 0;   // their fade nodes held anew, and with no pin
			std::uint64_t fadeNodesFromRoots = 0;
			std::uint64_t fadeNodesOffChain = 0, fadeNodesMissing = 0;  // with neither: off the geometry's mirror chain (none to hold), and on it (a pin missing)
			std::uint32_t fadeNodeNamed = 0;
			std::string fadeNodeFirst;
			std::uint64_t fadeRootsUnowned = 0;                  // a fade root (or a component's node) left unlisted for want of its entry's reference
			std::string firstPropertyRefused;
		} referenceStats;
		struct LeafStats
		{
			std::uint64_t missing = 0, rescheduled = 0;
		} leafStats;
		/** @brief The records whose fields changed, and the entries classified again for them (FollowRecordChanges). */
		struct RecordFollowStats
		{
			std::uint64_t records = 0, followed = 0;
		} recordFollowStats;
		/** @brief An attach whose parent the mirror holds no record of yet (ResolveUnparented). */
		struct Unparented
		{
			RE::NiPointer<RE::NiAVObject> root;
			const void* parent = nullptr;
			std::vector<const void*> ancestors;  // the parent first
			std::uint64_t sequence = 0, round = 0;
		};
		std::vector<Unparented> unparented;
		SceneMirror mirror;
	};
}
