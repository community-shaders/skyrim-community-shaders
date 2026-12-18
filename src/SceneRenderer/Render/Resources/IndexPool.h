#pragma once

#include "RenderGraph/BufferRef.h"

// The index pool holds every geometry slot's indices in one buffer, which every plain indexed draw binds.

// volk must come before every Vulkan header in this translation unit.
#include "Features/DrawcallLimitFix/Core/Render/Resources/Helpers.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Versioned.h"
#include "Features/DrawcallLimitFix/Core/Render/Resources/IndexRanges.h"
#include "Features/DrawcallLimitFix/Core/Runtime/KeptState.h"

#include "RenderGraph/ComputeProgram.h"
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <rhi.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace DCLF::Draws
{
	/** @brief Every geometry slot's indices in one buffer, so plain indexed draws bind one index buffer and keep vertex reuse.
	 * Ranges are per slot and never shared, since freed buffer addresses are reused at once. Render thread. */
	struct IndexPool : IndexRanges
	{
		Versioned indices;  // 16-bit
		Versioned firsts;   // per geometry slot, kNoRange without one
		Versioned copies;   // this commit's copies
		// The versions the last update filled. A new indices version is laid out again and every range recopied.
		org::services::FilledVersion indicesFilled, firstsFilled;
		// The serial of an indices version found fragmented despite twice the room. The producer then requires a newer version.
		// A serial alone, so relaxed order is enough.
		std::atomic<std::uint64_t> fragmentedAt{ 0 };
		// The revision producer's bound, every slot's index count kept from the log.
		struct Bound
		{
			LogCursor cursor;
			std::vector<std::uint32_t> indices;
			std::uint64_t total = 0;
		} bound;
		std::shared_ptr<const ComputeProgram> program;
		rhi::CommandSignaturePtr dispatchSignature;
		LogCursor cursor;
		std::uint64_t firstsSerial = 0;  // a new value whenever slotFirst, which firsts holds, or a range's contents may have changed
	};
}
