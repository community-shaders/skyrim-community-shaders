#include "SceneRenderer/Render/Internal.h"

namespace SceneRenderer
{
	std::string IndirectDraws::Impl::RevisionReport()
	{
		// The first of each window logged itself.
		auto& rv = revisions;
		std::string text;
		for (std::uint32_t e = 0, count = EpochCount(); e < count; ++e) {
			if (const auto unrevised = std::exchange(rv.unrevised[e], 0))
				text += fmt::format("[DCLF] {} epoch: {} frames without the revision's shape <- UNREVISED\n", EpochTraitsOf(e).name, unrevised);
			if (const auto clamped = std::exchange(rv.latchClamped[e], 0))
				text += fmt::format("[DCLF] {} epoch: {} frames with values past its latch <- LATCH\n", EpochTraitsOf(e).name, clamped);
		}
		const auto main = std::exchange(unbuilt, {});
		if (const auto shadow = std::exchange(shadowUnbuilt, 0); main[kAsyncZPrepass] || main[kAsyncColour] || shadow)
			text += fmt::format("[DCLF] covered epochs without the installed publication's payload: Z-prepass {}, colour {}, shadow {} <- UNBUILT\n", main[kAsyncZPrepass],
				main[kAsyncColour], shadow);
		return text;
	}

	std::string IndirectDraws::EpochReport()
	{
		const auto f = std::exchange(impl->forward, { .submittedFrame = impl->forward.submittedFrame });
		return fmt::format(
				   "[DCLF] forward epoch: reached {} frames, {} epochs; not submitted: {} without this frame's colour epoch, "
				   "{} without a forward recording{}, {} with nothing to draw (no forward or refraction slot), {} failed{}\n",
				   f.reached, f.epochs, f.noColour, f.noRecording,
				   f.noRecording ? " <- NO FORWARD RECORDING" : "", f.empty, f.failed,
				   f.failed ? " <- EPOCH FAILED" : "") +
		       fmt::format(
				   "[DCLF] refraction: {} forward epochs drew the refraction normals, {} with refraction slots did not "
				   "(no refracting object, no refraction pipeline yet, or no refraction normals){}\n",
				   f.refraction, f.noRefraction,
				   f.noRefraction && !f.refraction ? " <- NO REFRACTION DRAW" : "") +
		       impl->RevisionReport();
	}
}
