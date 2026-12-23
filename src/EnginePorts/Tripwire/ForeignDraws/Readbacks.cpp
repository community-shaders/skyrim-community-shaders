#include "EnginePorts/Tripwire/ForeignDraws/Readbacks.h"

#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "Snapshot/Holders.h"
#include "Utils/D3D.h"

#include <d3d10.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::Readbacks
{
	/** @brief Under the table's lock. */
	struct Readback
	{
		/** @brief One of CS's copies of the staging resource. */
		struct Copy
		{
			winrt::com_ptr<ID3D11Resource> resource;
			std::uint64_t serial = 0;  // the newest of the plugin's copies it holds
			std::uint32_t maps = 0;    // maps the plugin has open on it
		};

		winrt::com_ptr<ID3D11Resource> staging;  // the plugin's
		std::uint64_t recorded = 0;              // the newest copy recorded into it
		std::uint64_t done = 0;                  // the newest whose list ran
		std::array<Copy, 3> copies;
		int finished = 0;  // the copy reads map
		int flying = -1;   // the copy the GPU is writing
		std::vector<std::pair<UINT, int>> maps;  // open maps: the subresource and the copy
	};

	namespace
	{
		struct Table
		{
			std::mutex lock;
			std::vector<std::shared_ptr<Readback>> readbacks;
			std::atomic<std::uint32_t> count{ 0 };

			void Counted() { count.store(static_cast<std::uint32_t>(readbacks.size()), std::memory_order_release); }

			std::shared_ptr<Readback> Find(const ID3D11Resource* a_staging) const
			{
				const auto found = std::ranges::find_if(readbacks, [&](const auto& a_readback) { return a_readback->staging.get() == a_staging; });
				return found != readbacks.end() ? *found : nullptr;
			}
		};

		Table& GetTable()
		{
			static auto* table = new Table;  // never destroyed: plugins' lists may still hold copies at exit
			return *table;
		}

		[[maybe_unused]] const bool g_readbackHolders = ::Snapshot::Holders::Register({ .name = "ForeignDraws.Readbacks",
			.bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Any,
			.count = [] {
				auto& table = GetTable();
				std::scoped_lock lock(table.lock);
				return ::Snapshot::Holders::Count{ .items = table.readbacks.size() };
			},
			.limit = "the staging resources plugins copy engine textures into: one only CS holds goes at the next present",
			.holds = "a plugin's staging resource and CS's copies of it" });

		/**
		 * @brief Holds the side immediate context's own lock (ID3D10Multithread), taken before the table's. A plugin may hold it around its
		 * calls and then need the table, so the table's holder must never wait for it.
		 */
		class ContextLock
		{
		public:
			explicit ContextLock(SideDevice::Backend& a_side)
			{
				if (SUCCEEDED(a_side.immediate->QueryInterface(IID_PPV_ARGS(multithread.put()))))
					multithread->Enter();
			}
			~ContextLock()
			{
				if (multithread)
					multithread->Leave();
			}
			ContextLock(const ContextLock&) = delete;
			ContextLock& operator=(const ContextLock&) = delete;

		private:
			winrt::com_ptr<ID3D10Multithread> multithread;
		};

		/** @brief A staging resource like a_staging that the CPU reads. Both side devices make it with zeros in it. Null on failure (logged once). */
		winrt::com_ptr<ID3D11Resource> MakeLike(ID3D11Device* a_device, ID3D11Resource* a_staging)
		{
			winrt::com_ptr<ID3D11Resource> out;
			HRESULT result = E_INVALIDARG;
			const auto make = [&]<class Texture, class Desc>(HRESULT (STDMETHODCALLTYPE ID3D11Device::*a_create)(const Desc*, const D3D11_SUBRESOURCE_DATA*, Texture**)) {
				Desc desc{};
				static_cast<Texture*>(a_staging)->GetDesc(&desc);
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				winrt::com_ptr<Texture> made;
				result = (a_device->*a_create)(&desc, nullptr, made.put());
				if (SUCCEEDED(result))
					out.copy_from(made.get());
			};
			D3D11_RESOURCE_DIMENSION dimension{};
			a_staging->GetType(&dimension);
			switch (dimension) {
			case D3D11_RESOURCE_DIMENSION_BUFFER:
				make(&ID3D11Device::CreateBuffer);
				break;
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				make(&ID3D11Device::CreateTexture1D);
				break;
			case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
				make(&ID3D11Device::CreateTexture2D);
				break;
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				make(&ID3D11Device::CreateTexture3D);
				break;
			default:
				break;
			}
			if (!out) {
				static std::once_flag s_logged;
				std::call_once(s_logged, [&] {
					logger::warn("[ORG] foreign draws: no staging resource to read a plugin's copy with ({:#x}); its read may wait for the GPU", static_cast<std::uint32_t>(result));
				});
				return nullptr;
			}
			Util::SetResourceName(out.get(), "ForeignDraws::Readback");
			return out;
		}

		/** @brief Whether a_resource is a staging resource the CPU reads. */
		bool ReadByCpu(ID3D11Resource* a_resource)
		{
			const auto reads = [](const auto& a_desc) { return a_desc.Usage == D3D11_USAGE_STAGING && (a_desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) != 0; };
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			switch (dimension) {
			case D3D11_RESOURCE_DIMENSION_BUFFER:
				{
					D3D11_BUFFER_DESC desc{};
					static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&desc);
					return reads(desc);
				}
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				{
					D3D11_TEXTURE1D_DESC desc{};
					static_cast<ID3D11Texture1D*>(a_resource)->GetDesc(&desc);
					return reads(desc);
				}
			case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
				{
					D3D11_TEXTURE2D_DESC desc{};
					static_cast<ID3D11Texture2D*>(a_resource)->GetDesc(&desc);
					return reads(desc);
				}
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				{
					D3D11_TEXTURE3D_DESC desc{};
					static_cast<ID3D11Texture3D*>(a_resource)->GetDesc(&desc);
					return reads(desc);
				}
			default:
				return false;
			}
		}

		/** @brief Under the lock: when the GPU finished the copy it was writing, that is the one reads map from now on. */
		void Finish(ID3D11DeviceContext* a_immediate, Readback& a_readback)
		{
			if (a_readback.flying < 0)
				return;
			auto* const resource = a_readback.copies[a_readback.flying].resource.get();
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const HRESULT result = a_immediate->Map(resource, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (result == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			if (SUCCEEDED(result)) {
				a_immediate->Unmap(resource, 0);
				a_readback.finished = a_readback.flying;
			}
			a_readback.flying = -1;
		}

		/** @brief Whether CS holds the last reference to a_resource. */
		bool OnlyOurs(ID3D11Resource* a_resource)
		{
			a_resource->AddRef();
			return a_resource->Release() == 1;
		}
	}

	Write Recorded(SideDevice::Backend& a_side, ID3D11Resource* a_destination)
	{
		if (!a_destination || !ReadByCpu(a_destination))
			return {};
		auto& table = GetTable();
		std::scoped_lock lock(table.lock);
		auto readback = table.Find(a_destination);
		if (!readback) {
			readback = std::make_shared<Readback>();
			readback->copies[0].resource = MakeLike(a_side.device.get(), a_destination);
			if (!readback->copies[0].resource)
				return {};
			readback->staging.copy_from(a_destination);
			table.readbacks.push_back(readback);
			table.Counted();
		}
		const auto serial = ++readback->recorded;
		return { std::move(readback), serial };
	}

	void WrittenAtOnce(ID3D11Resource* a_destination)
	{
		auto& table = GetTable();
		if (!a_destination || table.count.load(std::memory_order_acquire) == 0)
			return;
		std::shared_ptr<Readback> gone;  // released after the lock
		std::scoped_lock lock(table.lock);
		std::erase_if(table.readbacks, [&](const auto& a_readback) {
			if (a_readback->staging.get() != a_destination || a_readback->done != a_readback->recorded || !a_readback->maps.empty())
				return false;
			gone = a_readback;
			return true;
		});
		table.Counted();
	}

	void Done(std::span<const Write> a_writes)
	{
		if (a_writes.empty())
			return;
		std::scoped_lock lock(GetTable().lock);
		for (const auto& write : a_writes)
			if (write.readback)
				write.readback->done = (std::max)(write.readback->done, write.serial);
	}

	bool Collect(SideDevice::Backend& a_side)
	{
		auto& table = GetTable();
		if (table.count.load(std::memory_order_acquire) == 0)
			return false;
		auto* const immediate = a_side.immediate.get();
		std::vector<std::shared_ptr<Readback>> gone;  // released after the lock
		bool copied = false;
		const ContextLock context(a_side);
		std::scoped_lock lock(table.lock);
		std::erase_if(table.readbacks, [&](const auto& a_readback) {
			if (a_readback->done != a_readback->recorded || !OnlyOurs(a_readback->staging.get()))
				return false;
			gone.push_back(a_readback);
			return true;
		});
		table.Counted();
		for (const auto& readback : table.readbacks) {
			Finish(immediate, *readback);
			if (readback->flying >= 0 || readback->copies[readback->finished].serial >= readback->done)
				continue;
			for (int i = 0; i < static_cast<int>(readback->copies.size()); ++i) {
				auto& copy = readback->copies[i];
				if (i == readback->finished || copy.maps)
					continue;
				if (!copy.resource)
					copy.resource = MakeLike(a_side.device.get(), readback->staging.get());
				if (!copy.resource)
					break;
				immediate->CopyResource(copy.resource.get(), readback->staging.get());
				copy.serial = readback->done;
				readback->flying = i;
				copied = true;
				break;
			}
		}
		return copied;
	}

	bool Map(SideDevice::Backend& a_side, const void* a_caller, ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags,
		D3D11_MAPPED_SUBRESOURCE* a_out, HRESULT& a_result)
	{
		auto& table = GetTable();
		if (!a_resource || !a_out || a_type != D3D11_MAP_READ || table.count.load(std::memory_order_acquire) == 0)
			return false;
		bool stale = false;
		{
			const ContextLock context(a_side);
			std::scoped_lock lock(table.lock);
			const auto readback = table.Find(a_resource);
			if (!readback)
				return false;
			Finish(a_side.immediate.get(), *readback);
			auto& copy = readback->copies[readback->finished];
			stale = copy.serial < readback->recorded;
			if (stale && (a_flags & D3D11_MAP_FLAG_DO_NOT_WAIT)) {
				*a_out = {};
				a_result = DXGI_ERROR_WAS_STILL_DRAWING;
				return true;
			}
			// The GPU is done with this copy, so the map does not wait.
			a_result = a_side.immediate->Map(copy.resource.get(), a_subresource, D3D11_MAP_READ, a_flags, a_out);
			if (SUCCEEDED(a_result)) {
				++copy.maps;
				readback->maps.emplace_back(a_subresource, readback->finished);
			}
		}
		if (stale)
			PluginGaps::Note(a_caller, "ID3D11DeviceContext", "Map", "of a copy that has not run yet, answered with the last finished contents (zeros before the first)");
		return true;
	}

	bool Unmap(SideDevice::Backend& a_side, ID3D11Resource* a_resource, UINT a_subresource)
	{
		auto& table = GetTable();
		if (!a_resource || table.count.load(std::memory_order_acquire) == 0)
			return false;
		const ContextLock context(a_side);
		std::scoped_lock lock(table.lock);
		const auto readback = table.Find(a_resource);
		if (!readback)
			return false;
		const auto open = std::ranges::find(readback->maps, a_subresource, &std::pair<UINT, int>::first);
		if (open == readback->maps.end())
			return false;
		auto& copy = readback->copies[open->second];
		readback->maps.erase(open);
		--copy.maps;
		a_side.immediate->Unmap(copy.resource.get(), a_subresource);
		return true;
	}
}
