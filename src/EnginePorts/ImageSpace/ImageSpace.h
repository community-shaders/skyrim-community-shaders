#pragma once

#include "Compat/LocalMapLook.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

/**
* @brief The engine's ImageSpace draws on the render graph. The *Steps.cpp files declare a pass for each effect. For the world, the Native*.cpp files
* compute the effects' constants from the snapshot and stage the passes; a new world effect goes this way. Menus still call the engine's effect
* functions, which Hooks.cpp catches. A draw with no pass is an error.
*/
struct ID3D11ShaderResourceView;

namespace GraphResources
{
	class Resource;
}

namespace rhi
{
	enum class Format : std::uint32_t;
}

namespace RenderGraph::Engine
{
	struct TonemapTargets;
}

namespace RenderGraph::Engine::Native::WaterEffects
{
	struct Work;
	struct Simulation;
}

namespace RenderGraph::Engine::ImageSpace
{
	struct GameInputs;
	struct WorldSettings;

	/** @brief The adopted snapshot's ImageSpace inputs. Null before the first snapshot. Render owner. */
	const GameInputs* SnapshotInputs();

	/** @brief The adopted snapshot's settings for the RenderWorld scopes. Null before the first snapshot. Render owner. */
	const WorldSettings* SnapshotWorld();

	/** @brief Whether RenderSSAO's second call changes kMAIN. If not, neither it nor the copy it reads is drawn. Render owner. */
	bool WorldCompositeDraws(const WorldSettings& a_world);

	/** @brief Whether SAO is on and the adopted revision has its textures and steps. Render owner. */
	bool SaoDraws(const WorldSettings& a_world);

	/** @brief Whether a save asked for a screenshot that is not copied yet. Render owner. */
	bool SaveScreenshotDue();

	/**
	* @brief Whether this render frame applies a TAA history reset the game asked for: the first world render after the snapshot's count moves.
	* Render owner.
	*/
	bool TaaResetDue();

	/** @brief A failure is fatal. */
	void Install();

	/** @brief Once the graph is up. */
	void Setup();

	/** @brief The start of the world chain's end-of-frame effects, with their target, and their end. Render owner. */
	void OnEndOfFrame(bool a_begin, std::int32_t a_final = -1);

	/** @brief The start of an ImageSpace override's data: the HDR, cinematic, tint and depth of field values. */
	using MenuOverride = std::array<float, 20>;

	/**
	* @brief The ImageSpace override (manager +0xB0) the game has set now, or none, for a menu scene's render. On the thread that runs the game or a
	* loading screen, never the render thread. No menu frees the data when it closes, but it sets the pointer back, so read this once for each
	* render.
	*/
	std::optional<MenuOverride> ReadMenuOverride();

	/**
	* @brief A menu scene's HDR effect from a_source into a_final, for a light scheme with an ImageSpace override (UI3DSceneManager::Render's
	* RenderEndOfFrameEffects, AE 52727). False without ImageSpace or the frame's inputs. Render owner, inside the UI stage.
	*/
	bool MenuSceneHdr(std::int32_t a_source, std::int32_t a_final, const MenuOverride& a_override);

	/**
	* @brief A menu scene's copy from a_source into a_final, for a light scheme without an ImageSpace override, and the movies after the scene
	* draw into a_final. The engine resolves its TAA into a_final at this place. With TAA off it keeps a_source bound, and UI::DrawInterface
	* copies it after the last movie, but the UI stage has the copy before the movies that follow the scene. Render owner, inside the UI stage.
	*/
	void MenuSceneCopy(std::int32_t a_source, std::int32_t a_final);

	struct LocalMapForm
	{
		std::array<float, 2> texel{};  // 1 / the local map's size
		// The fog of war is in the scene's alpha. Without it the whole map shows.
		bool fogOfWar = true;
		Compat::LocalMapLook look{};
	};
	/** @brief ISLocalMap from kLOCAL_MAP_SWAP into kLOCAL_MAP. False when not staged. Render owner. */
	bool LocalMapEffect(const LocalMapForm& a_form);
	/**
	* @brief Install time. a_take is asked at each RenderEffect of ISLocalMap, on the calling thread. If it returns true, that map is drawn another
	* way and nothing is drawn here.
	*/
	void SetForeignLocalMap(bool (*a_take)(const void* a_caller));
	/** @brief Game thread, in a capture. How the local map is drawn now, which depends on the map mod. */
	Compat::LocalMapLook ReadLocalMapLook();
	/** @brief From the frame's snapshot. Render owner. */
	Compat::LocalMapLook MapMenuLook();

	/** @brief The world post chain in the engine's order. Render owner. */
	void WorldPostProcess(std::uint32_t a_target);

	/**
	* @brief Main::RenderWorld's ImageSpace calls (SE 100424, AE 107142): RenderSSAO, the copy of kMAIN into kSNOW_SWAP and RenderSSAO's composite.
	* Render owner.
	*/
	void RenderWorldImageSpace();

	/** @brief The reflections pass (SE 100428, AE 107146). Render owner. */
	void NativeReflections();

	/** @brief The water blend (SE 100550, AE 107285). Render owner. */
	void NativeWaterBlend();

	/** @brief PerGeometry (b2) as the engine's SetupGeometry writes it, and which rows it writes. */
	struct StepRows
	{
		std::array<std::byte, 1024> bytes{};
		std::uint32_t size = 0;                  // 0: no PerGeometry
		std::array<std::uint8_t, 64> offsets{};  // each written row's offset in floats
		std::uint32_t count = 0;

		std::span<const std::byte> Bytes() const { return { bytes.data(), size }; }
	};

	/** @brief A face tint bake's ISAlphaBlend pixel rows from its job's ImageSpaceShaderParam. Returns why not, or null. Game thread, in a capture. */
	const char* BuildTintRows(const void* a_param, StepRows& a_out);

	/**
	* @brief Stages one face tint bake (ISAlphaBlend into kPLAYER_FACEGEN_TINT) from its sixteen mask views (null reads the null texture) and rows.
	* False when the build has no pass for it yet or a mask is still loading: the caller tries again the next frame. a_submitted runs once the
	* bake is on its way to the GPU, and never for one whose stage is dropped. Render owner, inside the pre-depth stage.
	*/
	bool StageFaceTint(const std::array<ID3D11ShaderResourceView*, 16>& a_masks, const StepRows& a_rows, std::function<void()> a_submitted);

	/**
	* @brief Stages the water work the game side planned: a_simulation's waiting steps, then a_work's mask. What the frame's build
	* has no room for goes on waiting. Render owner.
	*/
	void StageNativeWater(const Native::WaterEffects::Work& a_work, Native::WaterEffects::Simulation& a_simulation);

	/** @brief Called between OnEndOfFrame's begin and end. Render owner. */
	void WorldEndOfFrame(std::int32_t a_source, std::int32_t a_final);

	/** @brief At Renderer::Begin, after the frame's schedule was chosen. Render owner. */
	void OnFrameBegin();

	/** @brief The engine targets' sizes changed. One revision then carries the new targets and the steps built for them. Render owner. */
	void OnTargetsResized();

	/**
	* @brief The adapted luminance written last, one of AdaptedLuminanceIds, or empty before the first. A reader before the post chain gets the last
	* frame's. Render owner.
	*/
	std::string_view AdaptedLuminanceId();

	/** @brief For a reader to declare. */
	std::span<const std::string_view> AdaptedLuminanceIds();

	/** @brief For a client that writes the pair in place of the HDR effect. */
	struct AdaptedLuminancePair
	{
		std::array<const GraphResources::Resource*, 2> twins{};  // by parity, nulls when CS does not own the pair
		rhi::Format format{};                                    // fixed for the session
	};

	/** @brief Render owner. */
	AdaptedLuminancePair AdaptedLuminanceTargets();

	/** @brief A client writes the pair this frame, so AdaptedLuminanceId names it. Render owner. */
	void NoteAdaptedLuminanceWritten();

	/** @brief kMAIN and the final target while CS's steps draw the world chain (SceneInMain). False elsewhere. Render owner. */
	bool ChainSceneTargets(TonemapTargets& a_out);

	/**
	* @brief A display-sized transient in kMAIN's format, where a Post Processing chain that ends with Composite leaves its result for the tonemap.
	* Null without Post Processing.
	*/
	const GraphResources::Resource* PostedScene();

	/** @brief False for a menu's tonemap. Render owner. */
	bool TonemapReadsPosted();

	/**
	* @brief Whether CS's steps draw the world chain's effects now. The scene the tonemap reads is then in kMAIN, whatever target the engine names.
	* Render owner.
	*/
	bool SceneInMain();
}
