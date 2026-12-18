#pragma once

// One registry of the graph resource of each image.
// An image has at most one live graph resource, since each resource tracks the image's layout and two would race.
// Registering a second live resource for one image is fatal. Owners retire their resource before its image can go,
// so a reused image handle never finds an old resource.

#include <ORGModuleServices/Host/ImageRegistry.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

struct IUnknown;

/** @brief Any thread. One lock. Entries hold their resource and slot weakly, so the owners decide their lives. */
namespace RenderGraph::ImageRegistry
{
	/** @brief Who made the resource, which decides who may take it. CS registers frame anchors' and DCLF's imports, D3D11 exports
	* of ORG images (twins, engine and streamed textures, native exempt textures) and native graph-owned textures. */
	using Kind = org::services::host::ImageRegistry::Kind;

	/** @brief owner names the registrant for the logs: "GraphResources", "native", "frame anchors". */
	using Entry = org::services::host::ImageRegistry::Entry;

	/**
	* @brief Registers a_entry.resource as a_image's graph resource. Registering the same resource again updates its entry: a slot,
	* views, owner or name given replace the old ones, and a kind other than Import replaces the old kind. A second live resource
	* for one image is fatal. Any thread.
	*/
	void Register(std::uint64_t a_image, Entry a_entry);

	/** @brief Sets the slot of a registered resource; null clears it. Nothing when a_resource is not registered. Any thread. */
	void SetSlot(const org::Resource* a_resource, std::shared_ptr<org::VersionedTexture> a_slot);

	/** @brief a_image's live entry, or nothing. Any thread. */
	std::optional<Entry> Find(std::uint64_t a_image);

	/**
	* @brief The live entry of the image behind a D3D11 texture or tripwire handle, described through RenderGraphRuntime::DescribeResource
	* (dxvkGetInteropResourceInfo, or the native record in native mode). Describing synchronizes with DXVK's worker, so resolve once.
	* Any thread.
	*/
	std::optional<Entry> Find(const IUnknown* a_d3d11);

	/** @brief Forgets a_resource. Frames may still finish with it, but no lookup finds it. Call it before its image can go. Any thread. */
	void Retire(const org::Resource* a_resource);

	/**
	* @brief Moves a_old's entry to a_new: the resource now lives in another image (a relocation). Call it before a_old can go.
	* An entry of another live resource under a_new is fatal, as in Register. False when a_old has no entry. Any thread.
	*/
	bool Rekey(std::uint64_t a_old, std::uint64_t a_new);

	/**
	* @brief Rekey for a batch of moves at once: every old entry is taken out first, then each goes in under its new image. One
	* resource of the batch may move into an image another left in the same batch (a defrag pass reuses image handles). An entry
	* of a live resource outside the batch under a new image is fatal, as in Register. Returns the entries moved. Any thread.
	*/
	std::size_t RekeyAll(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& a_moves);
}
