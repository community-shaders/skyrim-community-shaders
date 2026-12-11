#pragma once

// FlickerScope: an instanced, reprojected A-B-A flicker detector for test runs (docs/development/plans/flickerscope.md).
//
// An instance watches one per-frame texture on the render graph. It keeps a short ring of analysis frames on the GPU, aligns them
// to one view, tests every pixel for change that leaves and comes back within maxHold frames, gates the result per 8x8 cell against
// a noise floor learnt per cell, and reads back only a header and the flagged cells. A CPU worker groups the cells into events and
// writes <run>/flickerscope/<name>/events.jsonl. Graph modes only; not in Release builds. It depends on no feature: the test steps
// (flicker-scope, flicker-scope-stop) and the scene-ready tap are its only ways in.

#if !defined(CS_RELEASE_PROFILE)

#	include <cstdint>
#	include <filesystem>
#	include <string>
#	include <string_view>
#	include <vector>

namespace FlickerScope
{
	/** @brief How the ring's frames are aligned to the view under test. */
	enum class Motion : std::uint8_t
	{
		Mv,      // the engine's motion vectors, chained backward and inverted forward
		Camera,  // depth and each frame's camera: exact for static geometry
		None,    // no warp: sources without meaningful motion (shadow maps, UI)
	};

	/** @brief The debug injector: artifacts written into the instance's analysis copy at known frames, never into the shown frame. */
	struct Injector
	{
		bool enabled = false;
		std::uint64_t seed = 1;
		std::uint32_t period = 120;  // frames between artifacts
		// Kinds, as bits: 1 blank, 2 flash, 4 vanish, 8 blip, 16 shadow.
		std::uint32_t kinds = 31;
	};

	struct Desc
	{
		std::string name;
		// An engine colour target (RE::RENDER_TARGETS) as it stands after the ImageSpace chain, or -1 for the clean scene:
		// kFRAMEBUFFER before the UI draws.
		std::int32_t sourceTarget = -1;
		Motion motion = Motion::Mv;
		std::uint32_t maxHold = 3;           // 1-8
		float analysisScale = 0.5f;          // of the display size
		float absFloor = 0.05f;              // the smallest cell score that flags, in YCoCg distance (0-1 luma)
		float ratio = 4.0f;                  // a score must pass this many times the cell's noise floor
		float blinkCap = 0.2f;               // a cell whose blink rate passes this is quiet
		float minValid = 0.5f;               // the share of a cell's pixels that must be aligned
		float depthTolerance = 0.03f;        // a reprojected baseline's position may differ by this share of its distance
		std::uint32_t minArea = 2;           // cells a weak event needs
		float strongRatio = 2.5f;            // an event this far over its floor may be one cell
		float minRatio = 2.0f;               // a local event's strongest cell passes its threshold this many times
		std::uint32_t isolationFrames = 30;  // cells that fired this recently are periodic
		std::uint32_t warmFrames = 30;       // tested frames that only learn the floors before any cell may flag
		std::filesystem::path outDir;
		bool fingerprint = true;
		bool dumpFeatures = false;  // every readback into features.bin, for tests/FlickerScopeCore's replay
		Injector injector;
	};

	/**
	* @brief Any thread (a step runs at Present). Queues a start for the next OnSceneReady, which logs it if it fails there. False with
	* a_error when the name is taken, every slot is taken or the graph is off.
	*/
	bool Start(const Desc& a_desc, std::string& a_error);

	/** @brief Any thread. Queues a stop of the named instance, or of all for an empty name; the stop finishes its files. */
	bool Stop(std::string_view a_name, std::string& a_error);

	/** @brief The exit report: stops every instance on the render thread, or finishes their files from any other. */
	void StopAtExit();

	/**
	* @brief Render thread: Upscaling's Main_PostProcessing after the ImageSpace chain. Applies the queued starts and stops, then runs
	* the active instances' passes.
	*/
	void OnSceneReady();

	/** @brief The test steps, from Testing's command registration. */
	void RegisterCommands();
}

#endif
