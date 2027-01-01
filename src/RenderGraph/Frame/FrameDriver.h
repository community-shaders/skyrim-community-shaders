#pragma once

#include <functional>

#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/TapErrors.h"

#include <cstdint>
#include <string_view>

/**
* @brief The frame driver: builds each frame's description at Renderer::Begin and checks the declared frame's taps. The frame kind
* comes from the adopted snapshot (Snapshot/FrameSnapshot.h). A tap the description does not cover, or a segment whose tap never
* fired, is a tap error. OnBegin runs on the beginning thread, everything else on the render owner unless it says otherwise.
*/
namespace RenderGraph::Frame::Driver
{
	/** @brief Whether the scene renderer wants background jobs to take every worker, for a load. Set at static initialisation; may be null. */
	inline bool (*wantsWideBackground)() = nullptr;

	/** @brief Installs the driver's hooks, after the Bink hooks. */
	void Install();

	/** @brief In Renderer::Begin's detour, before the engine's Begin. */
	void OnBegin();

	/**
	* @brief Renderer::Begin's CS part: claims the render owner, adopts the snapshot with its resize event, then runs OnBegin. The render
	* thread runs it without Renderer::Lock. Other producers park that thread first, so Begins never overlap.
	*/
	void StartRendererFrame();

	/** @brief The engine's own Renderer::Begin body. Under Renderer::Lock. */
	void EngineBegin(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_flags);

	/**
	* @brief Whether a loading screen started in the current frame. The engine then drops the rest of its world work, so waits on that are
	* not tap errors. In a Begin the last frame is current until the new one is described.
	*/
	bool LoadStartedThisFrame();

	/** @brief The same for the frame before the current one. */
	bool LoadStartedLastFrame();

	/** @brief Around BSMoviePlayer::Tick: a Begin from there begins a Bink frame. */
	class MovieTickScope
	{
	public:
		MovieTickScope();
		~MovieTickScope();
		MovieTickScope(const MovieTickScope&) = delete;
		MovieTickScope& operator=(const MovieTickScope&) = delete;

	private:
		bool outer = false;
		bool outerNext = false;
	};

	/** @brief For native's render thread: its Begin adopts the newest published snapshot and publishes none of its own. */
	class GameSnapshotRenderScope
	{
	public:
		GameSnapshotRenderScope();
		~GameSnapshotRenderScope();
		GameSnapshotRenderScope(const GameSnapshotRenderScope&) = delete;
		GameSnapshotRenderScope& operator=(const GameSnapshotRenderScope&) = delete;

	private:
		bool outer = false;
	};

	/**
	* @brief Whether this thread is in a movie tick before its Begin. The tick then decodes and clears the framebuffer and main depth, which
	* belongs to the frame it is about to begin, not to Current().
	*/
	bool MovieFrameNext();

	/** @brief Before the first Begin, a main-menu frame with nothing declared. */
	const Description& Current();

	/** @brief A segment's end tap fired this frame. False for a repeat. */
	bool NoteTap(SegmentId a_segment, std::string_view a_tap);

	/** @brief A segment's recording was asked for. a_reason names what changed. */
	void NoteRecording(SegmentId a_segment, std::uint64_t a_frame, std::string_view a_reason);

	/** @brief A segment's schedule for a_slot switched to a new description after waiting a_lag frames. Rate-limited in the log. */
	void NoteSwitch(SegmentId a_segment, std::uint64_t a_frame, std::uint32_t a_slot, std::uint64_t a_lag, std::string_view a_what);

	/** @brief The running schedule leaves out a client's work: not drawn this frame if it may lag, else TapError::Untappable. */
	void NoteStepLag(SegmentId a_segment, std::string_view a_client, std::string_view a_what);
}
