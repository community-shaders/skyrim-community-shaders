// Screenshot Feature
// Non-blocking screenshot tool. GPU copy and readback run on the
// render thread; encoding and disk I/O run on the screenshot lane (background tasks) so
// capture does not stall the frame.

#include "Features/ScreenshotFeature.h"
#include "Snapshot/EngineReads.h"

#include <PCH.h>

#include "Features/DrawcallLimitFix.h"
#include "Features/HDRDisplay.h"
#include "Features/HDRDisplay/ORGHDRDisplay.h"
#include "Features/PhysicalSky.h"
#include "Features/Screenshot/Avif.h"
#include "Features/Screenshot/ORGScreenshot.h"
#include "RenderGraph/Native/Native.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Clipboard.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/GameThread.h"
#include "Utils/Switches.h"

#define I18N_KEY_PREFIX "feature.screenshot."

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#pragma warning(push)
#pragma warning(disable: 4244)  // double->float conversion in third-party header
#include <sk_hdr_png.hpp>
#pragma warning(pop)

#include <format>
#include <fstream>
#include <functional>
#include <malloc.h>

namespace
{
	// Capture source for the current runtime. SRV is non-owning - the texture's
	// lifetime is owned by the slot or a caller-held com_ptr.
	struct CaptureSource
	{
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		// kFRAMEBUFFER's SRV aliases the swap-chain backbuffer, which ImGui's DX11
		// backend can't sample directly. When true, the preview path copies through
		// the SRV-readable cache instead.
		bool needsPreviewCache = false;
		const char* description = "(none)";
		// The render graph's copy (ORGScreenshot): the engine target it is (-1: none), else its import name.
		std::int32_t engineTarget = -1;
		const char* importName = nullptr;
		// The render graph's clean scene (ORGScreenshot::SnapshotCleanScene); texture is null.
		bool graphCleanScene = false;
		// A face of the water reflection cube (ScreenshotFeature::kCubeFaceTarget), or -1. texture is the cube.
		std::int32_t cubeFace = -1;
	};

	struct CaptureStateGuard
	{
		ID3D11DeviceContext* context;
		ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
		winrt::com_ptr<ID3D11ComputeShader> shader;
		ID3D11ClassInstance* instances[256]{};
		UINT instanceCount = ARRAYSIZE(instances);
		ID3D11ShaderResourceView* srvs[2]{};
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11Buffer> cb;

		explicit CaptureStateGuard(ID3D11DeviceContext* a_context) :
			context(a_context)
		{
			context->OMGetRenderTargets(ARRAYSIZE(rtvs), rtvs, dsv.put());
			context->CSGetShader(shader.put(), instances, &instanceCount);
			context->CSGetShaderResources(0, ARRAYSIZE(srvs), srvs);
			context->CSGetUnorderedAccessViews(0, 1, uav.put());
			context->CSGetConstantBuffers(0, 1, cb.put());
			context->OMSetRenderTargets(0, nullptr, nullptr);
			ID3D11UnorderedAccessView* nullUAV = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		}

		~CaptureStateGuard()
		{
			ID3D11ShaderResourceView* nullSRVs[2]{};
			context->CSSetShaderResources(0, ARRAYSIZE(nullSRVs), nullSRVs);
			auto* savedUAV = uav.get();
			const UINT keepCounter = UINT32_MAX;
			context->CSSetUnorderedAccessViews(0, 1, &savedUAV, &keepCounter);
			context->OMSetRenderTargets(ARRAYSIZE(rtvs), rtvs, dsv.get());
			context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
			auto* savedCB = cb.get();
			context->CSSetConstantBuffers(0, 1, &savedCB);
			context->CSSetShader(shader.get(), instances, instanceCount);
			for (auto* rtv : rtvs)
				if (rtv)
					rtv->Release();
			for (auto* srv : srvs)
				if (srv)
					srv->Release();
			for (UINT i = 0; i < instanceCount; ++i)
				if (instances[i])
					instances[i]->Release();
		}
	};

	/**
	 * @brief Copies a staging texture into `image` without stalling on the GPU. Render thread only.
	 * @return DXGI_ERROR_WAS_STILL_DRAWING while the GPU copy is in flight, S_OK on success, E_FAIL otherwise.
	 */
	HRESULT PopulateScratchImageFromStagingTexture(
		ID3D11DeviceContext* context,
		ID3D11Texture2D* stagingTexture,
		DXGI_FORMAT format,
		uint32_t width,
		uint32_t height,
		DirectX::ScratchImage& image)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (const HRESULT mapHr = context->Map(stagingTexture, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped); FAILED(mapHr)) {
			return mapHr == DXGI_ERROR_WAS_STILL_DRAWING ? mapHr : E_FAIL;
		}
		if (!mapped.pData || mapped.RowPitch == 0) {
			context->Unmap(stagingTexture, 0);
			return E_FAIL;
		}

		const HRESULT initHr = image.Initialize2D(format, width, height, 1, 1);
		if (FAILED(initHr)) {
			context->Unmap(stagingTexture, 0);
			return E_FAIL;
		}

		const auto* destImage = image.GetImage(0, 0, 0);
		if (!destImage) {
			context->Unmap(stagingTexture, 0);
			return E_FAIL;
		}

		// Driver-mapped region can be smaller than height * mapped.RowPitch
		// (alignment quirks, partial mappings). Cap by mapped.DepthPitch and
		// clamp each row's copy to whichever of source/dest pitches is smaller -
		// stepping past either side hits unmapped memory and the copy crashes
		// inside rep movsb (see crash 2026-05-19).
		const size_t bytesPerRow = std::min<size_t>(destImage->rowPitch, mapped.RowPitch);
		const size_t mappedDepth = mapped.DepthPitch != 0 ? mapped.DepthPitch :
		                                                    mapped.RowPitch * destImage->height;
		const size_t maxRowsBySize = mapped.RowPitch > 0 ? (mappedDepth / mapped.RowPitch) : 0;
		const size_t rowsToCopy = std::min<size_t>(destImage->height, maxRowsBySize);

		auto* destPixels = image.GetPixels();
		const auto* srcPixels = static_cast<const uint8_t*>(mapped.pData);

		// Initialize2D leaves the pixel buffer uninitialized. If the mapped
		// region is short (rowsToCopy < height) or narrow (bytesPerRow <
		// destImage->rowPitch), the gaps would otherwise read back as
		// undefined memory and SaveToWICFile would encode garbage. Zero-fill
		// up front so any uncopied bytes encode as deterministic black.
		std::memset(destPixels, 0, image.GetPixelsSize());

		for (size_t row = 0; row < rowsToCopy; ++row) {
			memcpy(
				destPixels + row * destImage->rowPitch,
				srcPixels + row * mapped.RowPitch,
				bytesPerRow);
		}

		context->Unmap(stagingTexture, 0);
		return S_OK;
	}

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
			logger::warn("Screenshot not found for clipboard: {}", absolutePath.string());
			return;
		}
		if (std::filesystem::file_size(absolutePath, ec) == 0) {
			logger::warn("Screenshot file is empty, skipping clipboard: {}", absolutePath.string());
			return;
		}

		if (!Util::CopyFileToClipboard(absolutePath)) {
			logger::warn("Screenshot saved but clipboard copy failed.");
		}
	}

	// Resolves the slot's underlying texture, falling back to QueryInterface on
	// SRV/RTV when slot.texture is null (kFRAMEBUFFER on flat aliases the swap-
	// chain backbuffer that way). `holder` keeps the QI refcount alive across
	// the caller's use of the returned pointer.
	ID3D11Texture2D* ResolveSlotTexture(
		const RE::BSGraphics::RenderTargetData& slot,
		winrt::com_ptr<ID3D11Texture2D>& holder)
	{
		if (slot.texture) {
			return REX::W32::AsReal(slot.texture);
		}
		auto resolveFromView = [&](ID3D11View* view) -> ID3D11Texture2D* {
			if (!view) {
				return nullptr;
			}
			winrt::com_ptr<ID3D11Resource> resource;
			view->GetResource(resource.put());
			if (!resource) {
				return nullptr;
			}
			if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), holder.put_void()))) {
				return nullptr;
			}
			return holder.get();
		};
		if (auto* tex = resolveFromView(REX::W32::AsReal(slot.SRV))) {
			return tex;
		}
		return resolveFromView(REX::W32::AsReal(slot.RTV));
	}

	// ApplyHDR has encoded the back buffer before the actual Present.
	ID3D11Texture2D* ResolveDisplayedBackBuffer(winrt::com_ptr<ID3D11Texture2D>& holder)
	{
		if (!globals::d3d::swapChain) {
			return nullptr;
		}

		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		if (FAILED(globals::d3d::swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), backBuffer.put_void()))) {
			return nullptr;
		}
		holder = std::move(backBuffer);
		return holder.get();
	}

	bool IsFlatHdrScreenshotCapture()
	{
		return globals::features::hdrDisplay.loaded &&
		       globals::features::hdrDisplay.IsHDREnabledForFrame();
	}

	// Picks the capture source:
	//   HDR + CS menu open -> clean HDR composite (no UI, no menu blur): the graph's in graph modes, else D3D11's.
	//   HDR / D3D12        -> swap-chain back buffer after ApplyHDR, plus separate FG UI.
	//   otherwise          -> kFRAMEBUFFER (tonemapped UNORM).
	// forCapture: post-blur screenshot uses the snapshot; pre-blur preview uses hdrTexture.
	CaptureSource SelectCaptureSource(winrt::com_ptr<ID3D11Texture2D>& holder, bool forCapture, std::int32_t a_engineTarget = -1)
	{
		CaptureSource src;
		auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
		if (!renderer) {
			return src;
		}

		// A face of the water reflection cube: the cube texture, copied from the face's array slice.
		if (a_engineTarget >= ScreenshotFeature::kCubeFaceTarget && a_engineTarget < ScreenshotFeature::kCubeFaceTarget + 6) {
			auto& cube = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
			if (cube.texture) {
				src.texture = REX::W32::AsReal(cube.texture);
				src.srv = REX::W32::AsReal(cube.SRV);
				src.needsPreviewCache = true;
				src.description = "a face of the water reflection cube (the request's)";
				src.importName = "screenshot.cube";
				src.cubeFace = a_engineTarget - ScreenshotFeature::kCubeFaceTarget;
				return src;
			}
			src.description = "the frame's source: the reflection cube has no texture";
			return src;
		}
		// A request for an engine render target (RequestCapture's a_engineTarget) comes before every source of the frame. A target with
		// no memory in the render graph's modes (EngineTargetSet) is never imported: its use is fatal there, so the frame's source is
		// shot instead.
		if (a_engineTarget >= 0 && a_engineTarget < RE::RENDER_TARGETS::kTOTAL &&
			!RenderGraph::Engine::Targets::Unbacked(RenderGraph::Engine::Targets::Colour(static_cast<std::uint32_t>(a_engineTarget)))) {
			auto& target = renderer->GetRuntimeData().renderTargets[a_engineTarget];
			if (auto* texture = ResolveSlotTexture(target, holder)) {
				src.texture = texture;
				src.srv = REX::W32::AsReal(target.SRV);
				src.needsPreviewCache = true;
				src.description = "an engine target (the request's)";
				src.engineTarget = a_engineTarget;
				src.importName = "screenshot.target";
				return src;
			}
			// No texture behind it this frame (not created, or a slot the graph does not resolve): the request's capture takes the
			// frame's source instead, which its description names.
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::warn("[Screenshot] engine target {} has no texture to read; the capture takes the frame's source instead (logged once)", a_engineTarget);
			src.description = "the frame's source: the requested engine target has no texture";
		}

		if (IsFlatHdrScreenshotCapture()) {
			// Graph modes: the graph composed the scene alone this frame, since the menu is open (ORGHDRDisplay::Compose).
			if (forCapture && Menu::GetSingleton()->IsOpen()) {
				if (auto* clean = ORGHDRDisplay::Get().CleanOutputThisFrame()) {
					src.texture = clean;
					src.description = "HDR clean composite on the render graph (no UI, no menu blur)";
					src.importName = "screenshot.hdr-clean";
					return src;
				}
			}
			// Recompose from the clean scene with no UI buffer.
			auto& hdr = globals::features::hdrDisplay;
			if (!hdr.hdrTexture || !hdr.outputTexture || !hdr.hdrDataCB || !hdr.GetHDROutputCS())
				return src;

			if (Menu::GetSingleton()->IsOpen() && hdr.outputTexture && hdr.outputTexture->srv) {
				ID3D11ShaderResourceView* sceneSRV =
					(forCapture && hdr.IsCleanSceneCaptureFresh()) ? hdr.cleanSceneCapture->srv.get() :
																	 (hdr.hdrTexture ? hdr.hdrTexture->srv.get() : nullptr);
				if (sceneSRV) {
					if (ID3D11Texture2D* clean = hdr.ComposeCleanCapture(sceneSRV, /*sdrPreview=*/!forCapture)) {
						src.texture = clean;
						src.srv = hdr.outputTexture->srv.get();
						src.needsPreviewCache = false;
						src.description = "HDR clean composite (no UI, no menu blur)";
						src.importName = "screenshot.hdr-clean";
						return src;
					}
				}
			}
		}

		if (!IsFlatHdrScreenshotCapture()) {
			if (forCapture && ORGScreenshot::Get().HasFreshCleanScene()) {
				src.graphCleanScene = true;
				src.description = "Pre-UI scene snapshot on the render graph (no HUD, no menu blur)";
				return src;
			}
			if (auto* clean = globals::features::screenshotFeature.GetFreshCleanScene()) {
				src.texture = clean;
				src.description = "Pre-UI scene snapshot (no HUD, no menu blur)";
				return src;
			}
		}

		// Frame generation runs on DXVK's Vulkan presenter, after the D3D11 back buffer: the back buffer is the composite.
		if (IsFlatHdrScreenshotCapture()) {
			src.texture = ResolveDisplayedBackBuffer(holder);
			src.needsPreviewCache = true;
			src.description = "Swap chain back buffer (display composite)";
			src.importName = "screenshot.back-buffer";
			return src;
		}

		// CS_ORG_SHOT_TARGET=<n> (a diagnostic): the shot copies engine render target n instead of the framebuffer, as it is at the
		// capture point.
		static const auto shotTarget = static_cast<std::int32_t>(Switches::Number("CS_ORG_SHOT_TARGET", RE::RENDER_TARGETS::kFRAMEBUFFER));
		if (shotTarget != RE::RENDER_TARGETS::kFRAMEBUFFER && shotTarget >= 0 && shotTarget < RE::RENDER_TARGETS::kTOTAL) {
			auto& target = renderer->GetRuntimeData().renderTargets[shotTarget];
			if (auto* texture = ResolveSlotTexture(target, holder)) {
				src.texture = texture;
				src.srv = REX::W32::AsReal(target.SRV);
				src.needsPreviewCache = true;
				src.description = "an engine target (CS_ORG_SHOT_TARGET)";
				src.engineTarget = shotTarget;
				src.importName = "screenshot.target";
				return src;
			}
		}
		// CS_ORG_SHOT_PHYSSKY (a diagnostic): the shot copies a Physical Sky texture as it is at the capture point. apshadow is the
		// aerial perspective shadow. cubelum, cubetr, tracelum, tracetr and traceaux are face 0 of the cloud reflection cubes.
		static const auto physSkyShot = Switches::Value("CS_ORG_SHOT_PHYSSKY");
		auto& sky = globals::features::physicalSky;
		Texture2D* physSkyTexture = physSkyShot == "apshadow" ? sky.texApShadow.get() :
		                            physSkyShot == "cubelum"  ? sky.texVolCubeLum.get() :
		                            physSkyShot == "cubetr"   ? sky.texVolCubeTr.get() :
		                            physSkyShot == "tracelum" ? sky.texVolCubeTraceLum.get() :
		                            physSkyShot == "tracetr"  ? sky.texVolCubeTraceTr.get() :
		                            physSkyShot == "traceaux" ? sky.texVolCubeTraceAux.get() :
		                                                        nullptr;
		if (sky.loaded && physSkyTexture) {
			auto* texture = physSkyTexture;
			src.texture = texture->resource.get();
			src.srv = texture->srv.get();
			src.needsPreviewCache = true;
			src.description = "a Physical Sky texture (CS_ORG_SHOT_PHYSSKY)";
			src.importName = "screenshot.physsky";
			return src;
		}
		auto& slot = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER];
		src.texture = ResolveSlotTexture(slot, holder);
		src.srv = REX::W32::AsReal(slot.SRV);
		src.needsPreviewCache = true;
		if (a_engineTarget < 0)
			src.description = "kFRAMEBUFFER";
		src.engineTarget = static_cast<std::int32_t>(RE::RENDER_TARGETS::kFRAMEBUFFER);
		src.importName = "screenshot.framebuffer";
		return src;
	}

	ORGScreenshot::Source OrgSource(const CaptureSource& a_source)
	{
		return { .texture = a_source.texture,
			.srv = a_source.srv,
			.engineTarget = a_source.engineTarget,
			.importName = a_source.importName,
			.cleanScene = a_source.graphCleanScene,
			.cubeFace = a_source.cubeFace };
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

	// Forces BlendEnable=FALSE and opaque alpha for the preview Image draw.
	// Paired with ImDrawCallback_ResetRenderState queued by Subrect::DrawEditor.
	void OpaquePreviewBlendCallback(const ImDrawList*, const ImDrawCmd*)
	{
		const bool writeAlpha = IsFlatHdrScreenshotCapture() && Menu::GetSingleton()->IsOpen();

		static winrt::com_ptr<ID3D11BlendState> rgbBlend;
		static winrt::com_ptr<ID3D11BlendState> rgbaBlend;
		auto& blend = writeAlpha ? rgbaBlend : rgbBlend;
		if (!blend) {
			D3D11_BLEND_DESC desc{};
			desc.RenderTarget[0].BlendEnable = FALSE;
			desc.RenderTarget[0].RenderTargetWriteMask =
				D3D11_COLOR_WRITE_ENABLE_RED |
				D3D11_COLOR_WRITE_ENABLE_GREEN |
				D3D11_COLOR_WRITE_ENABLE_BLUE |
				(writeAlpha ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0);
			globals::d3d::device->CreateBlendState(&desc, blend.put());
		}
		if (blend) {
			globals::d3d::context->OMSetBlendState(blend.get(), nullptr, 0xFFFFFFFF);
		}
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
	ORGScreenshot::Get().Setup();
}

void ScreenshotFeature::ApplyVanillaScreenshotSetting()
{
	// Toggles the in-memory value only; Skyrim.ini on disk is never rewritten. An INI value is game state: game thread.
	GameThread::Write(GameWrite::kScreenshotIni, [this, disable = disableVanillaScreenshot] {
		auto* setting = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("bAllowScreenShot:Display"));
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
	if (auto* controls = CS_ENGINE_READ(UI, RecordTime, RE::MenuControls::GetSingleton()); controls && controls->screenshotHandler)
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

	// Preview reflects what Capture() would save; asks next frame's pre-UI hook for a snapshot.
	previewVisible = true;
	CaptureStateGuard guard(globals::d3d::context);
	winrt::com_ptr<ID3D11Texture2D> previewTextureKeepAlive;
	const auto src = SelectCaptureSource(previewTextureKeepAlive, /*forCapture=*/false);

	ID3D11ShaderResourceView* previewView = src.srv;
	if (src.texture && (src.needsPreviewCache || !previewView)) {
		EnsurePreviewCache(src.texture);
		if (previewCacheSRV && previewCacheTexture) {
			globals::d3d::context->CopySubresourceRegion(
				previewCacheTexture.get(), 0, 0, 0, 0, src.texture, 0, nullptr);
			previewView = previewCacheSRV.get();
		}
	}

	subrect.DrawEditor(previewView, src.texture, 1.0f, 0.0f, OpaquePreviewBlendCallback);
}

void ScreenshotFeature::EnsurePreviewCache(ID3D11Texture2D* sourceTexture)
{
	if (!sourceTexture) {
		return;
	}
	D3D11_TEXTURE2D_DESC srcDesc{};
	sourceTexture->GetDesc(&srcDesc);

	// Reuse the cache when the source dimensions/format haven't changed.
	if (previewCacheTexture) {
		D3D11_TEXTURE2D_DESC cacheDesc{};
		previewCacheTexture->GetDesc(&cacheDesc);
		if (cacheDesc.Width == srcDesc.Width &&
			cacheDesc.Height == srcDesc.Height &&
			cacheDesc.Format == srcDesc.Format) {
			return;
		}
		previewCacheSRV = nullptr;
		previewCacheTexture = nullptr;
	}

	// SRV-readable copy. Match source format for CopySubresourceRegion compatibility.
	D3D11_TEXTURE2D_DESC cacheDesc = srcDesc;
	cacheDesc.MipLevels = 1;
	cacheDesc.ArraySize = 1;
	cacheDesc.SampleDesc.Count = 1;
	cacheDesc.SampleDesc.Quality = 0;
	cacheDesc.Usage = D3D11_USAGE_DEFAULT;
	cacheDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	cacheDesc.CPUAccessFlags = 0;
	cacheDesc.MiscFlags = 0;

	if (FAILED(globals::d3d::device->CreateTexture2D(&cacheDesc, nullptr, previewCacheTexture.put()))) {
		previewCacheTexture = nullptr;
		return;
	}
	Util::SetResourceName(previewCacheTexture.get(), "Screenshot::PreviewCache");
	if (FAILED(globals::d3d::device->CreateShaderResourceView(
			previewCacheTexture.get(), nullptr, previewCacheSRV.put()))) {
		previewCacheSRV = nullptr;
		previewCacheTexture = nullptr;
		return;
	}
	Util::SetResourceName(previewCacheSRV.get(), "Screenshot::PreviewCache SRV");
}

void ScreenshotFeature::Reset()
{
	if (previewCacheTexture && !Menu::GetSingleton()->IsOpen()) {
		previewCacheSRV = nullptr;
		previewCacheTexture = nullptr;
	}
}

void ScreenshotFeature::SnapshotCleanScene()
{
	const bool previewWanted = std::exchange(previewVisible, false);
	// The render graph took this frame's capture snapshot already.
	const bool captureWanted = captureRequested && !ORGScreenshot::Get().HasFreshCleanScene();
	if (!loaded || !(captureWanted || previewWanted) || IsFlatHdrScreenshotCapture() || !CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)) {
		if (cleanSceneTexture && globals::state->frameCount - cleanSceneFrame > 600)
			cleanSceneTexture.reset();
		return;
	}

	winrt::com_ptr<ID3D11Texture2D> sceneKeepAlive;
	auto* scene = ResolveSlotTexture(CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER], sceneKeepAlive);
	if (!scene)
		return;

	D3D11_TEXTURE2D_DESC desc{};
	scene->GetDesc(&desc);
	if (!cleanSceneTexture || cleanSceneTexture->desc.Width != desc.Width || cleanSceneTexture->desc.Height != desc.Height || cleanSceneTexture->desc.Format != desc.Format) {
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.SampleDesc.Quality = 0;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		cleanSceneTexture = std::make_unique<Texture2D>(desc, "Screenshot::CleanScene");
	}
	globals::d3d::context->CopyResource(cleanSceneTexture->resource.get(), scene);
	cleanSceneFrame = globals::state->frameCount;
}

ID3D11Texture2D* ScreenshotFeature::GetFreshCleanScene() const
{
	return cleanSceneTexture && cleanSceneFrame == globals::state->frameCount ? cleanSceneTexture->resource.get() : nullptr;
}

void ScreenshotFeature::SnapshotCleanSceneOnGraph()
{
	if (!loaded || !captureRequested || IsFlatHdrScreenshotCapture() || !ORGScreenshot::Get().IsActive())
		return;
	// A frame it does not copy, such as before the copy's first build switches in, falls back to the D3D11 snapshot.
	(void)ORGScreenshot::Get().SnapshotCleanScene();
}

bool ScreenshotFeature::HasFreshCleanScene() const
{
	return GetFreshCleanScene() || ORGScreenshot::Get().HasFreshCleanScene();
}

void ScreenshotFeature::ProcessCaptureRequest()
{
	ProcessPendingReadbacks();
	// The Present's time, once a Present (a frame may pass here twice).
	if (const auto present = globals::state->frameCount; present != lastTimedPresent) {
		lastTimedPresent = present;
		presentMs[presentsTimed++ % presentMs.size()] = ScreenshotBurst::NowMs();
	}
	// A deferred or waiting capture keeps the path it was requested with.
	if (!captureDeferred && !captureWaiting) {
		captureOutputPath.clear();
		captureKeep.reset();
		captureEngineTarget = -1;
		std::lock_guard lock(requestedPathsMutex);
		// A burst takes the Presents from here until it has its frames. Later requests wait behind it.
		if (!activeBurst && !requestedPaths.empty() && requestedPaths.front().burst) {
			activeBurst = std::move(requestedPaths.front().burst);
			requestedPaths.pop();
		}
#if !defined(CS_RELEASE_PROFILE)
		// A watch never ends, so a burst behind it would wait (and hold the steps that wait for it) until the game exits: it is dropped.
		const bool watching = activeBurst && activeBurst->watch;
		while (watching && !requestedPaths.empty() && requestedPaths.front().burst) {
			logger::error("[TEST] burst {}: dropped, a flicker watch holds the Presents for good", requestedPaths.front().burst->directory.filename().string());
			requestedPaths.pop();
			scriptedInFlight.fetch_sub(1, std::memory_order_acq_rel);
		}
#else
		constexpr bool watching = false;
#endif
		// A request waits for a frame that renders the snapshot it names. Under a watch it takes its Present from the watch (a shot step,
		// the sun trace's mask shots), which skips that one.
		if ((!activeBurst || watching) && !requestedPaths.empty() && !requestedPaths.front().burst &&
			Snapshot::CurrentId() >= requestedPaths.front().minSnapshot) {
			captureOutputPath = std::move(requestedPaths.front().path);
			captureKeep = std::move(requestedPaths.front().keep);
			captureEngineTarget = requestedPaths.front().engineTarget;
			requestedPaths.pop();
			captureRequested = true;
		}
	}
#if !defined(CS_RELEASE_PROFILE)
	if (activeBurst)
		StepBurst();
#endif
	if (captureRequested.exchange(false)) {
		// Hotkeys and the button are handled after the UI draws, so the pre-UI snapshot needs a one-frame wait.
		// Scripted captures (RequestCapture) keep the frame they were asked for.
		if (!IsFlatHdrScreenshotCapture() && captureOutputPath.empty() && !HasFreshCleanScene() && !captureDeferred) {
			captureDeferred = true;
			captureRequested = true;
		} else {
			captureDeferred = false;
			captureWaiting = false;
			try {
				Capture();
			} catch (const std::exception& e) {
				logger::error("Screenshot capture failed: {}", e.what());
			} catch (...) {
				logger::error("Screenshot capture failed with an unknown exception.");
			}
			if (captureWaiting)
				captureRequested = true;
#if !defined(CS_RELEASE_PROFILE)
			// A scripted shot names the snapshot its frame rendered (cs-test's cadence comparison reads it).
			if (!captureWaiting && !captureOutputPath.empty()) {
				// The eye the frame drew with, to compare with the player's place the shot step logged, and in native what DCLF still withholds.
				const auto& camera = Snapshot::FrameCamera::Main();
				const auto& eye = camera.GetCameraPosAdjust();
				const auto& view = camera.GetCameraView();
				logger::info("[TEST] shot {} rendered snapshot {} (render frame {}), eye {:.0f} {:.0f} {:.0f}, view rows ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f}){}",
					captureOutputPath.stem().string(), Snapshot::CurrentId(), Snapshot::Render().frame, eye.x, eye.y, eye.z, view._11, view._12, view._13, view._21,
					view._22, view._23, view._31, view._32, view._33,
					Snapshot::FrameCamera::Owned() ? "; " + DrawcallLimitFix::DescribeLoadHold() + "; " + DrawcallLimitFix::AuditFrameRows() : std::string());
			}
#endif
		}
	}
	// The render graph's readbacks: finished ones go to the screenshot lane.
	ORGScreenshot::Get().Poll();
}

void ScreenshotFeature::ProcessPendingReadbacks()
{
	std::erase_if(pendingReadbacks, [this](PendingScreenshot& screenshot) {
		const HRESULT hr = PopulateScratchImageFromStagingTexture(
			globals::d3d::context,
			screenshot.stagingTexture.get(),
			screenshot.format,
			screenshot.width,
			screenshot.height,
			screenshot.image);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
			return false;
		}
		screenshot.stagingTexture = nullptr;
		if (FAILED(hr)) {
			logger::error("Failed to map screenshot staging texture.");
		} else {
			if (screenshot.burst)
				++screenshot.burst->handed;
			// Throwing out of the predicate would leave moved-from entries in pendingReadbacks.
			try {
				EnqueueScreenshot(std::move(screenshot));
			} catch (const std::exception& e) {
				logger::error("Screenshot failed: could not hand off to the screenshot lane: {}", e.what());
			}
		}
		return true;
	});
}

void ScreenshotFeature::EnqueueScreenshot(PendingScreenshot&& screenshot)
{
	// An encode is long CPU work; the file write is its tail.
	std::call_once(screenshotLaneMade, [this] {
		screenshotLane = new RenderGraph::Frame::JobLane<PendingScreenshot>({ "screenshot", RenderGraph::Frame::Executor::Background },
			[this](PendingScreenshot& a_screenshot) { ProcessScreenshot(a_screenshot); });
	});
	if (!screenshotLane->Post(std::move(screenshot)))
		throw std::runtime_error("the screenshot lane stopped");
}

void ScreenshotFeature::ProcessScreenshot(PendingScreenshot& a_screenshot)
{
	// WIC needs COM on the thread that encodes. A thread already in another apartment keeps it.
	const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const struct ComScope
	{
		HRESULT result;
		~ComScope()
		{
			if (SUCCEEDED(result))
				CoUninitialize();
		}
	} comScope{ com };
	auto& screenshot = a_screenshot;
#if !defined(CS_RELEASE_PROFILE)
	if (screenshot.burst) {
		ProcessBurstEntry(screenshot);
		return;
	}
#endif

	// A render-graph readback (ORGScreenshot): its crop into the image here, off the render thread.
	if (!screenshot.readback.data.empty()) {
		// A resize adopted between the request and its copy gives a smaller frame: the copy holds that frame, so the crop shrinks to it.
		if (screenshot.cropX < screenshot.readback.width && screenshot.cropY < screenshot.readback.height &&
			(screenshot.cropX + screenshot.width > screenshot.readback.width || screenshot.cropY + screenshot.height > screenshot.readback.height)) {
			logger::info("Screenshot: the frame was resized before its copy; the {}x{} capture is saved at {}x{}", screenshot.width, screenshot.height,
				(std::min)(screenshot.width, screenshot.readback.width - screenshot.cropX), (std::min)(screenshot.height, screenshot.readback.height - screenshot.cropY));
			screenshot.width = (std::min)(screenshot.width, screenshot.readback.width - screenshot.cropX);
			screenshot.height = (std::min)(screenshot.height, screenshot.readback.height - screenshot.cropY);
		}
		const bool copied = ORGScreenshot::Crop(screenshot.readback, screenshot.cropX, screenshot.cropY, screenshot.width, screenshot.height,
			screenshot.format, screenshot.image);
		const auto readbackWidth = screenshot.readback.width;
		const auto readbackHeight = screenshot.readback.height;
		screenshot.readback = {};
		if (!copied) {
			logger::error("Screenshot failed: the render graph's readback ({}x{}) does not hold the {}x{} capture at {},{}.",
				readbackWidth, readbackHeight, screenshot.width, screenshot.height, screenshot.cropX, screenshot.cropY);
			ShowInGameNotification("Screenshot failed - see CommunityShaders.log");
			return;
		}
	}

	// A small half-float Physical Sky shot is also logged as hex, one 4-digit half per channel, because its PNG clips the values.
	if (static const auto physSkyRaw = Switches::Value("CS_ORG_SHOT_PHYSSKY"); !physSkyRaw.empty()) {
		if (const auto* raw = screenshot.image.GetImage(0, 0, 0); raw && raw->format == DXGI_FORMAT_R16G16B16A16_FLOAT && raw->width <= 64) {
			std::string text;
			for (size_t y = 0; y < raw->height; ++y) {
				const auto* row = reinterpret_cast<const uint16_t*>(raw->pixels + y * raw->rowPitch);
				for (size_t i = 0; i < raw->width * 4; ++i)
					text += std::format("{:04x}", row[i]);
			}
			logger::info("Screenshot: Physical Sky raw {}x{} RGBA16F: {}", raw->width, raw->height, text);
		}
	}
	// A reflection cube face's mean and peak colour, since its PNG clips the half floats.
	if (screenshot.cubeFace >= 0) {
		if (const auto* raw = screenshot.image.GetImage(0, 0, 0); raw && raw->format == DXGI_FORMAT_R16G16B16A16_FLOAT && raw->width && raw->height) {
			std::array<double, 3> sum{};
			std::array<float, 3> peak{};
			for (size_t y = 0; y < raw->height; ++y) {
				const auto* row = reinterpret_cast<const DirectX::PackedVector::HALF*>(raw->pixels + y * raw->rowPitch);
				for (size_t x = 0; x < raw->width; ++x)
					for (size_t c = 0; c < 3; ++c) {
						const float value = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 4 + c]);
						sum[c] += value;
						peak[c] = (std::max)(peak[c], value);
					}
			}
			const double texels = double(raw->width) * raw->height;
			logger::info("[TEST] cube face {} ({}): mean {:.4f} {:.4f} {:.4f}, peak {:.3f} {:.3f} {:.3f}", screenshot.cubeFace, screenshot.outputPath.filename().string(),
				sum[0] / texels, sum[1] / texels, sum[2] / texels, peak[0], peak[1], peak[2]);
		} else {
			logger::info("[TEST] cube face {} ({}): format {} has no mean here", screenshot.cubeFace, screenshot.outputPath.filename().string(),
				raw ? static_cast<int>(raw->format) : -1);
		}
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
		ShowInGameNotification("Screenshot failed - see CommunityShaders.log");
	} else {
		logger::info("Saved screenshot to {}", screenshot.outputPath.string());
		// A scripted capture's notification would show in the next one.
		if (screenshot.notify)
			ShowInGameNotification(std::format("Screenshot saved: {}",
				screenshot.outputPath.filename().string()));
	}
	// A scripted capture is done (saved or failed): the file is whole or absent.
	if (!screenshot.notify && scriptedInFlight.load(std::memory_order_acquire) != 0)
		scriptedInFlight.fetch_sub(1, std::memory_order_acq_rel);
}

void ScreenshotFeature::ShowInGameNotification(std::string message)
{
	// ShowHUDMessage must run on the game's main thread. Third arg dedupes spam-clicks.
	RunOnMainThread([msg = std::move(message)]() {
		RE::SendHUDMessage::ShowHUDMessage(msg.c_str(), nullptr, true);
	});
}

void ScreenshotFeature::Capture()
{
	std::string why;
	if (CaptureInto(nullptr, &why) || captureWaiting || captureOutputPath.empty())
		return;
	// The test runner's exit waits for every scripted capture, so a lost one is counted off.
	logger::error("[TEST] shot {} was lost ({}); it has no file", captureOutputPath.filename().string(), why);
	if (scriptedInFlight.load(std::memory_order_acquire) != 0)
		scriptedInFlight.fetch_sub(1, std::memory_order_acq_rel);
}

bool ScreenshotFeature::CaptureInto(const std::shared_ptr<ScreenshotBurst::Burst>& a_burst, std::string* a_why)
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;
	const auto fail = [&](std::string a_reason) {
		if (a_why)
			*a_why = std::move(a_reason);
		return false;
	};

	if (!device || !context)
		return fail("no device");

	CaptureStateGuard guard(context);
	winrt::com_ptr<ID3D11Texture2D> sourceTextureKeepAlive;
	const auto src = SelectCaptureSource(sourceTextureKeepAlive, /*forCapture=*/true, a_burst ? a_burst->engineTarget : captureEngineTarget);
	logger::debug("Capturing from {}", src.description);

	const auto* cleanDesc = src.graphCleanScene ? ORGScreenshot::Get().CleanSceneDesc() : nullptr;
	if (!src.texture && !cleanDesc) {
		logger::error("Failed to acquire screenshot source texture ({}).", src.description);
		return fail("no source");
	}
	// A burst keeps the source of its first frame: a frame from another (with or without the HUD) is skipped. A watch follows the
	// source and starts its window again.
	if (a_burst && a_burst->source != src.description) {
		if (!a_burst->watch)
			return fail(fmt::format("source {}", src.description));
		logger::info("[TEST] flicker watch {}: source {} (was {})", a_burst->directory.filename().string(), src.description, a_burst->source);
		a_burst->source = src.description;
		++a_burst->sourceChanges;
	}
	ID3D11Texture2D* sourceTexture = src.texture;

	D3D11_TEXTURE2D_DESC srcDesc{};
	if (cleanDesc)
		srcDesc = *cleanDesc;
	else
		sourceTexture->GetDesc(&srcDesc);

	uint32_t copyX = 0;
	uint32_t copyY = 0;
	uint32_t copyW = srcDesc.Width;
	uint32_t copyH = srcDesc.Height;

	if (applyCropToScreenshot) {
		auto region = subrect.GetPixelRegion(srcDesc.Width, srcDesc.Height);
		copyX = region.x;
		copyY = region.y;
		copyW = region.w;
		copyH = region.h;
	}

	// Match SelectCaptureSource: only the flat HDR back-buffer path uses HDR encoding.
	// Do not key off DXGI format alone — kFRAMEBUFFER can be float/HDR-sized in SDR mode.
	const bool flatHdrCapture = IsFlatHdrScreenshotCapture();
	if (flatHdrCapture && !IsHdrCaptureFormat(srcDesc.Format)) {
		logger::error("Unsupported HDR screenshot format: {}", static_cast<uint32_t>(srcDesc.Format));
		return fail("unsupported HDR format");
	}
	const bool saveAsHdrPng = flatHdrCapture && !hdrUseAvif;
	const bool saveAsHdrAvif = flatHdrCapture && hdrUseAvif;
	const bool saveAsSdrPng = !flatHdrCapture && sdrUsePng;

	const char* extension = saveAsHdrAvif ? ".avif" : (saveAsHdrPng || saveAsSdrPng ? ".png" : ".bmp");
	const auto outputPath = a_burst                   ? a_burst->directory / fmt::format("f{:03}{}", a_burst->asked, extension) :
	                        captureOutputPath.empty() ? BuildScreenshotPath(screenshotPath, extension) :
	                                                    std::filesystem::path(captureOutputPath).replace_extension(extension);
	PendingScreenshot screenshot;
	screenshot.format = srcDesc.Format;
	screenshot.width = copyW;
	screenshot.height = copyH;
	screenshot.saveAsHdrPng = saveAsHdrPng;
	screenshot.saveAsHdrAvif = saveAsHdrAvif;
	screenshot.saveAsSdrPng = saveAsSdrPng;
	screenshot.hdrPngBitDepth = static_cast<int>(hdrPngBitDepth);
	screenshot.fixDiscordHdr = fixDiscordHdr;
	screenshot.outputPath = outputPath;
	screenshot.copyToClipboard = copyToClipboard && captureOutputPath.empty() && !a_burst;
	screenshot.notify = captureOutputPath.empty() && !a_burst;
	screenshot.keep = a_burst ? nullptr : captureKeep;
	screenshot.cubeFace = src.cubeFace;
	if (a_burst) {
		const auto& render = Snapshot::Render();
		screenshot.burst = a_burst;
		screenshot.burstFrame.index = a_burst->asked;
		screenshot.burstFrame.timeMs = ScreenshotBurst::NowMs() - a_burst->startMs;
		screenshot.burstFrame.sourceChanges = a_burst->sourceChanges;
		if (a_burst->watch) {
			const auto& camera = Snapshot::FrameCamera::Main();
			const auto& eye = camera.GetCameraPosAdjust();
			const auto& view = camera.GetCameraView();
			screenshot.burstFrame.camera = { eye.x, eye.y, eye.z, view._11, view._12, view._13, view._21, view._22, view._23, view._31, view._32, view._33 };
		}
		// The render graph's commit sets the frame it copied; D3D11 copies this one.
		screenshot.burstFrame.frame = { .present = globals::state->frameCount,
			.renderFrame = render.frame,
			.snapshot = Snapshot::CurrentId(),
			.rendersOfSnapshot = render.rendersOfSnapshot,
			.repeat = render.repeat };
	}

	// The render graph's readback, in graph mode: the whole source is copied, and the screenshot lane crops it.
	if (ORGScreenshot::Get().IsActive()) {
		screenshot.cropX = copyX;
		screenshot.cropY = copyY;
		auto shared = std::make_shared<PendingScreenshot>(std::move(screenshot));
		auto onPixels = [this, shared](ORGScreenshot::Pixels&& a_pixels) {
			// A lost capture: a burst gives its frame up by itself; a scripted capture is done, with no file.
			if (a_pixels.data.empty()) {
				if (!shared->burst && !shared->notify) {
					logger::error("[TEST] shot {} was lost on the render graph; it has no file", shared->outputPath.filename().string());
					if (scriptedInFlight.load(std::memory_order_acquire) != 0)
						scriptedInFlight.fetch_sub(1, std::memory_order_acq_rel);
				}
				return;
			}
			if (shared->burst) {
				shared->burstFrame.frame = a_pixels.frame;
				++shared->burst->handed;
			}
			shared->readback = std::move(a_pixels);
			try {
				EnqueueScreenshot(std::move(*shared));
			} catch (const std::exception& e) {
				logger::error("Screenshot failed: could not hand off to the screenshot lane: {}", e.what());
			}
		};
		const auto taken = ORGScreenshot::Get().Capture(OrgSource(src), std::move(onPixels), a_burst != nullptr);
		if (taken == ORGScreenshot::Taken::Yes) {
			logger::debug("Screenshot copied on the render graph from {}", src.description);
			return true;
		}
		// A burst's frame is never copied with D3D11 in a graph mode: native has no D3D11 content.
		if (a_burst)
			return fail("render graph busy");
		if (taken == ORGScreenshot::Taken::Busy) {
			captureWaiting = true;
			return fail("render graph busy");
		}
		if (RenderGraph::Engine::Native::Active()) {
			logger::error("Screenshot failed: the render graph cannot copy {}.", src.description);
			return fail("the render graph cannot copy its source");
		}
		screenshot = std::move(*shared);
	}
	// The graph's clean scene has no D3D11 texture to copy instead.
	if (!sourceTexture) {
		logger::error("Screenshot failed: the render graph could not take the capture of {}.", src.description);
		return fail("no D3D11 source");
	}

	D3D11_TEXTURE2D_DESC stagingDesc = srcDesc;
	stagingDesc.Width = copyW;
	stagingDesc.Height = copyH;
	stagingDesc.MipLevels = 1;
	stagingDesc.ArraySize = 1;
	stagingDesc.SampleDesc.Count = 1;
	stagingDesc.SampleDesc.Quality = 0;
	stagingDesc.Usage = D3D11_USAGE_STAGING;
	stagingDesc.BindFlags = 0;
	stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	stagingDesc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> stagingTexture;
	if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.put()))) {
		logger::error("Failed to create screenshot staging texture.");
		return fail("no staging texture");
	}
	Util::SetResourceName(stagingTexture.get(), "Screenshot::Staging");

	D3D11_BOX sourceRegion{};
	sourceRegion.left = copyX;
	sourceRegion.top = copyY;
	sourceRegion.front = 0;
	sourceRegion.right = copyX + copyW;
	sourceRegion.bottom = copyY + copyH;
	sourceRegion.back = 1;

	// A cube face is its array slice's top mip.
	const UINT sourceSubresource = src.cubeFace >= 0 ? D3D11CalcSubresource(0, static_cast<UINT>(src.cubeFace), srcDesc.MipLevels) : 0;
	context->CopySubresourceRegion(stagingTexture.get(), 0, 0, 0, 0, sourceTexture, sourceSubresource, &sourceRegion);

	screenshot.stagingTexture = std::move(stagingTexture);
	pendingReadbacks.push_back(std::move(screenshot));
	return true;
}

void ScreenshotFeature::RequestCapture(std::filesystem::path a_outputPath, std::uint64_t a_minSnapshot, std::int32_t a_engineTarget, std::shared_ptr<const void> a_keep)
{
	std::lock_guard lock(requestedPathsMutex);
	requestedPaths.push({ .path = std::move(a_outputPath), .minSnapshot = a_minSnapshot, .engineTarget = a_engineTarget, .keep = std::move(a_keep) });
	scriptedInFlight.fetch_add(1, std::memory_order_acq_rel);
}

#if !defined(CS_RELEASE_PROFILE)
void ScreenshotFeature::RequestBurst(std::filesystem::path a_directory, std::uint32_t a_count, bool a_png, std::uint64_t a_minSnapshot, std::int32_t a_engineTarget)
{
	auto burst = std::make_shared<ScreenshotBurst::Burst>();
	burst->directory = std::move(a_directory);
	burst->engineTarget = a_engineTarget;
	burst->count = a_count;
	burst->png = a_png;
	burst->minSnapshot = a_minSnapshot;
	std::lock_guard lock(requestedPathsMutex);
	requestedPaths.push({ .path = burst->directory, .minSnapshot = a_minSnapshot, .burst = std::move(burst) });
	scriptedInFlight.fetch_add(1, std::memory_order_acq_rel);
}

void ScreenshotFeature::RequestWatch(std::filesystem::path a_directory, float a_threshold, bool a_record, std::uint64_t a_minSnapshot)
{
	auto burst = std::make_shared<ScreenshotBurst::Burst>();
	burst->directory = std::move(a_directory);
	burst->png = false;
	burst->watch = true;
	burst->minSnapshot = a_minSnapshot;
	burst->watchState.threshold = a_threshold;
	burst->watchState.record = a_record;
	std::lock_guard lock(requestedPathsMutex);
	requestedPaths.push({ .path = burst->directory, .minSnapshot = a_minSnapshot, .burst = std::move(burst) });
}

void ScreenshotFeature::StepBurst()
{
	auto& burst = *activeBurst;
	const std::uint32_t present = globals::state->frameCount;
	if (burst.lastPresent == present)
		return;
	burst.lastPresent = present;
	// A frame whose present a load hold keeps back is never on screen, so a burst does not take it (Hooks.cpp's frameEnd).
	if (DrawcallLimitFix::PresentsHeld() && !globals::features::upscaling.IsFrameGenerationActive())
		return;
	// Every capture asked (a frame skipped for each that could not be taken, at most as many as the count): once each is handed to
	// the lane, the lane writes the files after them. A capture the render graph lost is given up after 600 frames.
	if (!burst.watch && (burst.asked == burst.count || burst.attempts >= 2 * burst.count)) {
		if (burst.handed < burst.asked && ++burst.idle < 600)
			return;
		if (burst.handed < burst.asked)
			logger::warn("[TEST] burst {}: {} of {} captures were never read back", burst.directory.filename().string(), burst.asked - burst.handed, burst.asked);
		PendingScreenshot end;
		end.burst = std::exchange(activeBurst, nullptr);
		end.burstEnd = true;
		try {
			EnqueueScreenshot(std::move(end));
		} catch (const std::exception& e) {
			logger::error("[TEST] burst: could not hand off to the screenshot lane: {}", e.what());
			scriptedInFlight.fetch_sub(1, std::memory_order_acq_rel);
		}
		return;
	}
	if (!burst.started) {
		if (Snapshot::CurrentId() < burst.minSnapshot)
			return;
		winrt::com_ptr<ID3D11Texture2D> holder;
		const auto src = SelectCaptureSource(holder, /*forCapture=*/true, burst.engineTarget);
		// The render graph's ring must be built before the first capture, or the first frames would be skipped.
		if (ORGScreenshot::Get().IsActive()) {
			ORGScreenshot::Get().SetRing(ScreenshotBurst::kRing);
			if (!ORGScreenshot::Get().Ready(OrgSource(src))) {
				++burst.waited;
				return;
			}
		}
		burst.started = true;
		burst.source = src.description;
		burst.startMs = ScreenshotBurst::NowMs();
		// The median frame time of the Presents before this one.
		std::vector<double> intervals;
		const auto timed = std::min<std::uint32_t>(presentsTimed, static_cast<std::uint32_t>(presentMs.size()));
		for (std::uint32_t i = 1; i < timed; ++i)
			intervals.push_back(presentMs[(presentsTimed - i) % presentMs.size()] - presentMs[(presentsTimed - i - 1) % presentMs.size()]);
		if (!intervals.empty()) {
			std::ranges::nth_element(intervals, intervals.begin() + intervals.size() / 2);
			burst.preFrameMs = intervals[intervals.size() / 2];
		}
		if (burst.watch) {
			logger::info("[TEST] flicker watch {}: every frame from Present {} (snapshot {}, render frame {}) until the game exits, source {}, threshold {:.1f}, {:.2f} ms a frame before",
				burst.directory.filename().string(), present, Snapshot::CurrentId(), Snapshot::Render().frame, burst.source, burst.watchState.threshold, burst.preFrameMs);
		} else {
			logger::info("[TEST] burst {}: {} frames from Present {} (snapshot {}, render frame {}), source {}, {:.2f} ms a frame before, {} frames waited for the readback ring",
				burst.directory.filename().string(), burst.count, present, Snapshot::CurrentId(), Snapshot::Render().frame, burst.source, burst.preFrameMs, burst.waited);
		}
	}
	++burst.attempts;
	std::string why;
	if (burst.watch && captureRequested.load()) {
		// A single capture takes this Present (ProcessCaptureRequest).
		++burst.skippedTotal;
		if (burst.skipped.size() < 1000)
			burst.skipped.push_back({ present, "a shot took this Present" });
		return;
	}
	if (CaptureInto(activeBurst, &why)) {
		++burst.asked;
	} else {
		++burst.skippedTotal;
		// A watch lists its first skips only; it runs for as long as the game does.
		if (!burst.watch || burst.skipped.size() < 1000)
			burst.skipped.push_back({ present, std::move(why) });
	}
}

void ScreenshotFeature::ProcessBurstEntry(PendingScreenshot& a_screenshot)
{
	auto& burst = *a_screenshot.burst;
	if (a_screenshot.burstEnd) {
		try {
			ScreenshotBurst::Write(burst);
		} catch (const std::exception& e) {
			logger::error("[TEST] burst {}: its files could not be written: {}", burst.directory.filename().string(), e.what());
		}
		scriptedInFlight.fetch_sub(1, std::memory_order_acq_rel);
		return;
	}
	if (burst.watch) {
		ProcessWatchFrame(a_screenshot);
		return;
	}
	auto frame = std::move(a_screenshot.burstFrame);
	bool ok = true;
	if (!a_screenshot.readback.data.empty()) {
		ok = ORGScreenshot::Crop(a_screenshot.readback, a_screenshot.cropX, a_screenshot.cropY, a_screenshot.width, a_screenshot.height, a_screenshot.format,
			a_screenshot.image);
		a_screenshot.readback = {};
	}
	if (ok) {
		DirectX::ScratchImage converted;
		if (const auto* image = PrepareSdrImage(a_screenshot.image, converted))
			frame.grid = ScreenshotBurst::Grid(*image);
		if (burst.png) {
			Util::FileHelpers::EnsureDirectoryExists(a_screenshot.outputPath.parent_path());
			if (!SaveScreenshotToDisk(a_screenshot.image, a_screenshot.outputPath, a_screenshot.format, a_screenshot.hdrPngBitDepth, a_screenshot.saveAsHdrPng,
					a_screenshot.saveAsHdrAvif, a_screenshot.saveAsSdrPng))
				logger::error("[TEST] burst {}: frame {} could not be saved", burst.directory.filename().string(), frame.index);
		}
	}
	if (frame.grid.empty())
		logger::error("[TEST] burst {}: frame {} has no grid (format {})", burst.directory.filename().string(), frame.index, static_cast<int>(a_screenshot.format));
	std::scoped_lock lock(burst.mutex);
	burst.width = a_screenshot.width;
	burst.height = a_screenshot.height;
	burst.frames.push_back(std::move(frame));
}

void ScreenshotFeature::ProcessWatchFrame(PendingScreenshot& a_screenshot)
{
	auto& burst = *a_screenshot.burst;
	ScreenshotBurst::WatchFrame entry;
	entry.frame = std::move(a_screenshot.burstFrame);
	if (!a_screenshot.readback.data.empty()) {
		const bool cropped = ORGScreenshot::Crop(a_screenshot.readback, a_screenshot.cropX, a_screenshot.cropY, a_screenshot.width, a_screenshot.height,
			a_screenshot.format, a_screenshot.image);
		a_screenshot.readback = {};
		if (!cropped)
			return;
	}
	{
		DirectX::ScratchImage converted;
		if (const auto* image = PrepareSdrImage(a_screenshot.image, converted))
			entry.frame.grid = ScreenshotBurst::Grid(*image);
	}
	if (entry.frame.grid.empty())
		return;
	entry.image = std::make_shared<DirectX::ScratchImage>(std::move(a_screenshot.image));
	burst.width = a_screenshot.width;
	burst.height = a_screenshot.height;
	const auto event = ScreenshotBurst::Observe(burst, std::move(entry));
	if (!event)
		return;
	if (event->save) {
		for (std::size_t i = 0; i < event->window.size(); ++i) {
			const auto path = ScreenshotBurst::EventPng(burst, *event, i);
			Util::FileHelpers::EnsureDirectoryExists(path.parent_path());
			if (!SaveSdrScreenshot(*burst.watchState.window[event->window[i]].image, path, true))
				logger::error("[TEST] flicker watch {}: {} could not be saved", burst.directory.filename().string(), path.filename().string());
		}
	}
	ScreenshotBurst::RecordEvent(burst, *event);
}
#endif
#undef I18N_KEY_PREFIX
