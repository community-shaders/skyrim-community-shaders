#pragma once

// The graph resource of each image. Each resource tracks its image's layout, so an image has at most one live; a second is fatal. Owners
// retire theirs before the image can go, so a reused handle never finds an old one.

#include <ORGModuleServices/Host/ImageRegistry.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

struct IUnknown;

/** @brief Any thread. Entries hold their resource and slot weakly. */
namespace RenderGraph::ImageRegistry
{
	/** @brief Who made the resource, which decides who may take it. */
	using Kind = org::services::host::ImageRegistry::Kind;

	/** @brief owner names the registrant for the logs: "GraphResources", "native", "frame anchors". */
	using Entry = org::services::host::ImageRegistry::Entry;

	/** @brief Registering the same resource again updates its entry with what is given. Kind Import never replaces another kind. */
	void Register(std::uint64_t a_image, Entry a_entry);

	/** @brief Null clears the slot. Does nothing when a_resource is not registered. */
	void SetSlot(const org::Resource* a_resource, std::shared_ptr<org::VersionedTexture> a_slot);

	std::optional<Entry> Find(std::uint64_t a_image);

	/** @brief By a D3D11 texture or tripwire handle, through Engine::Native::DescribeResource. */
	std::optional<Entry> Find(const IUnknown* a_d3d11);

	/** @brief Call before the image can go. Frames may still finish with the resource. */
	void Retire(const org::Resource* a_resource);

	/** @brief The resource moved to another image. Call before a_old can go. False when a_old has no entry. */
	bool Rekey(std::uint64_t a_old, std::uint64_t a_new);

	/**
	* @brief Rekey for a batch: takes every old entry out first, since a defrag pass moves resources into images that others of the batch
	* left. Returns the entries moved.
	*/
	std::size_t RekeyAll(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& a_moves);
}
