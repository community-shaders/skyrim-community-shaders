/**
* @brief The memory of the versions adoptions replace: each is watched until nothing holds its resource, and one still held long
* after is logged with its reference count.
*/
#include "RenderGraph/Frame/RevisionInternal.h"

namespace RenderGraph::Frame::Revision
{
	namespace
	{
		/** @brief A resource's device bytes, about. A texture counts its mips as a third more; 0 when its size is unknown. */
		std::uint64_t ApproxBytes(const org::Resource& a_resource)
		{
			std::uint64_t bytes = 0;
			if (a_resource.TryGetBufferByteSize(bytes))
				return bytes;
			rhi::ResourceDesc desc{};
			if (!a_resource.TryGetRHIResourceDesc(desc))
				return 0;
			std::uint64_t texel = org::services::EncodedTexelBytes(desc.texture.format);
			// No texel encoding covers the depth formats.
			if (!texel && !rhi::helpers::IsBlockCompressed(desc.texture.format))
				texel = rhi::helpers::BytesPerBlock(desc.texture.format);
			bytes = texel * desc.texture.width * desc.texture.height * (std::max)(std::uint64_t(desc.texture.depthOrLayers), std::uint64_t(1)) *
			        (std::max)(std::uint64_t(desc.texture.sampleCount), std::uint64_t(1));
			return desc.texture.mipLevels > 1 ? bytes + bytes / 3 : bytes;
		}
	}

	namespace detail
	{
		/** @brief Notes a version an adoption replaces, so ReleaseRetired can tell when its memory goes. Render thread. */
		void WatchReplaced(Coordinator& a_coordinator, const std::shared_ptr<org::Resource>& a_old, std::string_view a_name, std::uint64_t a_frame)
		{
			if (!a_old)
				return;
			a_coordinator.replaced.push_back({ a_old, std::string(a_name), ApproxBytes(*a_old), a_frame });
		}

		void ReleaseRetired(Coordinator& a_coordinator, std::uint64_t a_frame)
		{
			const auto completed = Retirement::Clock()->Completed();
			while (!a_coordinator.retiring.empty() && a_coordinator.retiring.front().first <= completed)
				a_coordinator.retiring.pop_front();
			// The assembler keeps the publication the last adoption replaced until it is reclaimed. It names that revision's versions.
			a_coordinator.assembler->ReclaimRetired();
			// The payloads of buffers that are gone. A later Begin does it when a caller is posting contents now.
			if (const std::unique_lock lock(a_coordinator.bufferMutex, std::try_to_lock); lock.owns_lock())
				std::erase_if(a_coordinator.adoptedPayloads, [](const auto& a_entry) { return a_entry.second.buffer.expired(); });
			// A replaced version goes once its retiring revision, the recordings that bound it and the frames that ran it are gone.
			// One still held long after is a holder this rule missed.
			constexpr std::uint64_t kHeldFrames = 600;
			std::uint32_t released = 0;
			std::uint64_t bytes = 0;
			std::erase_if(a_coordinator.replaced, [&](const ReplacedVersion& a_version) {
				if (!a_version.resource.expired())
					return false;
				++released;
				bytes += a_version.bytes;
				return true;
			});
			std::uint32_t held = 0;
			std::uint64_t heldBytes = 0;
			for (auto& version : a_coordinator.replaced) {
				++held;
				heldBytes += version.bytes;
				if (version.reported || a_frame < version.replaced + kHeldFrames)
					continue;
				version.reported = true;
				// The count of references tells one missed holder from several.
				logger::warn("[ORG] versions: {} ({:.1f} MB) is still held {} frames after an adoption replaced it ({} references)", version.name,
					static_cast<double>(version.bytes) / (1024.0 * 1024.0), a_frame - version.replaced, version.resource.use_count());
			}
			// The VRAM dump's copy, about twice a second, and at once when the list empties.
			constexpr std::uint64_t kPublishFrames = 30;
			if (a_frame >= a_coordinator.heldPublished + kPublishFrames || (released && a_coordinator.replaced.empty())) {
				std::vector<HeldVersion> published;
				published.reserve(a_coordinator.replaced.size());
				for (const auto& version : a_coordinator.replaced)
					published.push_back({ version.name, version.bytes, a_frame - version.replaced, version.resource.use_count() });
				const std::lock_guard lock(a_coordinator.heldMutex);
				a_coordinator.held = std::move(published);
				a_coordinator.heldPublished = a_frame;
			}
			if (!released)
				return;
			a_coordinator.replacedReleased += released;
			a_coordinator.replacedReleasedBytes += bytes;
			logger::info("[ORG] versions released: {} ({:.1f} MB) at frame {}; {} replaced versions still held ({:.1f} MB); {} released this session ({:.1f} MB)",
				released, static_cast<double>(bytes) / (1024.0 * 1024.0), a_frame, held, static_cast<double>(heldBytes) / (1024.0 * 1024.0),
				a_coordinator.replacedReleased, static_cast<double>(a_coordinator.replacedReleasedBytes) / (1024.0 * 1024.0));
		}
	}

	std::vector<HeldVersion> HeldReplacedVersions()
	{
		auto& coordinator = detail::GetCoordinator();
		const std::lock_guard lock(coordinator.heldMutex);
		return coordinator.held;
	}
}
