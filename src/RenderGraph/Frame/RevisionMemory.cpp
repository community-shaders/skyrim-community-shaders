// The replaced versions are listed until nothing holds them, for the VRAM dump and the holder table.
#include "RenderGraph/Frame/RevisionInternal.h"

namespace RenderGraph::Frame::Revision
{
	namespace
	{
		/** @brief About its device bytes, with mips as a third more, or 0. */
		std::uint64_t ApproxBytes(const org::Resource& a_resource)
		{
			std::uint64_t bytes = 0;
			if (a_resource.TryGetBufferByteSize(bytes))
				return bytes;
			rhi::ResourceDesc desc{};
			if (!a_resource.TryGetRHIResourceDesc(desc))
				return 0;
			std::uint64_t texel = org::services::EncodedTexelBytes(desc.texture.format);
			if (!texel && !rhi::helpers::IsBlockCompressed(desc.texture.format))
				texel = rhi::helpers::BytesPerBlock(desc.texture.format);
			bytes = texel * desc.texture.width * desc.texture.height * (std::max)(std::uint64_t(desc.texture.depthOrLayers), std::uint64_t(1)) *
			        (std::max)(std::uint64_t(desc.texture.sampleCount), std::uint64_t(1));
			return desc.texture.mipLevels > 1 ? bytes + bytes / 3 : bytes;
		}
	}

	namespace detail
	{
		/** @brief Render thread. */
		void WatchReplaced(Coordinator& a_coordinator, const std::shared_ptr<org::Resource>& a_old, std::string_view a_name, std::uint64_t a_frame)
		{
			if (!a_old)
				return;
			const std::lock_guard lock(a_coordinator.replacedMutex);
			a_coordinator.replaced.push_back({ a_old, std::string(a_name), ApproxBytes(*a_old), a_frame });
		}

		void ForgetReleased(Coordinator& a_coordinator)
		{
			if (a_coordinator.replaced.empty())
				return;
			// A later Begin does it when a VRAM dump reads the list now.
			if (const std::unique_lock lock(a_coordinator.replacedMutex, std::try_to_lock); lock.owns_lock())
				std::erase_if(a_coordinator.replaced, [](const ReplacedVersion& a_version) { return a_version.resource.expired(); });
		}
	}

	std::vector<HeldVersion> HeldReplacedVersions()
	{
		auto& coordinator = detail::GetCoordinator();
		const auto frame = FrameClock::BeginFrame();
		std::vector<HeldVersion> held;
		const std::lock_guard lock(coordinator.replacedMutex);
		for (const auto& version : coordinator.replaced)
			if (const auto references = version.resource.use_count())
				held.push_back({ version.name, version.bytes, frame > version.replaced ? frame - version.replaced : 0, references });
		return held;
	}
}
