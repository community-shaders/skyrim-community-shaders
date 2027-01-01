#pragma once

// Features include this header directly, so it must stay self-contained.

#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/ComputeProgram.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Utils/Switches.h"

#include <ORGModuleServices/GrowthPolicy.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>
#include <string_view>

namespace SceneRenderer::Draws
{
	// For the passes that may run beside the frame's graphics work. Falls back to the graphics queue on a device without a compute queue.
	inline constexpr org::QueueKind AsyncComputeQueue() { return org::QueueKind::Compute; }

	// A power of two that only grows, so recordings settle. Never past a_limit, even when the buffer shrinks under the current count.
	inline std::uint32_t GrowCapacity(std::uint32_t a_current, std::uint32_t a_needed, std::uint32_t a_limit)
	{
		if (a_needed <= a_current)
			return std::min(a_current, a_limit);
		return std::min(a_limit, std::max(256u, std::bit_ceil(a_needed)));
	}

	/** @brief Doubles a latch layout's a_held until it holds a_wanted, and logs that. At least a_least. */
	inline void GrowTo(std::uint32_t& a_held, std::uint32_t a_wanted, std::string_view a_what, std::uint32_t a_least = 1)
	{
		if (a_wanted <= a_held)
			return;
		const auto grown = org::services::GrowthPolicy::Doubling(a_least).NextAs(a_held, a_wanted);
		logger::info("[DCLF] {}: {} grown to {}", a_what, a_held, grown);
		a_held = grown;
	}

	inline std::shared_ptr<org::Buffer> CreateWords(std::uint64_t a_words, bool a_unorderedAccess, const char* a_name)
	{
		auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, static_cast<std::uint32_t>(a_words), sizeof(std::uint32_t), a_unorderedAccess);
		buffer->SetName(a_name);
		buffer->Materialize();
		return buffer;
	}

	constexpr std::uint32_t kZeroBlockBytes = 1216;                // at least the largest block a draw reads from it
	constexpr std::uint32_t kCharacterLightMaterialRegister = 11;  // the engine's register for the character light's noise
	constexpr std::uint32_t kInvalidIndex = DCLF::GpuTextures::kInvalid;
}
