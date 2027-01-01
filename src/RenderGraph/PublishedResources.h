#pragma once

#include <cstdint>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>

struct ID3D11ShaderResourceView;

namespace org
{
	class IVersionedResource;
	class Resource;
}

namespace GraphResources
{
	class Resource;
	class Texture2D;
}

namespace FrameAnchors
{
	class Texture;
}

/**
* @brief Graph resources that a producer shares with every epoch's passes by id. ORG orders a reader after the producer's write; one
* earlier in the frame reads the previous frame's contents. Render thread, unless a function says otherwise.
*
* Publish each id once, at setup. Another resource under a published id is fatal, and so is a new id after the first graph build,
* since its readers were built without it. An id whose feature is off is one texel, never gone, so a reader asks the owner's adopted
* setting whether it is on.
*/
namespace PublishedResources
{
	/** @brief Fatal when the twin is empty or aliasable, or the runtime is inactive. A versioned twin is published as its slot. */
	void Publish(std::string_view a_id, const GraphResources::Resource& a_resource);

	/** @brief For a 2D texture, whose shape picks the whole-resource view (ShaderResourceIndex). */
	void Publish(std::string_view a_id, const GraphResources::Texture2D& a_texture);

	/** @brief Under the twin's own name. */
	void Publish(const GraphResources::Resource& a_resource);
	void Publish(const GraphResources::Texture2D& a_texture);

	/** @brief Publishes a FrameAnchors import under its import id. a_srv is the view readers find bound. */
	bool PublishImport(std::string_view a_id, const FrameAnchors::Texture& a_import, const ID3D11ShaderResourceView* a_srv);

	bool IsPublished(std::string_view a_id);

	/** @brief Whether every graph registers a_id, so that a pass may declare it. Any thread. */
	bool IsRegistered(std::string_view a_id);

	/** @brief Whether a_view is the D3D11 export of a_id's twin. Does not allocate. */
	bool IsExportOf(const ID3D11ShaderResourceView* a_view, std::string_view a_id);

	/**
	* @brief The bindless index of a_id's whole-resource SRV. False without one. Not a declaration, so the undeclared-access check raises it
	* at a_where. Any thread during a build, which reads its graph's snapshot; so do the lookups below.
	*/
	bool ShaderResourceIndex(std::string_view a_id, std::uint32_t& a_index, std::source_location a_where = std::source_location::current());

	/** @brief The same for its stencil SRV. A reader declares the stencil view itself. */
	bool StencilResourceIndex(std::string_view a_id, std::uint32_t& a_index, std::source_location a_where = std::source_location::current());

	/** @brief The view variant ShaderResourceIndex hands out, for the declaration. UINT32_MAX for a primary view or an unknown id. */
	std::uint32_t ShaderResourceVariant(std::string_view a_id);

	/** @brief The id whose twin exports a_view, or empty. Allocates, so use IsExportOf on hot paths. */
	std::string ExportedId(const ID3D11ShaderResourceView* a_view);

	bool IsExport(const ID3D11ShaderResourceView* a_view);

	/**
	* @brief Changes with every publish and stored snapshot. A lookup holds while this and the relocation journal's head stay the same, and
	* for a versioned id its slot's CurrentNumber.
	*/
	std::uint64_t Serial();

	/** @brief Null for a plain resource or an unknown id. Valid for the process. */
	const org::IVersionedResource* VersionedSlotOf(std::string_view a_id);
}
