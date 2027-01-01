#include "EnginePorts/Tripwire/ForeignDraws/SideMemory.h"

#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Backend.h"
#include "Utils/CodeAddress.h"

#include <DirectXTex.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_set>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideMemory
{
	namespace
	{
		// {5B0C7E12-93A4-4D6F-8E21-C7405AF6D938} is an Entry.
		constexpr GUID kEntryTag{ 0x5b0c7e12, 0x93a4, 0x4d6f, { 0x8e, 0x21, 0xc7, 0x40, 0x5a, 0xf6, 0xd9, 0x38 } };

		// ImGui and the like make many small buffers, which are nothing in a list of large owners.
		constexpr std::uint64_t kSmallestBuffer = 64 * 1024;
		// D3D12 gives a committed texture whole pages of this size.
		constexpr std::uint64_t kD3D12Page = 64 * 1024;

		struct Entry;

		struct Entries
		{
			std::mutex lock;  // held for one insert or erase, or while Live copies the list
			std::unordered_set<const Entry*> live;
		};
		Entries& GetEntries()
		{
			static auto* const entries = new Entries;  // never destroyed: plugins release objects during shutdown
			return *entries;
		}

		/** @brief The private data of a listed object. It goes with the object. */
		struct Entry final : IUnknown
		{
			explicit Entry(Item a_item) :
				item(std::move(a_item))
			{
				auto& entries = GetEntries();
				std::lock_guard guard(entries.lock);
				entries.live.insert(this);
			}
			~Entry()
			{
				auto& entries = GetEntries();
				std::lock_guard guard(entries.lock);
				entries.live.erase(this);
			}

			std::atomic<ULONG> references{ 1 };
			const Item item;

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_iid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_iid != __uuidof(IUnknown)) {
					*a_out = nullptr;
					return E_NOINTERFACE;
				}
				AddRef();
				*a_out = static_cast<IUnknown*>(this);
				return S_OK;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return references.fetch_add(1, std::memory_order_relaxed) + 1; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = references.fetch_sub(1, std::memory_order_acq_rel) - 1;
				if (!left)
					delete this;
				return left;
			}
		};

		/** @brief Every mip and slice in its format; 0 when DirectXTex cannot size it. */
		std::uint64_t TextureBytes(DXGI_FORMAT a_format, UINT a_width, UINT a_height, UINT a_depth, UINT a_mips, UINT a_slices, UINT a_samples)
		{
			std::uint64_t perSlice = 0;
			for (UINT mip = 0; mip < a_mips; ++mip) {
				std::size_t row = 0, slice = 0;
				if (FAILED(DirectX::ComputePitch(a_format, (std::max)(a_width >> mip, 1u), (std::max)(a_height >> mip, 1u), row, slice)))
					return 0;
				perSlice += static_cast<std::uint64_t>(slice) * (std::max)(a_depth >> mip, 1u);
			}
			const auto bytes = perSlice * a_slices * a_samples;
			return ::RenderGraph::Backend::IsD3D12() ? (bytes + kD3D12Page - 1) / kD3D12Page * kD3D12Page : bytes;
		}

		std::string TextureDetail(UINT a_width, UINT a_height, UINT a_depthOrSlices, UINT a_mips, DXGI_FORMAT a_format)
		{
			return fmt::format("{}x{}x{} mips {} format {}", a_width, a_height, a_depthOrSlices, a_mips, static_cast<int>(a_format));
		}

		/** @brief a_item with the object's size, kind and heap. False for an object that is not worth a row. */
		bool Describe(ID3D11Resource* a_resource, Item& a_item)
		{
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
			if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
				D3D11_TEXTURE1D_DESC desc{};
				static_cast<ID3D11Texture1D*>(a_resource)->GetDesc(&desc);
				a_item.bytes = TextureBytes(desc.Format, desc.Width, 1, 1, desc.MipLevels, desc.ArraySize, 1);
				a_item.detail = TextureDetail(desc.Width, 1, desc.ArraySize, desc.MipLevels, desc.Format);
				usage = desc.Usage;
			} else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
				D3D11_TEXTURE2D_DESC desc{};
				static_cast<ID3D11Texture2D*>(a_resource)->GetDesc(&desc);
				a_item.bytes = TextureBytes(desc.Format, desc.Width, desc.Height, 1, desc.MipLevels, desc.ArraySize, (std::max)(desc.SampleDesc.Count, 1u));
				a_item.detail = TextureDetail(desc.Width, desc.Height, desc.ArraySize, desc.MipLevels, desc.Format);
				usage = desc.Usage;
			} else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
				D3D11_TEXTURE3D_DESC desc{};
				static_cast<ID3D11Texture3D*>(a_resource)->GetDesc(&desc);
				a_item.bytes = TextureBytes(desc.Format, desc.Width, desc.Height, desc.Depth, desc.MipLevels, 1, 1);
				a_item.detail = TextureDetail(desc.Width, desc.Height, desc.Depth, desc.MipLevels, desc.Format);
				usage = desc.Usage;
			} else if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
				D3D11_BUFFER_DESC desc{};
				static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&desc);
				if (desc.ByteWidth < kSmallestBuffer)
					return false;
				a_item.bytes = desc.ByteWidth;
				a_item.detail = fmt::format("bind flags {:#x}", desc.BindFlags);
				a_item.texture = false;
				usage = desc.Usage;
				// D3D11On12 keeps a buffer the CPU writes in an upload heap.
				if (usage == D3D11_USAGE_DYNAMIC && ::RenderGraph::Backend::IsD3D12())
					a_item.deviceLocal = false;
			} else {
				return false;
			}
			if (usage == D3D11_USAGE_STAGING)
				a_item.deviceLocal = false;
			return a_item.bytes != 0;
		}

		void Note(std::string a_owner, ID3D11Resource* a_resource)
		{
			if (!a_resource || IsHandle(a_resource))
				return;
			Item item{ .owner = std::move(a_owner) };
			if (!Describe(a_resource, item))
				return;
			auto* const entry = new Entry(std::move(item));
			// When the object refuses it, the last reference goes here and the entry with it.
			a_resource->SetPrivateDataInterface(kEntryTag, entry);
			entry->Release();
		}
	}

	void NotePlugin(const void* a_caller, ID3D11Resource* a_resource)
	{
		Note("Other plugins/" + Util::CodeAddress::ModuleNameAt(a_caller), a_resource);
	}

	void NoteOwn(const char* a_owner, ID3D11Resource* a_resource) { Note(a_owner, a_resource); }

	std::vector<Item> Live()
	{
		std::vector<Item> items;
		auto& entries = GetEntries();
		std::lock_guard guard(entries.lock);
		items.reserve(entries.live.size());
		for (const auto* entry : entries.live)
			items.push_back(entry->item);
		return items;
	}
}
