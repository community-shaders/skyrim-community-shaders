// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Relocation/Holders.h"

#include <Resources/BackedResource.h>
#include <Resources/GloballyIndexedResource.h>
#include <Resources/Relocation.h>
#include <Resources/Resource.h>

#include <algorithm>
#include <exception>
#include <mutex>
#include <optional>
#include <vector>

namespace RenderGraph::Relocation
{
	namespace
	{
		org::BackedResource* BackedOf(const org::Resource& a_resource)
		{
			return dynamic_cast<org::BackedResource*>(const_cast<org::Resource*>(&a_resource));
		}

		struct MovesListeners
		{
			std::mutex mutex;
			std::vector<std::function<void()>> buffers;
			std::vector<std::function<void(std::span<const std::uint64_t>, bool)>> textures;
		};

		MovesListeners& Listeners()
		{
			static MovesListeners listeners;
			return listeners;
		}
	}

	void Pin(const org::Resource& a_resource)
	{
		auto* backed = BackedOf(a_resource);
		// Hot callers (buffer refs, device addresses) pin the same buffers again and again. The class is an atomic load.
		if (!backed || backed->GetRelocationClass() == org::relocation::Class::Pinned)
			return;
		(void)backed->PinBacking();
	}

	rhi::Resource PinnedResource(const org::Resource& a_resource)
	{
		auto* backed = BackedOf(a_resource);
		const auto version = backed ? backed->PinBacking() : nullptr;
		return version ? version->allocation.resource : const_cast<org::Resource&>(a_resource).GetAPIResource();
	}

	void FollowAtIdle(const org::Resource& a_resource)
	{
		auto* backed = BackedOf(a_resource);
		if (!backed)
			return;
		// Hot callers (buffer refs, device addresses) mark the same buffers again and again. The class is an atomic load.
		const auto current = backed->GetRelocationClass();
		if (current == org::relocation::Class::Pinned || current == org::relocation::Class::Written)
			return;
		auto* record = backed->CurrentRelocationRecord();
		if (!record)
			return;
		// ORG pins mapped and shared memory by default. Saying so on the resource keeps the next call on the fast path.
		if (record->GetClass() == org::relocation::Class::Pinned) {
			(void)backed->PinBacking();
			return;
		}
		// A ReadOnly resource comes back to Written too: once its address went out it must not move while the GPU runs.
		backed->SetRelocationClass(org::relocation::Class::Written);
	}

	void Seal(const std::shared_ptr<org::Resource>& a_resource)
	{
		if (!a_resource)
			return;
		auto* backed = BackedOf(*a_resource);
		if (!backed)
			return;
		const auto current = backed->GetRelocationClass();
		// Only FollowAtIdle sets Written on a resource. Its followers cannot follow a move while the GPU runs.
		if (current == org::relocation::Class::Pinned || current == org::relocation::Class::ReadOnly || current == org::relocation::Class::Written)
			return;
		// Without an owner record (no backing yet, or placed in an alias heap) nothing could move it.
		if (!backed->CurrentRelocationRecord())
			return;
		// Sealed contents are kept as they are: a resource declared Transient or History is rewritten, so it is not sealed.
		const auto lifetime = a_resource->GetContentLifetime();
		if (lifetime != rhi::ContentLifetime::Persistent && lifetime != rhi::ContentLifetime::Static) {
			logger::warn("[ORG] relocation: not sealing '{}': its contents are {}", a_resource->GetName(), rhi::ContentLifetimeName(lifetime));
			return;
		}
		// Nothing may write sealed contents, so a resource with a writable view is not sealed (the sealed-write check).
		if (const auto* indexed = dynamic_cast<const org::GloballyIndexedResource*>(a_resource.get());
			indexed && (indexed->HasUAVShaderVisible() || indexed->HasUAVNonShaderVisible() || indexed->HasRTV() || indexed->HasDSV())) {
			logger::warn("[ORG] relocation: not sealing '{}': it has a writable view", a_resource->GetName());
			return;
		}
		a_resource->SetContentLifetime(rhi::ContentLifetime::Static);
		backed->SetRelocationClass(org::relocation::Class::ReadOnly);
	}

	void Unseal(org::Resource& a_resource)
	{
		auto* backed = BackedOf(a_resource);
		if (!backed || backed->GetRelocationClass() != org::relocation::Class::ReadOnly)
			return;
		backed->SetRelocationClass(org::relocation::Class::Written);
		a_resource.SetContentLifetime(rhi::ContentLifetime::Persistent);
		static std::atomic<std::uint32_t> logged{ 0 };
		if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
			logger::info("[ORG] relocation: '{}' is written after it was sealed, so it stays where it is from now on", a_resource.GetName());
	}

	void AddBufferMovesListener(std::function<void()> a_listener)
	{
		if (!a_listener)
			return;
		auto& listeners = Listeners();
		std::scoped_lock lock(listeners.mutex);
		listeners.buffers.push_back(std::move(a_listener));
	}

	void AddTextureMovesListener(std::function<void(std::span<const std::uint64_t> a_resourceIDs, bool a_complete)> a_listener)
	{
		if (!a_listener)
			return;
		auto& listeners = Listeners();
		std::scoped_lock lock(listeners.mutex);
		listeners.textures.push_back(std::move(a_listener));
	}

	void FollowBufferMoves()
	{
		const auto& journal = org::relocation::Service::Get().Journal();
		static std::uint64_t cursor = journal.Head();
		if (!journal.MovedInPlace(cursor))
			return;
		static std::vector<org::relocation::JournalEntry> entries;
		entries.clear();
		const bool complete = journal.Read(cursor, entries);
		static std::vector<std::uint64_t> textures;
		textures.clear();
		// A texture has no address, so its entry carries 0 for both. A replaced buffer keeps its own.
		for (const auto& entry : entries)
			if (!entry.replacementID && !entry.oldAddress && !entry.newAddress)
				textures.push_back(entry.resourceID);
		if (!textures.empty() || !complete) {
			std::vector<std::function<void(std::span<const std::uint64_t>, bool)>> listeners;
			{
				auto& registry = Listeners();
				std::scoped_lock lock(registry.mutex);
				listeners = registry.textures;
			}
			for (const auto& listener : listeners)
				listener(textures, complete);
		}
		const auto buffers = std::ranges::count_if(entries, [](const auto& a_entry) { return !a_entry.replacementID && a_entry.oldAddress != a_entry.newAddress; });
		if (complete && buffers == 0)
			return;
		std::vector<std::function<void()>> listeners;
		{
			auto& registry = Listeners();
			std::scoped_lock lock(registry.mutex);
			listeners = registry.buffers;
		}
		if (complete)
			logger::info("[ORG] relocation: {} buffers with device addresses moved; {} followers refresh them", buffers, listeners.size());
		else
			logger::warn("[ORG] relocation: journal entries were lost, so buffers may have moved; {} followers refresh their addresses", listeners.size());
		for (const auto& listener : listeners)
			listener();
	}

	std::uint64_t InPlaceHead()
	{
		return org::relocation::Service::Get().Journal().InPlaceHead();
	}

	bool MovedSince(std::uint64_t a_from, std::uint64_t a_resourceID)
	{
		const auto& journal = org::relocation::Service::Get().Journal();
		if (!journal.MovedInPlace(a_from))
			return false;
		std::vector<org::relocation::JournalEntry> entries;
		if (!journal.Read(a_from, entries))
			return true;
		return std::ranges::any_of(entries, [&](const auto& a_entry) { return a_entry.resourceID == a_resourceID && !a_entry.replacementID; });
	}
}
