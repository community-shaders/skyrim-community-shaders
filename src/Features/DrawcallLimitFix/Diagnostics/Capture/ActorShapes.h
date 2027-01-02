#pragma once

#include <string>

/**
 * @brief The capture's end/actor-shapes.tsv: every shape in the 3D of the player and the loaded actors, drawn or not, as the engine has
 * it. end/left-out.tsv (Scene::Coordinator::LeftOutText) names the shapes DCLF does not draw by the same addresses.
 */
namespace ActorShapes
{
	/** @brief Main thread. */
	std::string Text();
}
