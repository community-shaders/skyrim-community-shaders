// Screenshot Feature
// Non-blocking screenshot tool. The GPU copy is submitted on the
// render thread; readback, encoding and disk I/O run on the screenshot lane (background tasks) so
// capture does not stall the frame.

#include "Features/ScreenshotFeature.h"
#include "Snapshot/EngineReads.h"

#include <PCH.h>

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "Features/HDRDisplay.h"
#include "Features/Screenshot/Avif.h"
#include "Features/Screenshot/ScreenshotPasses.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/TextureViewer.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Clipboard.h"
#include "Utils/ComScope.h"
#include "Utils/FileSystem.h"
#include "Utils/GameThread.h"

#define I18N_KEY_PREFIX "feature.screenshot."

#include <DirectXTex.h>
#pragma warning(push)
#pragma warning(disable: 4244)  // double->float conversion in third-party header
#include <sk_hdr_png.hpp>
#pragma warning(pop)

#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <malloc.h>

namespace
{
	const DirectX::Image* PrepareSdrImage(const DirectX::ScratchImage& sourceImage, DirectX::ScratchImage& convertedImage)
	{
		if (sourceImage.GetMetadata().format == DXGI_FORMAT_B8G8R8X8_UNORM) {
			return sourceImage.GetImage(0, 0, 0);
		}

		if (SUCCEEDED(DirectX::Convert(
				sourceImage.GetImages(),
				sourceImage.GetImageCount(),
				sourceImage.GetMetadata(),
				DXGI_FORMAT_B8G8R8X8_UNORM,
				DirectX::TEX_FILTER_SRGB,
				0.0f,
				convertedImage))) {
			return convertedImage.GetImage(0, 0, 0);
		}

		return nullptr;
	}

	// Game-root-relative paths (e.g. "Screenshots") must be absolute for CF_HDROP / Discord.
	std::filesystem::path ResolveToAbsoluteGamePath(const std::filesystem::path& path)
	{
		if (path.is_absolute()) {
			return path;
		}
		wchar_t buffer[MAX_PATH]{};
		const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
		if (length > 0 && length < MAX_PATH) {
			return std::filesystem::path(buffer).parent_path() / path;
		}
		std::error_code ec;
		return std::filesystem::absolute(path, ec);
	}

	void RunOnMainThread(std::function<void()> fn)
	{
		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask(std::move(fn));
		} else {
			fn();
		}
	}

	void CopySavedPathToClipboard(bool enabled, const std::filesystem::path& path)
	{
		if (!enabled || path.empty()) {
			return;
		}

		const auto absolutePath = ResolveToAbsoluteGamePath(path);
		std::error_code ec;
		if (!std::filesystem::exists(absolutePath, ec)) {
			logger::warn("Screenshot not found for clipboard: {}", Util::PathHelpers::ToUtf8(absolutePath));
			return;
		}
		if (std::filesystem::file_size(absolutePath, ec) == 0) {
			logger::warn("Screenshot file is empty, skipping clipboard: {}", Util::PathHelpers::ToUtf8(absolutePath));
			return;
		}

		if (!Util::CopyFileToClipboard(absolutePath)) {
			logger::warn("Screenshot saved but clipboard copy failed.");
		}
	}

	bool IsFlatHdrScreenshotCapture()
	{
		return globals::features::hdrDisplay.loaded &&
		       globals::features::hdrDisplay.IsHDREnabledForFrame();
	}

	/** @brief Whether the user's shot leaves the interface out. With HDR on it does so only for CS's menu, so the HUD shows while that is closed. */
	bool ShootsCleanScene()
	{
		return !IsFlatHdrScreenshotCapture() || Menu::GetSingleton()->IsOpen();
	}

	/**
	* @brief The requested engine target. Without one, the scene without the interface when this frame made it for the user's capture, or
	* else the back buffer. Without a_cleanScene always the back buffer.
	*/
	ScreenshotPasses::Source SelectCaptureSource(std::int32_t a_engineTarget, bool a_cleanScene = true)
	{
		namespace Targets = RenderGraph::Engine::Targets;
		if (a_engineTarget >= 0 && a_engineTarget != RE::RENDER_TARGETS::kFRAMEBUFFER) {
			const auto target = Targets::Colour(static_cast<std::uint32_t>(a_engineTarget));
			return { .texture = FrameAnchors::EngineTexture(target), .format = Targets::ViewFormat(target), .description = "an engine target (the request's)", .frame = false };
		}

		// Everything below has the back buffer's format.
		const auto format = Targets::FramebufferFormat();
		if (a_cleanScene && ScreenshotPasses::Get().HasFreshCleanScene())
			return { .texture = ScreenshotPasses::Get().CleanSceneTexture(), .format = format, .description = "the scene before the interface" };
		// The present copies kFRAMEBUFFER's slot into the swap chain, HDR's composite included.
		return { .texture = RenderGraph::Engine::UiTargets::Current().backBuffer, .format = format, .description = "the back buffer" };
	}

	// True when our hotkey is the single PrintScreen key vanilla binds. Anything
	// else (different key, chord, modifier) means the user wants both ours and
	// vanilla independently.
	bool HotkeyCollidesWithVanilla()
	{
		const auto& combo = Menu::GetSingleton()->GetSettings().ScreenshotKey;
		return combo.size() == 1 &&
		       combo[0].GetDevice() == InputDeviceType::Keyboard &&
		       combo[0].GetKey() == VK_SNAPSHOT;
	}

	std::filesystem::path BuildScreenshotPath(const std::string& screenshotPath, const char* extension)
	{
		SYSTEMTIME st;
		GetLocalTime(&st);
		char buf[80];
		snprintf(buf, sizeof(buf), "CS_%04d-%02d-%02d_%02d-%02d-%02d_%03d%s",
			st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond,
			st.wMilliseconds,
			extension);
		return ResolveToAbsoluteGamePath(std::filesystem::path(screenshotPath) / buf);
	}

	struct HdrFormatInfo
	{
		DXGI_FORMAT dxgi;
		sk_hdr_png::format png;
		size_t bytesPerPixel;
	};

	constexpr HdrFormatInfo kHdrFormats[] = {
		{ DXGI_FORMAT_R10G10B10A2_UNORM, sk_hdr_png::format::r10g10b10a2_unorm, 4 },
		{ DXGI_FORMAT_R16G16B16A16_FLOAT, sk_hdr_png::format::r16g16b16a16_pq, 8 },
	};

	const HdrFormatInfo* LookupHdrFormat(DXGI_FORMAT format)
	{
		for (const auto& info : kHdrFormats) {
			if (info.dxgi == format) {
				return &info;
			}
		}
		return nullptr;
	}

	bool IsHdrCaptureFormat(DXGI_FORMAT format)
	{
		return LookupHdrFormat(format) != nullptr;
	}

	// sk_hdr_png requires 16-byte aligned pixel memory.
	bool CopyToAlignedPixelBuffer(
		const DirectX::Image& image,
		size_t bytesPerPixel,
		void*& outAligned,
		size_t& outByteSize)
	{
		if (bytesPerPixel == 0) {
			return false;
		}

		const size_t tightRowBytes = static_cast<size_t>(image.width) * bytesPerPixel;
		outByteSize = tightRowBytes * image.height;

		outAligned = _aligned_malloc(outByteSize, 16);
		if (!outAligned) {
			return false;
		}

		auto* dest = static_cast<uint8_t*>(outAligned);
		const auto* src = image.pixels;
		for (size_t row = 0; row < image.height; ++row) {
			memcpy(dest + row * tightRowBytes, src + row * image.rowPitch, tightRowBytes);
		}
		return true;
	}

	bool SaveHdrPng(
		const DirectX::ScratchImage& image,
		const std::filesystem::path& outputPath,
		int quantizationBits,
		DXGI_FORMAT format)
	{
		const DirectX::Image* firstImage = image.GetImage(0, 0, 0);
		const HdrFormatInfo* hdrInfo = firstImage ? LookupHdrFormat(format) : nullptr;
		if (!firstImage || !hdrInfo || firstImage->format != format) {
			return false;
		}

		void* alignedPixels = nullptr;
		size_t byteSize = 0;
		if (!CopyToAlignedPixelBuffer(*firstImage, hdrInfo->bytesPerPixel, alignedPixels, byteSize)) {
			return false;
		}

		const bool saved = sk_hdr_png::write_image_to_disk(
			outputPath.wstring().c_str(),
			static_cast<unsigned int>(firstImage->width),
			static_cast<unsigned int>(firstImage->height),
			alignedPixels,
			quantizationBits,
			hdrInfo->png,
			false);

		_aligned_free(alignedPixels);
		return saved;
	}

	/** @brief Removes the cICP chunk from a PNG; Discord misreads it, while the iCCP profile still describes the HDR colour space. */
	bool StripPngCicpChunk(const std::filesystem::path& path)
	{
		constexpr size_t kPngSignatureSize = 8;
		constexpr size_t kChunkTypeOffset = 4;
		constexpr size_t kChunkOverhead = 12;  // length + type + CRC

		std::error_code ec;
		const auto fileSize = std::filesystem::file_size(path, ec);
		if (ec) {
			return false;
		}
		std::string data(fileSize, '\0');
		{
			std::ifstream file(path, std::ios::binary);
			if (!file.read(data.data(), static_cast<std::streamsize>(data.size()))) {
				return false;
			}
		}

		for (size_t offset = kPngSignatureSize; offset + kChunkOverhead <= data.size();) {
			uint32_t length;
			std::memcpy(&length, &data[offset], sizeof(length));
			const size_t chunkSize = kChunkOverhead + _byteswap_ulong(length);
			const auto* type = &data[offset + kChunkTypeOffset];
			// cICP must precede IDAT, so stop there.
			if (offset + chunkSize > data.size() || std::memcmp(type, "IDAT", 4) == 0) {
				return false;
			}
			if (std::memcmp(type, "cICP", 4) == 0) {
				data.erase(offset, chunkSize);
				return Util::FileHelpers::WriteFileAtomically(path, data, "HDR screenshot");
			}
			offset += chunkSize;
		}
		return false;
	}

	bool SaveSdrScreenshot(
		DirectX::ScratchImage& image,
		const std::filesystem::path& outputPath,
		bool saveAsPng)
	{
		DirectX::ScratchImage convertedImage;
		const DirectX::Image* saveImage = PrepareSdrImage(image, convertedImage);
		if (!saveImage) {
			return false;
		}

		const GUID& codec = saveAsPng ?
		                        DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG) :
		                        DirectX::GetWICCodec(DirectX::WIC_CODEC_BMP);
		return SUCCEEDED(DirectX::SaveToWICFile(
			*saveImage,
			DirectX::WIC_FLAGS_FORCE_SRGB,
			codec,
			outputPath.c_str()));
	}

	bool SaveScreenshotToDisk(
		DirectX::ScratchImage& image,
		const std::filesystem::path& outputPath,
		DXGI_FORMAT format,
		int hdrPngBitDepth,
		bool saveAsHdrPng,
		bool saveAsHdrAvif,
		bool saveAsSdrPng)
	{
		if (saveAsHdrAvif) {
			const auto* firstImage = image.GetImage(0, 0, 0);
			return firstImage && Screenshot::SaveHdrAvif(*firstImage, outputPath);
		}
		if (saveAsHdrPng) {
			return SaveHdrPng(image, outputPath, hdrPngBitDepth, format);
		}
		return SaveSdrScreenshot(image, outputPath, saveAsSdrPng);
	}

}

ScreenshotFeature::~ScreenshotFeature() = default;

bool ScreenshotFeature::IsInMenu() const
{
	return true;
}

void ScreenshotFeature::PostPostLoad()
{
	ApplyVanillaScreenshotSetting();
}

void ScreenshotFeature::SetupResources()
{
	ScreenshotPasses::Get().Setup();
}

void ScreenshotFeature::ApplyVanillaScreenshotSetting()
{
	// Toggles the in-memory value only; Skyrim.ini on disk is never rewritten.
	GameThread::Write("Screenshot: bAllowScreenShot", [this, disable = disableVanillaScreenshot] {
		auto* setting = CS_ENGINE_READ(Ini, RE::GetINISetting("bAllowScreenShot:Display"));
		if (!setting || setting->GetType() != RE::Setting::Type::kBool)
			return;
		if (!vanillaScreenshotDefault)
			vanillaScreenshotDefault = setting->GetBool();
		const bool allow = disable ? false : *vanillaScreenshotDefault;
		if (setting->GetBool() != allow) {
			setting->data.b = allow;
			logger::info("[Screenshot] Vanilla screenshots {}", allow ? "enabled" : "disabled");
		}
	});
}

void ScreenshotFeature::SuppressVanillaMultiScreenshot() const
{
	// The engine's Multi-Screenshot toggle ignores bAllowScreenShot, so the queued request is cleared directly.
	if (!disableVanillaScreenshot)
		return;
	if (auto* controls = CS_ENGINE_READ(UI, RE::MenuControls::GetSingleton()); controls && controls->screenshotHandler)
		controls->screenshotHandler->multiScreenshotQueued = false;
}

void ScreenshotFeature::LoadSettings(json& a_json)
{
	if (a_json.contains("ScreenshotPath"))
		screenshotPath = a_json["ScreenshotPath"];
	if (a_json.contains("ApplyCropToScreenshot"))
		applyCropToScreenshot = a_json["ApplyCropToScreenshot"];
	if (a_json.contains("HdrPngBitDepth"))
		hdrPngBitDepth = std::clamp<unsigned int>(a_json["HdrPngBitDepth"], 7u, 16u);
	if (a_json.contains("HdrUseAvif") && a_json["HdrUseAvif"].is_boolean())
		hdrUseAvif = a_json["HdrUseAvif"];
	if (a_json.contains("FixDiscordHdr") && a_json["FixDiscordHdr"].is_boolean())
		fixDiscordHdr = a_json["FixDiscordHdr"];
	if (a_json.contains("SdrUsePng"))
		sdrUsePng = a_json["SdrUsePng"];
	if (a_json.contains("CopyToClipboard"))
		copyToClipboard = a_json["CopyToClipboard"];
	if (a_json.contains("DisableVanillaScreenshot") && a_json["DisableVanillaScreenshot"].is_boolean())
		disableVanillaScreenshot = a_json["DisableVanillaScreenshot"];

	subrect.LoadSettings(a_json);
	ApplyVanillaScreenshotSetting();
}

void ScreenshotFeature::SaveSettings(json& a_json)
{
	a_json["ScreenshotPath"] = screenshotPath;
	a_json["ApplyCropToScreenshot"] = applyCropToScreenshot;
	a_json["HdrPngBitDepth"] = hdrPngBitDepth;
	a_json["HdrUseAvif"] = hdrUseAvif;
	a_json["FixDiscordHdr"] = fixDiscordHdr;
	a_json["SdrUsePng"] = sdrUsePng;
	a_json["CopyToClipboard"] = copyToClipboard;
	a_json["DisableVanillaScreenshot"] = disableVanillaScreenshot;
	subrect.SaveSettings(a_json);
}

void ScreenshotFeature::DrawSettings()
{
	ImGui::TextWrapped("%s", T(TKEY("async_note"), "Capture and save run asynchronously without stalling the game."));

	const bool hdrCaptureAvailable = globals::features::hdrDisplay.loaded &&
	                                 globals::features::hdrDisplay.IsHDREnabledForFrame();

	if (hdrCaptureAvailable) {
		int hdrFormat = hdrUseAvif ? 1 : 0;
		ImGui::RadioButton(T(TKEY("hdr_png"), "HDR PNG"), &hdrFormat, 0);
		ImGui::SameLine();
		ImGui::RadioButton(T(TKEY("hdr_avif"), "HDR AVIF"), &hdrFormat, 1);
		hdrUseAvif = hdrFormat != 0;
		if (hdrUseAvif) {
			ImGui::TextWrapped("%s",
				T(TKEY("hdr_avif_note"),
					"Saves PQ/BT.2020 HDR with lossless 4:4:4 encoding. HDR10 pixels retain 10-bit precision; "
					"floating-point pixels are quantized to 12-bit. Encoding runs in the background and may take longer. "
					"Viewing requires HDR AVIF support."));
		} else {
			ImGui::TextWrapped("%s",
				T(TKEY("hdr_note"),
					"HDR enabled: saves the displayed frame as PNG with HDR10 metadata (48 bpp RGB, cICP/cLLi). "
					"Use an HDR-aware viewer such as Windows Photos (HDR on) or Special K SKIF."));
			ImGui::SliderInt(
				T(TKEY("hdr_bit_depth"), "HDR PNG bit depth"),
				reinterpret_cast<int*>(&hdrPngBitDepth),
				7,
				16,
				"%d-bit",
				ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"%s", T(TKEY("hdr_bit_depth_tooltip"),
							  "Quantization for the 48 bpp RGB PNG payload. 11-bit is a good default; "
							  "higher values increase file size with diminishing returns."));
			ImGui::Checkbox(T(TKEY("fix_discord_hdr"), "Fix Discord HDR screenshots"), &fixDiscordHdr);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"%s", T(TKEY("fix_discord_hdr_tooltip"),
							  "Removes the cICP tag from HDR PNGs, which Discord misreads and shows washed out.\n"
							  "The embedded ICC profile still describes the HDR colour space."));
		}
	} else {
		ImGui::TextWrapped("%s",
			T(TKEY("sdr_note"),
				"Enable HDR Display to capture HDR PNG or AVIF screenshots with HDR10 metadata. "
				"SDR captures use the lossless format selected below."));
	}

	if (Util::Button(T(TKEY("take_screenshot"), "Take Screenshot Now"))) {
		captureRequested = true;
	}
	ImGui::SameLine();
	ImGui::Checkbox(T(TKEY("apply_crop"), "Apply crop"), &applyCropToScreenshot);

	ImGui::SeparatorText(T(TKEY("output"), "Output"));

	ImGui::Checkbox(T(TKEY("copy_to_clipboard"), "Copy saved file to clipboard"), &copyToClipboard);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("copy_to_clipboard_tooltip"), "Places the saved screenshot on the clipboard as a file (paste in Explorer or attach in chat apps)."));

	if (!hdrCaptureAvailable) {
		int sdrFormat = sdrUsePng ? 1 : 0;
		ImGui::RadioButton(T(TKEY("format_bmp"), "BMP (lossless)"), &sdrFormat, 0);
		ImGui::SameLine();
		ImGui::RadioButton(T(TKEY("format_png"), "PNG (lossless)"), &sdrFormat, 1);
		sdrUsePng = sdrFormat != 0;
	}

	char buf[260];
	strncpy_s(buf, sizeof(buf), screenshotPath.c_str(), _TRUNCATE);
	ImGui::PushItemWidth(-FLT_MIN - 120.0f);
	if (ImGui::InputText("##ScreenshotFolder", buf, sizeof(buf))) {
		screenshotPath = buf;
	}
	ImGui::PopItemWidth();
	ImGui::SameLine();
	const bool canOpen = !screenshotPath.empty();
	ImGui::BeginDisabled(!canOpen);
	if (Util::Button(T(TKEY("open"), "Open"))) {
		std::error_code ec;
		std::filesystem::create_directories(screenshotPath, ec);
		ShellExecuteA(nullptr, "open", screenshotPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::Text("%s", T(TKEY("folder"), "Folder"));
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("folder_tooltip"),
							  "Relative paths resolve against the Skyrim install dir.\n"
							  "Absolute paths (e.g. D:\\Captures) save there directly."));
	}

	auto& menuSettings = Menu::GetSingleton()->GetSettings();
	Util::InputComboWidget(
		T(TKEY("hotkey"), "Hotkey"),
		menuSettings.ScreenshotKey,
		Menu::GetSingleton()->settingScreenshotKey,
		"Change##ScreenshotFeature");

	if (ImGui::Checkbox(T(TKEY("disable_vanilla"), "Disable vanilla screenshots"), &disableVanillaScreenshot))
		ApplyVanillaScreenshotSetting();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("disable_vanilla_tooltip"),
							  "Suppresses Skyrim's built-in PrintScreen capture while the game is running.\n"
							  "Skyrim.ini is not modified; unchecking restores its bAllowScreenShot value."));

	if (!disableVanillaScreenshot && vanillaScreenshotDefault.value_or(false) && HotkeyCollidesWithVanilla()) {
		Util::Text::WrappedWarning(
			T(TKEY("hotkey_collision_vanilla"),
				"This hotkey collides with vanilla PrintScreen; both saves will fire. "
				"Enable \"Disable vanilla screenshots\" above, or pick a different hotkey."));
	}

	ImGui::SeparatorText(T(TKEY("crop"), "Crop"));

	previewVisible = true;
	auto& passes = ScreenshotPasses::Get();
	const auto preview = passes.StagedCleanScene() ? passes.CleanSceneTexture() : FrameAnchors::Texture{};
	const auto width = preview.Width(), height = preview.Height();
	if (!width || !height) {
		subrect.DrawEditor({}, 1.0f);
		return;
	}
	// With HDR on, the clean scene is the composite, in the display's encoding.
	const auto& hdr = globals::features::hdrDisplay;
	const TextureViewer::View view{ .paperWhite = passes.CleanSceneIsHdr() ? static_cast<float>(hdr.settings.hdrPaperWhite) : 0.0f };
	subrect.DrawEditor([&](float a_width) { TextureViewer::Image(preview, view, a_width); }, static_cast<float>(width) / static_cast<float>(height));
}

bool ScreenshotFeature::UserCapturePending() const
{
	return loaded && (captureRequested || captureDeferred);
}

void ScreenshotFeature::SnapshotCleanSceneOnGraph()
{
	const bool preview = std::exchange(previewVisible, false);
	if (loaded && (preview || (UserCapturePending() && ShootsCleanScene()) || PictureWantsCleanScene()))
		ScreenshotPasses::Get().SnapshotCleanScene();
}

void ScreenshotFeature::ProcessCaptureRequest()
{
	// The user's capture comes first, then the scripted ones in order.
	std::optional<RequestedCapture> request;
	if (captureDeferred || captureRequested.exchange(false)) {
		request.emplace();
	} else {
		std::lock_guard lock(requestedPathsMutex);
		// A request waits for a frame that renders the snapshot it names.
		if (!requestedPaths.empty() &&
			Snapshot::CurrentId() >= requestedPaths.front().minSnapshot) {
			request = std::move(requestedPaths.front());
			requestedPaths.pop();
		}
	}
	auto& passes = ScreenshotPasses::Get();
	if (request) {
		// The user's capture is asked for after the UI drew, so the scene without it comes with a later frame, once the revision that makes its
		// texture is adopted. A frame that then has none, such as the main menu's, is shot as it is.
		captureDeferred = request->path.empty() && passes.IsActive() && ShootsCleanScene() && !passes.HasFreshCleanScene() &&
		                  (!captureDeferred || !passes.CleanSceneReady());
		if (!captureDeferred)
			Capture(std::move(*request));
	}
	// The copies finish in the order they were submitted.
	while (!copying.empty() && copying.front().copy->Done()) {
		if (!EnqueueScreenshot(std::move(copying.front())))
			NotifyFailed();
		copying.pop_front();
	}
	ProcessPicture();
	passes.WantCleanScene(previewVisible || (UserCapturePending() && ShootsCleanScene()) || PictureWantsCleanScene());
}

void ScreenshotFeature::RequestPicture(std::uint64_t a_minSnapshot, bool a_withoutInterface, PictureCallback a_onPicture)
{
	askedPicture.Post(std::make_unique<PictureRequest>(PictureRequest{ a_minSnapshot, a_withoutInterface, std::move(a_onPicture) }));
}

bool ScreenshotFeature::PictureWantsCleanScene()
{
	if (auto asked = askedPicture.Take())
		picture = std::move(asked);
	return picture && picture->withoutInterface && Snapshot::CurrentId() >= picture->minSnapshot;
}

void ScreenshotFeature::ProcessPicture()
{
	auto& passes = ScreenshotPasses::Get();
	if (const bool clean = PictureWantsCleanScene(); picture && Snapshot::CurrentId() >= picture->minSnapshot) {
		// As the user's capture: a later frame has the scene without the interface, once the revision that makes its texture is adopted.
		const bool defers = clean && passes.IsActive() && !passes.HasFreshCleanScene() && (!picture->deferred || !passes.CleanSceneReady());
		picture->deferred = true;
		if (!defers) {
			const auto request = std::exchange(picture, nullptr);
			try {
				const auto source = SelectCaptureSource(-1, clean);
				PictureCopy taken{ .format = source.format, .width = source.texture.Width(), .height = source.texture.Height(), .onPicture = request->onPicture };
				if (IsFlatHdrScreenshotCapture()) {
					const auto hdr = globals::features::hdrDisplay.FrameHDRData();
					taken.hdr = { hdr.paperWhite, hdr.peakNits };
				}
				taken.copy = RenderGraph::HostCopy::SubmitTexture("cs.screenshot.picture", source.texture);
				copyingPicture = std::move(taken);
				logger::debug("Picture for another plugin copied from {}", source.description);
			} catch (const std::exception& e) {
				logger::error("The picture for another plugin could not be copied: {}", e.what());
				request->onPicture(nullptr);
			}
		}
	}
	if (!copyingPicture || !copyingPicture->copy->Done())
		return;
	auto taken = *std::exchange(copyingPicture, std::nullopt);
	const auto onPicture = taken.onPicture;
	if (!RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Background, "picture for a plugin", [taken = std::move(taken)] {
			// The plugin gets its answer whatever happens here.
			std::shared_ptr<const DirectX::ScratchImage> made;
			try {
				const auto bytes = taken.copy->Bytes(0);
				const std::size_t pitch = taken.copy->RowPitch();
				// WIC converts some formats, and needs COM.
				const Util::ComScope com;
				made = Screenshot::MakeSdrPicture(
					{ taken.width, taken.height, taken.format, pitch, pitch * taken.height, reinterpret_cast<std::uint8_t*>(const_cast<std::byte*>(bytes.data())) }, taken.hdr);
				if (!made)
					logger::error("The picture for another plugin could not be made ({}x{}, format {})", taken.width, taken.height, static_cast<int>(taken.format));
			} catch (const std::exception& e) {
				logger::error("The picture for another plugin could not be made: {}", e.what());
			}
			taken.onPicture(std::move(made));
		}))
		onPicture(nullptr);
}

bool ScreenshotFeature::PendingScreenshot::CropReadback()
{
	const auto source = std::exchange(copy, nullptr);
	const std::size_t texelBytes = DirectX::BitsPerPixel(format) / 8;
	const std::size_t rowBytes = width * texelBytes;
	const std::size_t start = static_cast<std::size_t>(cropY) * source->RowPitch() + cropX * texelBytes;
	const auto bytes = source->Bytes(0);
	if (!rowBytes || !height || start + static_cast<std::size_t>(height - 1) * source->RowPitch() + rowBytes > bytes.size() ||
		FAILED(image.Initialize2D(format, width, height, 1, 1)))
		return false;
	const auto* target = image.GetImage(0, 0, 0);
	for (std::size_t row = 0; row < height; ++row)
		std::memcpy(target->pixels + row * target->rowPitch, bytes.data() + start + row * source->RowPitch(), rowBytes);
	return true;
}

bool ScreenshotFeature::EnqueueScreenshot(PendingScreenshot&& screenshot)
try {
	std::call_once(screenshotLaneMade, [this] {
		screenshotLane = new RenderGraph::Frame::JobLane<PendingScreenshot>({ "screenshot", RenderGraph::Frame::Executor::Background },
			[this](PendingScreenshot& a_screenshot) { ProcessScreenshot(a_screenshot); });
	});
	const bool posted = screenshotLane->Post(std::move(screenshot));
	if (!posted)
		logger::error("Screenshot failed: could not hand off to the screenshot lane: the screenshot lane stopped");
	return posted;
} catch (const std::exception& e) {
	// Short of memory, lose the picture rather than the game.
	logger::error("Screenshot failed: could not hand off to the screenshot lane: {}", e.what());
	return false;
}

void ScreenshotFeature::ProcessScreenshot(PendingScreenshot& screenshot)
try {
	// WIC needs COM on the thread that encodes.
	const Util::ComScope com;
	// Let go once the file is written, whichever way this returns.
	const auto keep = std::move(screenshot.keep);

	if (!screenshot.CropReadback()) {
		logger::error("Screenshot failed: the readback does not hold the {}x{} capture at {},{}.", screenshot.width, screenshot.height, screenshot.cropX,
			screenshot.cropY);
		NotifyFailed();
		return;
	}

	Util::FileHelpers::EnsureDirectoryExists(screenshot.outputPath.parent_path());

	const bool saveOk = SaveScreenshotToDisk(
		screenshot.image,
		screenshot.outputPath,
		screenshot.format,
		screenshot.hdrPngBitDepth,
		screenshot.saveAsHdrPng,
		screenshot.saveAsHdrAvif,
		screenshot.saveAsSdrPng);
	if (!saveOk) {
		logger::error(
			"Failed to save {} screenshot.",
			screenshot.saveAsHdrAvif ? "HDR AVIF" : (screenshot.saveAsHdrPng ? "HDR PNG" : "SDR"));
	}

	if (saveOk && screenshot.saveAsHdrPng && screenshot.fixDiscordHdr && !StripPngCicpChunk(screenshot.outputPath)) {
		logger::warn("Failed to strip cICP chunk from HDR PNG for Discord.");
	}

	if (saveOk) {
		CopySavedPathToClipboard(screenshot.copyToClipboard, screenshot.outputPath);
	}

	if (!saveOk) {
		NotifyFailed();
	} else {
		logger::info("Saved screenshot to {}", Util::PathHelpers::ToUtf8(screenshot.outputPath));
		// A scripted capture's notification would show in the next one.
		if (screenshot.notify)
			ShowInGameNotification(std::format("Screenshot saved: {}",
				Util::PathHelpers::ToUtf8(screenshot.outputPath.filename())));
	}
} catch (const std::exception& e) {
	logger::error("Screenshot failed: {}", e.what());
	NotifyFailed();
}

void ScreenshotFeature::ShowInGameNotification(std::string message)
{
	// ShowHUDMessage must run on the game's main thread. Third arg dedupes spam-clicks.
	RunOnMainThread([msg = std::move(message)]() {
		RE::SendHUDMessage::ShowHUDMessage(msg.c_str(), nullptr, true);
	});
}

void ScreenshotFeature::NotifyFailed()
{
	ShowInGameNotification("Screenshot failed - see CommunityShaders.log");
}

void ScreenshotFeature::Capture(RequestedCapture&& a_request)
{
	std::string why;
	try {
		// Only the user's capture leaves the interface out. The crop preview makes the clean scene too.
		const auto source = SelectCaptureSource(a_request.engineTarget, a_request.path.empty() && ShootsCleanScene());
		PendingScreenshot shot;
		if (Prepare(shot, source, a_request.path, why)) {
			shot.keep = std::move(a_request.keep);
			shot.copy = RenderGraph::HostCopy::SubmitTexture("cs.screenshot", source.texture);
			copying.push_back(std::move(shot));
			logger::debug("Screenshot copied from {}", source.description);
		}
	} catch (const std::exception& e) {
		why = e.what();
	}
	if (a_request.path.empty()) {
		if (!why.empty()) {
			logger::error("Screenshot failed: {}.", why);
			NotifyFailed();
		}
		return;
	}
	if (!why.empty())
		logger::error("[Screenshot] {} was lost ({}); it has no file", Util::PathHelpers::ToUtf8(a_request.path.filename()), why);
}

bool ScreenshotFeature::Prepare(PendingScreenshot& a_screenshot, const ScreenshotPasses::Source& a_source, const std::filesystem::path& a_outputPath, std::string& a_why)
{
	a_screenshot.width = a_source.texture.Width();
	a_screenshot.height = a_source.texture.Height();
	// One texel stands for a texture that does not exist now.
	if (a_screenshot.width <= 1 && a_screenshot.height <= 1) {
		a_why = fmt::format("no source: {}", a_source.description);
		return false;
	}
	// A scripted capture stays whole, since what reads it goes by pixel positions.
	if (applyCropToScreenshot && a_outputPath.empty()) {
		const auto region = subrect.GetPixelRegion(a_screenshot.width, a_screenshot.height);
		a_screenshot.cropX = region.x;
		a_screenshot.cropY = region.y;
		a_screenshot.width = region.w;
		a_screenshot.height = region.h;
	}

	// Not from the format alone: the back buffer has an HDR format in SDR too, once HDR Display is loaded.
	const bool flatHdrCapture = a_source.frame && IsFlatHdrScreenshotCapture();
	if (flatHdrCapture && !IsHdrCaptureFormat(a_source.format)) {
		logger::error("Unsupported HDR screenshot format: {}", static_cast<uint32_t>(a_source.format));
		a_why = "unsupported HDR format";
		return false;
	}
	a_screenshot.format = a_source.format;
	a_screenshot.saveAsHdrPng = flatHdrCapture && !hdrUseAvif;
	a_screenshot.saveAsHdrAvif = flatHdrCapture && hdrUseAvif;
	a_screenshot.saveAsSdrPng = !flatHdrCapture && sdrUsePng;
	a_screenshot.hdrPngBitDepth = static_cast<int>(hdrPngBitDepth);
	a_screenshot.fixDiscordHdr = fixDiscordHdr;

	const char* extension = a_screenshot.saveAsHdrAvif ? ".avif" : (a_screenshot.saveAsHdrPng || a_screenshot.saveAsSdrPng ? ".png" : ".bmp");
	a_screenshot.outputPath = a_outputPath.empty() ? BuildScreenshotPath(screenshotPath, extension) :
	                                                 std::filesystem::path(a_outputPath).replace_extension(extension);
	a_screenshot.copyToClipboard = copyToClipboard && a_outputPath.empty();
	a_screenshot.notify = a_outputPath.empty();
	return true;
}

std::shared_ptr<const void> ScreenshotFeature::CountInFlight(std::shared_ptr<const void> a_keep)
{
	scriptedInFlight.fetch_add(1, std::memory_order_acq_rel);
	return std::shared_ptr<const void>(&scriptedInFlight,
		[keep = std::move(a_keep)](std::atomic<std::uint32_t>* a_inFlight) { a_inFlight->fetch_sub(1, std::memory_order_acq_rel); });
}

void ScreenshotFeature::RequestCapture(std::filesystem::path a_outputPath, std::uint64_t a_minSnapshot, std::int32_t a_engineTarget, std::shared_ptr<const void> a_keep)
{
	auto counted = CountInFlight(std::move(a_keep));
	std::lock_guard lock(requestedPathsMutex);
	requestedPaths.push({ .path = std::move(a_outputPath), .minSnapshot = a_minSnapshot, .engineTarget = a_engineTarget, .keep = std::move(counted) });
}

#undef I18N_KEY_PREFIX
