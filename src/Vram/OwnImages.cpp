#include "Vram/OwnImages.h"

#include <memory>
#include <mutex>
#include <unordered_set>

namespace Vram
{
	namespace
	{
		struct Listed;
		struct List
		{
			std::mutex lock;
			std::unordered_set<const Listed*> live;
		};
		List& Images()
		{
			// Never destroyed: an image can outlive the statics.
			static auto* list = new List;
			return *list;
		}

		struct Listed
		{
			OwnImage image;
			rhi::ResourcePtr resource;

			Listed(OwnImage a_image, rhi::ResourcePtr a_resource) :
				image(std::move(a_image)), resource(std::move(a_resource))
			{
				std::lock_guard guard(Images().lock);
				Images().live.insert(this);
			}
			~Listed()
			{
				std::lock_guard guard(Images().lock);
				Images().live.erase(this);
			}
			Listed(const Listed&) = delete;
			Listed& operator=(const Listed&) = delete;
		};
	}

	rhi::Result CreateOwnImage(rhi::Device a_device, const rhi::ResourceDesc& a_desc, rhi::ResourcePtr& a_out)
	{
		rhi::ResourcePtr made;
		if (const auto result = a_device.CreateCommittedResource(a_desc, made); result != rhi::Result::Ok || !made)
			return result;
		rhi::ResourceAllocationInfo allocation{};
		a_device.GetResourceAllocationInfo(&a_desc, 1, &allocation);
		const auto& texture = a_desc.texture;
		const auto resource = made.Get();
		auto listed = std::make_shared<Listed>(OwnImage{ a_desc.debugName ? a_desc.debugName : "",
												   fmt::format("{}x{}x{} mips {} format {}", texture.width, texture.height, texture.depthOrLayers, texture.mipLevels, static_cast<int>(texture.format)),
												   allocation.sizeInBytes },
			std::move(made));
		a_out = rhi::ResourcePtr(a_device, resource, nullptr, std::move(listed));
		return rhi::Result::Ok;
	}

	std::vector<OwnImage> OwnImages()
	{
		std::vector<OwnImage> images;
		std::lock_guard guard(Images().lock);
		images.reserve(Images().live.size());
		for (const auto* listed : Images().live)
			images.push_back(listed->image);
		return images;
	}
}
