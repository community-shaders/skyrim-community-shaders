#pragma once

#include "EngineFix.h"

struct WaterReflectionCubemapFix : EngineFix
{
	std::string GetName() override { return "Water Reflection Cubemap Fix"; }

	void Install() override;

	/** @brief Whether the cell or worldspace changed since the last call. False while the fix is not installed. Game side in native. */
	static bool SceneChanged();

	/** @brief Clears the reflection cube's faces. Render side. */
	static void ClearCubemap();

	/** @brief Updates CS's exterior reflection on a sky-lit exterior frame. Call it only when no water reflection rendered a face that frame. */
	static void RenderExteriorCubemap(bool a_mapOpen);

private:
	static inline bool installed = false;

	/** @brief CS's own dynamic reflection, built like an exterior water's; it lives for the session. */
	static inline RE::TESWaterReflections* exteriorReflections = nullptr;
	/** @brief Whether this fix hooks the face render: without the graph, or with CS_DCLF=0. */
	static inline bool faceHook = false;
	/** @brief Frame in which a reflection cubemap face last rendered, with faceHook. */
	static inline uint lastCubemapFrame = UINT32_MAX;

	struct Main_RenderWaterEffects
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSWaterShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSCubeMapCamera_RenderCubemap
	{
		static void thunk(RE::NiAVObject* camera, int faces, bool a3, bool a4, bool a5);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
