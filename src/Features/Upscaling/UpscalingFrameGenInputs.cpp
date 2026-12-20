// Frame generation inputs for the Upscaling feature: the hudless colour texture, its copy and
// capture, and the per-frame tagging or evaluate that hands depth, motion and hudless colour to
// DLSS-G or FSR frame generation.
// It is kept apart from Upscaling.cpp because it feeds frame generation, not the upscaler.

#include "Features/Upscaling.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "Features/Effects11/D3D11StateBackup.h"
#include "Features/HDRDisplay.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "State.h"
#include "Features/Upscaling/DxvkPresenter.h"
#include "Features/Upscaling/FrameGenController.h"
#include "Features/Upscaling/ORGUpscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "Utils/Game.h"

Texture2D* Upscaling::SelectD3D11Hudless()
{
	hudlessTexture = nullptr;
	auto& hdr = globals::features::hdrDisplay;
	const bool hdrActive = hdr.loaded && hdr.IsHDREnabledForFrame();
	const auto surface = FrameGen::ActivePresenter().Surface();
	DXGI_FORMAT presenterFormat = DXGI_FORMAT_UNKNOWN;
	if (surface.format == rhi::Format::R8G8B8A8_UNorm)
		presenterFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
	else if (surface.format == rhi::Format::B8G8R8A8_UNorm)
		presenterFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
	else if (surface.format == rhi::Format::R10G10B10A2_UNorm)
		presenterFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	// The presenter publishes its format asynchronously and has none until it committed one, at startup and across each colour
	// space change. That is "not yet", so the frame has no hudless colour. So is a surface still in the other encoding.
	const auto index = ORGUpscaling::HudlessFormatIndex(hdrActive, presenterFormat, surface.hdr10);
	if (!index) {
		if (surface.format != rhi::Format::Unknown && !hdrActive && !surface.hdr10)
			logger::error("[Upscaling] Unsupported HUD-less presenter format {} (HDR10 {})", static_cast<int>(surface.format), surface.hdr10);
		return nullptr;
	}
	if (auto* made = hudlessTextures[*index])
		return hudlessTexture = made;

	// The display size: the composed HDR output's, or kFRAMEBUFFER's.
	D3D11_TEXTURE2D_DESC texDesc{};
	if (hdrActive) {
		if (!hdr.outputTexture || !hdr.outputTexture->resource)
			return nullptr;
		hdr.outputTexture->resource->GetDesc(&texDesc);
		// The one-texel version HDR Display keeps while HDR is off, until the revision that turns HDR on adopts the display size.
		if (texDesc.Width <= 1 && texDesc.Height <= 1)
			return nullptr;
	} else {
		auto& fb = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER];
		if (!fb.SRV)
			return nullptr;
		winrt::com_ptr<ID3D11Resource> fbResource;
		REX::W32::AsReal(fb.SRV)->GetResource(fbResource.put());
		winrt::com_ptr<ID3D11Texture2D> fbTexture;
		if (!fbResource || FAILED(fbResource->QueryInterface(IID_PPV_ARGS(fbTexture.put()))) || !fbTexture)
			return nullptr;
		fbTexture->GetDesc(&texDesc);
	}

	texDesc.Format = ORGUpscaling::kHudlessFormats[*index];
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.CPUAccessFlags = 0;
	texDesc.MiscFlags = 0;
	// Always give the hudless target a render-target view. FFX derives the UI as (backbuffer - hudless), so the two must agree
	// in format; blitting through an RTV converts, whereas CopyResource requires an exact match.
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

	auto* made = new Texture2D(texDesc);
	Util::SetResourceName(made->resource.get(), "Upscaling::HudlessTexture");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = texDesc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MostDetailedMip = 0;
	srvDesc.Texture2D.MipLevels = 1;
	made->CreateSRV(srvDesc);

	D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
	rtvDesc.Format = texDesc.Format;
	rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	made->CreateRTV(rtvDesc);

	logger::info("[Upscaling] Created hudless texture ({}x{}, format={})", texDesc.Width, texDesc.Height, static_cast<int>(texDesc.Format));
	hudlessTextures[*index] = made;
	return hudlessTexture = made;
}

ID3D11Texture2D* Upscaling::HudlessResource() const
{
	return ORGUpscaling::Get().Texture(ORGUpscaling::Target::Hudless, hudlessTexture ? hudlessTexture->resource.get() : nullptr);
}

bool Upscaling::CopyHudlessColor(ID3D11ShaderResourceView* a_source)
{
	// Graph modes: the copy is a pass of the UI stage's FrameGeneration step.
	if (ORGUpscaling::Get().Holds(ORGUpscaling::Target::Hudless))
		return ORGUpscaling::Get().CopyHudless(a_source);
	if (!a_source || !hudlessTexture || !hudlessTexture->rtv)
		return false;

	auto* vertexShader = GetUpscaleVS();
	auto* pixelShader = GetCopyHudlessPS();
	if (!vertexShader || !pixelShader)
		return false;

	auto* context = globals::d3d::context;
	Effects11Util::D3D11ScopedPostFxBackup backup;
	backup.Save(context);

	context->IASetInputLayout(nullptr);
	context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
	context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(vertexShader, nullptr, 0);

	D3D11_VIEWPORT viewport{};
	viewport.Width = static_cast<float>(hudlessTexture->desc.Width);
	viewport.Height = static_cast<float>(hudlessTexture->desc.Height);
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);
	context->RSSetState(nullptr);
	context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
	context->OMSetDepthStencilState(nullptr, 0);

	ID3D11ShaderResourceView* sources[] = { a_source };
	context->PSSetShaderResources(0, ARRAYSIZE(sources), sources);
	context->PSSetShader(pixelShader, nullptr, 0);
	ID3D11RenderTargetView* output = hudlessTexture->rtv.get();
	context->OMSetRenderTargets(1, &output, nullptr);
	context->Draw(3, 0);

	sources[0] = nullptr;
	context->PSSetShaderResources(0, ARRAYSIZE(sources), sources);
	backup.Restore(context);
	backup.Release();
	return true;
}

ID3D11Resource* Upscaling::CaptureHudlessColor()
{
	// Graph modes: the adopted revision's hudless texture, which the copy pass writes. Its copy also notes the source it reads.
	if (!ORGUpscaling::Get().Holds(ORGUpscaling::Target::Hudless) && !SelectD3D11Hudless())
		return nullptr;

	auto& hdr = globals::features::hdrDisplay;
	if (hdr.loaded && hdr.IsHDREnabledForFrame() && hdr.hdrTexture && hdr.hdrTexture->srv) {
		// Compose the scene with no UI, then blit it into the 10-bit hudless target. A blit, not CopyResource, because that needs
		// equal formats, and without HUDLessColor FFX interpolates the UI along with the scene and it flashes on generated frames.
		// The blit converts, so the hudless buffer always has the 10-bit format of the presented back buffer that FFX subtracts it
		// from. Both frame-generation methods take this path.
		if (!hdr.ComposeCleanCapture(hdr.hdrTexture->srv.get(), false))
			return nullptr;
		if (!hdr.outputTexture || !hdr.outputTexture->srv)
			return nullptr;
		return CopyHudlessColor(hdr.outputTexture->srv.get()) ? HudlessResource() : nullptr;
	}

	auto& fb = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER];
	if (!fb.SRV)
		return nullptr;

	return CopyHudlessColor(REX::W32::AsReal(fb.SRV)) ? HudlessResource() : nullptr;
}

void Upscaling::PrepareFrameGeneration(ID3D11Resource* a_hudlessColor)
{
	const auto& snapshot = Snapshot::Current();
	// A snapshot before the first game update (id 0) is the startup's: no gameplay yet.
	const bool gameplay = snapshot && snapshot->id != 0 && !snapshot->menus.paused && !snapshot->menus.main && !snapshot->menus.loading;
	const auto fgMethod = GetFrameGenMethod();
	if (!FrameGen::ActivePresenter().Surface().ready ||
		(fgMethod == FrameGenMethod::kFSR &&
		 !FrameGen::Controller::GetSingleton()->IsFSRPresenterReady())) {
		Streamline::NoteFrameGenSkip("the presenter is not ready");
		return;
	}

	auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	// Engine target fields can be tripwire handles: Streamline takes the wrapped objects.
	using RenderGraph::Engine::Tripwire::Unwrap;
	auto* motionTexture = Unwrap(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR].texture);

	if (fgMethod == FrameGenMethod::kDLSSG) {
		FrameGen::Controller::GetSingleton()->EngageDLSSG();

		if (gameplay) {
			const auto displaySize = Util::DisplaySize();
			const auto renderSize = Util::ConvertToDynamic(displaySize, true);
			auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
			auto& depthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY];
			const bool depthIsCopy = IsUpscalingActive() && depthCopy.texture;
			ID3D11Resource* fgDepth = Unwrap(depthIsCopy ? depthCopy.texture : depth.texture);

			// Guest gives DLSS-G an evaluate a frame without an upscaler. Native sets the frame's constants in the inputs pass instead.
			if (!IsUpscalingActive() && !RenderGraph::Engine::Native::Active()) {
				CreateUpscaledTexture();
				auto& mainColor = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
				// The graph's upscaled texture is one texel until the revision that turns frame generation on is adopted.
				const auto covers = [&](ID3D11Texture2D* a_texture) {
					D3D11_TEXTURE2D_DESC desc{};
					a_texture->GetDesc(&desc);
					return desc.Width >= static_cast<UINT>(displaySize.x) && desc.Height >= static_cast<UINT>(displaySize.y);
				};
				if (auto* upscaled = UpscaledResource(); upscaled && mainColor.texture && covers(upscaled))
					(void)Streamline::GetSingleton()->EvaluateFSR(
						Unwrap(mainColor.texture), upscaled, fgDepth, motionTexture,
						(uint32_t)displaySize.x, (uint32_t)displaySize.y, (uint32_t)displaySize.x, (uint32_t)displaySize.y,
						0, 0.0f, jitter.x, jitter.y);
			}

			static uint32_t s_lastTagFrame = UINT32_MAX;
			const uint32_t tagFrame = globals::state->frameCount;
			if (s_lastTagFrame != tagFrame) {
				s_lastTagFrame = tagFrame;
				Streamline::GetSingleton()->TagDLSSGResources(
					fgDepth, motionTexture, a_hudlessColor,
					(uint32_t)renderSize.x, (uint32_t)renderSize.y,
					(uint32_t)displaySize.x, (uint32_t)displaySize.y, jitter.x, jitter.y, depthIsCopy);
			}
		}
	} else if (fgMethod == FrameGenMethod::kFSR && !gameplay) {
		Streamline::NoteFrameGenSkip("the game is paused, or the main menu or a loading screen is open");
	} else if (fgMethod == FrameGenMethod::kFSR) {
		const auto displaySize = Util::DisplaySize();
		const auto renderSize = Util::ConvertToDynamic(displaySize, true);
		auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& depthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY];
		const bool depthIsCopy = IsUpscalingActive() && depthCopy.texture;
		ID3D11Resource* fgDepth = Unwrap(depthIsCopy ? depthCopy.texture : depth.texture);
		(void)Streamline::GetSingleton()->EvaluateFSRFrameGen(
			fgDepth, motionTexture, a_hudlessColor,
			(uint32_t)renderSize.x, (uint32_t)renderSize.y,
			(uint32_t)displaySize.x, (uint32_t)displaySize.y,
			jitter.x, jitter.y, depthIsCopy);
		Streamline::GetSingleton()->CaptureFSRFrameGenState();
	}
}
