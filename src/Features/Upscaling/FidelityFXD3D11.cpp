#include "FidelityFXD3D11.h"

#include "../../Globals.h"
#include "../../RenderGraph/Mode.h"

#include <FidelityFX/host/backends/dx11/ffx_dx11.h>
#include <FidelityFX/host/ffx_fsr3.h>

#include <algorithm>
#include <cstdlib>
#include <memory>

namespace FidelityFXD3D11
{
	namespace
	{
		// Skyrim world units to meters for FSR's depth heuristics (about 70 units a meter), as sl.fsr passes it.
		constexpr float kSkyrimViewSpaceToMeters = 0.01428222656f;

		struct State
		{
			FfxFsr3Context context{};
			void* scratch = nullptr;
			bool made = false;
			bool failed = false;  // the last make failed: not tried again until the output size changes
			std::uint32_t width = 0, height = 0;
			std::int64_t lastQpc = 0;
			std::uint64_t frameId = 0;
			bool dispatchErrorLogged = false;
		};

		State& GetState()
		{
			static State s_state;
			return s_state;
		}

		/** @brief The FFX resource for a D3D11 resource, in the state the dispatch reads (or writes) it in. */
		FfxResource Resource(ID3D11Resource* a_resource, FfxResourceStates a_state)
		{
			FfxResource resource{};
			resource.resource = a_resource;
			resource.state = a_state;
			if (a_resource)
				resource.description = GetFfxResourceDescriptionDX11(a_resource);
			return resource;
		}

		bool Make(State& a_state, std::uint32_t a_width, std::uint32_t a_height)
		{
			auto* device = globals::d3d::device;
			const size_t scratchSize = ffxGetScratchMemorySizeDX11(1);
			a_state.scratch = std::calloc(scratchSize, 1);
			if (!a_state.scratch)
				return false;
			FfxInterface backend{};
			if (ffxGetInterfaceDX11(&backend, ffxGetDeviceDX11_Fsr31(device), a_state.scratch, scratchSize, 1) != FFX_OK) {
				std::free(a_state.scratch);
				a_state.scratch = nullptr;
				return false;
			}
			// The render size may be any fraction of the output, up to native AA, so the context takes the output size as its maximum.
			FfxFsr3ContextDescription description{};
			description.flags = FFX_FSR3_ENABLE_UPSCALING_ONLY | FFX_FSR3_ENABLE_AUTO_EXPOSURE | FFX_FSR3_ENABLE_HIGH_DYNAMIC_RANGE;
			description.maxRenderSize = { a_width, a_height };
			description.maxUpscaleSize = { a_width, a_height };
			description.displaySize = { a_width, a_height };
			description.backendInterfaceUpscaling = backend;
			description.backBufferFormat = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
			if (ffxFsr3ContextCreate(&a_state.context, &description) != FFX_OK) {
				std::free(a_state.scratch);
				a_state.scratch = nullptr;
				return false;
			}
			a_state.made = true;
			a_state.width = a_width;
			a_state.height = a_height;
			a_state.lastQpc = 0;
			return true;
		}

		/** @brief The dispatch, with a fault in the SDK or the driver reported as a failure. */
		__declspec(noinline) FfxErrorCode GuardedDispatch(FfxFsr3Context* a_context, const FfxFsr3DispatchUpscaleDescription* a_description)
		{
			__try {
				return ffxFsr3ContextDispatchUpscale(a_context, a_description);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return FFX_ERROR_BACKEND_API_ERROR;
			}
		}

		float FrameDeltaMs(State& a_state)
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			float delta = 16.6f;
			if (a_state.lastQpc) {
				LARGE_INTEGER frequency;
				QueryPerformanceFrequency(&frequency);
				const double ms = double(now.QuadPart - a_state.lastQpc) * 1000.0 / double(frequency.QuadPart);
				delta = static_cast<float>(std::clamp(ms, 1.0, 100.0));
			}
			a_state.lastQpc = now.QuadPart;
			return delta;
		}
	}

	bool Available()
	{
		return RenderGraph::Mode::Current() == RenderGraph::Mode::Kind::SystemD3D11 && globals::d3d::device && globals::d3d::context;
	}

	bool Upscale(const Dispatch& a_dispatch)
	{
		auto& state = GetState();
		if (!Available() || !a_dispatch.colorIn || !a_dispatch.colorOut || !a_dispatch.depth || !a_dispatch.motionVectors)
			return false;
		if (state.width != a_dispatch.outputWidth || state.height != a_dispatch.outputHeight) {
			Destroy();
			state.failed = false;
			state.width = a_dispatch.outputWidth;
			state.height = a_dispatch.outputHeight;
		}
		if (!state.made) {
			if (state.failed)
				return false;
			if (!Make(state, a_dispatch.outputWidth, a_dispatch.outputHeight)) {
				state.failed = true;
				logger::error("[FidelityFX] the D3D11 FSR context could not be made ({}x{})", a_dispatch.outputWidth, a_dispatch.outputHeight);
				return false;
			}
			logger::info("[FidelityFX] D3D11 FSR context made ({}x{})", a_dispatch.outputWidth, a_dispatch.outputHeight);
		}

		FfxFsr3DispatchUpscaleDescription description{};
		description.commandList = ffxGetCommandListDX11(globals::d3d::context);
		description.color = Resource(a_dispatch.colorIn, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
		description.depth = Resource(a_dispatch.depth, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
		description.motionVectors = Resource(a_dispatch.motionVectors, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
		description.exposure = Resource(nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
		description.reactive = Resource(nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
		description.transparencyAndComposition = Resource(nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
		description.upscaleOutput = Resource(a_dispatch.colorOut, FFX_RESOURCE_STATE_UNORDERED_ACCESS);
		description.jitterOffset = { -a_dispatch.jitterX, -a_dispatch.jitterY };
		description.motionVectorScale = { static_cast<float>(a_dispatch.renderWidth), static_cast<float>(a_dispatch.renderHeight) };
		description.renderSize = { a_dispatch.renderWidth, a_dispatch.renderHeight };
		description.upscaleSize = { a_dispatch.outputWidth, a_dispatch.outputHeight };
		description.enableSharpening = a_dispatch.sharpness > 0.0f;
		description.sharpness = a_dispatch.sharpness;
		description.frameTimeDelta = FrameDeltaMs(state);
		description.preExposure = a_dispatch.preExposure;
		description.reset = a_dispatch.reset;
		description.cameraNear = a_dispatch.cameraNear;
		description.cameraFar = a_dispatch.cameraFar;
		description.cameraFovAngleVertical = a_dispatch.verticalFov;
		description.viewSpaceToMetersFactor = kSkyrimViewSpaceToMeters;
		description.frameID = ++state.frameId;

		const FfxErrorCode result = GuardedDispatch(&state.context, &description);
		if (result != FFX_OK) {
			if (!state.dispatchErrorLogged) {
				state.dispatchErrorLogged = true;
				logger::error("[FidelityFX] the D3D11 FSR dispatch failed (0x{:08X})", static_cast<std::uint32_t>(result));
			}
			return false;
		}
		return true;
	}

	void Destroy()
	{
		auto& state = GetState();
		if (state.made && ffxFsr3ContextDestroy(&state.context) != FFX_OK)
			logger::error("[FidelityFX] the D3D11 FSR context could not be destroyed");
		state.made = false;
		state.context = {};
		if (state.scratch) {
			std::free(state.scratch);
			state.scratch = nullptr;
		}
	}
}
