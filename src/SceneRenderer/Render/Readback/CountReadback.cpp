#include "SceneRenderer/Render/Readback/CountReadback.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include <RenderPasses/RunReadbackPass.h>

#include <cstddef>
#include <cstring>
#include <utility>

namespace SceneRenderer::Draws
{
	namespace
	{
		constexpr std::uint32_t kCountBytes = kCountWords * sizeof(std::uint32_t);
		constexpr std::uint32_t kCountRegionBytes = kCountBytes + sizeof(std::uint32_t);  // the counts, then the stamp
	}

	CountReadback::CountReadback() :
		readback(org::RunReadback::CreateRegions("cs.dclf.count-readback", kCountRegionBytes, kReadbackRanges, ::RenderGraph::FatalHandler("Drawcall Limit Fix")))
	{}

	std::shared_ptr<org::RenderPass> CountReadback::MakePass(const std::shared_ptr<org::Buffer>& a_counts) const
	{
		org::RunReadbackPassDesc desc;
		desc.readback = readback;
		desc.sources.push_back(org::ReadbackSourceOf(a_counts));
		// On the copy queue it would add a wait between queues.
		desc.queue = org::QueueKind::Graphics;
		desc.copies = [](const org::PassPrepareContext& a_preparation) {
			org::RunReadbackCopies copies;
			// The colour shape's culling latch is at its slot region's start.
			if (const auto frame = CurrentFrame(a_preparation, RenderGraphRuntime::Segment::MainOpaque); frame && frame->latch) {
				copies.latch = frame->latch;
				copies.copies.push_back({ 0, 0, 0, kCountBytes });
				copies.copies.push_back({ org::RunReadbackCopy::kLatch, offsetof(BuildDrawsLatch, visibilityStamp), kCountBytes, sizeof(std::uint32_t) });
			}
			return copies;
		};
		return org::MakeRunReadbackPass(std::move(desc));
	}

	CountReadback::Committed CountReadback::Commit(const org::RunRef& a_run, const Run& a_noted, Words& a_words)
	{
		Committed committed;
		const std::uint32_t region = readback->RegionOf(a_run);
		if (region >= runs.size())
			return committed;
		auto& noted = runs[region];
		if (noted.pending) {
			committed.last = noted.run;
			readback->ReadRegion(region, [&](const std::byte* a_bytes) {
				std::uint32_t stamp = 0;
				std::memcpy(&stamp, a_bytes + kCountBytes, sizeof(stamp));
				committed.read = stamp == noted.run.stamp;
				if (committed.read)
					std::memcpy(a_words.data(), a_bytes, kCountBytes);
			});
		}
		noted = { a_noted, true };
		return committed;
	}
}
