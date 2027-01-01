#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <array>
#include <cstdint>
#include <memory>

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
* @brief CS's driver of the world frame. Main::DrawFrame's calls of Main::RenderScene go to it: the world's (SE 35556 +0x2DC,
* AE 36555 +0x4C8), and the one that draws a freezing menu's background into kMENUBG (SE 35558 +0x78, AE 36555 +0x284). Neither
* Main::RenderScene (SE 35559, AE 36558) nor Main::RenderPlayerView (SE 35560, AE 36559) is entered.
*
* The driver does the game-side work of both functions in their order, runs CS's points through the call sites' hook chains
* (Util::VersionedRelocation::GetCallTarget), and makes the skeleton's clears before RenderWorld. It leaves out the render state bookkeeping that
* only fed the engine's own render functions.
*/
namespace RenderGraph::Engine::Native::Scene
{
	/** @brief What the driver's game half leaves for its render half, which reads this and not the game. Values only. */
	struct Prepared
	{
		bool valid = false;  // a world frame's game half ran
		// A routed update's SceneRenderer::FrameTicket. Null when both halves run at once.
		std::shared_ptr<const void> sceneTicket;
		bool firstPerson = false;
		bool firstPersonNode = false;  // with it: the first-person 3D is a node, which RenderDepth's first-person block asks for
		bool controlDriven = false;    // the movement controller's vfunc +0x78: the second argument of RenderDepth and RenderFirstPersonView
		bool menuMode = false;         // UI +0x160 above 0: the first argument of RenderWorld and RenderFirstPersonView
		// The clears before RenderWorld: (c, c, 0, 0) for the normals target, and kMAIN's colour.
		float normalsClear = 0.0f;
		std::int32_t normalsTarget = 4;  // WorldPass::NormalsTarget's rule
		std::array<float, 3> mainClear{};
		// 414573 and gEnableEOFImageSpace.
		bool endOfFrame = false;
		bool splatter = false;
		// The first-person camera's planes after the shift back, for the depth of field (415007 +0x160, +0x164).
		bool dofCamera = false;
		float dofNear = 0.0f;
		float dofFar = 0.0f;
		// For the masks: the scene's shadows (390933), a caster kept last frame (415035), and the sun's shadows off (415040), which picks
		// their clear.
		bool sceneShadows = false;
		std::int32_t keptCasters = 0;
		bool sunShadowsOff = false;
		// What the water blend tests: TAA's water history (ImageSpaceManager +0x1f0 +0x38), the water's height
		// (TESWaterSystem +0xc0) and the local map's passes (414746).
		bool taaWaterHistory = false;
		float waterHeight = 0.0f;
		bool localMapPasses = false;
		// What the shadow maps, masks and lens flares draw from. Null without DCLF.
		std::shared_ptr<const DCLF::Features::Shadows::Native::LightSet> shadowLights;
		// Taken after the queued lights and the casters. Null without Light Limit Fix.
		std::shared_ptr<const LightLimitFixLights> pointLights;
		// Without Light Limit Fix: DCLF's plain lights (SceneClient::capturePlainLights).
		std::shared_ptr<const void> plainLights;
		/**
		* @brief The first-person camera (415007) between the shift and the shift back. eye is Main::DrawWorld's (415027), the first-person
		* node's position, which trails the world camera by about one update's step while the player runs.
		*/
		struct FirstPersonCamera
		{
			bool valid = false;
			RE::NiTransform world{};
			RE::NiFrustum frustum{};
			std::array<float, 4> port{};  // left, right, top, bottom
			std::array<float, 3> eye{};
		} firstPersonCamera;
	};

	/** @brief Sends Main::DrawFrame's calls of Main::RenderScene to CS's driver. */
	void InstallHooks();

	/** @brief A routed update's game half, on the game thread in place of Main::DrawFrame's world call. Fatal without the player or the world camera. */
	Prepared PrepareRouted(RE::Main* a_main, const Snapshot::FrameSnapshot& a_snapshot);

	/** @brief A routed render's world: DCLF's render half, the water work, then the driver's. Render owner. */
	void RecordRouted(const Prepared& a_frame);

	/** @brief Whether this thread is in PrepareRouted. */
	bool InGameHalf();

	/** @brief Whether InstallHooks ran. */
	bool Owns();

	/** @brief Main::RenderPlayerView's first-person branch: the root is shown, with neither the main menu nor the free camera on. Main thread. */
	bool ShowsFirstPerson(RE::PlayerCharacter& a_player, const Snapshot::FrameSnapshot& a_snapshot);

	/** @brief The Prepared that the driver's render half records from. Render side only; invalid outside it. */
	const Prepared& Current();
}
