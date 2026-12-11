#pragma once

// FlickerScope's CPU half: the readback's layout, the gates that turn flagged cells into events, event keys and JSON, and the
// feature dump's records for offline replay. Plain C++ with no CS, ORG or D3D includes, so tests/FlickerScopeCore builds it alone.
// docs/development/plans/flickerscope.md describes the detector.

#include <array>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace FlickerScope::Core
{
	/** @brief The readback list's header, in 32-bit words. The items start after it. Mirrors package/Shaders/FlickerScope/Common.hlsli. */
	inline constexpr std::uint32_t kHeaderWords = 192;
	/** @brief One flagged cell in the list, in 32-bit words. */
	inline constexpr std::uint32_t kItemWords = 8;
	inline constexpr std::uint32_t kHistogramBins = 16;
	/** @brief The luma grid each frame's dHash is taken from: 9 columns, 8 rows. */
	inline constexpr std::uint32_t kGridX = 9, kGridY = 8;
	inline constexpr std::uint32_t kMaxHold = 8;

	/** @brief Header words. Luma sums are in 1/255 units. */
	enum HeaderWord : std::uint32_t
	{
		kCount = 0,       // items appended (may pass the list's capacity)
		kStamp = 1,       // the readback's stamp for the run
		kValidCells = 2,  // cells with enough valid pixels to test
		kRawFlagged = 3,  // cells over their threshold, before the blink cap
		kLumaSum = 4,     // the newest frame's analysis luma, summed
		kPixels = 5,      // its analysis pixels
		kDarkPixels = 6,  // its pixels under the blank luma
		kTested = 7,      // 1 when the detect pass tested a frame this run
		kHistogram = 8,   // 16 luma bins
		kGrid = 24,       // 9x8 luma sums for the dHash
		kGridCount = 96,  // 9x8 pixel counts
		kHeaderEnd = 96 + kGridX * kGridY,
	};
	static_assert(kHeaderEnd <= kHeaderWords);

	/** @brief Item words, as the detect pass appends them. */
	enum ItemWord : std::uint32_t
	{
		kItemCell = 0,       // y << 16 | x
		kItemPacked = 1,     // hold (4 bits) | valid fraction * 255 << 8 | luma share * 255 << 16 | suspect << 24 | near << 25
		kItemScore = 2,      // float
		kItemThreshold = 3,  // float
		kItemNoise = 4,      // float: the cell's noise floor before this frame
		kItemResidualMv = 5,
		kItemResidualCam = 6,
		kItemBlink = 7,
	};

	/** @brief The analysis grid an instance runs on. */
	struct Layout
	{
		std::uint32_t analysisWidth = 0, analysisHeight = 0;
		std::uint32_t cellPx = 8;  // analysis pixels a cell side
		std::uint32_t cellsX = 0, cellsY = 0;
		std::uint32_t displayWidth = 0, displayHeight = 0;
		std::uint32_t maxHold = 3;
	};

	/** @brief The CPU gates' settings. */
	struct Tuning
	{
		std::uint32_t minArea = 2;           // cells a weak component needs
		float strongRatio = 2.5f;            // a component this far over its floor may be one cell
		float minRatio = 2.0f;               // a local event's strongest cell must pass its threshold this many times
		float strongSpike = 1e9f;            // a local event spiking this far (absolute) skips the ratio and area gates
		std::uint32_t mergeGap = 2;          // components of one window this few cells apart are one event
		std::uint32_t isolationFrames = 30;  // cells that fired this recently are periodic, not reported
		float widespreadFraction = 0.25f;    // flagged share of valid cells that makes a frame widespread
		float flashSpike = 0.05f;            // global A-B-A on mean luma (0-1) that makes a flash
		float blankLuma = 0.02f;             // a frame this dark on average, or
		float blankDark = 0.98f;             // with this share of dark pixels, is blank
		float blankFlat = 0.98f;             // or with this share of its pixels in one histogram bin
	};

	/** @brief A frame's identity, recorded when its run was committed. */
	struct FrameIds
	{
		std::uint64_t serial = 0;   // the instance's frame counter: consecutive frames differ by one
		std::uint32_t present = 0;  // State::frameCount
		std::uint64_t renderFrame = 0;
		std::uint64_t snapshot = 0;
		std::int64_t pathKey = 0;    // game frames since the instance started (snapshot - start snapshot)
		std::array<float, 3> eye{};  // the camera position the frame drew from
		bool valid = false;
	};

	/** @brief What the header says about the newest frame and the frame under test. */
	struct FrameStats
	{
		float meanLuma = 0.0f;
		float darkFraction = 0.0f;
		std::array<float, kHistogramBins> histogram{};  // shares
		std::array<float, kGridX * kGridY> grid{};      // mean luma per grid cell
		std::uint32_t validCells = 0;
		std::uint32_t rawFlagged = 0;
		std::uint32_t listed = 0;  // items appended
		bool overflow = false;     // more items than the list holds
		bool tested = false;
	};

	/** @brief One flagged cell. */
	struct Cell
	{
		std::uint32_t x = 0, y = 0, hold = 1;
		float score = 0.0f, threshold = 0.0f, noise = 0.0f;
		float residualMv = 0.0f, residualCam = 0.0f, blink = 0.0f;
		float lumaShare = 0.0f, validFraction = 0.0f;
		bool suspect = false;
		bool nearHold = false;  // the held frame has geometry close to the eye where the baseline is far (Detect.cs.hlsl)
	};

	/**
	* @brief Decodes one readback: a_words holds the header and min(count, capacity) items. Cells outside a_layout are dropped.
	* @return False when a_words is shorter than the header.
	*/
	bool Decode(std::span<const std::uint32_t> a_words, std::uint32_t a_capacity, const Layout& a_layout, FrameStats& a_stats, std::vector<Cell>& a_cells);

	struct EventFrame
	{
		std::string role;  // before2, before, hold1..holdN, after, after2
		FrameIds ids;
	};

	/** @brief A rect in cells, [x0, x1) by [y0, y1). */
	struct CellRect
	{
		std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
	};

	struct Event
	{
		std::uint64_t id = 0;
		std::string kind;  // local, widespread, flash, blank
		std::uint32_t hold = 1;
		float spike = 0.0f;
		float ratioOverFloor = 0.0f;
		CellRect cells;
		std::array<std::uint32_t, 4> rectPx{};  // display pixels: x, y, width, height
		std::array<float, 4> rectNorm{};        // the same over the display size
		std::vector<EventFrame> frames;
		std::uint64_t testSerial = 0;  // the first held frame's serial
		std::int64_t pathKey = 0;
		std::array<float, 3> eye{};
		std::uint64_t dhashB = 0, dhashA = 0;
		float lumaShare = 0.0f;
		bool suspect = false;
		bool nearHold = false;  // most of its cells are near (Cell::nearHold): likely geometry passing the camera, not a flicker
		float validFraction = 0.0f;
		std::uint32_t cellCount = 0;
		std::string crop;  // the crop strip's path in the instance folder, when one came back
	};

	/** @brief A 64-bit dHash of a 9x8 luma grid: bit (y * 8 + x) is set when column x is darker than column x + 1. */
	std::uint64_t DHash(std::span<const float> a_grid9x8);

	/** @brief The Hamming distance of two hashes. */
	std::uint32_t Hamming(std::uint64_t a_left, std::uint64_t a_right);

	/** @brief The event key: FNV-1a of the path key quantized to 8 game frames, the rect center on a 16x9 grid, and the kind. */
	std::uint64_t EventId(std::int64_t a_pathKey, float a_centerX, float a_centerY, std::string_view a_kind);

	/** @brief One events.jsonl line, without the newline. */
	std::string ToJson(const Event& a_event, std::string_view a_instance);

	/** @brief The gates' counts, for the report. */
	struct Counters
	{
		std::uint64_t frames = 0;  // readbacks fed
		std::uint64_t tested = 0;  // frames the detect pass tested
		std::uint64_t validCells = 0;  // testable cells summed over the tested frames
		std::uint64_t rawFlagged = 0;  // cells over their threshold summed over the tested frames, before the blink cap
		std::uint64_t cells = 0;   // flagged cells read
		std::uint64_t components = 0;
		std::uint64_t droppedArea = 0;      // weak components too small
		std::uint64_t droppedPeriodic = 0;  // components whose cells fired recently
		std::uint64_t droppedBaseline = 0;  // local events whose baselines or held frames a frame-level event covers
		std::uint64_t events = 0;
		std::uint64_t gaps = 0;  // frames missing from the history when an event needed them
	};

	/**
	* @brief Turns each frame's flagged cells into events. Feed the readbacks in serial order. The readback of frame T carries T's own
	* stats (it was ingested in that run) and the cells tested for the hold that starts at s = T - (maxHold + 1): every frame from
	* s - 2 to T is ingested by then.
	*
	* A local event is held back until no frame-level event (blank, flash, widespread) can still cover one of its frames. A baseline
	* that is itself an outlier breaks the return-to-baseline test: a blank b leaves D(b, a) at a's luma, which no longer cancels
	* the reprojection error between the hold and a, so textured cells score in every window next to the frame-level event. The
	* frame-level event covering after2 (s + h + 1) starts there at the latest, so every local event waits for the test of
	* s + maxHold + 2 and comes out maxHold + 2 frames late, in its test's order.
	*/
	class Gates
	{
	public:
		Gates(const Layout& a_layout, const Tuning& a_tuning);

		/** @brief a_newest is frame T's identity, a_stats its readback's header, a_cells its flagged cells. */
		std::vector<Event> Feed(const FrameIds& a_newest, const FrameStats& a_stats, std::span<const Cell> a_cells);

		/** @brief The local events still held back, at the end of a run: no later frame-level event can cover them now. */
		std::vector<Event> Flush();

		const Counters& Count() const { return counters; }
		const Layout& GetLayout() const { return layout; }

		/** @brief The serial of the first held frame a readback of frame a_newest tests. */
		std::uint64_t TestSerial(std::uint64_t a_newest) const { return a_newest - (layout.maxHold + 1); }

	private:
		struct Seen
		{
			FrameIds ids;
			FrameStats stats;
		};

		const Seen* Find(std::uint64_t a_serial) const;
		std::vector<EventFrame> Frames(std::uint64_t a_start, std::uint32_t a_hold);
		/** @brief A frame-level event (flash or blank) for the hold starting at a_start, or none. */
		std::optional<Event> Global(std::uint64_t a_start);
		void Finish(Event& a_event, std::uint64_t a_start);
		/** @brief The events of the test of a_start: frame-level ones, or the local components. */
		std::vector<Event> Test(std::uint64_t a_start, const FrameStats& a_stats, std::span<const Cell> a_cells);
		/** @brief Whether a frame-level event covers any frame of a local event's window, baselines included. */
		bool Covered(const Event& a_event) const;
		/** @brief Moves the held local events no frame-level event can cover any more (all of them with a_all) into a_out. */
		void Release(std::uint64_t a_start, bool a_all, std::vector<Event>& a_out);

		Layout layout;
		Tuning tuning;
		Counters counters;
		std::map<std::uint64_t, Seen> history;
		std::vector<std::uint64_t> lastFired;            // per cell: the start serial it last fired at, or kNever
		std::vector<Event> waiting;                      // local events waiting for the frame-level tests of their after frames
		std::map<std::uint64_t, std::uint64_t> covered;  // frame-level events' held frames: first serial to last
		static constexpr std::uint64_t kNever = ~0ull;
	};

	/** @brief Whether a frame's stats look blank: near black, or nearly all one luma. */
	bool Blank(const FrameStats& a_stats, const Tuning& a_tuning);

	// The feature dump (Desc::dumpFeatures): every readback with its frame's identity, for replay through Gates.

	/** @brief Appends one record. */
	void WriteRecord(std::ostream& a_out, const FrameIds& a_ids, std::span<const std::uint32_t> a_words);

	/** @brief Reads the next record. False at the end or on a short record. */
	bool ReadRecord(std::istream& a_in, FrameIds& a_ids, std::vector<std::uint32_t>& a_words);
}
