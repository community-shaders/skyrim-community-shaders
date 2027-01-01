#pragma once

// The CPU pipeline's view batches, one immutable set per snapshot. Its sequences must be GPU ready before the snapshot is posted.

#include "SceneRenderer/Render/Direct/Direct.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace org::runtime
{
	class IUploadService;
}

namespace org
{
	class RenderPassBuilder;
}

namespace RenderGraph
{
	struct DeclaredRefs;
}

namespace SceneRenderer
{
	struct SceneTables;
	struct Lookups;
	struct PipelineCatalog;
	struct DrawSequence;
}

namespace SceneRenderer::Draws::detail
{
	class SceneLists;
}

namespace SceneRenderer::Draws
{
	struct ScenePayload;
	struct MainPayload;
	struct ShadowPayload;

	/** @brief keep holds everything here alive as long as the set. */
	struct ViewBatchInputs
	{
		std::shared_ptr<const void> keep;
		const SceneTables* tables = nullptr;
		const Lookups* lookups = nullptr;
		const PipelineCatalog* catalog = nullptr;
		const ScenePayload* payload = nullptr;
		const MainPayload* main = nullptr;
		const ShadowPayload* shadow = nullptr;
		std::shared_ptr<org::runtime::IUploadService> uploads;
		// Only the forward family's lanes and the actors' main lanes, for the GPU-driven graph's forward draws and focus marks.
		bool forwardOnly = false;
	};

	/** @brief Snapshot builder only. */
	class ViewBatchBuilder
	{
	public:
		ViewBatchBuilder();
		~ViewBatchBuilder();
		ViewBatchBuilder(const ViewBatchBuilder&) = delete;
		ViewBatchBuilder& operator=(const ViewBatchBuilder&) = delete;
		struct Pending;  // a sequences version in flight

		/**
		 * @brief Whether the set for a_in's payload is complete with its sequences GPU ready. The first call makes it. Also true with no set
		 * when it cannot be made, and then the CPU-mode epochs are not covered.
		 */
		bool Ready(const ViewBatchInputs& a_in);
		/** @brief Null when there is none or it is not Ready yet. */
		const std::shared_ptr<Direct::ViewBatchSet>& Set() const { return set; }
		/** @brief The payload of the set or the one being made. */
		const void* For() const { return payload; }
		/** @brief Forgets anything in flight too. */
		void Reset();

	private:
		const void* payload = nullptr;  // the set's, or the pending one's
		bool forwardOnly = false;
		std::shared_ptr<Direct::ViewBatchSet> set, building;
		std::shared_ptr<Pending> pending;
		std::shared_ptr<const Direct::SnapshotSpheres> spheres;
		std::uint64_t versions = 0;
		bool failed = false;  // Ready returns true with no set until the payload changes
		std::unique_ptr<detail::SceneLists> lists;
		std::uint64_t listSets = 0;
	};

	/** @brief Render thread. Keeps a_set's sequences from reuse until a_point. Call wherever the installed payload is bound. */
	void BindViewBatches(const Direct::ViewBatchSet& a_set, std::uint64_t a_point);

	/** @brief Render thread. Makes a_set's sequences current in the late-bound buffer the CPU sites read. */
	void PublishViewBatches(const Direct::ViewBatchSet* a_set);

	/** @brief Graph build. Declares the read of the sequences, for CheckDeclaredRefs in Prepare. */
	void DeclareViewBatchReads(org::RenderPassBuilder& a_builder, RenderGraph::DeclaredRefs& a_out);
}
