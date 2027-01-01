#pragma once

#include "RenderGraph/Fatal.h"
#include "RenderGraph/LinearDispatch.h"
#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Payload/PayloadVersions.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"

#include <Render/RunRef.h>

namespace SceneRenderer::Draws
{
	/** @brief BuildDrawsCS's groups along X. Y holds the views, so the list can't wrap into rows, and a dispatch past the axis limit would lose
	 * the device. */
	inline std::uint32_t InputGroups(std::uint32_t a_inputs)
	{
		const std::uint32_t groups = a_inputs / 64 + (a_inputs % 64 != 0 ? 1u : 0u);
		if (groups > ::RenderGraph::kMaxGroupsPerAxis)
			::RenderGraph::Fatal("Drawcall Limit Fix", "a view culls more draws than one dispatch holds");
		return groups;
	}

	inline void LatchCullCamera(BuildDrawsLatch& a_latch, const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye)
	{
		std::memcpy(a_latch.viewProj, a_viewProj.data(), sizeof(a_latch.viewProj));
		a_latch.cullEye[0] = a_eye.x;
		a_latch.cullEye[1] = a_eye.y;
		a_latch.cullEye[2] = a_eye.z;
		a_latch.cullEye[3] = CullPlaneMargin(a_eye.x, a_eye.y, a_eye.z);
	}

	// MainPayload::objectState values.
	constexpr std::uint8_t kObjectStateDrawable = 0;
	constexpr std::uint8_t kObjectStateDecal = 1;
	constexpr std::uint8_t kObjectStateUnbound = 2;     // no bindings, so only its shadow is drawn or nothing
	constexpr std::uint8_t kObjectStateWaiting = 3;     // bound but not in the set
	constexpr std::uint8_t kObjectStateUndrawable = 4;  // in the set, and the build could not draw it
	constexpr std::uint8_t kObjectStateAbsent = 0xFF;

	/** @brief The scene's index pool, made by whichever extension sets up first. Null, logged, when it cannot be created. */
	std::shared_ptr<IndexPool> EnsureIndexPool(SceneBuffers& a_scene);

	/** @brief Brings the index pool up to the sealed tables. The first commit of a frame to draw from it writes the copy dispatch. Returns the
	 * copy count. */
	std::uint32_t UpdateIndexPool(const NamedVersions& a_sealed, IndexPool& a_pool, const SceneTables& a_tables, std::uint32_t a_generation, const org::LatchBlock& a_latch,
		const org::RunRef& a_latchRun, std::uint32_t a_poolOffset, CommitUploads& a_uploads);

	// Null when the state has no resources for them.
	struct BuildState;
	std::unique_ptr<org::IRenderGraphExtension> MakeMainOpaqueExtension(std::shared_ptr<const BuildState> a_build);
	std::unique_ptr<org::IRenderGraphExtension> MakeShadowExtension(std::shared_ptr<const BuildState> a_build);

	/** @brief Every extension calls this. A second registration is an update. */
	void RegisterSceneBuffers(org::RenderGraph& a_graph, const SceneBuffers& a_scene);

	/** @brief Only the schedule's executor calls this. */
	using PassKind = Api::PassKind;
	using PassQueue = Api::PassQueue;
	template <class Epoch>
	void AddPass(std::vector<org::ExternalPassDesc>& a_out, PassKind a_kind, std::string a_name, std::shared_ptr<org::RenderPass> a_pass, Epoch a_epoch,
		PassQueue a_queue = PassQueue::Default, bool a_recordAtExecution = false)
	{
		using Desc = org::ExternalPassDesc;
		auto desc = a_kind == PassKind::Copy    ? Desc::Copy(std::move(a_name), std::move(a_pass)) :
		            a_kind == PassKind::Compute ? Desc::Compute(std::move(a_name), std::move(a_pass)) :
		                                          Desc::Render(std::move(a_name), std::move(a_pass));
		if (a_queue == PassQueue::Compute)
			desc.PreferQueue(AsyncComputeQueue());
		else if (a_queue == PassQueue::Default && a_kind != PassKind::Render)
			desc.PreferQueue(org::QueueKind::Graphics);
		if (a_recordAtExecution)
			desc.RecordAtExecution();
		a_out.push_back(std::move(desc.Epoch(a_epoch)));
	}

	/** @brief Sorts the main view's decal buckets by engine ordinal, a dispatch per bucket. */
	std::shared_ptr<org::RenderPass> MakeDecalSortPass(std::shared_ptr<Resources> a_resources);

	inline void SetRowStrides(BuildDrawsConstants& a_constants)
	{
		a_constants.materialRowStride = kMaterialRowBytes;
		a_constants.pipelineRowStride = kPipelineRowBytes;
	}
	/** @brief Every view's latch takes this once its own cull flags are set. */
	inline void LatchMapHide(BuildDrawsLatch& a_latch)
	{
		if (Scene::FrameView::Get().MapHidesWorld())
			a_latch.cullFlags |= kCullMapHides;
	}

	inline void PayloadLatch(const PayloadVersions& a_payload, BuildDrawsLatch& a_latch)
	{
		const std::uint64_t materialRows = a_payload[PayloadPart::MaterialRows].address, pipelineRows = a_payload[PayloadPart::PipelineRows].address;
		a_latch.inputsIndex = a_payload[PayloadPart::Inputs].srvIndex;
		a_latch.geometriesIndex = a_payload[PayloadPart::Geometries].srvIndex;
		a_latch.materialRowsLo = static_cast<std::uint32_t>(materialRows);
		a_latch.materialRowsHi = static_cast<std::uint32_t>(materialRows >> 32);
		a_latch.pipelineRowsLo = static_cast<std::uint32_t>(pipelineRows);
		a_latch.pipelineRowsHi = static_cast<std::uint32_t>(pipelineRows >> 32);
		const auto frameRows = PassFrameRows();
		a_latch.frameRowsRef = frameRows.ref;
		a_latch.frameRowsCount = frameRows.ref ? frameRows.count : 0u;
	}
	inline void ShadowPayloadLatch(const PayloadVersions& a_payload, BuildDrawsLatch& a_latch)
	{
		const std::uint64_t shadowRows = a_payload[PayloadPart::ShadowRows].address;
		a_latch.inputsIndex = a_payload[PayloadPart::Inputs].srvIndex;
		a_latch.geometriesIndex = a_payload[PayloadPart::Geometries].srvIndex;
		a_latch.materialRowsLo = static_cast<std::uint32_t>(shadowRows);
		a_latch.materialRowsHi = static_cast<std::uint32_t>(shadowRows >> 32);
		a_latch.pipelineRowsLo = a_latch.pipelineRowsHi = 0;
	}
	/** @brief Slots added since the map was made get kNoBucket. */
	inline void WriteBucketMap(const org::LatchBlock& a_latch, const org::RunRef& a_run, std::uint32_t a_offset, std::span<const std::uint32_t> a_map, std::uint32_t a_slots)
	{
		if (!a_map.empty())
			a_latch.Write(a_run, a_offset, std::as_bytes(a_map));
		if (a_slots <= a_map.size())
			return;
		static thread_local std::vector<std::uint32_t> none;
		none.assign(a_slots - a_map.size(), kNoBucket);
		a_latch.Write(a_run, a_offset + static_cast<std::uint32_t>(a_map.size() * sizeof(std::uint32_t)), std::as_bytes(std::span(none)));
	}
}
