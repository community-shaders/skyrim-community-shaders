#include "SceneRenderer/Gpu/FrameValueStaging.h"

#include "RenderGraph/Fatal.h"

#include <Render/FrameArena.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>

namespace SceneRenderer
{
	std::shared_ptr<org::Buffer> FrameValueStaging::MakeFirst(std::uint64_t a_units, const char* a_name)
	{
		auto created = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, static_cast<std::uint32_t>(kExtent.ElementsFor(a_units)),
			kExtent.structuredStride, false, false, false, org::FrameArena::DeviceUploadHeap());
		created->SetName(a_name);
		// Its later versions are like it. Memory of their own, because a version of tens of MB goes away as a whole.
		created->SetMemoryGroup(org::MemoryGroup::MappedLarge);
		created->Materialize();
		return created;
	}

	FrameValueStaging::FrameValueStaging(const org::services::NamedEntry& a_entry) :
		version(a_entry.version), serial(a_entry.serial), sliceBytes(a_entry.units * kUnitBytes), srvIndex(a_entry.srvIndex)
	{
		void* data = nullptr;
		version->buffer->GetAPIResource().Map(&data, 0, a_entry.bytes);
		if (!data)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the frame values' staging ({} bytes) could not be mapped", a_entry.bytes));
		mapped = static_cast<std::byte*>(data);
	}

	FrameValueStaging::~FrameValueStaging()
	{
		if (mapped)
			version->buffer->GetAPIResource().Unmap(0, version->buffer->GetSize());
	}
}
