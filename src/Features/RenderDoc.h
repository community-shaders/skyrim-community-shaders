#pragma once

#include "Utils/FileLane.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using json = nlohmann::json;

// Forward declarations
struct ID3D11Device;
struct RENDERDOC_API_1_7_0;

// Structure to hold capture file information for UI display
struct CaptureFileInfo
{
	std::string filename;
	std::string sizeStr;
	uint64_t fileSize = 0;
	std::filesystem::file_time_type lastWriteTime;
	std::filesystem::path fullPath;
	bool deletionFailed = false;
	std::string deletionErrorMessage;
};

/**
 * @brief In-application RenderDoc capture support. A component of the Developer Tools feature, not a feature itself.
 */
class RenderDoc
{
public:
	static RenderDoc* GetSingleton();

	// Core RenderDoc functionality
	bool IsAvailable() const { return renderDocApi != nullptr; }
	/** @brief True when renderdoc.dll is in the process, whether loaded by CS or injected by the RenderDoc UI. */
	static bool IsLoaded();
	/** @brief Render thread. Captures the next frames, one file each. Each file's comments get a_userComments after the automatic ones. */
	void TriggerCapture(uint32_t a_frameCount = 1, std::string_view a_userComments = {});
	/** @brief Render thread. Captures with the configured frame count after checking disk space. @return False when it could not start. */
	bool CaptureNow();
	/** @brief Render thread, once a frame: writes the comments of the captures RenderDoc finished since. */
	void Poll();
	/** @brief For the next start. */
	void SetCaptureEnabled(bool a_enabled) { enableRenderDocCapture = a_enabled; }
	bool HandleCaptureHotkey(uint32_t a_vkKey);
	void ClearFrameCaptures();

	// Lifecycle and UI, driven by DeveloperTools
	/** @brief Renders the RenderDoc tab of the Developer Tools panel. */
	void DrawSettings();
	void RestoreDefaultSettings();
	void LoadSettings(json& o_json);
	void SaveSettings(json& o_json);
	/** @brief Loads renderdoc.dll when capture is enabled. Called once the settings are read, before the D3D imports are captured. */
	void Load();

	// Helper methods
	std::filesystem::path GetCapturesPath() const;
	std::filesystem::path GetRenderDocDllPath() const;
	/** @brief The versions of the game and Community Shaders, the loaded features, then a_userComments. */
	static std::string BuildCaptureComments(const std::string& a_userComments);
	void ClearFailedDeletions();

	/** @brief True when the RenderDoc warning should be drawn in the overlay: RenderDoc is loaded and the user has not hidden it. */
	bool ShouldShowOverlay() const { return IsAvailable() && !hideOverlay; }

private:
	uint32_t GetCaptureFrameCount() const;
	void SetCaptureFrameCount(uint32_t a_frameCount);
	uint64_t GetRequiredCaptureSpaceBytes() const;
	bool HasSufficientDiskSpaceForConfiguredCapture() const;

	// Cache management for capture files
	/** @brief Lists the files again on a worker. The list on screen stays until GetCachedCaptureFiles takes the new one. */
	void RefreshCaptureFileCache();
	const std::vector<CaptureFileInfo>& GetCachedCaptureFiles();
	/** @brief Any thread. The next GetCachedCaptureFiles lists the files again. */
	void InvalidateCaptureCache();

public:
	RenderDoc() = default;
	~RenderDoc() = default;

	// Delete copy/move operations
	RenderDoc(const RenderDoc&) = delete;
	RenderDoc& operator=(const RenderDoc&) = delete;
	RenderDoc(RenderDoc&&) = delete;
	RenderDoc& operator=(RenderDoc&&) = delete;

	// RenderDoc library and API
	void* renderDocModule = nullptr;
	RENDERDOC_API_1_7_0* renderDocApi = nullptr;

	// The user's comments for the next userCommentCaptures captures.
	std::string userComments;
	uint32_t userCommentCaptures = 0;
	uint32_t commentedCaptures = 0;  // captures whose comments are written

	// RenderDoc capture enable setting
	bool enableRenderDocCapture = false;
	uint32_t captureFrameCount = 1;

	/** @brief Hides the RenderDoc warning in the overlay. Session-only: deliberately never saved or loaded, so it resets on every launch. */
	bool hideOverlay = false;

	// Cache for capture file information to avoid frequent filesystem access
	std::vector<CaptureFileInfo> cachedCaptureFiles;
	std::chrono::steady_clock::time_point cacheLastUpdate;
	bool cacheValid = false;
	std::atomic<bool> captureFilesChanged{ false };
	Util::FileRead<std::vector<CaptureFileInfo>> captureFileRead;

	// Track files that failed to delete for UI feedback
	std::unordered_map<std::filesystem::path, std::string> failedDeletions;

	static constexpr uint64_t kMinCaptureSpaceBytes = 100ULL * 1024ULL * 1024ULL;   // 100 MB minimum free space floor
	static constexpr uint64_t kObservedPerFrameBytes = 256ULL * 1024ULL * 1024ULL;  // ~256 MB per frame observed for multi-frame captures
	static constexpr uint32_t kCacheRefreshIntervalSeconds = 5;                     // Cache refresh interval
	static constexpr size_t kCommentsBufferSize = 1024;                             // Size of comments input buffer
	static constexpr uint32_t kMinCaptureFrameCount = 1;
	static constexpr uint32_t kMaxCaptureFrameCount = 120;
};
