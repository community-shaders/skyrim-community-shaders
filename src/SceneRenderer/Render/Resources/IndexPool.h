#pragma once

#include "RenderGraph/BufferRef.h"

#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Resources/IndexRanges.h"
#include "SceneRenderer/Render/Resources/TableSizes.h"
#include "SceneRenderer/Runtime/KeptState.h"

#include "RenderGraph/ComputeProgram.h"
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <rhi.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief Every geometry slot's indices in one buffer, so plain indexed draws bind one index buffer and keep vertex reuse. Render thread. */
	struct IndexPool : IndexRanges
	{
		Versioned indices;  // 16-bit
		Versioned firsts;   // per geometry slot, kNoRange without one
		Versioned copies;   // this commit's copies
		// A new indices version is laid out again and every range recopied.
		org::services::FilledVersion indicesFilled, firstsFilled;
		// The serial of an indices version found fragmented despite its slack. The producer then requires a newer one.
		std::atomic<std::uint64_t> fragmentedAt{ 0 };
		// The revision producer's: every slot's index count, kept from the log.
		struct Bound
		{
			LogCursor cursor;
			std::vector<std::uint32_t> indices;
			std::uint64_t total = 0;
		};
		std::shared_ptr<const ComputeProgram> program;
		LogCursor cursor;
		std::uint64_t firstsSerial = 0;  // new whenever slotFirst or a range's contents may have changed
	};
}
