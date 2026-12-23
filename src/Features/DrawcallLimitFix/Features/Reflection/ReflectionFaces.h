#pragma once

// The water reflection's faces: what the engine's water update says about them, and their draws. Included by the feature's sources,
// CS's water update and the cubemap fix.

#include "SceneRenderer/Api/Views.h"
#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>

namespace RE
{
	class NiCamera;
	class TESWaterReflections;
}

namespace RenderGraph::Engine::Native::WaterEffects
{
	struct Face;
}

namespace DCLF::Features::Reflection::ReflectionFaces
{
	/*
	 * The water reflection's cube map faces (AE 1.6.1170; skyrim-engine-notes.md, "Water reflections: the cube map").
	 * TESWaterReflections::Update (0x140520570) adds the cube camera's roots (FUN_1405275e0) and calls its face render, whose place CS
	 * takes: the water update records the faces in the game half (Native/WaterEffects.h) and the render half draws them (DrawRecorded).
	 */

	/** @brief Hooks the update and its LOD add-roots, which tell the roots an update's faces show. */
	void Install();
	/** @brief Checks the calls before any hook is written. Each hook calls on. */
	void Preflight();

	/**
	 * @brief Called with a face's camera when the face is drawn. Render thread.
	 */
	using FaceOriented = void (*)(const ShadowCameras::Camera& a_camera, std::uint32_t a_face);
	void SetFaceOriented(FaceOriented a_callback);

	/** @brief TESWaterReflections::Update of a reflection CS owns, which no hooked call runs. */
	void UpdateReflection(RE::TESWaterReflections* a_reflection);

	/**
	 * @brief The LOD roots a TESWaterReflections::Update adds to the cube camera, one bit each. The update adds LOD land, LOD objects
	 * and LOD trees by bReflectLODLand, bReflectLODObjects and bReflectLODTrees, and none for a reflection with flag bit 12 or a
	 * worldspace without LOD. The faces draw only these.
	 */
	enum LodRoots : std::uint32_t
	{
		kReflectLand = 1u << 0,
		kReflectObjects = 1u << 1,
		kReflectTrees = 1u << 2,
		kReflectAll = kReflectLand | kReflectObjects | kReflectTrees,
	};
	/** @brief The roots the running or last update added. The thread that runs the updates: the game thread. */
	std::uint32_t UpdateLodRoots();
	/** @brief The roots of the face being drawn (kReflectAll before the first). Render thread. */
	std::uint32_t FaceLodRoots();

	/** @brief The colour TESWaterReflections::Update clears its faces to: the sky's lower colour times the inverse frame buffer range, alpha 0. */
	std::array<float, 4> FaceClearColour();

	/** @brief The cube camera's LOD roots (BSCubeMapCamera +0x188), released after an update's last face as the face render does. */
	void ReleaseRoots(RE::NiCamera* a_camera);

	/** @brief DrawRecorded's faces, a bit each. One in neither mask was not drawn this time. */
	struct DrawnFaces
	{
		std::uint32_t drawn = 0;
		std::uint32_t refused = 0;  // CS never draws a face like it
	};

	/**
	 * @brief Draws the faces the game half recorded (Native/WaterEffects.h), each with its sky and LOD, or, without the sky (bReflectSky
	 * off), with its LOD on its clear colour. Render thread.
	 */
	DrawnFaces DrawRecorded(std::span<const ::RenderGraph::Engine::Native::WaterEffects::Face> a_faces);

	/** @brief The faces' report line since the last call. */
	std::string TakeReport();

	/**
	 * @brief The LOD roots DCLF can draw in the faces now.
	 * Values match Api::ViewRootBit.
	 */
	enum RootBits : std::uint32_t
	{
		kLodRoots = Api::ViewRootBit(Api::ViewRoot::LodLandAndObjects),
		kTreeRoot = Api::ViewRootBit(Api::ViewRoot::LodTrees),
	};
	using RootsOwned = std::uint32_t (*)();
	void SetRootsOwned(RootsOwned a_callback);
}
