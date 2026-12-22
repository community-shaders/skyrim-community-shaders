#pragma once

// The diagnostic capture's water shapes: every water shape DCLF tracks, and why one was not drawn. It answers "this water is missing":
// - The water census (Scene/WaterSceneCensus.cpp) samples every tracked shape at each walk's end: where it hangs, its nearest
//   app-culled ancestor, the LOD gate that marks an ancestor, and Core's verdict, slot, veto, wait and residency.
// - At the window's end the main view's visibility words for the shapes' slots are copied to the host. The
//   colour segment writes a water object's word with the test that dropped it (BuildDrawsCS's deferred range block). The CPU repeats
//   the frustum test with the colour latch and the frame's placement rows.
// - The LOD gates' record (Features/Lod/LodGateTrace.h) says whether the gate holding a shape's block was still open.
// The words say what DCLF's water ranges culled, not what the mask or the surface draws then left on the screen.
// Off, each call costs one relaxed load. In every build.

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Water::Shapes
{
	namespace Detail
	{
		inline std::atomic<bool> recording{ false };
	}

	/** @brief True while a capture's window records. Any thread; a relaxed load. */
	inline bool Active() { return Detail::recording.load(std::memory_order_relaxed); }

	/** @brief Starts a recording, dropping an earlier one, and the LOD gates' record with it. Any thread. */
	void Begin();

	/** @brief Where a shape hangs (WaterSceneCensus.cpp's placements). */
	enum class Placement : std::uint8_t
	{
		Tile,          // Unified Water's distant tiles
		Lod,           // vanilla LOD water
		Procedural,    // under the water system's root
		CellOrStatic,  // cell water and water inside statics
		Count
	};

	/** @brief One tracked shape at a walk's end. The names point into the mirror's records and are read during NoteWalk only. */
	struct Sample
	{
		const void* geometry = nullptr;
		const char* name = nullptr;
		const char* parent = nullptr;
		const char* reference = nullptr;
		std::string chain;  // the ancestors' names up to the water root, nearest first
		Placement placement = Placement::CellOrStatic;
		const char* refusal = "";  // the port's classification
		std::uint32_t slot = ~0u, layerSlot = ~0u;
		std::uint8_t reason = 0;  // Core's candidate verdict (Ineligible)
		std::uint8_t veto = 0, waitCause = 0, waitWhy = 0;
		bool classified = false, leafWaiting = false, resident = false;
		const char* hidden = nullptr;  // the nearest app-culled node at or above the shape, or null
		std::uint32_t hiddenDepth = 0;  // 0 is the shape itself
		std::uint64_t gate = 0;         // the LOD gate whose mark is on the shape or an ancestor, 0 for none
		bool gateIncoming = false;      // the mark is the gate's incoming side
	};

	/** @brief Scene lane, at the end of a walk: every tracked water shape. */
	void NoteWalk(std::vector<Sample>& a_samples);

	/** @brief Render thread, at the window's end. Stops recording and submits the copy of the visibility words. */
	void End();
	/** @brief Render thread. Whether the words have come, or none will. */
	bool Read();
	/** @brief Render thread, after End: the folder's files, (name, text): shapes.txt, shapes.csv and lod-gates.csv. Empty when none ran. */
	std::vector<std::pair<std::string, std::string>> Files();

	/** @brief Render thread. Stops a recording without writing it. */
	void Cancel();
}
