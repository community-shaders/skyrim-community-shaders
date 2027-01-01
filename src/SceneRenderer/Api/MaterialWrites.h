#pragma once

// Calls a feature's engine hooks make after the engine writes a material or a property's shading in place, so Core's records follow.

namespace RE
{
	class BSShaderMaterial;
	class BSShaderProperty;
}

namespace SceneRenderer::Api
{
	/** @brief Any thread, lock-free. Null is ignored. */
	void NoteMaterialWritten(const RE::BSShaderMaterial* a_material);
	/** @brief Any thread, lock-free. Never null. */
	void NotePropertyShading(const RE::BSShaderProperty* a_property);

	/**
	 * @brief Main thread, around a plugin's update that gives effect properties a material and keeps storing into it on later runs with no
	 * engine call. Those properties are compared after each run and taken again when they moved, until nothing else holds them.
	 */
	void BeginRepeatedWriter();
	void EndRepeatedWriter();
}
