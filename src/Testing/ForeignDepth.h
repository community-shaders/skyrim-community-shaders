#pragma once

#include <cstdint>
#include <string>

/**
 * @brief The test command "foreigndepth": a plugin's draw that binds the engine's scene depth and main colour, made from code
 * outside CS and the game as another plugin's would be, so ForeignDraws routes it to the side device in native mode.
 *
 * Each game update while it runs, it draws one full-screen triangle on the engine's context, on the overlay target every foreign
 * list starts with: the scene's colour (the main render target's view) in an inset at the top left, and a green tint wherever the
 * main depth holds geometry (the main depth stencil's view), clear over the sky. Native mode reads both through their mirrors
 * (ForeignDraws/EngineMirrors.h), so the overlay shows the frame's own depth and colour; a native handle that became null would
 * draw black or nothing. The calls go through a stub in an executable page of its own, so their return address is in no module.
 * Before its first draw it also makes render target views of kFRAMEBUFFER's and kMAIN's textures through the engine's device, as a
 * loading-screen plugin does; native's side device must refuse them rather than take the engine's handles.
 * Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::ForeignDepth
{
	/** @brief Main thread: draws in each of the next a_updates game updates. */
	void Start(std::uint32_t a_updates);

	/** @brief Main thread, each game update (Testing::OnGameUpdate): the draw, while it runs. */
	void OnGameUpdate();

	/**
	 * @brief Logs what the draw did: its draws, and the engine texture copies made for the side device. False with a_error when it
	 * drew but no copy ran in native mode (the side device read no engine texture).
	 */
	bool Check(std::string& a_error);
}
