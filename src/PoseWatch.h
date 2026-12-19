#pragma once

/**
* @brief The pose watch (CS_POSE_WATCH=1, with the stall probe on): a diagnostic that counts, every second, the game updates and how
* many of them changed the player's animated pose and one nearby NPC's, with the longest time between two changes.
*
* Each update's end (Main::Update returned, the frame jobs joined) reads three bones of each actor (head, pelvis, right hand): their
* local transforms (what the animation graph wrote) and their world transforms relative to the actor's 3D root (what the scene graph
* update propagated, without the actor's own movement). The capture (the snapshot's build at Main::DrawFrame's call) reads the same, so
* the log tells which point a stale pose shows at. Three more checks find a skin drawn from two poses: the player's newest record
* against its skins' bones at both points (a bone written after the publish), the records of moving actors that kept some bones at the
* previous record's value, and the bones the player's skins share drawn apart after the presentation blend. One log line a second
* each. Off by default; every call returns at once with it off.
*/
namespace PoseWatch
{
	/** @brief Where in the update a sample is taken. */
	enum class Point : std::uint8_t
	{
		Capture,    // the snapshot's capture, game thread
		UpdateEnd,  // Main::Update's return, main thread
		kCount
	};

	/** @brief Whether CS_POSE_WATCH=1. Any thread. */
	bool On() noexcept;

	/** @brief Samples both actors' poses at a_point. Main thread. */
	void Sample(Point a_point) noexcept;

	/** @brief What happened to a move key (FrameValues' move events). */
	enum class KeyStep : std::uint8_t
	{
		Pushed,   // a move writer pushed it
		Drained,  // the producer drained it
		Mapped,   // and it names a kept mover
		kCount
	};

	/** @brief Counts a_step for a_key when it is a watched actor. Any thread. */
	void OnMoveKey(const void* a_key, KeyStep a_step) noexcept;

	/** @brief Where a watched actor's skinned item went in a sampling job (FrameValues' listing). */
	enum class ItemStep : std::uint8_t
	{
		DueMover,   // listed as a due mover
		Written,    // listed as a plan's written item
		SlotTaken,  // its slot was listed already this job
		NoPalette,  // listed without its palette (block taken or out of range)
		Sampled,    // sampled with its palette
		kCount
	};

	/** @brief Counts a_step for a skinned item under a watched actor's root. Any thread. */
	void OnItem(const RE::NiAVObject* a_geometry, ItemStep a_step) noexcept;

	/**
	* @brief DCLF's frame values sampled a skin's palette (a_rows float4 rows at a_current): counted when the skin is one of the watched
	* actors' (the first skin seen under each), with whether the rows changed since its last sample. The sampling job's thread.
	*/
	void OnPaletteSampled(const RE::BSGeometry& a_geometry, const float* a_current, std::uint32_t a_rows) noexcept;

	/** @brief One render's measure of the bones the player's skins share (FrameValues' drawn palettes). */
	struct SkinSeams
	{
		std::uint32_t blocks = 0, blending = 0;  // the player's palette blocks, and those in the presentation blend
		std::uint32_t shared = 0;                // bone pairs found in two blocks
		float maxGap = 0.0f;                     // the largest drawn translation difference of a pair, game units
		std::uint32_t rowsA = 0, rowsB = 0;      // the two blocks of that pair
		bool blendingA = false, blendingB = false;
	};

	/** @brief Counts a render's skin seams for the next log line. The upload's thread. */
	void OnSkinSeams(const SkinSeams& a_seams) noexcept;
}

#if defined(CS_RELEASE_PROFILE)
// Release builds compile the watch out.
namespace PoseWatch
{
	inline bool On() noexcept { return false; }
	inline void Sample(Point) noexcept {}
	inline void OnMoveKey(const void*, KeyStep) noexcept {}
	inline void OnItem(const RE::NiAVObject*, ItemStep) noexcept {}
	inline void OnPaletteSampled(const RE::BSGeometry&, const float*, std::uint32_t) noexcept {}
	inline void OnSkinSeams(const SkinSeams&) noexcept {}
}
#endif
