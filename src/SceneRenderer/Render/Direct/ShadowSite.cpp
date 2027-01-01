// The CPU-driven pipeline's shadow site, at shadow-maps.after. Each view's casters go into its map's slice, with the bias and cull state
// of each lane's pipeline.

#include "SceneRenderer/Render/Direct/ShadowSite.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Render/Direct/SiteFrame.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Revision/Shapes.h"
#include "Utils/Zones.h"

#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <Tracy/Tracy.hpp>
#include <Tracy/TracyC.h>
#include <algorithm>
#include <array>
#include <deque>
#include <memory>
#include <source_location>
#include <vector>

namespace SceneRenderer::Direct::detail
{
	namespace
	{
		struct ShadowPass
		{
			SiteView* view = nullptr;
			std::uint32_t target = 0, slice = 0;
			Area area;
			bool occlusion = false;  // the map is cleared here. Nothing does it before this pass
		};

		/** @brief Released with the run. */
		struct ShadowState
		{
			std::shared_ptr<const Draws::ShadowFrame> shape;  // the bindings point into it
			std::shared_ptr<const Draws::ShadowResources> resources;
			std::vector<Draws::SunEntryProcess> sunEntry;  // the sun views' full-frustum processes
			std::shared_ptr<const StrictGates> strict;
			// Per view, never moved, because the bindings and site views point into them.
			std::deque<std::vector<std::uint32_t>> mapRows;
			std::deque<RecordBindings> bindings;
			std::vector<ShadowPass> passes;  // in the latch's order, placement views then occlusion maps
		};

		/** @brief A view's map row: each key slot's pipeline under the view's mode and state. ~0u for one past the published set, not drawn. */
		void MapRowOf(const Draws::RowBuckets& a_row, std::vector<std::uint32_t>& a_out)
		{
			a_out.assign(a_row.bucketOfSlot.size(), ~0u);
			for (std::size_t k = 0; k < a_row.bucketOfSlot.size(); ++k)
				if (const std::uint32_t bucket = a_row.bucketOfSlot[k]; bucket < a_row.pipelines.size())
					a_out[k] = a_row.pipelines[bucket];
		}

		bool IsOcclusionView(ViewType a_type) { return a_type == ViewType::SkyOccluder || a_type == ViewType::PrecipOccluder; }
	}

	void RecordShadowSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets)
	{
		const auto* state = static_cast<const ShadowState*>(a_run.state.get());
		if (!state)
			return;
		for (const auto& pass : state->passes) {
			// A target grown since the graph was built has slices its pass does not declare.
			const auto& slices = a_targets.slices[pass.target];
			if (pass.slice >= slices.size())
				continue;
			SiteRendering rendering(pass.occlusion ? "DCLF direct occlusion map" : "DCLF direct shadow view", {}, slices[pass.slice], pass.area);
			if (pass.occlusion)
				rendering.ClearDepth();
			RecordViewPass(a_list, a_run, *pass.view, rendering.begin, *pass.view->bindings);
		}
	}
}

namespace SceneRenderer::Direct
{
	using namespace detail;

	void ShadowCommitted(const ShadowCommitInputs& a_inputs)
	{
		DCLF_ZONE("CS.DCLF.Cpu.ShadowCommitted");
		auto& s = S();
		auto* slot = s.current;
		if (!slot || !slot->ownsEpochs || !slot->set || !a_inputs.shape || !a_inputs.resources || !a_inputs.adopted)
			return;
		const auto& shape = *a_inputs.shape;
		const auto& resources = *a_inputs.resources;
		TakePoolFirsts(*slot, resources.pool.get());
		TracyCZoneN(sState, "CS.DCLF.Cpu.Shadow.State", true);
		auto& run = NewBareRun(*slot, Site::Shadow);
		auto state = std::make_shared<ShadowState>();
		state->shape = a_inputs.shape;
		state->resources = a_inputs.resources;
		state->sunEntry.assign(a_inputs.sunEntry.begin(), a_inputs.sunEntry.end());
		if (resources.scene)
			state->strict = FrameStrictGates(*resources.scene, slot->sceneFrame);
		run.state = state;
		RecordBindings common{};
		common.resourceHeap = shape.resourceHeap;
		common.samplerHeap = shape.samplerHeap;
		common.shadow = &shape.indirect;
		run.bindings.resourceHeap = shape.resourceHeap;
		run.bindings.samplerHeap = shape.samplerHeap;
		if (resources.pool)
			if (auto version = a_inputs.adopted->Find(*resources.pool->indices); version && version->buffer) {
				common.indexPool = version->buffer->GetAPIResource().GetHandle();
				slot->holds.push_back(std::move(version));
			}
		common.poolFirsts = slot->poolFirsts;
		const bool drawable = shape.indirect.valid && common.indexPool.valid() && shape.rows;
		// D3D12's layout holds root constants only, so a view's push words name its blocks by ref and by view.
		const bool d3d12 = ::RenderGraph::Backend::IsD3D12();
		RenderGraph::BufferRef viewBlocksRef{};
		if (d3d12 && drawable) {
			if (resources.viewBlocks.buffer)
				if (auto version = a_inputs.adopted->Find(*resources.viewBlocks.buffer); version && version->buffer) {
					viewBlocksRef = RenderGraph::MakeBufferRef(s.device, version->buffer->GetAPIResource().GetHandle(), 0, std::source_location::current());
					slot->holds.push_back(std::move(version));
				}
			if (!viewBlocksRef || !resources.constantsRef || !resources.blockViews)
				::RenderGraph::Fatal("Drawcall Limit Fix", "the D3D12 CPU shadow site has no buffer view ref of the view blocks or the constants, or no SharedData view");
		}
		TracyCZoneEnd(sState);
		for (const auto& latched : a_inputs.views) {
			if (!drawable || latched.index >= shape.views.size() || latched.index >= shape.rows->size())
				continue;
			const auto& view = shape.views[latched.index];
			if (view.target >= Draws::kShadowDepthTargets)
				continue;
			const bool occlusion = IsOcclusionView(latched.type);
			// Without a caster an occlusion map still has to be cleared here, or it keeps those of the last place. A shadow map's slice is cleared
			// at the start of this graph in every frame that draws it (ShadowMapsNative.cpp).
			if (slot->set->List(latched.type).empty() && !occlusion)
				continue;
			auto& mapRow = state->mapRows.emplace_back();
			MapRowOf((*shape.rows)[latched.index], mapRow);
			auto& bindings = state->bindings.emplace_back(common);
			static_assert(std::tuple_size_v<decltype(view.push)> == std::tuple_size_v<decltype(bindings.shadowPush)>);
			std::copy(view.push.begin(), view.push.end(), bindings.shadowPush.begin());
			if (d3d12) {
				auto& push = bindings.shadowPush;
				const auto ref = [&](std::uint32_t a_word, RenderGraph::BufferRef a_ref) {
					push[a_word] = a_ref.viewSlot;
					push[a_word + 1] = a_ref.byteOffset;
				};
				const RenderGraph::BufferRef viewBlock = viewBlocksRef + std::uint64_t(view.slot) * Draws::kShadowViewSlotBytes;
				ref(kShadowPushViewBlock, viewBlock);
				ref(kShadowPushPerFrame, viewBlock + Draws::kShadowPerFrameOffset);
				ref(kShadowPushZeros, resources.constantsRef + Draws::kShadowArenaBlocksOffset);  // the zero block heads the arena
				push[kShadowPushSharedData] = resources.blockViewIndices[0];
				push[kShadowPushRecordView] = resources.blockViewIndices[2];
				push[kShadowPushFeatureData] = resources.blockViewIndices[1];
				push[kShadowPushFeatureData + 1] = 0;
			}
			bindings.shadowMapRow = mapRow;
			CullView cull = ShadowCullView(latched.type, latched.slot, latched.latch, state->sunEntry);
			cull.strict = state->strict.get();
			auto& site = NewView(*slot, run, latched.type, cull, false);
			site.bindings = &bindings;
			ShadowPass pass{};
			pass.view = &site;
			pass.target = view.target;
			pass.slice = view.slice;
			pass.area = { view.x, view.y, view.width, view.height, view.minDepth, view.maxDepth };
			pass.occlusion = occlusion;
			state->passes.push_back(pass);
		}
		DCLF_ZONE_NAMED(sCull, "CS.DCLF.Cpu.Shadow.OnCullFrame", true);
		CullWithFrame(*slot, run);
		SetPending(run);
	}
}
