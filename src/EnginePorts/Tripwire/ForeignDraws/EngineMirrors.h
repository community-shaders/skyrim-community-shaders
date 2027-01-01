#pragma once

// The engine's textures on the side device. A texture a plugin binds, views or copies from gets a mirror that both devices use. Native copies
// the engine texture into it at the present that runs the plugin's lists. The engine's own image can't be shared: it moves between layouts
// and versions through the frame, and plugins must not change it.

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
	/** @brief Held by every list that reads it. */
	struct Mirror;
	using MirrorPtr = std::shared_ptr<Mirror>;

	/** @brief The view on the mirror that matches a_handle, with the mirror in a_used. Null when it cannot be mirrored (logged once). Any thread. */
	ID3D11ShaderResourceView* ShaderResource(SideDevice::Backend& a_side, ID3D11ShaderResourceView* a_handle, MirrorPtr& a_used);

	/** @brief The same for an engine depth stencil view handle. */
	ID3D11DepthStencilView* DepthStencil(SideDevice::Backend& a_side, ID3D11DepthStencilView* a_handle, MirrorPtr& a_used);

	/** @brief A plugin's create on the side device. For an engine texture handle the view is made on its mirror, which it keeps. */
	HRESULT CreateShaderResourceView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
		ID3D11ShaderResourceView** a_out);

	HRESULT CreateDepthStencilView(SideDevice::Backend& a_side, ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
		ID3D11DepthStencilView** a_out);

	/** @brief The mirror's texture for an engine texture a plugin copies from. */
	ID3D11Texture2D* Texture(SideDevice::Backend& a_side, ID3D11Resource* a_handle, MirrorPtr& a_used);

	/** @brief The mirror that a side-device view is on or a side-device texture is of, or null. Any thread. */
	MirrorPtr Of(ID3D11DeviceChild* a_sideObject);

	/** @brief The engine texture whose mirror a side-device view is on, or null. Any thread. */
	winrt::com_ptr<ID3D11Texture2D> EngineTextureOf(ID3D11ShaderResourceView* a_sideView);

	/** @brief A plugin's list uses a_mirror, so an engine texture made on demand needs its memory. Any thread. */
	void Want(const MirrorPtr& a_mirror);

	/**
	 * @brief At the present, render owner, before lists that use a_mirrors run: copies the engine textures into them and waits until that is on the
	 * queue. Skips a texture whose shape changed.
	 */
	void Refresh(std::span<const MirrorPtr> a_mirrors);

	/** @brief Around the side device's use on its immediate context (D3D11On12 acquires and releases them). */
	void BeginUse(SideDevice::Backend& a_side, std::span<const MirrorPtr> a_mirrors);
	void EndUse(SideDevice::Backend& a_side, std::span<const MirrorPtr> a_mirrors);

	void AddUnique(std::vector<MirrorPtr>& a_list, const MirrorPtr& a_mirror);
}
