#pragma once

// The water reflection's engine hooks. Render thread. Included by the feature's sources, native water and the cubemap fix.

#include "Features/DrawcallLimitFix/Api/Views.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"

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
	 * TESWaterReflections::Update (0x140520570) adds the cube camera's roots (FUN_1405275e0) and renders its faces through
	 * BSCubeMapCamera vfunc 0x35. Each face clears its targets, orients the camera (FUN_1414ed500), culls into the accumulator
	 * (+0x1A0) and renders it.
	 */

	/** @brief Hooks the update, the LOD add-roots and the face render. What is drawn inside them is decided per frame. */
	void Install();
	/**
	 * @brief Checks the calls before any hook is written. The LOD add-roots are replaced, not chained, so each must be the
	 * engine's own.
	 */
	void Preflight();

	/** @brief Whether a face render is running, and its face mask. Render thread. */
	bool InFace();
	std::uint32_t FaceMask();
	/** @brief Whether the face render's mode is plain (0). PassCapture withholds only then. */
	bool Plain();

	/**
	 * @brief Called with a face's camera before anything is drawn into it: the engine's once it oriented the camera to the face, or
	 * the one computed for a face drawn without the engine. Render thread.
	 */
	using FaceOriented = void (*)(const ShadowCameras::Camera& a_camera, std::uint32_t a_face);
	void SetFaceOriented(FaceOriented a_callback);

	/** @brief Whether Install wrote the hooks. Any thread after DCLF's install. */
	bool Installed();
	/** @brief Face render calls (BSCubeMapCamera vfunc 0x35) since load. Guest only, native records its faces. Render thread. */
	std::uint64_t FacesRendered();
	/** @brief TESWaterReflections::Update of a reflection CS owns, with the roots DCLF draws left out as at the water's call. */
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
	/** @brief The roots the running or last update added. The thread that runs the updates: the render thread in guest, the game thread in native. */
	std::uint32_t UpdateLodRoots();
	/** @brief The roots of the face being drawn (kReflectAll before the first). Render thread. */
	std::uint32_t FaceLodRoots();

	/** @brief The colour TESWaterReflections::Update clears its faces to: the sky's lower colour times the inverse frame buffer range, alpha 0. */
	std::array<float, 4> FaceClearColour();

	/** @brief The cube camera's LOD roots (BSCubeMapCamera +0x188), released after an update's last face as the face render does. */
	void ReleaseRoots(RE::NiCamera* a_camera);

	/**
	* @brief Native: draws the faces the game side recorded (Native/WaterEffects.h), one face each, as faces drawn without the engine's face
	* render: a plain face's sky and LOD, or a face without the sky (bReflectSky off) cleared to its clear colour with its LOD. A face DCLF
	* cannot draw is not drawn: native never runs the engine's face render. Returns the faces drawn. Render thread.
	*/
	std::uint32_t DrawRecorded(std::span<const ::RenderGraph::Engine::Native::WaterEffects::Face> a_faces);

	/** @brief The faces' report line since the last call: native faces and the faces left to the engine. */
	std::string TakeReport();

	/**
	 * @brief The cube camera's LOD roots DCLF draws in this update's faces. Their add-root calls are skipped, the sky's stays.
	 * Values match Api::ViewRootBit.
	 */
	enum RootBits : std::uint32_t
	{
		kLodRoots = Api::ViewRootBit(Api::ViewRoot::LodLandAndObjects),
		kTreeRoot = Api::ViewRootBit(Api::ViewRoot::LodTrees),
	};
	using RootsOwned = std::uint32_t (*)(bool a_plain);
	void SetRootsOwned(RootsOwned a_callback);
	/** @brief Updates since the last call, and those whose LOD and tree roots were not added. */
	struct RootStats
	{
		std::uint32_t updates = 0, lodSkipped = 0, treeSkipped = 0;
	};
	RootStats TakeRootStats();
}
