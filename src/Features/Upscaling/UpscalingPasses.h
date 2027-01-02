#pragma once

#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Port.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

/**
* @brief Upscaling's own passes on the render graph. Render thread throughout.
*
* At the Upscale anchor: the masks the upscalers take, Streamline's evaluate, which writes the display pair's colour, and the display
* client, which fills what the evaluate did not write. At the UI stage's FrameGeneration step: the finished frame without the interface, then
* frame generation's inputs.
*/
class UpscalingPasses : public RenderGraph::Port<UpscalingPasses>
{
public:
	static constexpr std::string_view kName = "Upscaling";

	/** @brief SetupResources. Declares the textures and clients: the first frame revision registers them. A failure is fatal. */
	void Setup();

	/**
	* @brief Whether the frame's schedule holds the evaluate pass. After a size or move ends, the upscaler resumes before builds with it
	* switch in.
	*/
	bool EvaluateScheduled() const;

	static constexpr std::size_t kEvaluateImages = 6;
	/**
	* @brief Records the SDK's commands on the native list, a VkCommandBuffer or ID3D12GraphicsCommandList.
	* Images in order: colour in (kMAIN), colour out, depth, motion vectors, the reactive mask, the transparency mask. False when the SDK
	* refused, which is logged once a label.
	*/
	using EvaluateRecord = std::function<bool(void* a_nativeList, std::span<const RenderGraph::Engine::Native::ExternalImageInfo> a_images)>;

	/**
	* @brief Held around an SDK call recorded into a pass's list. Two frames' late recordings may run on two workers at once, and the
	* SDKs' evaluate and tag calls for one context are made one at a time.
	*/
	static std::mutex& SdkRecordMutex();

	/** @brief For the next Run. a_record runs once, in the evaluate pass's Record, on whichever thread records it. */
	void QueueEvaluate(std::string a_label, EvaluateRecord a_record);

	/**
	* @brief Runs frame generation's passes now: the hudless colour, which is the finished frame without the interface (the back buffer, or
	* with HDR output on HDR Display's composite of the scene alone, in the presented 10-bit format; FFX subtracts one from the other), then
	* the inputs pass. a_record runs once, in that pass's Record, on whichever thread records the UI stage. Images in order: kMAIN's depth,
	* motion vectors, hudless. False when the passes cannot run this frame: their build has not switched in yet.
	*/
	bool QueueFrameGenInputs(std::string a_label, EvaluateRecord a_record);

	/** @brief What became of a frame's upscale. */
	enum class Outcome : std::uint8_t
	{
		Upscaled,
		NoSdk,         // no SDK upscaler is the method
		Suspended,     // Upscaling::IsUpscalerSuspended
		NotScheduled,  // EvaluateScheduled was false
		Skipped,       // the evaluate was not queued
		NotRun,        // it was queued, and the anchor did not run
	};

	/**
	* @brief Render thread, once in a world frame: runs the Upscale anchor, with the evaluate if one is queued. The display pair is filled
	* from kMAIN and depth where nothing upscaled. Notes a_outcome for DescribeFrame. False when the world has the display's size and
	* nothing upscales it, so what draws next needs no other size.
	*/
	bool Run(Outcome a_outcome);

	/** @brief One line on a render frame's outcome, for captures and the flicker watch. Kept for the last 256 render frames. */
	static std::string DescribeFrame(std::uint64_t a_frame);
	~UpscalingPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<UpscalingPasses>;
	UpscalingPasses();

	std::unique_ptr<Impl> impl;
};
