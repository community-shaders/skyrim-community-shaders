#pragma once

// A commit's uploads on the render thread, staged or latched into the epoch's latch block. Every write names the descriptors its bytes
// use, so they stay alive while the bytes are current. Features include this header directly, so it must stay self-contained.

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/OwnedRows.h"
#include "SceneRenderer/Render/Payload/Latched.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "Utils/Zones.h"

#include <ORGModuleServices/CommitUploads.h>
#include <ORGModuleServices/ContentOwners.h>
#include <Render/LatchBlock.h>
#include <Render/Runtime/IUploadService.h>
#include <Render/Runtime/StagedUploadBatch.h>
#include <Render/Runtime/UploadServiceAccess.h>
#include <Resources/Buffers/Buffer.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief RenderGraph::Fatal for the upload classes' errors. */
	const org::services::CommitUploadHooks& CommitHooks();
	/** @brief Reuses a released batch from a_pool, or adds a new one. */
	std::shared_ptr<org::runtime::StagedUploadBatch> AcquireCommitBatch(std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>>& a_pool);

	// A commit's own uploads, submitted when it ends. A versioned buffer is written in the version the adopted set names.
	class CommitUploads : public org::services::CommitUploads
	{
	public:
		CommitUploads(std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>>& a_pool, const NamedVersions& a_adopted, org::services::ContentOwners* a_content = nullptr) :
			org::services::CommitUploads(AcquireCommitBatch(a_pool), a_adopted, CommitHooks(), a_content)
		{}
	};

	/** @brief Per-frame values, copied to their targets by the epoch's first pass. A value with no latched copy is staged instead. */
	using LatchedUploads = org::services::LatchedUploads;
}
