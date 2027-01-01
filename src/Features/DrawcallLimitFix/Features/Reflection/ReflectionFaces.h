#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <span>

namespace RE
{
	class NiCamera;
}

namespace RenderGraph::Engine::Native::WaterEffects
{
	struct Face;
}

namespace DCLF::Features::Reflection::ReflectionFaces
{
	/*
	 * The water reflection's cube map faces (addresses are AE 1.6.1170's). TESWaterReflections::Update (AE 32160) adds the cube camera's roots
	 * and calls its face render, whose place CS takes: the water update records the faces in the game half and DrawRecorded draws them.
	 */

	void Install();
	/** @brief Before any hook is written. */
	void Preflight();

	/**
	 * @brief Updates the reflection cube on a sky-lit exterior frame: Dynamic Cubemaps and IBL read it every frame, but the engine renders it only
	 * for water with a dynamic cubemap. Game side, when no water reflection rendered a face that frame.
	 */
	void UpdateExterior(bool a_mapOpen);

	/** @brief The roots an update adds, by bReflectLODLand, bReflectLODObjects and bReflectLODTrees. None with flag bit 12 or without LOD. */
	enum LodRoots : std::uint32_t
	{
		kReflectLand = 1u << 0,
		kReflectObjects = 1u << 1,
		kReflectTrees = 1u << 2,
		kReflectAll = kReflectLand | kReflectObjects | kReflectTrees,
	};
	/** @brief The running or last update's. Game thread. */
	std::uint32_t UpdateLodRoots();

	/** @brief The sky's lower colour times the inverse frame buffer range, alpha 0, as TESWaterReflections::Update clears. */
	std::array<float, 4> FaceClearColour();

	/** @brief The cube camera's (BSCubeMapCamera +0x188), after an update's last face as the engine's face render does. */
	void ReleaseRoots(RE::NiCamera* a_camera);

	/** @brief A bit per face. One in neither mask was not drawn this time. */
	struct DrawnFaces
	{
		std::uint32_t drawn = 0;
		std::uint32_t refused = 0;  // CS never draws a face like it
	};

	/** @brief Draws each face with its sky and LOD, or with its LOD on the clear colour while bReflectSky is off. Render thread. */
	DrawnFaces DrawRecorded(std::span<const ::RenderGraph::Engine::Native::WaterEffects::Face> a_faces);
}
