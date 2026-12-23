#pragma once

// Small helpers used across the DCLF draws: formats, handles, buffers, registers.
// Features include this header directly, so it must stay self-contained.

// volk must come before every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Settings/Switches.h"
#include "RenderGraph/ComputeProgram.h"
#include "Utils/Switches.h"

#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	// The least a sun caster's bound may project to, in texels, or 0 for off. It is data only, so it can change live for A/B tests.
	inline std::atomic<float> shadowMinTexels{ 0.0f };
	// The queue of the passes that may run beside the frame's graphics work. ORG maps it to a queue of the device: its own
	// compute queue, or the graphics queue where the device has none for it.
	inline constexpr org::QueueKind AsyncComputeQueue() { return org::QueueKind::Compute; }

	// A power of two that only grows, so the recording settles while preprocess memory stays near what the frame draws.
	// Never past a_limit, even when the buffer shrinks under the current count.
	inline std::uint32_t GrowCapacity(std::uint32_t a_current, std::uint32_t a_needed, std::uint32_t a_limit)
	{
		if (a_needed <= a_current)
			return std::min(a_current, a_limit);
		return std::min(a_limit, std::max(256u, std::bit_ceil(a_needed)));
	}

	// The dispatch signature every BuildDraws pass records with. One Dispatch argument, read from a latch.
	inline rhi::CommandSignaturePtr CreateDispatchSignature(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout)
	{
		rhi::IndirectArg args[] = { { .kind = rhi::IndirectArgKind::Dispatch } };
		rhi::CommandSignaturePtr signature;
		if (a_device.CreateCommandSignature(rhi::CommandSignatureDesc{ rhi::Span<rhi::IndirectArg>(args, 1), sizeof(std::uint32_t) * 3 }, a_layout, signature) != rhi::Result::Ok)
			return {};
		return signature;
	}

	inline std::shared_ptr<org::Buffer> CreateWords(std::uint64_t a_words, bool a_unorderedAccess, const char* a_name)
	{
		auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, static_cast<std::uint32_t>(a_words), sizeof(std::uint32_t), a_unorderedAccess);
		buffer->SetName(a_name);
		buffer->Materialize();
		return buffer;
	}

	// The native draw rebinds only Extensions::PerDrawMask's constant buffers per object. Everything else in the main pass is per frame.

	constexpr std::uint32_t kStrictLightDataBytes = 1216;  // LightLimitFix.hlsli StrictLightData (15 lights)
	constexpr std::uint32_t kCharacterLightMaterialRegister = 11;  // the engine's register for the character light's noise
	constexpr std::uint32_t kInvalidIndex = DCLF::GpuTextures::kInvalid;
}
