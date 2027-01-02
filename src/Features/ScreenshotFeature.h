#pragma once

#include "Feature.h"
#include "Features/Screenshot/ScreenshotPasses.h"
#include "Features/Screenshot/SdrPicture.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/HostCopy.h"
#include "Utils/Subrect.h"
#include <DirectXTex.h>
#include <ORGModuleServices/Async/LatestSlot.h>
#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <vector>

struct ScreenshotFeature : public Feature
{
	virtual ~ScreenshotFeature();
	virtual std::string GetName() override { return "Screenshot"; }
	virtual std::string GetDisplayName() override { return T("feature.screenshot.name", "Screenshot"); }
	virtual std::string GetShortName() override { return "Screenshot"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }

	/** @brief Returns true, indicating this feature's settings are always visible in the menu. */
	virtual bool IsInMenu() const override;

	/** @brief Draws the ImGui settings UI for screenshot path, format, crop, and hotkey configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& a_json) override;
	virtual void SaveSettings(json& a_json) override;
	/** @brief Called after all features are loaded: applies the vanilla screenshot setting. */
	virtual void PostPostLoad() override;
	virtual void SetupResources() override;

	/** @brief Once the frame is submitted, before its present: copies it for a pending capture, and hands finished copies to the lane. Render thread. */
	void ProcessCaptureRequest();
	/** @brief After the ImageSpace chain, before the UI: copies the clean scene for a user's pending capture or the crop preview. */
	void SnapshotCleanSceneOnGraph();
	/**
	 * @brief Drops a queued vanilla Multi-Screenshot (Ctrl+PrintScreen) while vanilla screenshots are disabled.
	 * Its TestCameraPath mode locks game time to 33 ms per frame, speeding the game up. Call after input dispatch.
	 */
	void SuppressVanillaMultiScreenshot() const;
	/**
	 * @brief Any thread: saves the back buffer of the next Present whose frame renders snapshot a_minSnapshot or newer to a_outputPath (with the
	 * format's extension), for scripted runs. Requests are taken in order, without the user's crop. a_engineTarget (RE::RENDER_TARGETS)
	 * copies that target instead of the frame, as the frame left it. a_keep is let go once the file is saved or the capture failed.
	 */
	void RequestCapture(std::filesystem::path a_outputPath, std::uint64_t a_minSnapshot = 0, std::int32_t a_engineTarget = -1, std::shared_ptr<const void> a_keep = {});
	/** @brief Gets opaque R8G8B8A8_UNORM pixels at the display's size, in SDR with HDR on too, or null when they could not be had. */
	using PictureCallback = std::function<void(std::shared_ptr<const DirectX::ScratchImage>)>;
	/**
	 * @brief Any thread: gives a_onPicture the pixels of the first frame that renders snapshot a_minSnapshot or newer. a_withoutInterface leaves out the
	 * interface and the overlays; a frame that has no scene without them, such as the main menu's, is given as it is shown. One at a time: ask again only
	 * once a_onPicture was called. It runs on a worker or the render thread.
	 */
	void RequestPicture(std::uint64_t a_minSnapshot, bool a_withoutInterface, PictureCallback a_onPicture);
	/** @brief Render thread: the user's capture is asked for and not taken yet. */
	bool UserCapturePending() const;
	/** @brief Any thread: a RequestCapture capture is still to be saved. */
	bool ScriptedCapturesPending() const { return scriptedInFlight.load(std::memory_order_acquire) != 0; }
	bool applyCropToScreenshot = true;

	// Settings
	std::string screenshotPath = "Screenshots";
	// HDR PNG quantization (7-16); used when HDR Display captures the back buffer.
	unsigned int hdrPngBitDepth = 11;
	bool hdrUseAvif = false;
	// Strip cICP from HDR PNGs so Discord falls back to the embedded ICC profile.
	bool fixDiscordHdr = true;
	// SDR output.
	bool sdrUsePng = true;
	// After save, put the file path on the clipboard (CF_HDROP).
	bool copyToClipboard = true;
	// Suppress the game's own PrintScreen capture by clearing bAllowScreenShot in memory, and its Multi-Screenshot.
	bool disableVanillaScreenshot = true;

	// Any thread: the user's capture.
	std::atomic<bool> captureRequested{ false };
	// RequestCapture's captures not yet saved or failed.
	std::atomic<std::uint32_t> scriptedInFlight{ 0 };

private:
	struct PendingScreenshot
	{
		DirectX::ScratchImage image;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t width = 0;
		uint32_t height = 0;
		std::filesystem::path outputPath;
		bool saveAsHdrPng = false;
		bool saveAsHdrAvif = false;
		bool saveAsSdrPng = false;
		int hdrPngBitDepth = 11;
		bool fixDiscordHdr = true;
		bool copyToClipboard = true;
		bool notify = true;  // the in-game "saved" message
		// The whole source, which the lane crops at cropX, cropY.
		std::shared_ptr<const RenderGraph::HostCopy> copy;
		uint32_t cropX = 0;
		uint32_t cropY = 0;
		std::shared_ptr<const void> keep;  // RequestCapture's

		/** @brief Copies the crop into image and lets go of copy. */
		bool CropReadback();
	};

	// Encodes and saves one at a time, in capture order. Made at the first capture and never destroyed.
	RenderGraph::Frame::JobLane<PendingScreenshot>* screenshotLane = nullptr;
	std::once_flag screenshotLaneMade;
	Util::Subrect::Controller subrect;
	// bAllowScreenShot as loaded from Skyrim.ini, captured before we first override it.
	std::optional<bool> vanillaScreenshotDefault;
	// Taken in order, one a Present.
	struct RequestedCapture
	{
		std::filesystem::path path;  // empty: the user's
		std::uint64_t minSnapshot = 0;
		std::int32_t engineTarget = -1;
		std::shared_ptr<const void> keep = {};  // counted in scriptedInFlight while anything holds it
	};
	std::mutex requestedPathsMutex;
	std::queue<RequestedCapture> requestedPaths;
	// Render thread, from here to previewVisible. The captures whose copy the GPU has not finished, oldest first.
	std::deque<PendingScreenshot> copying;
	// The user's request already waited a frame for the scene without the interface.
	bool captureDeferred = false;
	struct PictureRequest
	{
		std::uint64_t minSnapshot = 0;
		bool withoutInterface = false;
		PictureCallback onPicture;
		bool deferred = false;  // a frame passed for the scene without the interface
	};
	org::async::LatestSlot<PictureRequest> askedPicture;  // RequestPicture to the render thread
	std::unique_ptr<PictureRequest> picture;              // the one not taken yet
	struct PictureCopy
	{
		std::shared_ptr<const RenderGraph::HostCopy> copy;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t width = 0, height = 0;
		std::optional<Screenshot::HdrEncoding> hdr;
		PictureCallback onPicture;
	};
	std::optional<PictureCopy> copyingPicture;  // the GPU has not finished it
	// The crop preview is drawn, so the next frame copies the clean scene.
	bool previewVisible = false;

	/** @brief Submits the copy of the frame just drawn. Tells the player, or a scripted run's log, when there is none. */
	void Capture(RequestedCapture&& a_request);
	/** @brief Whether a frame that renders the current snapshot is to be copied without the interface for RequestPicture. */
	bool PictureWantsCleanScene();
	/** @brief RequestPicture's part of ProcessCaptureRequest. */
	void ProcessPicture();
	/** @brief Fills in the crop, the format and the path. False, with a_why, when there is no source or its format cannot be saved. */
	bool Prepare(PendingScreenshot& a_screenshot, const ScreenshotPasses::Source& a_source, const std::filesystem::path& a_outputPath, std::string& a_why);

	/** @brief Writes bAllowScreenShot:Display in memory from disableVanillaScreenshot, restoring the ini value when off. */
	void ApplyVanillaScreenshotSetting();
	/** @brief Any thread. False, with an error logged, when the lane stopped. */
	bool EnqueueScreenshot(PendingScreenshot&& screenshot);
	/** @brief Any thread. ScriptedCapturesPending counts a capture while anything holds this, which also holds a_keep. */
	std::shared_ptr<const void> CountInFlight(std::shared_ptr<const void> a_keep = {});
	/** @brief The lane's job. */
	void ProcessScreenshot(PendingScreenshot& a_screenshot);
	static void ShowInGameNotification(std::string message);
	static void NotifyFailed();
};
