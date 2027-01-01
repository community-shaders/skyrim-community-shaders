#pragma once

#include "SceneRenderer/Gpu/TexcoordRecords.h"

#include <string>

namespace RE
{
	class BSShaderMaterial;
}

/** @brief Fills the texcoord records from the engine's materials: when DCLF takes or captures one, and when a float controller writes it. */
namespace SceneRenderer::TexcoordWrites
{
	/** @brief The records of the materials DCLF holds. Their readers use them directly. */
	TexcoordRecords& Records();

	/** @brief Any thread. Starts a_material's records with its buffers' values. Give them up (Release) before the material's reference. */
	void Hold(const RE::BSShaderMaterial* a_material);
	/** @brief Any thread. A held material was captured, perhaps because it was rewritten: records its buffers' values. */
	void Note(const RE::BSShaderMaterial* a_material);

	void SubscribeWriters();

	std::string Stats();
}
