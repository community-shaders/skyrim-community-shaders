#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

/**
 * @brief The table of everything in CS that holds object lifetimes. docs/development/render-thread.md says how to hold an
 * engine object.
 *
 * Every holder registers one row at start-up. Rows are counted on request only, each at its own side's safe point, so a count never races the holder.
 *
 * The world is DCLF's: its first ticket to its LeaveWorld. A row bound to it names the function that lets go of its holds. EndWorld runs the Game side's,
 * and the other sides run theirs at their next safe point (RunEnds). Then the settle check counts the World rows until all read zero, and logs what is
 * left at its deadline.
 *
 * An end never waits. If a job still reads what the row holds, the end queues the release behind that job, and the row counts it until it goes.
 * What the engine keeps attached across a world's end (the player, distant land, cells that stay) is bound to its record, not to the world. Its attach
 * doesn't come again, so an end must not drop work such an object still needs.
 */
namespace Snapshot::Holders
{
	enum class Bound : std::uint8_t
	{
		Frame,    // until a render frame's GPU work is done
		World,    // from the first world frame to the world's end
		Record,   // as long as the scene mirror records the object
		Process,  // caches, pools, persistent targets: never ended, so the row states its limit
	};

	enum class Side : std::uint8_t
	{
		Game,       // the game's main thread, at the engine lane's drain
		Render,     // the render side, when it takes a snapshot
		SceneLane,  // DCLF's scene pass
		Any,        // any thread: the count reads atomics or takes the holder's own lock
	};

	inline constexpr std::size_t kSides = 4;

	/** @brief Zero bytes or oldest means the holder cannot say. */
	struct Count
	{
		std::uint64_t items = 0;
		std::uint64_t bytes = 0;
		std::uint64_t oldest = 0;  // the world epoch or render frame of its oldest item
	};

	/** @brief The one place that orders a world's end: each side runs its rows' ends in this order, each function once. */
	enum class EndOrder : std::uint8_t
	{
		// Game side, in EndWorld, before the render side can see the end.
		GameTickets,          // the game ticket and the recent tickets, which keep the world's scenes and frames
		FrameViewGame,        // the frame view's game half
		OwnedTrees,           // the trees taken off the tree manager's animation list
		SceneFragment,        // on the post
		IndirectDrawsWrites,  // the indirect draws' game-side writes
		FrameValues,          // the plans and the chain
		LoadedCapture,        // the table
		LatePoses,            // the overrides
		// Render side, at the first frame that draws no world after the end.
		RenderTickets,    // the tickets a render keeps, and what was adopted from them
		FrameViewRender,  // the frame view's render half
		IndirectDraws,    // the adopted indirect draws and their visibility
		CullFrame,        // the newest cull frame, the frame values' view batches, the CPU frame state, the families' recent owners
		WakeScene,        // last: wakes the scene lane once the frame lane let go of the above
		// Scene lane, at its first pass after the end.
		SceneTables,  // the slot tables, placement plans and the open batch
		Default,
	};

	/** @brief The strings are literals: the table keeps the pointers. */
	struct Row
	{
		const char* name = nullptr;
		Bound bound = Bound::World;
		Side side = Side::Any;
		Count (*count)() = nullptr;
		const char* limit = nullptr;  // a Process row's limit in words: "fixed", "at most N", "trimmed to the recent peak"
		std::uint64_t maxItems = 0;   // the same as a count, logged once when passed. 0 when it is not a count
		// A release queue: an oldest item that stays for 600 render frames is logged as stuck.
		bool watch = false;
		// Why a Process row's count may differ between two equal rounds, so a steady check skips the row.
		const char* varies = nullptr;
		const char* holds = nullptr;  // what one item holds
		// Any thread: who keeps the oldest item. Null when the row cannot say.
		std::string (*who)() = nullptr;
		// A World row's end, run on endSide. Rows that one end empties name the same function. A World row without one is an error.
		void (*end)() = nullptr;
		Side endSide = Side::Game;
		EndOrder order = EndOrder::Default;
	};

	/** @brief Start-up only. Returns true, so a static initializer can register. */
	bool Register(const Row& a_row);

	/** @brief a_side's safe point (the engine lane's drain, the render side's adoption, the scene pass). */
	void Service(Side a_side);

	/**
	 * @brief Start-up: a_drain runs at each of a_side's safe points while no world is open, for holders whose let-go arrives as events that only in-world
	 * frames apply. False when a_side has no room left.
	 */
	bool AddOutOfWorldDrain(Side a_side, void (*a_drain)());

	/** @brief Start-up, for a side that runs only when woken (the scene lane out of the world). */
	void SetWaker(Side a_side, void (*a_wake)());

	/**
	 * @brief Any thread. Written on the main thread or the scene lane, once every side has answered or two seconds have passed. A newer request replaces a
	 * pending one. a_keep is let go after.
	 */
	void RequestCensus(std::filesystem::path a_file, std::shared_ptr<const void> a_keep = {});

	bool CensusWritten();

	/** @brief A member that counts the live objects of its owner's type, for holders with no container to count. */
	template <class Tag>
	struct Live
	{
		Live() { alive.fetch_add(1, std::memory_order_relaxed); }
		Live(const Live&) { alive.fetch_add(1, std::memory_order_relaxed); }
		Live& operator=(const Live&) { return *this; }
		~Live() { alive.fetch_sub(1, std::memory_order_relaxed); }
		static std::uint64_t Alive() { return alive.load(std::memory_order_relaxed); }

	private:
		static inline std::atomic<std::uint64_t> alive{ 0 };
	};

	const char* Name(Bound a_bound);
	const char* Name(Side a_side);

	/**
	 * @brief The world's epoch: odd while a world is open, and raised at each begin and end. It is the stamp of a value handed between threads, read before
	 * the value is built. A value whose stamp is not Current goes to the slot's stale path. A post publishes, then checks; the end raises the epoch, then
	 * takes. One of the two sees the other, so no ended world's value stays posted. This and the reads below are for any thread.
	 */
	std::uint64_t WorldStamp();

	bool WorldOpen();

	/** @brief Whether a world was open once and none is now. */
	bool WorldLeft();

	/** @brief A world that is open stays as it is. */
	void BeginWorld();

	/** @brief Also true when no world was ever open. */
	bool Current(std::uint64_t a_stamp);

	/** @brief Main thread. Runs the Game side's ends and starts the settle check. False when no world is open. */
	bool EndWorld();

	/** @brief a_side's safe point: runs the side's ends once for the newest end, after the Game side's. Returns whether it ran them. */
	bool RunEnds(Side a_side);

	bool EndsDue(Side a_side);

	/** @brief The newest epoch a_side has run its ends for. */
	std::uint64_t Ended(Side a_side);

	/** @brief Whether the settle check after the newest end has finished, at zero or at its deadline. */
	bool Settled();

	/** @brief Pins that name no mirror record, and records a category walk could ask for that have no pin. */
	struct RecordCheck
	{
		std::uint64_t pinsWithoutRecord = 0;
		std::uint64_t recordsWithoutPin = 0;
	};

	void SetRecordCheck(Side a_side, RecordCheck (*a_check)());
}
