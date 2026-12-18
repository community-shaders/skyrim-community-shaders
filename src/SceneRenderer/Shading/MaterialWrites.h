#pragma once

// The material write hooks on shader-property controller updates and in-place material rewrites. Any thread.
// Every write recaptures the material for the coordinator's records and names the shading it moved.
// Features' own write hooks and CS's PBR materials push through the sink in Api/MaterialWrites.h.

#include <vector>

#include "RenderGraph/Async/EventQueue.h"

struct ID3D11ShaderResourceView;

namespace SceneRenderer::MaterialWrites
{
	/** @brief Installs the write hooks on Lighting's controllers and material vtables. */
	void Install();

	/** @brief Any thread, lock-free. A material's fields were written. */
	void NoteWritten(const RE::BSShaderMaterial* a_material);

	/**
	 * @brief Any thread. Each head (a face tint's NiSourceTexture) was given a new renderer texture. The held captures that name
	 * one take its new view, and a main-thread task captures again the player's materials that name one, since the material may have
	 * been pointed at it without a write hook. A null head stands for the player's face in the race menu, whose material names a texture
	 * called FaceTint::kPlayerFaceTint. Does nothing before Install.
	 */
	void NoteFaceTintsReplaced(std::vector<RE::NiPointer<RE::NiSourceTexture>> a_heads);

	/** @brief A watched texture object's renderer view, read in the load hook once the engine stored it. Null if the load failed. */
	struct TextureLoaded
	{
		const void* texture = nullptr;  // the NiSourceTexture, an identity
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		std::uint64_t sequence = 0;  // SceneCapture::NextSequence after the store: a capture that missed the view has a lower number
		bool replaced = false;       // the texture had a view before: a capture with a lower sequence holds the old one
	};
	using TextureLoads = RenderGraph::Frame::EventQueue<TextureLoaded, 1024>;
	/** @brief The watched textures' loads, for the scene work, which gives each held capture that names one its view. */
	inline TextureLoads textureLoads;
	/**
	 * @brief Any thread. A capture found a_texture (an NiSourceTexture) in a texture field with no renderer view. The next time the
	 * engine stores its renderer texture (BSShaderResourceManager::LoadTexture), its view is pushed on a_loads. The capture reads
	 * the view again after this call, since a store just before it is not reported. a_loads lives as long as the process.
	 */
	void WatchTextureLoad(const void* a_texture, TextureLoads& a_loads = textureLoads);

	/** @brief Any thread. A property's per-object shading moved, so its dependents are resampled. */
	void NoteShading(const RE::BSShaderProperty* a_property);

	/**
	 * @brief Any thread, in a setter's hook after the call: SetMaterial, SetFlags or one of a material's in-place rewrites. Some plugins
	 * call a setter and then store into the material or property themselves, with no setter after it (DCMF's skin sets give a body a
	 * new face material, then store its tint map). The material and property are read again at the next main-thread read point after
	 * the writer is done (ReadAfterSetters), and taken again if they moved since the hook's capture. a_property may be null.
	 */
	void NoteSetterWrite(const RE::BSShaderProperty* a_property, const RE::BSShaderMaterial* a_material);

	/**
	 * @brief Main thread, at the frame values' input point. Reads again what NoteSetterWrite named. A write the main thread hooked is
	 * done by now. One hooked on a job thread is read once the update it ran in has joined its frame jobs and no lane tail still runs.
	 */
	void ReadAfterSetters();

	/** @brief Calls NoteWritten when the scope ends, for in-place rewrites with early returns. */
	struct NoteWrittenOnExit
	{
		const RE::BSShaderMaterial* material;
		~NoteWrittenOnExit() { NoteWritten(material); }
	};

	void DrainShadingChanges(std::vector<const void*>& a_out);
}
