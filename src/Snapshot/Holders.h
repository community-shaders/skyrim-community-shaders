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

	/** @brief A holder's row. The strings are literals: the table keeps the pointers. */
	struct Row
	{
		const char* name = nullptr;  // "DCLF.Coordinator.Tracked"
		Bound bound = Bound::World;
		Side side = Side::Any;
		Count (*count)() = nullptr;
		const char* limit = nullptr;  // a Process row's limit in words: "fixed", "at most N", "trimmed to the recent peak"
		const char* holds = nullptr;  // what one item holds, for the reader of holders.json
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

	/** @brief Start-up: how to wake a side that runs only when woken (the scene lane out of the world), so it answers a request. */
	void SetWaker(Side a_side, void (*a_wake)());

	/**
	* @brief Any thread: counts every row and writes the table to a_file once every side has answered. A side that does not answer
	* within two seconds is written as unanswered. A request while one is pending replaces its file.
	*/
	void RequestCensus(std::filesystem::path a_file);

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
}
