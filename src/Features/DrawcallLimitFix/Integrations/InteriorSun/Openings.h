#pragma once

// Detect Physical Openings: finds the holes in an interior's static shell (kFeatureShell) that let the sun in. Along each axis the sun
// comes from, one pass draws the shell's nearest depth into a grid and another finds the openings in it (OpeningsOrg.hlsl). That is one
// axis a frame, and only after the shell, the axis's side or a detection setting changed. An axis keeps its result until the next one is
// whole. The work memory exists only while an axis waits for its detection, the results while the cell detects openings.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRef.h"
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
		RenderGraph::BufferRef viewFrame;
		std::uint32_t openings = 0;
		std::uint32_t cells = 0;
		std::uint32_t tiles = 0;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		float clearance = 0.0f;
	};
	static_assert(sizeof(DrawBlock) == 20 * 4, "OpeningsOrg.hlsl's OpeningDraw is 20 words");

	/** @brief One axis's openings. The recording fills in the block's viewFrame and openings. */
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

	struct Kept
	{
		RenderGraph::Frame::DeclaredBuffer openings;
		RenderGraph::Frame::DeclaredBuffer arguments;
	};

	/** @brief Render thread, at CS's setup with the render graph. Declares the buffers and queues the programs. */
	void Setup();
	/** @brief Render thread, after Setup. */
	const Kept& Buffers();

	void RegisterPasses(Api::InstallContext& a_context, bool (*a_present)());

	/**
	 * @brief Render thread, in the shadow commit's hook, once a frame. a_direction is the sun's, into the room, or null while the frame has
	 * no sun cascade: then nothing is detected or drawn.
	 */
	Frame Commit(const Api::CommitContext& a_commit, const std::array<float, 3>* a_direction);

	/** @brief Render thread. Leaves a_run without a detection: a kept copy's run would find what an earlier frame stored for it. */
	void DropRun(const org::RunRef& a_run);

	/** @brief Render thread. */
	void Release();
}
