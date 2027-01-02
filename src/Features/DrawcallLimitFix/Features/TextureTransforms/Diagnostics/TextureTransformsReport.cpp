// CS_DCLF_STATS.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Observe/Observation.h"

namespace DCLF::Features::TextureTransforms
{
	namespace
	{
		// The producers run one at a time in frame order.
		std::uint64_t lineFrames = 0, lineSlots = 0, lineChanged = 0, lineUnread = 0;
	}

	void CountPoolLine(std::size_t a_slots, std::uint64_t a_changed, std::uint64_t a_unread)
	{
		++lineFrames;
		lineSlots += a_slots;
		lineChanged += a_changed;
		lineUnread += a_unread;
		if (lineFrames < 300)
			return;
		if (Diagnostics::Observe().stats) {
			const double n = static_cast<double>(lineFrames);
			logger::info(
				"[DCLF] frame values' texture transforms: {} frames; a frame {:.0f} material rows sampled, {:.1f} changed (scrolled) and sent; {} unread "
				"(no frame start read them yet)",
				lineFrames, lineSlots / n, lineChanged / n, lineUnread);
		}
		lineFrames = lineSlots = lineChanged = lineUnread = 0;
	}
}
