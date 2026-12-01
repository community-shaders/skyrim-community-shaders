// RenderDoc component of the Developer Tools feature providing in-application graphics debugging capabilities
#include "Features/RenderDoc.h"

#include "CSEditor/Browser/BrowserWidgets.h"
#include "DxvkLoader.h"
#include "Globals.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
// Include additional core headers required by the feature implementation
#include "Feature.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/MenuIcons.h"
#include "Plugin.h"
#include "State.h"
#if !defined(CS_RELEASE_PROFILE)
#	include "Testing/Testing.h"
#endif
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.renderdoc."

#include <imgui.h>

// Include the real RenderDoc API and Windows headers only in the implementation
#include <Renderdoc/renderdoc_app.h>
#include <algorithm>
#include <chrono>
#include <cwchar>
#include <dxgi.h>
#include <filesystem>
#include <format>
#include <thread>
#include <vector>
#include <windows.h>

namespace
{
	bool IsCaptureFile(const std::filesystem::directory_entry& a_entry)
	{
		return a_entry.is_regular_file() && _wcsicmp(a_entry.path().extension().c_str(), L".rdc") == 0;
	}
}

// Global feature instance implementation
RenderDoc* RenderDoc::GetSingleton()
{
	return &globals::features::renderDoc;
}

bool RenderDoc::IsLoaded()
{
	// Cached on first use, which is after Load(); RenderDoc cannot attach later anyway
	static const bool loaded = GetModuleHandleW(L"renderdoc.dll") != nullptr;
	return loaded;
}

void RenderDoc::Load()
{
	if (renderDocModule) {
		return;
	}

	// Only load RenderDoc if the user has enabled capture
	if (!enableRenderDocCapture) {
		logger::debug("[RenderDoc] RenderDoc capture disabled, skipping initialization");
		return;
	}

	// Load RenderDoc only from our expected location. Do not fall back to system PATH.
	std::filesystem::path renderdocPath = GetRenderDocDllPath();
	if (renderdocPath.empty() || !std::filesystem::exists(renderdocPath)) {
		logger::debug("[RenderDoc] renderdoc.dll not found at expected path: {}", renderdocPath.string());
		return;
	}

	std::wstring widePath = renderdocPath.wstring();
	HMODULE moduleHandle = LoadLibraryW(widePath.c_str());
	logger::debug("[RenderDoc] Attempting to load renderdoc.dll from {}", renderdocPath.string());

	renderDocModule = moduleHandle;
	if (!renderDocModule) {
		logger::debug("[RenderDoc] Failed to load renderdoc.dll from {}", renderdocPath.string());
		return;
	}

	// Log RenderDoc DLL version if possible. Prefer the actual loaded module path
	try {
		std::wstring dllPathW;
		// If we had a computed path and it exists, prefer that; otherwise ask the OS for the loaded module filename
		if (!renderdocPath.empty() && std::filesystem::exists(renderdocPath)) {
			dllPathW = renderdocPath.wstring();
		} else {
			wchar_t buf[MAX_PATH]{ 0 };
			if (GetModuleFileNameW((HMODULE)renderDocModule, buf, (DWORD)std::size(buf)) != 0) {
				dllPathW = std::wstring(buf);
			}
		}

		if (!dllPathW.empty()) {
			auto ver = Util::GetDllVersion(dllPathW);
			if (ver.has_value()) {
				logger::info("[RenderDoc] Loaded renderdoc.dll version {} (from {})", Util::GetFormattedVersion(*ver), Util::WStringToString(dllPathW));
			} else {
				logger::info("[RenderDoc] Loaded renderdoc.dll (version unknown) from {}", Util::WStringToString(dllPathW));
			}
		} else {
			logger::info("[RenderDoc] Loaded renderdoc.dll (module path unknown)");
		}
	} catch (...) {
		logger::info("[RenderDoc] Loaded renderdoc.dll (version lookup failed)");
	}

	// Get the API function pointer
	auto RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)GetProcAddress((HMODULE)renderDocModule, "RENDERDOC_GetAPI");
	if (!RENDERDOC_GetAPI) {
		logger::warn("[RenderDoc] Failed to get RENDERDOC_GetAPI function");
		FreeLibrary((HMODULE)renderDocModule);
		renderDocModule = nullptr;
		return;
	}

	// Get the API interface
	int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_7_0, (void**)&renderDocApi);
	if (ret != 1 || !renderDocApi) {
		logger::warn("[RenderDoc] Failed to get API interface");
		FreeLibrary((HMODULE)renderDocModule);
		renderDocModule = nullptr;
		renderDocApi = nullptr;
		return;
	}

	// Build a base capture file path template including the Skyrim runtime and version so captures are easy to identify
	try {
		auto capturesDir = GetCapturesPath();
		Util::FileHelpers::EnsureDirectoryExists(capturesDir);

		// Format runtime + game version into filename base
		auto runtimeName = std::string{ magic_enum::enum_name(REL::Module::GetRuntime()) };
		auto gameVersion = Util::GetFormattedVersion(REL::Module::get().version());

		// RenderDoc numbers captures per process, so stamp the session to avoid overwriting older captures
		const auto sessionStart = std::chrono::current_zone()->to_local(
			std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));

		// Build the path using std::filesystem so we don't hardcode separators
		std::filesystem::path fileBase = capturesDir / std::format("Skyrim_{}_{}_{:%Y%m%d_%H%M%S}", runtimeName, gameVersion, sessionStart);
		const auto fileBaseU8 = fileBase.u8string();
		renderDocApi->SetCaptureFilePathTemplate(reinterpret_cast<const char*>(fileBaseU8.c_str()));
	} catch (const std::exception& e) {
		logger::warn("[RenderDoc] Failed to prepare capture directory/template: {}", e.what());
	}

	// DXVK resources can outlive RenderDoc's normal frame-usage tracking.
	char refAllBuf[8] = {};
	const bool refAll = !(GetEnvironmentVariableA("CS_RENDERDOC_REF_ALL", refAllBuf, sizeof(refAllBuf)) && refAllBuf[0] == '0');
	renderDocApi->SetCaptureOptionU32(eRENDERDOC_Option_RefAllResources, refAll ? 1 : 0);
	// Reused command lists may have been recorded before capture begins.
	renderDocApi->SetCaptureOptionU32(eRENDERDOC_Option_CaptureAllCmdLists, 1);
	logger::info("[RenderDoc] Capture options: RefAllResources={}, CaptureAllCmdLists=1", refAll ? 1 : 0);

	renderDocApi->MaskOverlayBits(eRENDERDOC_Overlay_None, eRENDERDOC_Overlay_None);
	// Menu input owns capture hotkeys so they respect the configured frame count.
	renderDocApi->SetCaptureKeys(nullptr, 0);

	// RenderDoc disables vendor extensions (NvAPI) by default: nvapi_QueryInterface returns
	// NULL for unsupported NvAPI interfaces (known or whitelisted ones still pass through).
	// Skyrim relies on NvAPI for D3D11, and on hybrid graphics systems this makes the
	// driver remove the device at the first Present, crashing the game shortly after
	// startup. 0x10DE is the NVIDIA vendor id, enabling NvAPI passthrough.
	// Available since RenderDoc 1.3.0.
	const int result = renderDocApi->SetCaptureOptionU32(eRENDERDOC_Option_AllowUnsupportedVendorExtensions, 0x10DE);
	if (result != 1) {
		logger::warn("[RenderDoc] Failed to enable NvAPI passthrough (renderdoc.dll rejected vendor extensions, result {})", result);
	}

	// Initialize capture count tracking
	lastCaptureCount = renderDocApi->GetNumCaptures();

	// RenderDoc replay requires DXVK's classic descriptor and conservative barrier paths.
	if (!DxvkLoader::NativeModeRequested()) {
		if (GetEnvironmentVariableA("DXVK_CONFIG", nullptr, 0) == 0) {
			SetEnvironmentVariableA("DXVK_CONFIG",
				"dxvk.enableDescriptorBuffer = False; dxvk.enableDescriptorHeap = False; "
				"dxvk.enableGraphicsPipelineLibrary = False; dxvk.enableUnifiedImageLayouts = False; "
				"d3d11.relaxedBarriers = False; d3d11.relaxedGraphicsBarriers = False");
			logger::info("[RenderDoc] Applied DXVK capture config (legacy descriptor sets, strict barriers)");
		} else {
			logger::info("[RenderDoc] DXVK_CONFIG already set; leaving it untouched");
		}
		if (GetEnvironmentVariableA("DXVK_DEBUG", nullptr, 0) == 0) {
			SetEnvironmentVariableA("DXVK_DEBUG", "markers");
		}
	}

#if !defined(CS_RELEASE_PROFILE)
	// For test runs: a "call renderdoc.capture" step captures the next frame (or the configured count), as the panel's button does.
	::Testing::RegisterFeatureCommand("renderdoc", "capture", [](const std::string&, std::string& a_error) {
		if (GetSingleton()->CaptureNow())
			return true;
		a_error = "RenderDoc could not start a capture (see the log)";
		return false;
	});
#endif

	logger::info("[RenderDoc] Successfully initialized");
}

void RenderDoc::DrawSettings()
{
	// Include enable toggle and annotation forcing logic here
	bool prevRenderDocCapture = enableRenderDocCapture;
	if (ImGui::Checkbox(T(TKEY("enable_capture"), "Enable RenderDoc Capture"), &enableRenderDocCapture)) {
		const bool enabled = enableRenderDocCapture;
		enableRenderDocCapture = prevRenderDocCapture;
		SetCaptureEnabled(enabled);
	}

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_capture_tooltip"), "Enable RenderDoc frame capture for providing debug captures to the Community Shaders team."));
		ImGui::Text("%s", T(TKEY("enable_capture_tooltip2"), "Enabling capture will force-enable frame annotations for easier debugging and will restore the previous setting when disabled."));
	}

	bool renderDocCaptureEnabled = enableRenderDocCapture;
	bool renderDocActive = IsAvailable();

	const auto& themeSettings = Menu::GetSingleton()->GetTheme();

	if (renderDocCaptureEnabled && !renderDocActive) {
		ImGui::TextColored(themeSettings.StatusPalette.RestartNeeded, "%s", T(TKEY("restart_to_enable"), "Requires restart to enable RenderDoc capture."));
	} else if (!renderDocCaptureEnabled && renderDocActive) {
		ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s", T(TKEY("restart_to_disable"), "Requires restart to disable RenderDoc capture, performance will be severely impacted."));
	}

	if (renderDocActive) {
		// Session-only: not written to settings, so it is unticked on every launch
		ImGui::Checkbox(T(TKEY("hide_overlay"), "Hide Overlay Warning"), &hideOverlay);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("hide_overlay_tooltip"), "Hides the RenderDoc warning in the overlay. This is not saved and resets every time the game starts."));
		}
	}

	const bool captureActive = renderDocCaptureEnabled && renderDocActive;
	const auto& captureFiles = GetCachedCaptureFiles();

	if (captureActive || !captureFiles.empty()) {
		// Capture Control Section
		if (captureActive) {
			auto captureSection = Util::SectionWrapper(T(TKEY("capture_control"), "Capture Control"), T(TKEY("capture_control_tooltip"), "Manual capture creation and basic controls"));
			if (captureSection) {
				ImGui::AlignTextToFramePadding();
				ImGui::TextColored(themeSettings.StatusPalette.InfoColor, "%s", T(TKEY("capture_active"), "RenderDoc capture is active."));
				ImGui::SameLine();

				std::string enabledFeaturesPreview;
				for (auto* feat : Feature::GetFeatureList()) {
					if (!feat->loaded)
						continue;

					std::string ver = feat->version.empty() ? std::string("<unknown>") : feat->version;
					if (!enabledFeaturesPreview.empty())
						enabledFeaturesPreview += '\n';
					enabledFeaturesPreview += std::format("- {} ({})", feat->GetShortName(), ver);
				}

				// Comments input for next capture
				static char commentsBuffer[kCommentsBufferSize] = { 0 };

				ImGui::InputTextWithHint("##CaptureComments", T(TKEY("comments_hint"), "Additional comments for next capture (optional)"), commentsBuffer, sizeof(commentsBuffer));
				Util::AddTooltip(T(TKEY("comments_tooltip"), "Additional comments will be appended to automatic metadata and embedded in the .rdc file"));

				int captureFrameCountUI = static_cast<int>(GetCaptureFrameCount());
				if (ImGui::SliderInt(T(TKEY("capture_frames"), "Capture Frames"), &captureFrameCountUI, static_cast<int>(kMinCaptureFrameCount), static_cast<int>(kMaxCaptureFrameCount), "%d", ImGuiSliderFlags_AlwaysClamp)) {
					SetCaptureFrameCount(static_cast<uint32_t>(captureFrameCountUI));
				}
				Util::AddTooltip(T(TKEY("capture_frames_tooltip"), "Number of consecutive frames to capture. 1 uses a normal RenderDoc capture; higher values use TriggerMultiFrameCapture."));

				if (Util::Button(T(TKEY("create_capture"), "Create Capture"))) {
					// Check available disk space before allowing capture
					try {
						if (!HasSufficientDiskSpaceForConfiguredCapture()) {
							ImGui::OpenPopup("Not enough disk space##RenderDoc");
						} else {
							// Set comments if provided
							if (strlen(commentsBuffer) > 0) {
								// Build complete comments with automatic metadata plus user input
								std::string userComments = std::string(commentsBuffer);

								std::string completeComments = BuildAutomaticCaptureComments(userComments);

								SetPendingCaptureComments(completeComments);
								memset(commentsBuffer, 0, sizeof(commentsBuffer));  // Clear the buffer
							}

							// Actual capture logic
							logger::info("[RenderDoc] Manual capture triggered by user");
							TriggerConfiguredCapture(false);
						}
					} catch (const std::exception& e) {
						logger::error("[RenderDoc] Exception during capture logic: {}", e.what());
					}
				}

				if (ImGui::BeginPopup("Not enough disk space##RenderDoc")) {
					ImGui::Text("%s", T(TKEY("not_enough_space"), "Not enough free disk space to create a capture."));
					ImGui::Text(T(TKEY("space_required"), "At least %llu MB of free space is required."), static_cast<unsigned long long>(GetRequiredCaptureSpaceBytes() / (1024 * 1024)));
					if (Util::Button(T(TKEY("ok"), "OK"))) {
						ImGui::CloseCurrentPopup();
					}
					ImGui::EndPopup();
				}
			}
		}

		if (!captureActive) {
			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();
		}

		// Capture Files Section
		{
			auto filesSection = Util::SectionWrapper(T(TKEY("capture_files"), "Capture Files"), T(TKEY("capture_files_tooltip"), "View and manage individual capture files"));
			if (filesSection) {
				static CaptureFileInfo pendingDeletion;
				bool requestDeletion = false;

				uint64_t totalSize = 0;
				for (const auto& file : captureFiles) {
					totalSize += file.fileSize;
				}
				const uint32_t totalSizeMB = static_cast<uint32_t>(totalSize / (1024 * 1024));
				const float totalSizeGB = static_cast<float>(totalSizeMB) / 1024.0f;

				if (Util::LabeledButton("##RefreshCaptures", Icons::TI(ICON_TI_REFRESH), T(TKEY("refresh_list"), "Refresh List"))) {
					ClearFailedDeletions();
					RefreshCaptureFileCache();
				}

				if (!captureFiles.empty()) {
					const char* clearAllLabel = T(TKEY("clear_all_captures"), "Clear All Captures");
					BrowserUI::SameLineIfFits(Util::MeasureLabeledButton(Icons::TI(ICON_TI_TRASH), clearAllLabel));
					if (Util::LabeledButton("##ClearAllCaptures", Icons::TI(ICON_TI_TRASH), clearAllLabel)) {
						ImGui::OpenPopup("Confirm Clear Captures##RenderDoc");
					}
				}

				const char* openDirLabel = T(TKEY("open_capture_dir"), "Open Capture Directory");
				BrowserUI::SameLineIfFits(Util::MeasureLabeledButton(Icons::TI(MenuIcons::kFolder), openDirLabel));
				if (Util::LabeledButton("##OpenCaptureDir", Icons::TI(MenuIcons::kFolder), openDirLabel)) {
					Util::FileHelpers::OpenWithShell(GetCapturesPath());
				}

				ImGui::AlignTextToFramePadding();
				Util::ColorCodedValueConfig totalSizeConfig = Util::ColorCodedValueConfig::HighIsBad(0.1f, 1.0f, 5.0f);
				totalSizeConfig.tooltipText = T(TKEY("capture_size_tooltip"), "Total size of all capture files in the captures directory");
				Util::DrawColorCodedValue(T(TKEY("capture_size"), "Capture Size"), totalSizeGB, std::format("{:.2f} GB", totalSizeGB), totalSizeConfig);

				ImGui::SameLine();
				ImGui::TextDisabled(T(TKEY("capture_file_count"), "(%zu files)"), captureFiles.size());

				const std::string capturesDir = Util::PathHelpers::ToUtf8(GetCapturesPath());
				const float copyButton = Util::IconButtonSize();
				ImGui::SameLine();
				BrowserUI::MetaText(capturesDir.c_str(), std::max(1.0f, ImGui::GetContentRegionAvail().x - copyButton - ImGui::GetStyle().ItemSpacing.x));
				BrowserUI::RightAlign(copyButton);
				if (Util::IconButton("##CopyCaptureDir", Icons::TI(ICON_TI_COPY), T(TKEY("copy_dir_path"), "Copy Directory Path"))) {
					ImGui::SetClipboardText(capturesDir.c_str());
				}

				if (ImGui::BeginPopup("Confirm Clear Captures##RenderDoc")) {
					ImGui::Text("%s", T(TKEY("confirm_delete"), "Are you sure you want to delete all capture files?"));
					ImGui::Text(T(TKEY("delete_size"), "This will permanently remove %u MB of capture data."), totalSizeMB);
					ImGui::Separator();

					if (Util::Button(T(TKEY("yes_delete"), "Yes, Delete All"))) {
						ClearFrameCaptures();
						ImGui::CloseCurrentPopup();
					}
					ImGui::SameLine();
					if (Util::Button(T(TKEY("cancel"), "Cancel"))) {
						ImGui::CloseCurrentPopup();
					}
					ImGui::EndPopup();
				}

				if (captureFiles.empty()) {
					ImGui::TextDisabled("%s", T(TKEY("no_files"), "No capture files found."));
				} else {
					// Display custom table with double-click and hover support
					if (ImGui::BeginTable("##RenderDocCaptures", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate)) {
						// Setup headers
						ImGui::TableSetupColumn(T(TKEY("col_filename"), "Filename"), ImGuiTableColumnFlags_DefaultSort);
						ImGui::TableSetupColumn(T(TKEY("col_size"), "Size"));
						ImGui::TableSetupColumn(T(TKEY("col_created"), "Created"), ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending);
						ImGui::TableSetupColumn("##Delete", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, ImGui::GetFrameHeight());
						ImGui::TableHeadersRow();

						// Create a sorted copy of the capture files for display
						static std::vector<CaptureFileInfo> sortedCaptureFiles;
						static std::chrono::steady_clock::time_point sortedCacheLastUpdate = std::chrono::steady_clock::time_point::min();
						static ImGuiTableSortSpecs* sortSpecs = nullptr;

						// Update sorted copy if cache has been refreshed or sorting specs changed
						bool needsSortUpdate = (cacheLastUpdate != sortedCacheLastUpdate) || (sortedCaptureFiles.size() != cachedCaptureFiles.size());

						// Handle sorting
						if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
							sortSpecs = specs;
							if (specs->SpecsDirty || needsSortUpdate) {
								// Copy the current cache and sort it
								sortedCaptureFiles = cachedCaptureFiles;
								std::sort(sortedCaptureFiles.begin(), sortedCaptureFiles.end(),
									[specs](const CaptureFileInfo& a, const CaptureFileInfo& b) {
										for (int i = 0; i < specs->SpecsCount; ++i) {
											const ImGuiTableColumnSortSpecs* spec = &specs->Specs[i];
											int col = spec->ColumnIndex;
											bool ascending = spec->SortDirection == ImGuiSortDirection_Ascending;

											int cmp = 0;
											switch (col) {
											case 0:  // Filename
												cmp = a.filename.compare(b.filename);
												break;
											case 1:  // Size
												cmp = (a.fileSize < b.fileSize) ? -1 : (a.fileSize > b.fileSize) ? 1 :
												                                                                   0;
												break;
											case 2:  // Created (time)
												cmp = (a.lastWriteTime < b.lastWriteTime) ? -1 : (a.lastWriteTime > b.lastWriteTime) ? 1 :
												                                                                                       0;
												break;
											}

											if (cmp != 0) {
												return ascending ? (cmp < 0) : (cmp > 0);
											}
										}
										return false;
									});

								specs->SpecsDirty = false;
								sortedCacheLastUpdate = cacheLastUpdate;
							}
						} else if (needsSortUpdate) {
							// No sorting specs, just copy the cache (newest first by default)
							sortedCaptureFiles = cachedCaptureFiles;
							sortedCacheLastUpdate = cacheLastUpdate;
						}

						// Display rows from the sorted copy
						for (size_t i = 0; i < sortedCaptureFiles.size(); ++i) {
							const auto& file = sortedCaptureFiles[i];
							ImGui::TableNextRow();

							// Filename column with double-click and hover
							ImGui::TableSetColumnIndex(0);
							ImGui::AlignTextToFramePadding();
							bool isSelected = false;

							// Push red color for failed deletions
							if (file.deletionFailed) {
								ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetError());
							}

							if (Util::Selectable(file.filename.c_str(), isSelected, ImGuiSelectableFlags_AllowDoubleClick)) {
								if (ImGui::IsMouseDoubleClicked(0) && !Util::FileHelpers::OpenWithShell(file.fullPath)) {
									logger::error("[RenderDoc] Failed to open capture file '{}'", Util::PathHelpers::ToUtf8(file.fullPath));
								}
							}

							// Pop color if we pushed it
							if (file.deletionFailed) {
								ImGui::PopStyleColor();
							}

							// Hover tooltip for filename
							if (ImGui::IsItemHovered()) {
								// Calculate time ago dynamically for tooltip
								std::string currentTimeAgo = Util::FormatTimeAgo(file.lastWriteTime);
								std::string tooltip = std::format("File: {}\nSize: {}\nCreated: {}",
									file.fullPath.string(), file.sizeStr, currentTimeAgo);

								// Add deletion error message if applicable
								if (file.deletionFailed && !file.deletionErrorMessage.empty()) {
									tooltip += std::format("\n\nDeletion Failed: {}", file.deletionErrorMessage);
								}

								ImGui::SetTooltip("%s", tooltip.c_str());
							}

							// Size column
							ImGui::TableSetColumnIndex(1);
							ImGui::AlignTextToFramePadding();
							ImGui::TextUnformatted(file.sizeStr.c_str());

							// Created column - calculate time ago dynamically
							ImGui::TableSetColumnIndex(2);
							ImGui::AlignTextToFramePadding();
							std::string currentTimeAgo = Util::FormatTimeAgo(file.lastWriteTime);
							ImGui::TextUnformatted(currentTimeAgo.c_str());

							ImGui::TableSetColumnIndex(3);
							ImGui::PushID(file.filename.c_str());
							if (Util::IconButton("##DeleteCapture", Icons::TI(ICON_TI_TRASH), T(TKEY("delete_capture"), "Delete capture"), false, Util::DestructiveIconColor())) {
								pendingDeletion = file;
								requestDeletion = true;
							}
							ImGui::PopID();
						}

						ImGui::EndTable();
					}

					ImGui::TextDisabled("%s", T(TKEY("double_click_hint"), "Double-click a filename to open the capture file"));
					ImGui::TextDisabled("%s", T(TKEY("hover_hint"), "Hover over filenames for file details"));
				}

				if (requestDeletion) {
					ImGui::OpenPopup("Confirm Delete Capture##RenderDoc");
				}
				if (ImGui::BeginPopup("Confirm Delete Capture##RenderDoc")) {
					ImGui::Text("%s", T(TKEY("confirm_delete_capture"), "Permanently delete this capture?"));
					ImGui::TextDisabled("%s (%s)", pendingDeletion.filename.c_str(), pendingDeletion.sizeStr.c_str());
					ImGui::Separator();

					if (Util::Button(T(TKEY("delete"), "Delete"))) {
						try {
							auto deleteResult = Util::FileHelpers::SafeDelete(pendingDeletion.fullPath.string(), "capture file");
							if (!deleteResult.success) {
								failedDeletions[pendingDeletion.fullPath] = deleteResult.errorMessage;
							}
						} catch (const std::exception& e) {
							logger::error("[RenderDoc] Exception while deleting capture file: {}", e.what());
						}
						InvalidateCaptureCache();
						ImGui::CloseCurrentPopup();
					}
					ImGui::SameLine();
					if (Util::Button(T(TKEY("cancel"), "Cancel"))) {
						ImGui::CloseCurrentPopup();
					}
					ImGui::EndPopup();
				}
			}
		}
	}
}

std::string RenderDoc::GetCapturesDirectory() const
{
	auto path = GetCapturesPath();
	Util::FileHelpers::EnsureDirectoryExists(path);
	return path.string();
}

void RenderDoc::ClearFrameCaptures()
{
	try {
		auto path = GetCapturesPath();

		// Clear previous failed deletion tracking for a fresh start
		failedDeletions.clear();

		// Remove capture files in the captures directory using safe deletion
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
			if (ec) {
				logger::warn("[RenderDoc] Failed to iterate captures directory '{}': {}", path.string(), ec.message());
				break;
			}

			if (IsCaptureFile(entry)) {
				// Use safe delete with proper error handling and logging
				auto deleteResult = Util::FileHelpers::SafeDelete(entry.path().string(), "capture file");
				if (!deleteResult.success) {
					logger::warn("[RenderDoc] Failed to delete capture file '{}': {}", entry.path().string(), deleteResult.errorMessage);

					// Track this file as failed deletion
					failedDeletions[entry.path()] = deleteResult.errorMessage;
				}
			}
		}

		// Invalidate cache to refresh the UI and show failed deletions
		InvalidateCaptureCache();
	} catch (const std::exception& e) {
		logger::error("[RenderDoc] Exception in ClearFrameCaptures: {}", e.what());
	}
}

std::filesystem::path RenderDoc::GetCapturesPath() const
{
	// CS_RENDERDOC_CAPTURE_DIR moves the captures out of the game's folder, which cs-test's lab slots clean after a run.
	wchar_t dir[MAX_PATH]{};
	if (GetEnvironmentVariableW(L"CS_RENDERDOC_CAPTURE_DIR", dir, MAX_PATH) && dir[0])
		return std::filesystem::path(dir);
	return Util::PathHelpers::GetCommunityShaderPath() / "Captures";
}

static std::filesystem::path FindRegisteredRenderDocLayerDll()
{
	constexpr const wchar_t* kLayerKey = L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";
	for (HKEY hive : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
		HKEY key = nullptr;
		if (RegOpenKeyExW(hive, kLayerKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
			continue;
		}
		for (DWORD i = 0;; ++i) {
			wchar_t valueName[MAX_PATH]{};
			DWORD nameLen = MAX_PATH;
			if (RegEnumValueW(key, i, valueName, &nameLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
				break;
			}
			std::filesystem::path jsonPath(valueName);
			auto filename = jsonPath.filename().wstring();
			std::transform(filename.begin(), filename.end(), filename.begin(), ::towlower);
			if (filename == L"renderdoc.json") {
				auto dllPath = jsonPath.parent_path() / L"renderdoc.dll";
				std::error_code ec;
				if (std::filesystem::exists(dllPath, ec)) {
					RegCloseKey(key);
					return dllPath;
				}
			}
		}
		RegCloseKey(key);
	}
	return {};
}

std::filesystem::path RenderDoc::GetRenderDocDllPath() const
{
	wchar_t overridePath[MAX_PATH]{};
	if (GetEnvironmentVariableW(L"CS_RENDERDOC_DLL", overridePath, MAX_PATH) && overridePath[0]) {
		return std::filesystem::path(overridePath);
	}

	// Bind the same DLL as the Vulkan layer to avoid two RenderDoc instances.
	if (auto layerDll = FindRegisteredRenderDocLayerDll(); !layerDll.empty()) {
		return layerDll;
	}

	return Util::PathHelpers::GetDataPath() / "SKSE" / "Plugins" / "CommunityShaders" / "bin" / "renderdoc.dll";
}

void RenderDoc::SaveSettings(json& o_json)
{
	o_json["Enable RenderDoc Capture"] = enableRenderDocCapture;
	o_json["Capture Frame Count"] = GetCaptureFrameCount();
}

void RenderDoc::LoadSettings(json& o_json)
{
	if (o_json.contains("Enable RenderDoc Capture") && o_json["Enable RenderDoc Capture"].is_boolean()) {
		enableRenderDocCapture = o_json["Enable RenderDoc Capture"];
	}
	if (!o_json.contains("Capture Frame Count")) {
		return;
	}

	const auto& frameCountJson = o_json["Capture Frame Count"];
	if (frameCountJson.is_number_unsigned()) {
		const auto frameCount = std::min(frameCountJson.get<uint64_t>(), static_cast<uint64_t>(kMaxCaptureFrameCount));
		SetCaptureFrameCount(static_cast<uint32_t>(frameCount));
	} else if (frameCountJson.is_number_integer()) {
		const auto frameCount = std::clamp(
			frameCountJson.get<int64_t>(),
			static_cast<int64_t>(kMinCaptureFrameCount),
			static_cast<int64_t>(kMaxCaptureFrameCount));
		SetCaptureFrameCount(static_cast<uint32_t>(frameCount));
	}
}

void RenderDoc::RestoreDefaultSettings()
{
	enableRenderDocCapture = false;
	hideOverlay = false;
	SetCaptureFrameCount(1);
}

void RenderDoc::RefreshCaptureFileCache()
{
	cachedCaptureFiles.clear();
	cacheValid = false;

	try {
		auto capturesPath = GetCapturesPath();
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(capturesPath, ec)) {
			if (ec || !IsCaptureFile(entry))
				continue;

			CaptureFileInfo info;
			info.fullPath = entry.path();
			info.filename = entry.path().filename().string();
			info.fileSize = entry.file_size(ec);
			if (ec)
				continue;

			info.sizeStr = Util::FormatFileSize(info.fileSize);

			info.lastWriteTime = entry.last_write_time(ec);

			// Check if this file previously failed to delete
			auto failedIt = failedDeletions.find(info.fullPath);
			if (failedIt != failedDeletions.end()) {
				info.deletionFailed = true;
				info.deletionErrorMessage = failedIt->second;
			}

			cachedCaptureFiles.push_back(info);
		}

		// Sort by modification time (newest first)
		std::sort(cachedCaptureFiles.begin(), cachedCaptureFiles.end(),
			[](const CaptureFileInfo& a, const CaptureFileInfo& b) {
				return a.lastWriteTime > b.lastWriteTime;
			});

		cacheLastUpdate = std::chrono::steady_clock::now();
		cacheValid = true;

		// Apply automatic comments to any new captures
		ApplyAutomaticCommentsToNewCaptures();
	} catch (const std::exception& e) {
		logger::warn("[RenderDoc] Failed to refresh capture file cache: {}", e.what());
		cacheValid = false;
	}
}

const std::vector<CaptureFileInfo>& RenderDoc::GetCachedCaptureFiles()
{
	// Check if cache needs refresh (invalidate after 5 seconds or if not valid)
	auto now = std::chrono::steady_clock::now();
	auto cacheAge = now - cacheLastUpdate;
	auto maxAge = std::chrono::seconds(kCacheRefreshIntervalSeconds);

	if (!cacheValid || cacheAge > maxAge) {
		RefreshCaptureFileCache();
	}

	return cachedCaptureFiles;
}

void RenderDoc::InvalidateCaptureCache()
{
	cacheValid = false;
	cacheLastUpdate = std::chrono::steady_clock::time_point::min();
}

void RenderDoc::TriggerCapture()
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot trigger capture - RenderDoc API not available");
		return;
	}

	logger::info("[RenderDoc] Triggering immediate capture");
	renderDocApi->TriggerCapture();

	// Invalidate cache so it refreshes when next accessed (capture should appear in list)
	InvalidateCaptureCache();
}

void RenderDoc::TriggerMultiFrameCapture(uint32_t a_frameCount)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot trigger multi-frame capture - RenderDoc API not available");
		return;
	}

	const uint32_t frameCount = std::clamp(a_frameCount, kMinCaptureFrameCount, kMaxCaptureFrameCount);
	logger::info("[RenderDoc] Triggering multi-frame capture for {} frame(s)", frameCount);
	renderDocApi->TriggerMultiFrameCapture(frameCount);

	// Invalidate cache so it refreshes when next accessed (capture should appear in list)
	InvalidateCaptureCache();
}

bool RenderDoc::TriggerConfiguredCapture(bool a_checkDiskSpace)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot trigger configured capture - RenderDoc API not available");
		return false;
	}

	if (a_checkDiskSpace) {
		uint64_t requiredSpace = 0;
		if (!HasSufficientDiskSpaceForConfiguredCapture(&requiredSpace)) {
			logger::warn("[RenderDoc] Not enough free disk space to create a capture. At least {} MB required.", requiredSpace / (1024 * 1024));
			return false;
		}
	}

	const uint32_t frameCount = GetCaptureFrameCount();
	if (frameCount > 1) {
		TriggerMultiFrameCapture(frameCount);
	} else {
		TriggerCapture();
	}

	return true;
}

void RenderDoc::SetCaptureEnabled(bool a_enabled)
{
	if (a_enabled == enableRenderDocCapture)
		return;
	enableRenderDocCapture = a_enabled;
	if (a_enabled) {
		globals::state->useFrameAnnotations = globals::state->frameAnnotations;
		globals::state->frameAnnotations = true;
	} else {
		globals::state->frameAnnotations = globals::state->useFrameAnnotations;
	}
}

bool RenderDoc::HandleCaptureHotkey(uint32_t a_vkKey)
{
	if (a_vkKey != VK_F12 && a_vkKey != VK_SNAPSHOT) {
		return false;
	}

	constexpr int kKeyPressedMask = 0x8000;
	const bool modifierHeld =
		(GetAsyncKeyState(VK_CONTROL) & kKeyPressedMask) != 0 ||
		(GetAsyncKeyState(VK_SHIFT) & kKeyPressedMask) != 0 ||
		(GetAsyncKeyState(VK_MENU) & kKeyPressedMask) != 0;
	if (modifierHeld) {
		return false;
	}

	if (!IsAvailable()) {
		return false;
	}

	logger::info("[RenderDoc] Capture hotkey triggered");
	TriggerConfiguredCapture();
	return true;
}

uint32_t RenderDoc::GetCaptureFrameCount() const
{
	return std::clamp(captureFrameCount, kMinCaptureFrameCount, kMaxCaptureFrameCount);
}

void RenderDoc::SetCaptureFrameCount(uint32_t a_frameCount)
{
	captureFrameCount = std::clamp(a_frameCount, kMinCaptureFrameCount, kMaxCaptureFrameCount);
}

uint64_t RenderDoc::GetRequiredCaptureSpaceBytes() const
{
	const uint64_t estimated = kObservedPerFrameBytes * GetCaptureFrameCount();
	return std::max(estimated, kMinCaptureSpaceBytes);
}

bool RenderDoc::HasSufficientDiskSpaceForConfiguredCapture(uint64_t* a_requiredSpaceBytes) const
{
	const uint64_t requiredSpace = GetRequiredCaptureSpaceBytes();
	if (a_requiredSpaceBytes) {
		*a_requiredSpaceBytes = requiredSpace;
	}

	try {
		auto capturesDir = GetCapturesDirectory();
		std::error_code ec;
		const uint64_t freeSpace = std::filesystem::space(capturesDir, ec).available;
		if (ec) {
			logger::warn("[RenderDoc] Failed to check available space in '{}': {}", capturesDir, ec.message());
			return false;
		}

		return freeSpace >= requiredSpace;
	} catch (const std::exception& e) {
		logger::error("[RenderDoc] Exception while checking capture disk space: {}", e.what());
		return false;
	}
}

void RenderDoc::SetCaptureFilePathTemplate(const std::string& a_template)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot set capture template - RenderDoc API not available");
		return;
	}

	renderDocApi->SetCaptureFilePathTemplate(a_template.c_str());
	logger::info("[RenderDoc] Set capture file path template to: {}", a_template);
}

std::string RenderDoc::GetCapturePath(uint32_t a_index)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot get capture path - RenderDoc API not available");
		return "";
	}

	uint32_t numCaptures = renderDocApi->GetNumCaptures();
	if (a_index >= numCaptures) {
		logger::warn("[RenderDoc] Capture index {} out of range ({} captures available)", a_index, numCaptures);
		return "";
	}

	// Get the required buffer size first
	uint32_t pathLength = 0;
	uint32_t result = renderDocApi->GetCapture(a_index, nullptr, &pathLength, nullptr);
	if (result == 0 || pathLength == 0) {
		logger::warn("[RenderDoc] Failed to get capture path length for index {}", a_index);
		return "";
	}

	// Allocate buffer and get the path
	std::vector<char> pathBuffer(pathLength + 1, 0);
	result = renderDocApi->GetCapture(a_index, pathBuffer.data(), &pathLength, nullptr);
	if (result == 0) {
		logger::warn("[RenderDoc] Failed to get capture path for index {}", a_index);
		return "";
	}

	return std::string(pathBuffer.data());
}

uint32_t RenderDoc::GetNumCaptures() const
{
	if (!renderDocApi)
		return 0;
	return renderDocApi->GetNumCaptures();
}

void RenderDoc::SetPendingCaptureComments(std::string a_comments)
{
	std::lock_guard<std::mutex> lock(pendingCommentsMutex);
	pendingCaptureComments = std::move(a_comments);
	logger::info("[RenderDoc] Set pending capture comments: {}", pendingCaptureComments);
}

void RenderDoc::ApplyPendingCaptureComments(uint32_t a_index)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot apply capture comments - RenderDoc API not available");
		return;
	}

	std::lock_guard<std::mutex> lock(pendingCommentsMutex);
	if (pendingCaptureComments.empty()) {
		return;
	}

	uint32_t numCaptures = renderDocApi->GetNumCaptures();
	if (a_index >= numCaptures) {
		logger::warn("[RenderDoc] Cannot apply comments to capture {} - index out of range ({} captures available)", a_index, numCaptures);
		return;
	}

	// Get the capture file path
	std::string capturePath = GetCapturePath(a_index);
	if (capturePath.empty()) {
		logger::warn("[RenderDoc] Cannot get capture path for index {}", a_index);
		return;
	}

	// Use RenderDoc's built-in SetCaptureFileComments API to embed comments in the .rdc file
	renderDocApi->SetCaptureFileComments(capturePath.c_str(), pendingCaptureComments.c_str());
	logger::info("[RenderDoc] Applied comments to capture {}: {}", a_index, pendingCaptureComments);

	pendingCaptureComments.clear();
}

std::string RenderDoc::BuildAutomaticCaptureComments(const std::string& userComments) const
{
	std::string comments;

	// Runtime information
	auto runtime = REL::Module::GetRuntime();
	auto runtimeName = std::string{ magic_enum::enum_name(runtime) };
	auto gameVersion = Util::GetFormattedVersion(REL::Module::get().version());
	comments += std::format("Skyrim {} {}\n", runtimeName, gameVersion);

	// Plugin version
	auto pluginVersion = Util::GetFormattedVersion(Plugin::VERSION);
	if (Plugin::BUILD_DESCRIBE != std::format("v{}", pluginVersion))
		pluginVersion += " " + Util::GetBuildLabel();
	comments += std::format("Community Shaders {}\n", pluginVersion);

	// Enabled features
	const auto& features = Feature::GetFeatureList();
	std::vector<std::string> enabledFeatures;
	for (auto* feature : features) {
		if (feature->loaded) {
			std::string featVersion = feature->version.empty() ? "unknown" : feature->version;
			enabledFeatures.push_back(std::format("{} ({})", feature->GetShortName(), featVersion));
		}
	}

	// Sort features alphabetically for easier comparison
	std::sort(enabledFeatures.begin(), enabledFeatures.end());

	if (!enabledFeatures.empty()) {
		comments += "Enabled Features:\n";
		for (const auto& feature : enabledFeatures) {
			comments += std::format("- {}\n", feature);
		}
	}

	// Add user comments if provided
	if (!userComments.empty()) {
		comments += "\nUser Comments:\n";
		comments += userComments;
	}

	return comments;
}

void RenderDoc::ApplyAutomaticCommentsToNewCaptures()
{
	if (!renderDocApi) {
		return;
	}

	uint32_t numCaptures = renderDocApi->GetNumCaptures();
	if (numCaptures <= lastCaptureCount) {
		return;  // No new captures
	}

	// Build automatic comments for new captures
	std::string automaticComments = BuildAutomaticCaptureComments("");

	// Apply comments to new captures: user comments to first capture, automatic to others
	std::lock_guard<std::mutex> lock(pendingCommentsMutex);
	for (uint32_t i = lastCaptureCount; i < numCaptures; ++i) {
		std::string capturePath = GetCapturePath(i);
		if (capturePath.empty()) {
			break;
		}

		const std::string& commentsToApply = !pendingCaptureComments.empty() ? pendingCaptureComments : automaticComments;
		renderDocApi->SetCaptureFileComments(capturePath.c_str(), commentsToApply.c_str());
		logger::info("[RenderDoc] Applied comments to capture {}: {}", i, commentsToApply);
		pendingCaptureComments.clear();
		lastCaptureCount = i + 1;
	}
}

std::string RenderDoc::GetOverlayWarningMessage() const
{
	return "WARNING: RenderDoc capture is active, performance will be severely impacted.\n"
		   "Upscaling and Framegeneration may be incompatible.\n"
		   "Press F12, Print Screen or press the Capture button in the RenderDoc feature settings.\n"
		   "Disable RenderDoc capture in the RenderDoc feature settings.";
}

void RenderDoc::ClearFailedDeletions()
{
	failedDeletions.clear();
	logger::info("[RenderDoc] Cleared failed deletion tracking");
}
#undef I18N_KEY_PREFIX
