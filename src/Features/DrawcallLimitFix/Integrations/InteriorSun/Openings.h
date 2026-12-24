#pragma once

// Interior Sun's physical opening detection on the render graph (Detect Physical Openings, OpeningsOrg.hlsl): the holes in an
// interior's static shell that let the sun in. Drawcall Limit Fix's tables name the shell (kFeatureShell). Along each axis the sun comes from, a
// pass draws the shell's nearest depth into a grid and another finds the openings in it, one axis a frame, on the frames where the
// shell, the axis's side or a detection setting changed. Each axis keeps its result until its next one is whole. The window entry
// maps draw the kept openings every frame (WindowEntries.cpp).
//
// The grids' work memory exists only while an axis waits for its detection (Vars::InteriorSunOpeningsWork), the kept results while the
// cell detects openings (Vars::InteriorSunOpenings).

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Frame/Declare.h"
#include "SceneRenderer/Api/Feature.h"

#include <Render/RunRef.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace DCLF::Integrations::InteriorSun::Openings
{
	/** @brief Must match OpeningDraw in OpeningsOrg.hlsl. */
	struct DrawBlock
	{
		float toWorld[3][4]{};  // rows: grid cell in xy and rim depth in z, to the world
		std::uint32_t viewFrame[2]{};
		std::uint32_t openings = 0;
		std::uint32_t cells = 0;
		std::uint32_t tiles = 0;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		float clearance = 0.0f;
	};
	static_assert(sizeof(DrawBlock) == 20 * 4, "OpeningsOrg.hlsl's OpeningDraw is 20 words");

	/** @brief One axis's openings: viewFrame and openings are the recording's to fill. The draw's counts are at argumentsOffset. */
	struct Draw
	{
		DrawBlock block;
		std::uint64_t argumentsOffset = 0;
	};

	/** @brief What a shadow commit has of the cell's openings. */
	struct Frame
	{
		bool wanted = false;  // the cell detects openings, so the sun only enters by them and by the panes
		bool ready = false;   // every axis the sun comes from has a result
		std::vector<Draw> draws;
	};

	/** @brief The kept results' buffers, for the pass that draws them. */
	struct Kept
	{
		RenderGraph::Frame::DeclaredBuffer openings;
		RenderGraph::Frame::DeclaredBuffer arguments;
	};

	/** @brief Render thread, at CS's setup with the render graph. Declares the buffers and queues the programs. */
	void Setup();
	/** @brief Render thread, after Setup. */
	const Kept& Buffers();

	/** @brief The two detection passes, which the schedule names before the window entries. */
	void RegisterPasses(Api::InstallContext& a_context, bool (*a_present)());

	/**
	 * @brief Render thread, in the shadow commit's hook, once a frame. Follows the shell and starts an axis's detection when one is due.
	 * a_direction is the sun's, into the room, or null while the frame has no sun cascade: then nothing is detected or drawn.
	 */
	Frame Commit(const Api::CommitContext& a_commit, const std::array<float, 3>* a_direction);

	/** @brief Render thread. Leaves a_run without a detection. A kept copy's run finds what an earlier frame stored for it. */
	void DropRun(const org::RunRef& a_run);

	/** @brief Render thread. Forgets the shell and the results, and lets go of the memory. */
	void Release();
}
