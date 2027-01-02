#pragma once

#include "RenderGraph/Frame/StagedUndo.h"
#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace RE
{
	class Main;
	class NiCamera;
	class TESWaterSystem;
}

/**
* @brief CS's side of Main::SetupSunAndSky and Main::RenderWaterEffects, without the engine's draws.
*
* - Main::SetupSunAndSky (SE 35562, AE 36561) is CPU work, so the capture runs it before it reads the main camera.
* - Main::RenderWaterEffects (SE 35561, AE 36560): the capture runs its game half, which records its draws instead of making them (reflection
*   faces, displacement steps, the underwater mask). Water counts as visible within the snapshot camera's far distance
*   in any direction (WaterVisible).
* - The render side draws each queued item once, up to the snapshot it adopted, so a skipped snapshot's work comes with the next. Only the
*   underwater mask is drawn again for a repeated snapshot, since the post chain clears it after its use.
*/
namespace RenderGraph::Engine::Native::WaterEffects
{
	/** @brief One cube face TESWaterReflections::Update asked for, with the cube camera as it placed it. */
	struct Face
	{
		std::uint32_t face = 0;
		RE::NiPoint3 translate{};
		float scale = 1.0f;
		RE::NiFrustum frustum{};
		std::array<float, 4> port{};   // left, right, top, bottom
		bool plain = false;            // mode 0: no silhouettes, with the sky
		bool noSky = false;            // mode 0x19: no silhouettes and no sky (bReflectSky off)
		std::uint32_t lodRoots = 0;    // that the update added (ReflectionFaces::LodRoots)
		std::array<float, 4> clear{};  // ReflectionFaces::FaceClearColour
	};

	/** @brief One step of the displacement simulation, with the rows of its effect's param. */
	struct DisplacementStep
	{
		enum class Kind : std::uint8_t
		{
			TexOffset,  // ISWaterDisplacementTexOffset
			Ripple,     // ISWaterDisplacementWadingRipple: two vertex rows for the ripple's placement
			Heightmap,  // ISWaterWadingHeightmap
		};
		Kind kind = Kind::TexOffset;
		std::uint32_t count = 0;                     // pixel ids for the quads, vertex rows for a ripple
		std::array<std::array<float, 4>, 16> ids{};  // the param's float4 per id, in id order
	};

	/** @brief TESWaterSystem::RenderDisplacement's draws. Each moves the simulation on, so none may be lost or run twice. */
	struct Displacement
	{
		bool clear = false;                    // the simulation restarted: kWATER_DISPLACEMENT is cleared to 0.5 first
		const void* rippleGeometry = nullptr;  // the effect's quad (+0x90), held for the process's life
		std::vector<DisplacementStep> steps;

		/** @brief A restart makes the draws before it pointless. */
		void Append(Displacement&& a_newer);
	};

	/**
	* @brief The displacement simulation as the render side has drawn it. Only that side knows which texture of the pair (kWATER_DISPLACEMENT
	* and its SWAP) is the newest, since the game half plans steps for updates not drawn yet. Render owner.
	*/
	struct Simulation
	{
		struct Staged
		{
			Displacement taken;       // no longer in waiting
			std::int32_t newest = 8;  // from before
		};

		Displacement waiting;
		std::int32_t newest = 8;
		Frame::StagedUndo<Staged> staged;

		/** @brief Before a frame's steps are staged: those of a stage that was dropped wait again, ahead of the newer ones. */
		void TakeBackLost();
	};

	/**
	* @brief The mask TESWaterSystem::RenderUnderwaterMask (SE 31417, AE 32225) asks for while the camera's near plane crosses the water: the
	* quad that SE 100555 / AE 107290 builds. The renderer's reference is often the last, so it goes to the engine release lane (HoldQuad).
	*/
	struct UnderwaterMask
	{
		std::shared_ptr<RE::NiAVObject> quad;  // holder: WaterEffects.MaskQuads
	};

	/** @brief What one game update asks the render side to draw. */
	struct Work
	{
		std::uint64_t snapshot = 0;
		std::vector<Face> faces;
		Displacement displacement;
		std::optional<UnderwaterMask> mask;
		bool clearCube = false;  // the scene changed
	};

	/** @brief At load. */
	void InstallHooks();

	/** @brief Whether InstallHooks ran. Any thread. */
	bool Owns();

	/** @brief Game thread. Runs inside the capture before the main camera is captured, and before the game half of a menu's frozen background. */
	void SetupSunAndSky();

	/** @brief What Main::Draw's call of it returns. */
	std::uint64_t SunAndSkyResult();

	/** @brief Game thread, inside the capture, after the core block: RenderWaterEffects' game half. */
	void Capture(const Snapshot::FrameSnapshot& a_snapshot);

	/** @brief Render owner, at CS's frame start point: draws the queued water work up to the adopted snapshot, in order. */
	void Render();

	/** @brief Clears the reflection cube's faces. Render side. */
	void ClearReflectionCube();

	/** @brief The displacement pair's newest texture as drawn so far. Render thread and its recorders. */
	std::int32_t DisplacementTarget();

	/** @brief For the snapshot log: updates, faces and steps since the last line. */
	std::string TakeStatsLine();
}
