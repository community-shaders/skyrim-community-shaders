// The GPU-to-host copies: the fade and visibility event rings.

#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/RunReadbackPass.h>

namespace SceneRenderer::Draws
{
	std::shared_ptr<org::RenderPass> MakeEventReadbackPass(std::shared_ptr<SceneBuffers> a_scene, Versioned a_events, std::shared_ptr<org::RunReadback> a_list)
	{
		// The source holds the scene, so the pass keeps it alive as long as it may copy its list.
		auto source = [scene = std::move(a_scene), events = a_events](org::PassBuilder& a_builder) { return a_builder.CopySource(*events); };
		auto items = [events = std::move(a_events)](const org::PassPrepareContext& a_preparation) {
			return static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, events));
		};
		return org::MakeRunReadbackListPass(std::move(a_list), std::move(source), std::move(items));
	}

	namespace
	{
		// Weak, so only the graph's pass keeps each readback and its host buffers alive.
		std::array<std::atomic<std::weak_ptr<CounterReadback>>, static_cast<std::size_t>(CullCounterView::kCount)> counterReadbacks;
	}

	std::shared_ptr<CounterReadback> CullCounterReadback(CullCounterView a_view)
	{
		return counterReadbacks[static_cast<std::size_t>(a_view)].load(std::memory_order_acquire).lock();
	}

	std::shared_ptr<org::RenderPass> MakeCounterReadbackPass(CullCounterView a_view, std::vector<std::shared_ptr<org::Buffer>> a_counts,
		std::function<CounterSource(const org::PassPrepareContext&)> a_source)
	{
		// Each drawn source's count words and its latch's stamp go into the run's region.
		const auto sources = static_cast<std::uint32_t>(a_counts.size());
		auto readback = std::make_shared<CounterReadback>(sources);
		org::RunReadbackPassDesc desc;
		desc.readback = readback->readback;
		for (const auto& count : a_counts)
			desc.sources.push_back(org::ReadbackSourceOf(count));
		desc.queue = org::QueueKind::Graphics;
		desc.copies = [sources, source = std::move(a_source)](const org::PassPrepareContext& a_preparation) {
			constexpr std::uint64_t kWordBytes = sizeof(std::uint32_t);
			const auto counters = source(a_preparation);
			org::RunReadbackCopies copies{ counters.latch, {} };
			for (const auto& copy : counters.copies) {
				if (copy.source >= sources)
					continue;
				const std::uint64_t hostAt = std::uint64_t(copy.source) * CounterReadback::kSourceWords * kWordBytes;
				copies.copies.push_back({ copy.source, 0, hostAt, kCountWords * kWordBytes });
				copies.copies.push_back({ org::RunReadbackCopy::kLatch, copy.latchOffset + offsetof(BuildDrawsLatch, visibilityStamp), hostAt + kCountWords * kWordBytes, kWordBytes });
			}
			return copies;
		};
		desc.declared = [a_view, readback] { counterReadbacks[static_cast<std::size_t>(a_view)].store(readback, std::memory_order_release); };
		return org::MakeRunReadbackPass(std::move(desc));
	}

	std::shared_ptr<org::RenderPass> MakeShadowCullCounterPass(std::shared_ptr<ShadowResources> a_resources)
	{
		// Every view slot's count buffer, with each drawn view's latch at its slot within the region.
		return MakeCounterReadbackPass(CullCounterView::kShadow, a_resources->count, [](const org::PassPrepareContext& a_preparation) {
			CounterSource out;
			const auto* shapes = RevisionShapesOf(a_preparation);
			const auto frame = shapes ? shapes->shadow : nullptr;
			if (!frame)
				return out;
			out.latch = frame->latch;
			for (const auto& view : frame->views)
				out.copies.push_back({ view.slot, view.slot * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)) });
			return out;
		});
	}
}
