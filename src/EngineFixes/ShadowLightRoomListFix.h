#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps a shadow light's list of rooms to draw from growing until the light is next rendered.
 *
 * In cells with rooms, ShadowSceneNode::EnableLight appends every reachable room without clearing the list first,
 * and Actor::Update enables an actor's light on every update. Only rendering the light empties the list, so a light
 * that is not selected for shadows would later draw each room once per missed update.
 */
struct ShadowLightRoomListFix : EngineFix
{
	std::string GetName() override { return "Shadow Light Room List Fix"; }

	Result Install() override;

private:
	struct EnableLight
	{
		static void thunk(RE::ShadowSceneNode* shadowSceneNode, RE::BSLight* light);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
