#pragma once

// The material write hooks on shader-property controller updates and in-place material rewrites. Any thread.
// Every write recaptures the material for the coordinator's records and names the shading it moved.
// Features' own write hooks and CS's PBR materials push through the sink in Api/MaterialWrites.h.

#include <vector>

#include <ankerl/unordered_dense.h>

#include "RenderGraph/Async/EventQueue.h"

struct ID3D11ShaderResourceView;

namespace DCLF::MaterialWrites
{
	/** @brief Installs the write hooks on Lighting's controllers and material vtables. */
	void Install();

	/** @brief Any thread, lock-free. A material's fields were written. */
	void NoteWritten(const RE::BSShaderMaterial* a_material);

	/**
	 * @brief Any thread. Each head (a face tint's NiSourceTexture) was given a new renderer texture. A main-thread task captures again
	 * the player's materials that name one, since their captured views still name the old texture. Does nothing before Install.
	 */
	void NoteFaceTintsReplaced(std::vector<RE::NiPointer<RE::NiSourceTexture>> a_heads);

	/** @brief A watched texture object's renderer view, read in the load hook once the engine stored it. Null if the load failed. */
	struct TextureLoaded
	{
		const void* texture = nullptr;  // the NiSourceTexture, an identity
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		std::uint64_t sequence = 0;  // SceneCapture::NextSequence after the store: a capture that missed the view has a lower number
	};
	/** @brief The watched textures' loads, for the scene work, which gives each held capture that names one its view. */
	inline RenderGraph::Frame::EventQueue<TextureLoaded, 1024> textureLoads;
	/**
	 * @brief Any thread. A capture found a_texture (an NiSourceTexture) in a texture field with no renderer view. The next time the
	 * engine stores its renderer texture (BSShaderResourceManager::LoadTexture), its view is pushed on textureLoads. The capture reads
	 * the view again after this call, since a store just before it is not reported.
	 */
	void WatchTextureLoad(const void* a_texture);

	/** @brief Any thread. A property's per-object shading moved, so its dependents are resampled. */
	void NoteShading(const RE::BSShaderProperty* a_property);

	/** @brief Calls NoteWritten when the scope ends, for in-place rewrites with early returns. */
	struct NoteWrittenOnExit
	{
		const RE::BSShaderMaterial* material;
		~NoteWrittenOnExit() { NoteWritten(material); }
	};

	/** @brief Render thread, CS_DCLF_CAPTURE_PARITY only. Every material written since the last call. Always complete. */
	bool Drain(ankerl::unordered_dense::set<const RE::BSShaderMaterial*>& a_out);
	void DrainShadingChanges(std::vector<const void*>& a_out);
}
