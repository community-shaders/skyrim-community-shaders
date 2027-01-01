#include "EnginePorts/Buffers/PluginGeometry.h"

#include "EnginePorts/Buffers/BufferBacking.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Utils/PrivateData.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>
#include <winrt/base.h>

namespace RenderGraph::Engine::Buffers::PluginGeometry
{
	namespace
	{
		std::atomic<std::uint64_t> firstWrites{ 0 };

		constexpr GUID kWritesGuid = { 0x2f0d9b54, 0x7c1e, 0x4a63, { 0xb1, 0x8d, 0x46, 0xe2, 0x90, 0x3a, 0x7f, 0x15 } };

		/** @brief The bytes a plugin wrote to one buffer, which holds this. */
		struct Writes
		{
			std::mutex lock;               // held for a copy of the bytes at most, never while the plugin writes
			std::vector<std::byte> whole;  // the last finished contents, empty before the first
			std::vector<std::byte> open;   // what the plugin's map writes
			void* mapped = nullptr;        // the buffer's own memory while mapped
		};
		using WritesPtr = winrt::com_ptr<Util::PrivateData<Writes>>;

		WritesPtr WritesOf(ID3D11Buffer* a_buffer) { return Util::PrivateData<Writes>::Of(a_buffer, kWritesGuid); }

		/** @brief a_buffer's writes, made at the first call. A plugin writes one buffer from one thread at a time, as D3D11 asks. */
		WritesPtr Follow(ID3D11Buffer* a_buffer)
		{
			if (auto known = WritesOf(a_buffer))
				return known;
			auto made = Util::PrivateData<Writes>::Make();
			return SUCCEEDED(made->Attach(a_buffer, kWritesGuid)) ? made : WritesPtr{};
		}

		/** @brief Null when it is not a plugin's own followed buffer. */
		ID3D11Buffer* BufferOf(ID3D11Resource* a_resource, D3D11_BUFFER_DESC& a_desc)
		{
			if (!a_resource || Tripwire::IsHandle(a_resource))
				return nullptr;
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
				return nullptr;
			auto* const buffer = static_cast<ID3D11Buffer*>(a_resource);
			buffer->GetDesc(&a_desc);
			return Followed(a_desc) ? buffer : nullptr;
		}
	}

	bool Followed(const D3D11_BUFFER_DESC& a_desc)
	{
		constexpr UINT kGeometry = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER, kGpuWrites = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT;
		return a_desc.ByteWidth && (a_desc.BindFlags & kGeometry) && !(a_desc.BindFlags & kGpuWrites);
	}

	void Created(ID3D11Buffer* a_buffer, const D3D11_BUFFER_DESC& a_desc, const void* a_contents)
	{
		// Without contents the first write makes the record.
		if (!a_contents)
			return;
		if (const auto writes = Follow(a_buffer)) {
			const auto* const bytes = static_cast<const std::byte*>(a_contents);
			std::scoped_lock guard(writes->value.lock);
			writes->value.whole.assign(bytes, bytes + a_desc.ByteWidth);
		}
	}

	void Mapped(ID3D11Resource* a_resource, D3D11_MAP a_type, D3D11_MAPPED_SUBRESOURCE& a_mapped)
	{
		D3D11_BUFFER_DESC desc{};
		auto* const buffer = a_type == D3D11_MAP_READ || !a_mapped.pData ? nullptr : BufferOf(a_resource, desc);
		const auto writes = buffer ? Follow(buffer) : nullptr;
		if (!writes)
			return;
		std::scoped_lock guard(writes->value.lock);
		writes->value.open.resize(desc.ByteWidth);
		// A map without a discard keeps the rest of the buffer, and the whole buffer is sent on.
		if (a_type != D3D11_MAP_WRITE_DISCARD && !writes->value.whole.empty())
			std::memcpy(writes->value.open.data(), writes->value.whole.data(), writes->value.whole.size());
		writes->value.mapped = a_mapped.pData;
		a_mapped.pData = writes->value.open.data();
	}

	void Unmapping(ID3D11Resource* a_resource)
	{
		D3D11_BUFFER_DESC desc{};
		auto* const buffer = BufferOf(a_resource, desc);
		const auto writes = buffer ? WritesOf(buffer) : nullptr;
		if (!writes)
			return;
		std::scoped_lock guard(writes->value.lock);
		if (!writes->value.mapped)
			return;
		std::memcpy(writes->value.mapped, writes->value.open.data(), writes->value.open.size());
		writes->value.mapped = nullptr;
		const bool first = writes->value.whole.empty();
		std::swap(writes->value.whole, writes->value.open);
		// Under the lock, so Want can't make the copy from older bytes meanwhile.
		if (!WriteGeometry(buffer, 0, writes->value.whole.data(), writes->value.whole.size()) && first)
			firstWrites.fetch_add(1, std::memory_order_release);
	}

	void Updated(ID3D11Buffer* a_buffer, std::uint64_t a_offset, const void* a_data, std::uint64_t a_size)
	{
		D3D11_BUFFER_DESC desc{};
		if (!BufferOf(a_buffer, desc) || a_offset > desc.ByteWidth || a_size > desc.ByteWidth - a_offset)
			return;
		const auto writes = Follow(a_buffer);
		if (!writes)
			return;
		std::scoped_lock guard(writes->value.lock);
		// Want may have made the pool copy since the caller looked.
		if (WriteGeometry(a_buffer, a_offset, a_data, a_size))
			return;
		const bool first = writes->value.whole.empty();
		writes->value.whole.resize(desc.ByteWidth);
		std::memcpy(writes->value.whole.data() + a_offset, a_data, a_size);
		if (first)
			firstWrites.fetch_add(1, std::memory_order_release);
	}

	std::uint64_t FirstWrites()
	{
		return firstWrites.load(std::memory_order_acquire);
	}

	std::shared_ptr<org::RangeItem> Want(ID3D11Buffer* a_buffer)
	{
		D3D11_BUFFER_DESC desc{};
		if (!BufferOf(a_buffer, desc))
			return nullptr;
		const auto writes = WritesOf(a_buffer);
		if (!writes)
			return nullptr;
		std::scoped_lock guard(writes->value.lock);
		if (auto known = Tripwire::GeometryOf(a_buffer))
			return known;
		if (writes->value.whole.empty())
			return nullptr;
		auto item = detail::MakePluginItem(a_buffer, desc, writes->value.whole.data());
		if (item && desc.Usage != D3D11_USAGE_DYNAMIC)
			writes->value.whole = {};  // updates go straight to the pool copy from now on
		return item;
	}
}
