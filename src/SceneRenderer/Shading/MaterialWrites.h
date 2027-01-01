#pragma once

// The write hooks on materials and their controllers. Each write captures the material again and names the shading it moved.
// Features' and PBR materials' hooks push through Api/MaterialWrites.h.

#include <vector>

#include "RenderGraph/Async/EventQueue.h"

struct ID3D11ShaderResourceView;

namespace SceneRenderer::MaterialWrites
{
	void Install();

	/** @brief Any thread, lock-free. */
	void NoteWritten(const RE::BSShaderMaterial* a_material);

	/**
	 * @brief Any thread. Each head (a face tint's NiSourceTexture) has a new renderer texture. Held captures that name one take its view, and a
	 * main-thread task captures the player's materials again, since one may have been pointed at it without a write hook. A null head is the
	 * player's face in the race menu, whose texture is called FaceTint::kPlayerFaceTint. Does nothing before Install.
	 */
	void NoteFaceTintsReplaced(std::vector<RE::NiPointer<RE::NiSourceTexture>> a_heads);

	/** @brief A watched texture's renderer view, read in the load hook once the engine stored it. Null if the load failed. */
	struct TextureLoaded
	{
		const void* texture = nullptr;  // the NiSourceTexture, never dereferenced
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		std::uint64_t sequence = 0;  // taken after the store: a capture that missed the view has a lower number
		bool replaced = false;       // it had a view before, which captures with a lower number hold
	};
	using TextureLoads = RenderGraph::Frame::EventQueue<TextureLoaded, 1024>;
	/** @brief For the scene work, which gives each held capture that names one its view. */
	inline TextureLoads textureLoads;
	/**
	 * @brief Any thread. Pushes a_texture's view on a_loads the next time the engine stores its renderer texture
	 * (BSShaderResourceManager::LoadTexture). Read the view again after this call: a store just before it is not reported.
	 */
	void WatchTextureLoad(const void* a_texture, TextureLoads& a_loads = textureLoads);

	/** @brief Any thread. */
	void NoteShading(const RE::BSShaderProperty* a_property);

	/**
	 * @brief Any thread, in a setter's hook after the call: SetMaterial (also when the engine kept an equal material), SetFlags or an in-place
	 * rewrite. Some plugins then store into the material or property themselves (DCMF's skin sets store a new face material's tint map), so
	 * both are read again at the next main-thread read point (ReadAfterSetters) and taken again if they moved. a_property may be null.
	 */
	void NoteSetterWrite(const RE::BSShaderProperty* a_property, const RE::BSShaderMaterial* a_material);

	/**
	 * @brief Main thread, at the frame values' input point. A write hooked on a job thread is read once the update it ran in has joined its
	 * frame jobs and no lane tail still runs.
	 */
	void ReadAfterSetters();

	void DrainShadingChanges(std::vector<const void*>& a_out);
}
