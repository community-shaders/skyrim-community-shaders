#pragma once

// The scene mirror and its reads: the mirror, the read counters, and the batch's pins.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace DCLF::Scene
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
			LightEntry,
			SunEntry,
			Reference,  // a geometry the mirror's walk found with no pin
			kCount
		};
		static constexpr std::array<const char*, static_cast<std::size_t>(MirrorRead::kCount)> kMirrorReadNames{ "category node", "subtree", "switch event", "node event",
			"hidden chain", "move key", "light entry", "sun entry", "unpinned geometry" };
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
		// By key, a pin of each mirrored object an attach or a leaf update brought under no known category node. A cell's content
		// attaches before its category nodes join the category set, so their walk takes its references from these. A pin goes when the
		// mirror lets go of its record (a detach), or, for a node or geometry, once a category node above it is applied and walked.
		ankerl::unordered_dense::map<const void*, RE::NiPointer<RE::NiRefObject>> uncategorizedPins;
		// Every switch node in the world, held from its attach's pin until the mirror lets go of its record (ListSwitchCatchUps).
		ankerl::unordered_dense::map<const void*, RE::NiPointer<RE::NiAVObject>> worldSwitches;
		// Only the appearing categories' walk reads them (TrackAppearedCategories). Elsewhere a key from an older batch can name an object
		// that has since moved, which only its own batch's pins rule out.
		ankerl::unordered_dense::map<const void*, RE::NiRefObject*> categoryWalkPins;
		bool categoryWalkOpen = false;
		struct ReferenceStats
		{
			std::uint64_t pins = 0, pinned = 0, live = 0, refused = 0;
			std::uint64_t uncategorizedKept = 0;  // now: KeepUncategorizedPins' pins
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
