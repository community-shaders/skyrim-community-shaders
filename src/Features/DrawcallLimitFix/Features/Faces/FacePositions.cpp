#include "Features/DrawcallLimitFix/Features/Faces/Faces.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>

namespace DCLF::Features::Faces
{
	namespace
	{
		constexpr std::uint32_t kInitialFaceVertices = 1u << 18;
		Api::SceneResourcesId positionsResources;  // set at install

		/** @brief A head's shapes share a snapshot generation, so the place in the snapshot tells them apart. */
		struct FaceRegionUpload
		{
			std::uint32_t count = 0;
			std::uint64_t generation = 0;
			const float* vertices = nullptr;  // compared only
			bool operator==(const FaceRegionUpload&) const = default;
		};

		/** @brief This version's regions by their first vertex. No two of them overlap. */
		struct FaceUploads
		{
			org::services::FilledVersion version;
			std::map<std::uint32_t, FaceRegionUpload> regions;
		};

		/** @brief Forgets the regions it wrote over. False when the region holds a_upload already. */
		bool NoteUpload(std::map<std::uint32_t, FaceRegionUpload>& a_regions, std::uint32_t a_first, const FaceRegionUpload& a_upload)
		{
			auto at = a_regions.lower_bound(a_first);
			if (at != a_regions.end() && at->first == a_first && at->second == a_upload)
				return false;
			if (at != a_regions.begin())
				if (const auto before = std::prev(at); std::uint64_t(before->first) + before->second.count > a_first)
					a_regions.erase(before);
			while (at != a_regions.end() && at->first < std::uint64_t(a_first) + a_upload.count)
				at = a_regions.erase(at);
			a_regions.emplace_hint(at, a_first, a_upload);
			return true;
		}

		/** @brief One float4 per vertex. Render thread, except for the handle. */
		struct FacePositions
		{
			Draws::Versioned positions;
			FaceUploads uploaded;
		};

		std::shared_ptr<org::Buffer> DeviceBuffer(std::uint64_t a_bytes, const char* a_name)
		{
			auto created = org::Buffer::CreateShared(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, a_bytes, false);
			created->SetName(a_name);
			return created;
		}

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			auto state = std::make_shared<FacePositions>();
			state->positions = Draws::MakeVersioned(DeviceBuffer(std::uint64_t(kInitialFaceVertices) * Draws::kStreamVertexBytes,
														"cs.dclf.face-positions"),
				{ .extent = { 0, Draws::kStreamVertexBytes, 0 } });
			// Readers use each sealed version's ref.
			if (!RenderGraph::DeclaredRefOf(a_setup.device, *state->positions->Get()))
				RenderGraph::Fatal("DCLF face positions", "cs.dclf.face-positions has no buffer view");
			a_setup.PerStreamVertex(state->positions);
			return state;
		}
	}

	void RegisterPositions(Api::InstallContext& a_context)
	{
		positionsResources = a_context.RegisterSceneResources({ .name = "face-positions", .setup = &Setup });
	}
}

namespace SceneRenderer::Api
{
	std::shared_ptr<org::VersionedBuffer> VertexStreamOf(const Draws::SceneBuffers& a_scene)
	{
		using namespace DCLF::Features::Faces;
		const auto* faces = Extensions::SceneResourcesOf<FacePositions>(a_scene, positionsResources);
		return faces ? faces->positions : nullptr;
	}

	// Skips what the version already holds. A region past the version's vertices waits for the growth.
	std::uint32_t UploadVertexStream(const org::services::NamedVersions& a_adopted, std::span<const VertexStreamRow> a_rows, const Draws::SceneBuffers& a_scene,
		Draws::CommitUploads& a_uploads)
	{
		using namespace DCLF::Features::Faces;
		ZoneScopedN("CS.DCLF.UploadVertexStream");
		auto* faces = Extensions::SceneResourcesOf<FacePositions>(a_scene, positionsResources);
		if (!faces)
			return 0;
		auto& uploaded = faces->uploaded;
		const auto& version = a_adopted.Of(faces->positions);
		if (!uploaded.version.Holds(version)) {
			uploaded.regions.clear();
			uploaded.version.Filled(version);
		}
		std::uint32_t count = 0;
		for (const auto& stream : a_rows) {
			if (stream.object == VertexStreamRow::kNoObject || std::uint64_t(stream.first) + stream.count > version.units)
				continue;
			if (!NoteUpload(uploaded.regions, stream.first, { stream.count, stream.generation, stream.vertices }))
				continue;
			a_uploads(faces->positions, stream.vertices, std::size_t(stream.count) * Draws::kStreamVertexBytes, std::uint64_t(stream.first) * Draws::kStreamVertexBytes);
			++count;
		}
		return count;
	}
}
