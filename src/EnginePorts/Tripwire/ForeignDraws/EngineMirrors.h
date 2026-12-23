#pragma once

// Native mode: the engine's textures other plugins bind on the side device (ForeignDraws). The side device shares no D3D11
// objects with native, so an engine handle used to become null there. Each engine texture a plugin binds gets a mirror instead:
// a texture both devices use (SideDevice::Backend::MakeMirror), into which native copies the engine texture at the present that
// runs the plugin's lists, before the side device runs them. A plugin's draw then reads the frame's own depth or colour.
//
// Why a copy and not the engine's own image: the engine's targets move between layouts through the frame and are versioned, the
// next frame may read them (history), and a plugin that writes what it binds must not change native's frame.
//
// What is mirrored: engine shader resource views and depth stencil views a plugin binds (VS/PS/CS shader resources, the depth of
// OMSetRenderTargets), the views a plugin makes on the side device of an engine texture, and the engine textures it copies from.
// Such a copy is recorded into the plugin's list, since the mirror is filled only at the present. Engine render target views still
// become the overlay target (ForeignDraws). A copy or update into an engine texture, and a map of one, stay dropped.
//
// A target whose memory is made on demand (Targets::DemandTargetOf) is one texel until something wants it. Its mirror has the full
// shape from the start and holds zeros until the target was drawn, and each use of the mirror wants the memory (Want).

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	class Backend;
}

namespace RenderGraph::Engine::Tripwire::ForeignDraws::EngineMirrors
{
	/** @brief One engine texture's mirror. Lists that use it hold it, so it outlives every list that reads it. */
	struct Mirror;
	using MirrorPtr = std::shared_ptr<Mirror>;

	/**
	 * @brief A plugin's bind of an engine shader resource view handle: the matching view of its texture's mirror, or null when the
	 * texture cannot be mirrored (logged once). a_used gets the mirror. Any thread.
	 */
	ID3D11ShaderResourceView* ShaderResource(SideDevice::Backend& a_side, ID3D11ShaderResourceView* a_handle, MirrorPtr& a_used);

	/** @brief The same for an engine depth stencil view handle. */
	ID3D11DepthStencilView* DepthStencil(SideDevice::Backend& a_side, ID3D11DepthStencilView* a_handle, MirrorPtr& a_used);

	/**
	 * @brief A plugin's CreateShaderResourceView on the side device. On an engine texture handle the view is made on its mirror and
	 * remembered (UsedBy); on anything else it is the side device's own call.
	 */
	HRESULT CreateShaderResourceView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
		ID3D11ShaderResourceView** a_out);

	/** @brief The same for CreateDepthStencilView. */
	HRESULT CreateDepthStencilView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
		ID3D11DepthStencilView** a_out);

	/**
	 * @brief The mirror's texture for an engine texture handle a plugin copies from, or null when it cannot be mirrored (logged once).
	 * a_used gets the mirror. Any thread.
	 */
	ID3D11Texture2D* Texture(SideDevice::Backend& a_side, ID3D11Resource* a_handle, MirrorPtr& a_used);

	/** @brief The mirror whose side-device texture a_sideTexture is, or null. Cheap when there are none. */
	MirrorPtr OfTexture(const ID3D11Resource* a_sideTexture);

	/** @brief A plugin's list uses a_mirror: the engine texture needs its memory, if that is made on demand. Any thread. */
	void Want(const MirrorPtr& a_mirror);

	/** @brief The mirror a side-device view a plugin made with the creates above belongs to, or null. Cheap when there are none. */
	MirrorPtr UsedBy(const void* a_sideView);

	/**
	 * @brief Native's present, render owner, before the side device runs lists that use a_mirrors: copies each mirror's engine texture
	 * (its current version) into it through native's external work, after the frame's epochs, then waits until that is on the queue,
	 * so the side device's submission reads it. A mirror whose engine texture changed shape since it was made is skipped.
	 */
	void Refresh(std::span<const MirrorPtr> a_mirrors);

	/** @brief Brackets the side device's use of a_mirrors on its immediate context (D3D11On12 acquires and releases them). */
	void BeginUse(SideDevice::Backend& a_side, std::span<const MirrorPtr> a_mirrors);
	void EndUse(SideDevice::Backend& a_side, std::span<const MirrorPtr> a_mirrors);

	/** @brief Engine texture copies made so far, for the test harness. Any thread. */
	std::uint64_t Copies();

	/** @brief Adds a_mirror to a_list once. */
	void AddUnique(std::vector<MirrorPtr>& a_list, const MirrorPtr& a_mirror);
}
