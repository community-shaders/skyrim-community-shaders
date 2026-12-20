#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "SceneRenderer/Scene/Channels.h"

namespace SceneRenderer
{
	struct EntryCutPlan;
	struct EntrySpace;
	class SceneMirror;

	/**
	 * @brief The scene entries DCLF has whole: it draws everything they show, so it also produces what the engine's cull of their root
	 * would leave on it (kAccumulated, the fade, the tree update).
	 *
	 * An entry is a reference's root, with a plan the coordinator makes from its mirror. A plan is rejected when a node under the root
	 * has an OnVisible whose effects DCLF does not know. The others are admitted once every member they show is in the frame's set, and
	 * from then on their root is owned until the entry changes.
	 */
	class EntryOwnership
	{
	public:
		static EntryOwnership& Get();

		/** @brief Reads the engine's OnVisible slots the plans are judged by. Main thread, before DCLF's threads start. */
		void Install();
		bool Installed() const { return installed; }

		/**
		 * @brief The game half, as the shadow casters are selected: brings the entries up to the frame's candidates and switches, admits
		 * those whose members all draw, and tells the observers which roots came and went.
		 */
		void Update();
		/**
		 * @brief Main thread at Main::Update's entry, where no animation job reads the flags. Writes the owned roots' kAccumulated from
		 * DCLF's visibility, then calls the observers.
		 */
		void AtUpdateEntry();
		/**
		* @brief Main thread, at the world's end: every owned root leaves, so the observers let go of what they hold for them, and the
		* entries go with the world's candidates.
		*/
		void LeaveWorld();
		/** @brief The World rows' end that calls LeaveWorld (Holders::EndOrder::EntryOwnership). Observers' rows name it too. */
		static void EndWorld() { Get().LeaveWorld(); }
		/** @brief Game side: how many roots DCLF owns. */
		std::size_t OwnedRootCount() const { return ownedRoots.size(); }
		/** @brief The game half, on install: the joined members' entries are checked for admission. */
		void NoteJoined(const std::vector<const RE::BSGeometry*>& a_joined);
		/**
		 * @brief Coordinator thread, as it writes a candidate: the entry's plan from a walk of a_mirror's records under a_root.
		 * a_geometry(geometry) gives a geometry's object slot and own verdict. Null before Install. Reads no engine memory.
		 */
		std::shared_ptr<const EntryCutPlan> PlanFromMirror(const SceneMirror& a_mirror, const RE::NiAVObject* a_root,
			const std::function<std::pair<std::int32_t, std::uint8_t>(const RE::BSGeometry*)>& a_geometry) const;

		/** @brief The counters of a report window, and the entries as they stood at its end. */
		struct Counters
		{
			std::uint64_t frames = 0, updatedFrames = 0;
			// Plans taken from the candidates, and those of them rejected for a node the mirror had no record of.
			std::uint64_t plans = 0, plansUnrecorded = 0;
			std::uint64_t admitted = 0, compactions = 0;
			std::uint64_t switchesReadWhole = 0, switchEntriesRead = 0;
			std::int64_t ticks = 0;
			struct Rejection
			{
				const char* reason = nullptr;
				std::uint64_t entries = 0;
				std::string first;  // the first such root's name
			};
			std::uint64_t entries = 0, owned = 0, waiting = 0;
			std::vector<Rejection> rejected;  // most entries first
		};
		/** @brief Any thread. The last window's counters, null until an update ended one, and asks the next update to end another. */
		std::shared_ptr<const Counters> TakeCounters();

	private:
		EntryOwnership() = default;

		/** @brief The selected child index at AE's offset. CommonLib's offset is wrong for AE. */
		static std::int32_t SwitchIndex(const RE::NiSwitchNode* a_switch);
		/** @brief Whether every switch above the member selects its path. */
		bool PathSelected(const auto& a_member) const
		{
			for (std::uint32_t w = a_member.switchBegin; w < a_member.switchEnd; ++w)
				if (SwitchIndex(cut.switchPaths[w].first) != cut.switchPaths[w].second)
					return false;
			return true;
		}
		/** @brief Whether the member is shown: not hidden up to the root and selected by every switch above it. */
		bool MemberShown(std::uint32_t a_m, const RE::NiAVObject* a_root) const;
		/** @brief A set hash of an entry's DCLF members in the current snapshot. */
		std::uint64_t MemberSignature(std::uint32_t a_e) const;
		/** @brief Whether a member is in the frame's set with the main phase. */
		static bool MemberDrawable(std::int32_t a_object);
		/** @brief Refreshes an entry's memberLive from the switches. */
		void RefreshLive(std::uint32_t a_e);
		/** @brief Brings the entries up to a_candidates. Changed entries are let go and take the plans the snapshot carries. */
		void SyncCut(const std::shared_ptr<const EntrySpace>& a_candidates, std::span<const std::uint32_t> a_changed);
		/** @brief Puts a snapshot's plan in. */
		void SplicePlan(std::uint32_t a_e, const EntryCutPlan& a_plan);
		/** @brief Repacks the member and switch pools without the let-go ranges. */
		void CompactCut();
		/** @brief Admits an entry once every member it shows is in the frame's set. One with an untracked member waits a frame, since its geometry may be released. */
		void RunAdmission();

		enum class EntryPlan : std::uint8_t
		{
			Plain,     // no node under it needs OnVisible
			FadeRoot,  // the root is exactly a BSFadeNode, so DCLF runs its fade update
			LeafRoot,  // a BSLeafAnimNode: its LOD step, then the fade update
			TreeRoot,  // a BSTreeNode: height test, leaf node update and LOD fix-up
			Rejected,
		};

		bool installed = false;
		std::uintptr_t geometryOnVisible = 0;  // vtable slot 0x34, read from BSTriShape's vtable
		/**
		 * @brief OnVisibles (slot 0x34) whose effects DCLF makes itself or does not need, read from vtables at Install.
		 * See skyrim-engine-notes.md, "the OnVisibles a skipped entry no longer runs".
		 */
		struct WideOnVisible
		{
			std::uintptr_t node = 0, engineNode = 0, multiBound = 0, switchNode = 0, billboard = 0, ordered = 0, dynamic = 0, subIndex = 0, segmented = 0;
		};
		WideOnVisible wideOnVisible;

		/** @brief The candidates' entries, by entry index. */
		struct Cut
		{
			std::shared_ptr<const EntrySpace> candidates;
			std::vector<EntryPlan> plans;
			/** @brief A geometry under an entry. */
			struct Member
			{
				const RE::BSGeometry* geometry = nullptr;
				bool ours = false;         // DCLF draws it in the main view
				std::int32_t object = -1;  // its object slot, -1 for none
				// The switches above it. Shown only while each selects this path.
				std::uint32_t switchBegin = 0, switchEnd = 0;
			};
			std::vector<std::pair<const RE::NiSwitchNode*, std::int32_t>> switchPaths;
			// Per entry, its ranges in switches and members.
			std::vector<std::uint32_t> switchBegin, switchEnd;
			std::vector<const RE::NiSwitchNode*> switches;
			std::vector<std::uint32_t> memberBegin, memberEnd;
			std::vector<Member> members;
			// Per member, whether every switch above it selects its path. Kept current by switch events.
			std::vector<std::uint8_t> memberLive;
			ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint32_t> switchEntry;
			std::vector<const RE::NiAVObject*> roots;
			std::vector<std::uint8_t> admitted;
			std::vector<const char*> rejectReason;
			// A root whose members changed is admitted again only once the new ones are drawn.
			ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint64_t> admittedRoots;
			std::vector<std::uint32_t> pendingAdmission;
			std::size_t garbage = 0;  // members of let-go ranges still in the pool
		};
		Cut cut;
		std::vector<const RE::NiAVObject*> switchChanges;  // scratch
		bool liveStale = true;                             // a frame skipped the switch changes, so memberLive is read again
		Counters counters;
		std::atomic<bool> countersWanted{ false };
		std::shared_ptr<const Counters> countersTaken;  // atomic accesses: Update stores, TakeCounters takes
		/** @brief Ends the report window: the entries as they stand with the counters so far. */
		void EndWindow();

		enum : std::uint8_t
		{
			kOwnNone,
			kOwnPlain,
			kOwnFade,  // a fade, leaf or tree root: FadeStateCS and TreeWind follow it
		};
		std::uint8_t OwnStateOf(std::uint32_t a_e) const;
		/** @brief Updates the owned roots and their observers from the entries that changed. */
		void SyncRootOwnership();
		std::vector<std::uint8_t> ownState;
		std::vector<const RE::NiAVObject*> ownRoot;
		std::vector<std::uint32_t> ownDirty;
		// Every owned root. No engine cull writes their kAccumulated, so AtUpdateEntry does.
		ankerl::unordered_dense::set<const void*> ownedRoots;
		// The owned fade roots, which the coordinator takes whole.
		std::vector<const void*> ownedFadeRoots;
		ankerl::unordered_dense::map<const void*, std::uint32_t> ownedFadeRootPosition;
	};
}
