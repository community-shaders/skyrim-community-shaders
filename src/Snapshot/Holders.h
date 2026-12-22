#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>

/**
* @brief The table of everything in CS that holds object lifetimes.
*
* Every holder (a container of engine references, publications, GPU resources, a pool) registers one row at start-up: its name,
* what its holds are bound to, the thread side its count runs on, and a count function. The table is the inventory: the
* `holders-json` test command and the DCLF diagnostic capture write it as holders.json, each row counted on its own side.
*
* Rows count on request only. No holder keeps a counter for the census: a count reads container sizes at the side's safe
* point, so it never races the holder and costs nothing in between.
*
* Load and World are scopes with epochs. A row bound to a scope names its end: the function that lets go of its holds, the side it runs
* on and its place in EndOrder. End runs the Game side's ends; the render side and the scene lane run theirs at their next safe point
* (RunEnds). After a world's end every side records that it ran its ends, then the settle check counts
* the World rows every 30 main-thread ticks until all read zero ("[HOLDERS] world N released in F frames") or 600 render frames
* passed ("[HOLDERS] held past world end: <row> ..."). The test runs fail on the second line.
*
* docs/development/lifetimes.md describes the rules a holder follows and how to add one.
*/
namespace Snapshot::Holders
{
	/** @brief What a row's holds are bound to: the event that must let go of them. */
	enum class Bound : std::uint8_t
	{
		Frame,    // until a render frame's GPU work is done; the retire lanes let go of them
		Load,     // from a load's start to its settle
		World,    // from the first world frame to the world's end
		Record,   // as long as the scene mirror (or the engine object it keys) records the object
		Process,  // caches, pools, persistent targets: never ended, so the row states its limit
	};

	/** @brief Where a row's count runs. */
	enum class Side : std::uint8_t
	{
		Game,       // the game's main thread, at the engine lane's drain
		Render,     // the render side, at the render lane's drain
		SceneLane,  // DCLF's scene pass, between its passes' work
		Any,        // any thread: the count reads atomics or takes the holder's own lock
	};

	inline constexpr std::size_t kSides = 4;

	/** @brief A row's count. A zero bytes or oldest means the holder cannot say. */
	struct Count
	{
		std::uint64_t items = 0;
		std::uint64_t bytes = 0;
		std::uint64_t oldest = 0;  // the scope epoch or render frame of its oldest item
	};

	/**
	* @brief When a row's end runs among its side's ends. Ends run in this order on each side, each function once however many rows
	* name it. The list is the one place that orders a world's end.
	*/
	enum class EndOrder : std::uint8_t
	{
		// Game side, in End(World): the main thread, before the render side can see the end.
		GameTickets,          // the game ticket and the recent tickets, which keep the world's scenes and frames
		FrameViewGame,        // the frame view's game half: its installed publication, frame plans and class members
		EntryOwnership,       // what the handoff owns, reported gone to its listeners
		SceneFragment,        // the scene fragment on the post
		IndirectDrawsWrites,  // the indirect draws' game-side writes
		FrameValues,          // the frame values' plans and chain
		LoadedCapture,        // the loaded-capture table
		LatePoses,            // the late pose overrides
		Skin,                 // the skin renderer's geometries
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

	/** @brief A holder's row. The strings are literals: the table keeps the pointers. */
	struct Row
	{
		const char* name = nullptr;  // "DCLF.Coordinator.Tracked"
		Bound bound = Bound::World;
		Side side = Side::Any;
		Count (*count)() = nullptr;
		const char* limit = nullptr;  // a Process row's limit in words: "fixed", "at most N", "trimmed to the recent peak"
		std::uint64_t maxItems = 0;  // a Process row's limit as a count, logged once when passed; 0 when the limit is not a count
		// A release queue: an oldest item (Count::oldest, any unit) that stays the oldest for 600 render frames is logged as stuck.
		bool watch = false;
		// Why a Process row's count may differ between two equal rounds (an allocator's layout, a time window, what is loaded now).
		// The census writes it, and a steady check skips the row.
		const char* varies = nullptr;
		const char* holds = nullptr;  // what one item holds, for the reader of holders.json
		// A World or Load row's end: what lets go of its holds when the scope ends, run on endSide in order. Rows that one end empties
		// name the same function. A row bound to a scope with no end is logged as an error at the scope's end.
		void (*end)() = nullptr;
		Side endSide = Side::Game;
		EndOrder order = EndOrder::Default;
	};

	/**
	* @brief Start-up only (a static initializer may call it): adds a_row to the table. Returns true, so a file can register with
	* `static const bool registered = Holders::Register({...});`.
	*/
	bool Register(const Row& a_row);

	/**
	* @brief a_side's safe point. Answers a pending count request with that side's rows. The engine lane's drain calls it for
	* Game, the render lane's drain for Render, the scene pass for SceneLane.
	*/
	void Service(Side a_side);

	/**
	* @brief Start-up: a_drain runs at each of a_side's safe points while no world is open. For holders whose let-go arrives as events
	* that the in-world frames apply: out of the world those frames stop, and the events the world's unload sends would wait for the next
	* world. Returns false when a_side has no room left.
	*/
	bool AddOutOfWorldDrain(Side a_side, void (*a_drain)());

	/** @brief Start-up: how to wake a side that runs only when woken (the scene lane out of the world), so it answers a request. */
	void SetWaker(Side a_side, void (*a_wake)());

	/**
	* @brief Any thread: counts every row and writes the table to a_file once every side has answered. A side that does not answer
	* within two seconds is written as unanswered. A request while one is pending replaces its file. a_keep is let go once the file is
	* written or replaced.
	*/
	void RequestCensus(std::filesystem::path a_file, std::shared_ptr<const void> a_keep = {});

	/** @brief Whether the last requested census was written. */
	bool CensusWritten();

	/**
	* @brief A member that counts the live objects of its owner's type, for holders with no container to count (a publication, a
	* ticket): each owner type passes its own tag. One relaxed atomic per object made, so only for objects made per frame or per pass.
	*/
	template <class Tag>
	struct Live
	{
		Live() { alive.fetch_add(1, std::memory_order_relaxed); }
		Live(const Live&) { alive.fetch_add(1, std::memory_order_relaxed); }
		Live& operator=(const Live&) { return *this; }
		~Live() { alive.fetch_sub(1, std::memory_order_relaxed); }
		/** @brief Any thread: how many are alive. */
		static std::uint64_t Alive() { return alive.load(std::memory_order_relaxed); }

	private:
		static inline std::atomic<std::uint64_t> alive{ 0 };
	};

	/** @brief The name of a_bound or a_side, as holders.json writes it. */
	const char* Name(Bound a_bound);
	const char* Name(Side a_side);

	/** @brief A scope whose end lets go of its rows' holds. */
	enum class Scope : std::uint8_t
	{
		Load,   // a loading screen
		World,  // DCLF's world: its first ticket to its LeaveWorld
	};

	/** @brief Any thread: the scope's epoch. Odd while the scope is open; each Begin and each End raises it. */
	std::uint64_t Epoch(Scope a_scope);

	/** @brief Any thread: whether the scope is open. */
	bool Open(Scope a_scope);

	/**
	* @brief Opens the scope. A World that is open stays as it is. A Load that is open starts a new load: a loading screen that begins
	* inside another counts as one more load.
	*/
	void Begin(Scope a_scope);

	/** @brief Any thread: whether the scope was open once and is closed now. */
	bool Left(Scope a_scope);

	/**
	* @brief Any thread: the stamp a value handed between threads carries, read before the value is built: the world's epoch.
	* A value is current while the world it was stamped in is the open one (or no world was ever open). One that is not belongs to an
	* ended world: whoever posts or takes it hands it to the slot's stale path instead of using it. The post publishes, then checks;
	* the end raises the epoch, then takes: one of the two sees the other, so no ended world's value stays posted.
	*/
	std::uint64_t WorldStamp();
	/** @brief Any thread: whether a value stamped a_stamp belongs to the open world (see WorldStamp). */
	bool Current(std::uint64_t a_stamp);

	/**
	* @brief Main thread: closes the scope, runs the Game side's ends, wakes the sides that wait to be woken and starts the settle
	* check. Returns false, doing nothing, when the scope is closed.
	*/
	bool End(Scope a_scope);

	/**
	* @brief a_side's safe point: runs the side's ends once for the newest end, also when a new scope began since, and records that it
	* did. Another side's ends wait for the Game side's. Returns whether it ran them.
	*/
	bool RunEnds(Scope a_scope, Side a_side);

	/** @brief Any thread: whether a_side's ends for the scope's newest end are due: not run yet, and the Game side's ran. */
	bool EndsDue(Scope a_scope, Side a_side);

	/** @brief Any thread: the newest epoch a_side has run its ends for. */
	std::uint64_t Ended(Scope a_scope, Side a_side);

	/**
	* @brief Any thread: whether the settle check after the scope's newest end has finished, either with every row bound to the scope
	* at zero or at its deadline. False while the scope is open or before its first end. The test runner's "holders-released" wait.
	*/
	bool Settled(Scope a_scope);

	/**
	* @brief CS_HOLDERS_STRESS: the frames a world's end holds back what it lets go of on the frame lane, and the scene it took from the
	* post, so the late orders (the last holder dying after the scene lane's last pass, a scene posted after the end) happen every run.
	* 0 when unset.
	*/
	std::uint64_t StressFrames();

	/** @brief Any thread: whether the world ended and the render side has not run its ends yet. */
	bool WorldEnding();

	/** @brief What the record check found: pins that name no mirror record, and records a category walk could ask for with no pin. */
	struct RecordCheck
	{
		std::uint64_t pinsWithoutRecord = 0;
		std::uint64_t recordsWithoutPin = 0;
	};

	/** @brief Start-up: the record check, run on a_side's safe point when the settle check counts. */
	void SetRecordCheck(Side a_side, RecordCheck (*a_check)());
}
