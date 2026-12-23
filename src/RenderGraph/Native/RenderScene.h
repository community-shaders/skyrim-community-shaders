#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Native
{
	struct LightSet;
}
namespace Snapshot
{
	struct FrameSnapshot;
}
struct LightLimitFixLights;

/**
* @brief Native's world frame skeleton driven by CS.
*
* Main::DrawFrame's calls of Main::RenderScene go to CS's driver in native: the world's (SE 35556 +0x2DC, AE 36555 +0x4C8), and the one
* that draws a freezing menu's background into kMENUBG once (SE 35558 +0x78, AE 36555 +0x284). Neither
* Main::RenderScene (SE 35559, AE 36558) nor Main::RenderPlayerView (SE 35560, AE 36559) is entered. The driver runs, in their order:
*
* - the game-side work they do: the reflections' camera the game reads, the main list process's camera and frustum and
*   the queued lights (ShadowSceneNode::ProcessAllQueuedLights, which reads that process), the first-person root's hidden bit around
*   them, the first-person root shift and its camera (AE 107123 / 107124, which DCLF's first-person camera reads), the sky colours the
*   lighting shader and the SAO and snow helpers keep, and Main::Draw's tail (AE 107143: the sun's query flag and the engine's per-frame
*   releases);
* - CS's points, through the call sites' hook chains (EngineZones::CallTarget): DCLF's frame start, the shadow casters,
*   the shadow maps, the depth pass, the masks, the precipitation, RenderWorld, the first-person view, the post chain and the screen
*   splatter. None of them enters the engine's function;
* - the skeleton's clears before RenderWorld (the normals target and kMAIN), through CS's skeleton.
*
* Not made: the render state bookkeeping that only fed the engine's own render functions (SetCameraData and the camera cache, except
* guest's one call for other plugins' D3D11 draws, the clear colours, the target binds, the dirty bits, the first-person accumulator's
* and BSShaderManager::State's eye, the list processes' resets, the scene list and clear jobs, the map menu flag, the refraction group's
* count and clears). Plain D3D11 installs nothing.
*/
namespace RenderGraph::Engine::Native::Scene
{
	/**
	* @brief What the driver's game half leaves for its render half: the branches, the values the
	* points read of the game, the shadow light set, and the first-person camera as the shift placed it. Values only, apart from the SAO
	* helper, which only goes back to the engine's RenderSaoCs. The game half runs first, on the game thread; the render half reads this, not the game.
	*/
	struct Prepared
	{
		bool valid = false;          // a world frame's game half ran
		RE::NiCamera* camera = nullptr;  // the world camera, only for the engine's RenderSaoCs
		// A routed update's DCLF frame ticket (a SceneRenderer::FrameTicket): its render renders it. Null when both halves run at once.
		std::shared_ptr<const void> sceneTicket;
		bool firstPerson = false;    // the first-person view is drawn
		bool firstPersonNode = false;  // with it: the first-person 3D is a node, which RenderDepth's first-person block asks for
		bool controlDriven = false;  // the movement controller's vfunc +0x78: RenderDepth's and RenderFirstPersonView's second argument
		bool menuMode = false;       // UI +0x160 above 0: RenderWorld's and RenderFirstPersonView's first argument
		// The clears before RenderWorld: the normals target's (c, c, 0, 0) and kMAIN's colour.
		float normalsClear = 0.0f;
		std::int32_t normalsTarget = 4;  // the normals target this frame (WorldPass::NormalsTarget's rule)
		std::array<float, 3> mainClear{};
		// The end-of-frame ImageSpace runs (414573 and gEnableEOFImageSpace); the compute SAO's helper and flag; the screen splatter.
		bool endOfFrame = false;
		void* saoHelper = nullptr;
		bool saoCompute = false;
		bool splatter = false;
		// The first-person camera's near and far after the shift back, which the depth of field takes (415007 +0x160, +0x164).
		bool dofCamera = false;
		float dofNear = 0.0f;
		float dofFar = 0.0f;
		// The masks: the scene's shadows (390933), a caster kept last frame (415035), and the sun's shadows off (415040), which picks
		// the masks' clear.
		bool sceneShadows = false;
		std::int32_t keptCasters = 0;
		bool sunShadowsOff = false;
		// RenderWorld: its post-resolve flag 1 (391110), and what the water blend tests: TAA's water history (ImageSpaceManager +0x1f0
		// +0x38), the water's height (TESWaterSystem +0xc0) and the local map's passes (414746).
		bool postResolveFlag = false;
		bool taaWaterHistory = false;
		float waterHeight = 0.0f;
		bool localMapPasses = false;
		// The shadow casters' light set: what the shadow maps, masks and lens flares draw from. Null without DCLF.
		std::shared_ptr<const DCLF::Features::Shadows::Native::LightSet> shadowLights;
		// Light Limit Fix's scene lights, taken after the queued lights and the casters. Null without Light Limit Fix.
		std::shared_ptr<const LightLimitFixLights> pointLights;
		// Without Light Limit Fix: DCLF's plain lights, taken at the same place (SceneClient::capturePlainLights).
		std::shared_ptr<const void> plainLights;
		/**
		* @brief The first-person camera (415007) between the shift and the shift back, and Main::DrawWorld's eye (415027): the first-person
		* node's position, where the engine puts the first-person view. It is not the world camera's position: while the player runs it
		* trails it by about one update's step.
		*/
		struct FirstPersonCamera
		{
			bool valid = false;
			RE::NiTransform world{};
			RE::NiFrustum frustum{};
			std::array<float, 4> port{};  // NiRect<float>: left, right, top, bottom
			std::array<float, 3> eye{};
		} firstPersonCamera;
	};

	/** @brief Native only: Main::DrawFrame's calls of Main::RenderScene go to CS's driver. */
	void InstallHooks();

	/**
	* @brief A routed update's game half (Native/RenderThread.h), on the game thread in place of Main::DrawFrame's world call: the driver's
	* game half, with DCLF's frame start making its ticket only. Fatal without the player or the world camera.
	*/
	Prepared PrepareRouted(RE::Main* a_main, const Snapshot::FrameSnapshot& a_snapshot);

	/** @brief A routed render's world: DCLF's render half from the ticket, the water work, then the driver's render half. Render owner. */
	void RecordRouted(const Prepared& a_frame);

	/** @brief Whether this thread runs a routed update's game half (PrepareRouted). */
	bool InGameHalf();

	/** @brief Whether native's world frames run CS's driver in place of Main::RenderScene. */
	bool Owns();

	/**
	* @brief The game half's values the render half records from: the Prepared handed to the driver's render half, while it records.
	* Render side only; invalid outside a native world frame's render half (the game half never sees its own values here).
	*/
	const Prepared& Current();
}
