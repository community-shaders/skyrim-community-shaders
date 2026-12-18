#pragma once

#include "EngineFix.h"

/**
 * @brief Stops the game from activating a plugin whose masters are not in the data folder when it loads a save.
 *
 * When a save lists plugins that are in the data folder but not active, AE asks "$SaveGameInactiveContent ...
 * $SaveGameMissingContentActivate". Yes (442594) activates them through the content manager and sets Main's resetGame and
 * fullReset, so Main::ResetGame (36601) frees every form (TESDataHandler::ClearData), reloads all plugins (TESDataHandler::LoadFiles,
 * 13753) and loads the save again. At the main menu the activation waits for that reset and runs in the save loader (442577).
 *
 * LoadFiles checks each active plugin's masters before it loads anything and stops at the first plugin with a master it cannot
 * find. ResetGame ignores the result, so the game goes on with no forms at all: InitPlayer (36630) gives the player a null base
 * form, which TESObjectREFR::InitItemImpl (19507) reads. A plugin left in the data folder after its master's mod was removed (a
 * patch for it in an all-in-one mod) is offered for activation like any other, and Yes crashes the load.
 *
 * The fix answers No for the player when a plugin offered has a master that is not in the data folder. The game then asks the
 * usual "content no longer present" question and loads the save without those plugins. It also logs the plugin LoadFiles stops
 * at, for a reload that comes another way (the Creations menu).
 */
struct ContentReloadFix : EngineFix
{
	std::string GetName() override { return "Content Reload Fix"; }

	void Install() override;
};
