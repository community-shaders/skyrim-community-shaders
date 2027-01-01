#pragma once

#include <d3d11.h>

#include <cstdint>
#include <functional>
#include <memory>

#include "EnginePorts/Textures/EngineTextures.h"

/**
 * @brief Other plugins' textures on the engine's materials. They live on the side device (Tripwire::ForeignDraws), which native cannot
 * read, so a material that names one reads a native copy. Nothing at CreateTexture2D tells such a texture from an overlay's icon or font
 * atlas, so it can't be native from the start: each of those would have to go back to the side device at every present.
 *
 * - The copy is made once something imports the view, whose private data holds it.
 * - The first contents are read once the lists recorded so far ran, so a texture the plugin draws is not copied empty. Each later write
 *   through the engine's context makes the copy again (ForeignDraws::WatchSideTexture), and the import follows (GpuTextures::NoteViewChanged).
 *   One copy is made at a time, from the newest contents, and materials draw with the last complete one meanwhile.
 * - A copy that had no memory is tried again at later presents, from the same contents, and its first request stays unanswered until then.
 *   One that can never be made is settled at once, and only the plugin's next write tries again.
 * - The render thread only records the copy into the staging texture, maps and unmaps it. A lane reads the mapped bytes.
 * - A request for the view is answered once the copy is there, so its object joins the scene with the texture.
 * - The copy holds what the view shows a game slot (SlotView.h): of an array one slice, of a cube array one cube, each with all mips. A write to any
 *   part of the texture makes it again.
 * - A multisampled or 3D texture is not copied. No game shader declares a slot for one, so its materials get the null texture, as D3D11 reads zero.
 */
namespace RenderGraph::Engine::SideTextures
{
	/** @brief Whether native copies a_view's texture. The first call starts the copy. Any thread. */
	bool Follow(ID3D11ShaderResourceView* a_view);

	/** @brief Follow, and the first contents have not come yet. Any thread. */
	bool Waiting(ID3D11ShaderResourceView* a_view);

	/**
	 * @brief Runs a_run on a lane once the first copy was made or could not be. False, with a_run not kept, when that is settled or the
	 * view is not followed. Any thread.
	 */
	bool WhenSettled(ID3D11ShaderResourceView* a_view, std::function<void()> a_run);

	/** @brief The newest complete copy, or null. Any thread. */
	std::shared_ptr<const Textures::Texture> Current(ID3D11ShaderResourceView* a_view);

#if !defined(CS_RELEASE_PROFILE)
	/** @brief For the test runner: the next a_count copies find no memory. Any thread. */
	void RefuseCopies(std::uint32_t a_count);
#endif
}
