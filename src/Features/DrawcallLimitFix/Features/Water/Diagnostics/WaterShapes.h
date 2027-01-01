#pragma once

// The diagnostic capture's water shapes: every water shape DCLF tracks, and why one was not drawn.
// - The census samples each shape at every walk's end: where it hangs, what hides it, what the LOD gate
//   holding its block waits for, and Core's verdict.
// - At the window's end the main view's visibility words are copied to the host. The colour segment writes a water object's word with the
//   test that dropped it (BuildDrawsCS), and the CPU repeats the frustum test.
// The words don't say what the mask or the surface left on the screen. While off, each call costs one relaxed load.

#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace SceneRenderer
{
	enum class WaitReason : std::uint8_t;
}

namespace DCLF::Features::Water::Shapes
{
	namespace Detail
	{
		inline std::atomic<bool> recording{ false };
	}

	/** @brief Any thread; a relaxed load. */
	inline bool Active() { return Detail::recording.load(std::memory_order_relaxed); }

	enum class Placement : std::uint8_t
	{
		Tile,          // Unified Water's distant tiles
		Lod,           // vanilla LOD water
		Procedural,    // under the water system's root
		CellOrStatic,  // cell water and water inside statics
		Count
	};

	/** @brief One tracked shape at a walk's end. The names are read during NoteWalk only. */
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
		std::uint8_t veto = 0;
		WaitReason waitWhy{};  // of its last wait
		bool waiting = false, classified = false, leafWaiting = false, resident = false;
		const char* hidden = nullptr;   // the nearest app-culled node at or above the shape, or null
		std::uint32_t hiddenDepth = 0;  // 0 is the shape itself
		std::uint64_t gate = 0;         // the LOD gate whose mark is on the shape or an ancestor, 0 for none
		bool gateIncoming = false;      // the mark is the gate's incoming side
		Lod::Gates::GateWait gateWait;
	};

	/** @brief Scene lane, at the end of a walk: every tracked water shape. */
	void NoteWalk(std::vector<Sample>& a_samples);

	/** @brief The capture's water/ section, the trace's files included. Install only. */
	void RegisterCapture(bool (*a_installed)());
}
