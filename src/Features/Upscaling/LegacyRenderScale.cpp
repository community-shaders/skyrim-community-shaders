#include "Features/Upscaling/LegacyRenderScale.h"

#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"

namespace LegacyRenderScale
{
	namespace
	{
		// Upscaling::ConfigureUpscaling's ratio, and the one before it. Game side.
		float2 g_configured{ 1.0f, 1.0f };
		float2 g_previous{ 1.0f, 1.0f };
		float2 g_renderSize{};

		/** @brief The render side's record of the frame. Render owner. */
		struct Record
		{
			std::uint64_t frame = ~std::uint64_t{ 0 };
			Ratios ratios{};
			bool locked = true;
			bool pastUpscale = false;
		};
		Record g_record;

		/**
		* @brief The record for this render frame. A render frame without Main::UpdateJitter (a menu over the world, the main menu)
		* draws at full size. Only the render owner starts a new one; another thread reads the record as it stands.
		*/
		Record& Built()
		{
			if (FrameAnchors::IsRenderOwner()) {
				const auto frame = Snapshot::Render().frame;
				if (g_record.frame != frame)
					g_record = { frame };
			}
			return g_record;
		}

		void SetLocked(bool a_locked)
		{
			if (Snapshot::FrameCamera::Owned() && FrameAnchors::IsRenderOwner())
				Built().locked = a_locked;
		}

		auto& EngineState()
		{
			return CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData();
		}

		bool WritesEngine() { return !RenderGraph::Engine::Native::Active(); }

		struct Main_RenderPrecipitation
		{
			static void thunk()
			{
				NativeHooks::Fired<Main_RenderPrecipitation>();
				// Graph mode's occlusion maps make no engine render call (Snapshot::PrecipitationOcclusion), so they need no lock. The world
				// starts here: ConfigureUpscaling locks the frame's start, and what draws after this point is scaled.
				if (RenderGraph::Engine::GraphMode()) {
					func();
					if (WritesEngine())
						EngineState().dynamicResolutionLock = 0;
					SetLocked(false);
					return;
				}
				// D3D11: the precipitation camera renders at full size.
				auto& runtimeData = EngineState();
				runtimeData.dynamicResolutionLock = 1;
				func();
				runtimeData.dynamicResolutionLock = 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSFaceGenManager_UpdatePendingCustomizationTextures
		{
			static void thunk()
			{
				// Face textures are drawn at full size.
				auto& runtimeData = EngineState();
				runtimeData.dynamicResolutionLock = 1;
				func();
				runtimeData.dynamicResolutionLock = 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The face texture's copy: made at the render target's full size, with the failures the engine ignores logged. */
		struct FaceGen_CopyRenderTarget
		{
			static RE::NiTexture::RendererData* thunk(RE::BSGraphics::Renderer* a_renderer, RE::RENDER_TARGET a_target, D3D11_USAGE a_usage)
			{
				auto source = REX::W32::AsReal(a_renderer->GetRuntimeData().renderTargets[a_target].texture);
				if (!source) {
					logger::error("[Upscaling] FaceGen texture copy skipped: missing source render target");
					return nullptr;
				}

				// The render target manager is stored inline at this relocation.
				static REL::Relocation<RE::BSGraphics::RenderTargetManager*> renderTargetManager{ REL::RelocationID(524970, 411451) };
				const auto& properties = renderTargetManager->GetRenderTargetProperties(a_target);
				using CreateTexture = RE::NiTexture::RendererData*(RE::BSGraphics::Renderer*, uint32_t, uint32_t, const void*, D3D11_USAGE, DXGI_FORMAT, bool);
				static REL::Relocation<CreateTexture> createTexture{ REL::RelocationID(75511, 77303) };
				auto texture = createTexture(a_renderer, properties.width, properties.height, nullptr, a_usage, DXGI_FORMAT_R8G8B8A8_UNORM, false);
				if (!texture) {
					logger::error("[Upscaling] FaceGen texture allocation failed ({}x{}, usage {})", properties.width, properties.height, static_cast<uint32_t>(a_usage));
					return nullptr;
				}

				if (!texture->texture || (a_usage != D3D11_USAGE_STAGING && !texture->resourceView)) {
					logger::error("[Upscaling] FaceGen texture allocation returned incomplete resources ({}x{})", properties.width, properties.height);
					if (texture->resourceView)
						texture->resourceView->Release();
					if (texture->texture)
						texture->texture->Release();
					delete texture;
					return nullptr;
				}

				// The raw context takes D3D11 objects: the new texture may be an engine texture's tripwire handle (CS_ORG_ENGINE_TEXTURES).
				globals::d3d::context->CopyResource(RenderGraph::Engine::Tripwire::Unwrap(texture->texture), RenderGraph::Engine::Tripwire::Unwrap(source));
				return texture;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		// The precipitation point is where the frame's world starts, in every mode.
		stl::write_thunk_call<Main_RenderPrecipitation>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x3A1, 0x3A1, 0x3BF));
		NativeHooks::Reached<Main_RenderPrecipitation>();

		// Native never sets the engine's ratios, so its face textures are drawn at full size already.
		if (RenderGraph::Engine::Native::Requested())
			return;
		const auto faceGenUpdate = REL::RelocationID(26455, 27041).address();
		const auto faceGenCopy = faceGenUpdate + Util::VersionedRelocation::Select(0x119, 0x187, 0x19E);
		if (Util::VersionedRelocation::IsCallTo(faceGenCopy, REL::RelocationID(75524, 77318).address())) {
			stl::write_thunk_call<FaceGen_CopyRenderTarget>(faceGenCopy);
		} else {
			logger::warn("[Upscaling] FaceGen texture allocation guard not installed: unexpected copy call");
		}
		stl::detour_thunk<BSFaceGenManager_UpdatePendingCustomizationTextures>(faceGenUpdate);
	}

	void DataLoaded()
	{
		// c44.zw subtract it from the ratios for the edge clamp.
		static auto fDRClampOffset = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("fDRClampOffset:Display"));
		fDRClampOffset->data.f = 0.0f;

		// unk88 keeps the dynamic-resolution viewport, which rounds the 16x1 lens flare visibility target to nothing
		const auto& effects = CS_ENGINE_READ(ImageSpace, Other, RE::ImageSpaceManager::GetSingleton())->effects;
		const auto visibilityIndex = RE::ImageSpaceManager::GetCurrentIndex(RE::ImageSpaceManager::ISLensFlareVisibility);
		if (visibilityIndex < effects.size() && effects[visibilityIndex])
			effects[visibilityIndex]->unk88 = false;
	}

	void Configure(RE::BSGraphics::State* a_state, float2 a_scale, float2 a_renderSize)
	{
		g_previous = g_configured;
		g_configured = a_scale;
		g_renderSize = a_renderSize;
		if (!WritesEngine())
			return;
		auto& runtimeData = a_state->GetRuntimeData();
		runtimeData.dynamicResolutionPreviousWidthRatio = g_previous.x;
		runtimeData.dynamicResolutionPreviousHeightRatio = g_previous.y;
		runtimeData.dynamicResolutionWidthRatio = a_scale.x;
		runtimeData.dynamicResolutionHeightRatio = a_scale.y;
		runtimeData.dynamicResolutionLock = 1;
	}

	void ResetEngine(RE::BSGraphics::State* a_state)
	{
		if (!WritesEngine())
			return;
		auto& runtimeData = a_state->GetRuntimeData();
		runtimeData.dynamicResolutionPreviousWidthRatio = 1;
		runtimeData.dynamicResolutionPreviousHeightRatio = 1;
		runtimeData.dynamicResolutionWidthRatio = 1;
		runtimeData.dynamicResolutionHeightRatio = 1;
		runtimeData.dynamicResolutionLock = 1;
	}

	void LockEngine()
	{
		if (WritesEngine())
			EngineState().dynamicResolutionLock = 1;
	}

	float2 Configured()
	{
		return globals::features::upscaling.loaded ? g_configured : float2{ 1.0f, 1.0f };
	}

	float2 ConfiguredRenderSize()
	{
		return globals::features::upscaling.loaded ? g_renderSize : float2{};
	}

	Ratios ConfiguredRatios()
	{
		return { g_configured.x, g_configured.y, g_previous.x, g_previous.y };
	}

	void BeginFrame(const Ratios& a_ratios)
	{
		auto& record = Built();
		record.ratios = a_ratios;
		record.locked = true;
		record.pastUpscale = false;
	}

	void PastUpscale(bool a_display)
	{
		if (!Snapshot::FrameCamera::Owned() || !FrameAnchors::IsRenderOwner())
			return;
		auto& record = Built();
		record.pastUpscale = true;
		record.locked = true;
		if (a_display)
			record.ratios = {};
	}

	Frame Current()
	{
		if (Snapshot::FrameCamera::Owned()) {
			const auto& record = Built();
			return { record.ratios, record.locked };
		}
		const auto* state = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
		if (!state)
			return {};
		const auto& data = state->GetRuntimeData();
		return { { data.dynamicResolutionWidthRatio, data.dynamicResolutionHeightRatio, data.dynamicResolutionPreviousWidthRatio,
					 data.dynamicResolutionPreviousHeightRatio },
			data.dynamicResolutionLock != 0 };
	}

	Frame Addressing()
	{
		auto frame = Current();
		if (RenderGraph::Frame::Vars::WorldAtRender())
			frame.ratios = {};
		return frame;
	}

	std::array<float, 2> ViewportRatios()
	{
		const auto& record = Built();
		if (record.pastUpscale || RenderGraph::Frame::Vars::WorldAtRender())
			return { 1.0f, 1.0f };
		return { record.ratios.width, record.ratios.height };
	}
}
