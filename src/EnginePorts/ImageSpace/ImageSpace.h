#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

/**
* @brief The engine's ImageSpace draws on the render graph, in graph mode (Engine::GraphMode).
*
* Each engine effect step is a CS pass held by a CS stage (WorldSteps.cpp, ChainSteps.cpp, StartSteps.cpp, MenuSteps.cpp), which
* draws through its run gate with CS's HLSL for the effect. A step's constants come from one of two places (StepSource.h): the
* engine picks the effects, binds targets and writes constants, its draw or dispatch is withheld and the constants capture holds the
* bytes; or a native step computes the rows from the game's values with no engine draw (NativeSteps, NativePost). A draw with no pass
* is a mismatch. Effects whose vertex shader writes no SV_Position are taken with no pass.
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

	/**
	* @brief The adopted snapshot's ImageSpace inputs, which CS's post chain draws from, so the frame's description
	* at Begin reads the same values. Null before the first snapshot. Render owner.
	*/
	const GameInputs* SnapshotInputs();

	/**
	* @brief Native mode: the adopted snapshot's world settings (the RenderWorld scopes' INI values, switches and portal fog), which
	* the native scopes draw from, so the frame's description at Begin reads the same values. Null as SnapshotInputs. Render owner.
	*/
	const WorldSettings* SnapshotWorld();

	/**
	* @brief Whether RenderSSAO's second call changes kMAIN in this frame. If not, neither it nor the copy it reads is drawn.
	* The frame's description at Begin and the native scope both ask here. Render owner.
	*/
	bool WorldCompositeDraws(const WorldSettings& a_world);

	/**
	* @brief Whether the frame draws the SAO: it is on, and the adopted revision has its textures and steps. Until then a frame is
	* drawn without it. Render owner.
	*/
	bool SaoDraws(const WorldSettings& a_world);

	/**
	* @brief Whether a save's screenshot is due: the snapshot's save screenshot count is ahead of the last submitted copy, or the
	* copy's target was replaced since. False before the first snapshot. Render owner.
	*/
	bool SaveScreenshotDue();

	/**
	* @brief Whether this render frame applies a TAA history reset the game asked for (the loading menu's flag, taken in
	* the snapshot capture). True for one render, the first world render after the snapshot's count moves.
	* Render owner.
	*/
	bool TaaResetDue();

	/** @brief Published at Setup so the water draws read the texture the flow copies write. Not published without the flow copy port. */
	inline constexpr std::string_view kFlowMapId = "cs.d3d11.engine.flow-map";

	/** @brief Whether a_source is the flow map CS made at setup. It lives as long as the process, so the slot may take another. */
	bool IsSetupFlowMap(const RE::NiSourceTexture* a_source);

	/** @brief Call with the other engine hooks. Installs nothing unless requested. */
	void Install();

	/** @brief State::Setup, once the graph is up. */
	void Setup();

	/** @brief The world chain's RenderEndOfFrameEffects. True at entry with its arguments, false at return. Render owner. */
	void OnEndOfFrame(bool a_begin, std::int32_t a_source, std::int32_t a_final);

	/**
	* @brief Native: a menu scene's HDR effect from a_source into a_final, as UI3DSceneManager::Render's RenderEndOfFrameEffects draws it
	* for a light scheme with an ImageSpace override (manager +0xB0): the menu composite's HDR steps with CS's rows from the override's
	* data, and no engine call. False without an override or with CS's ImageSpace off. Render owner, inside the UI stage.
	*/
	bool MenuSceneHdr(std::int32_t a_source, std::int32_t a_final);
	/** @brief Native: the local map's ISLocalMap from kLOCAL_MAP_SWAP into kLOCAL_MAP with param row 0 = (a_texelX, a_texelY). False when not staged. */
	bool LocalMapEffect(float a_texelX, float a_texelY);

	/**
	* @brief The world post chain (Frame::PostChain::RunWorld): volumetric lighting, the snapshot's B fields, then CS's steps in the
	* engine's order. Render owner.
	*/
	void WorldPostProcess(std::uint32_t a_target);

	/**
	* @brief Native: Main::RenderWorld's ImageSpace calls in its order (SE 100424, AE 107142): RenderSSAO, the copy of kMAIN
	* into kSNOW_SWAP, then RenderSSAO's composite. CS's native RenderWorld calls it. Render owner.
	*/
	void RenderWorldImageSpace();

	/**
	* @brief Native: the pre-resolve's reflections pass (SE 100428, AE 107146) in native's RenderWorld, CS's steps with no engine call.
	* Nothing is drawn while CS cannot stage the world steps. Render owner.
	*/
	void NativeReflections();

	/** @brief Native: the post-resolve's water blend (SE 100550, AE 107285) in native's RenderWorld, as NativeReflections. Render owner. */
	void NativeWaterBlend();

	/** @brief A face tint bake's ISAlphaBlend pixel rows (PS b2), as the generic SetupGeometry would write them from its param. */
	struct TintRows
	{
		std::array<std::byte, 1024> bytes{};
		std::uint32_t size = 0;
		std::array<std::uint8_t, 64> offsets{};
		std::uint32_t count = 0;
	};

	/**
	* @brief Native, game thread (the capture): a_out from a face tint job's ImageSpaceShaderParam. Returns why it cannot, or null.
	* Reads the engine's ISAlphaBlend shader object for its row table.
	*/
	const char* BuildTintRows(const void* a_param, TintRows& a_out);

	/**
	* @brief Native: stages one face tint bake as the face tint step (ISAlphaBlend into kPLAYER_FACEGEN_TINT), from the bake's sixteen
	* mask views (null reads the null texture) and rows, with no engine call. False when the frame holds no build with the step yet,
	* or a mask is still loading: nothing is staged, and the caller stages it again the next frame. Render owner, inside the pre-depth stage.
	*/
	bool StageFaceTint(const std::array<ID3D11ShaderResourceView*, 16>& a_masks, const TintRows& a_rows);

	/**
	* @brief Native: the water work the game side planned (Native/WaterEffects.h) as start steps with CS's rows: a_simulation's waiting
	* displacement steps in order, then a_work's flow copies and mask. The displacement steps the frame's build has no room or no pass
	* for go on waiting; a_work draws nothing while CS cannot stage the start steps. Render owner.
	*/
	void StageNativeWater(const Native::WaterEffects::Work& a_work, Native::WaterEffects::Simulation& a_simulation);

	/**
	* @brief The world chain's end-of-frame effects from a_source into a_final, between OnEndOfFrame's begin and end. Render owner.
	*/
	void WorldEndOfFrame(std::int32_t a_source, std::int32_t a_final);

	/** @brief Renderer::Begin, after the frame's schedule was chosen. Render owner. */
	void OnFrameBegin();

	/**
	* @brief The engine target set's sizes changed (a native resize or a later set). Raises the ImageSpace shape with them, since its SAO
	* level count and luminance chain follow the screen: one revision then carries the new targets and the steps built for them. Render
	* owner.
	*/
	void OnTargetsResized();

	/**
	* @brief The published id of the CS target that replaces the engine's adapted luminance target behind a_view.
	* Empty when CS does not own the pair. DCLF's character light reads through it. Render owner.
	*/
	std::string_view AdaptedLuminanceOf(const ID3D11ShaderResourceView* a_view);

	std::span<const std::string_view> AdaptedLuminanceIds();

	/** @brief CS's adapted luminance pair (AdaptedLuminanceIds), for a client that writes it in place of the HDR effect. */
	struct AdaptedLuminancePair
	{
		std::array<const GraphResources::Resource*, 2> twins{};  // by parity, nulls when CS does not own the pair
		rhi::Format format{};                                     // fixed for the session
		std::int32_t engineTarget = -1;                           // the engine target this frame's parity stands in for, or -1
	};

	/** @brief Effects11's graph chain writes its adaptation into both parities, as EffectManager publishes it on D3D11. Render owner. */
	AdaptedLuminancePair AdaptedLuminanceTargets();

	/** @brief Native mode, world chain HDR effect only: kMAIN before the tonemap and the final target after. False elsewhere. Render owner. */
	bool ChainTonemapTargets(TonemapTargets& a_out);

	/**
	* @brief The world chain's tonemap targets while CS's steps draw it (SceneInMain): kMAIN, and the final target the chain's tonemap
	* step writes, which its later steps (TAA, the LDR slots, the upsample) read. False elsewhere. Render owner.
	*/
	bool ChainSceneTargets(TonemapTargets& a_out);

	/**
	* @brief Whether CS's steps draw the world chain's ImageSpace effects now, inside its RenderEndOfFrameEffects.
	* Then the scene the HDR tonemap reads is in kMAIN, whatever target the engine names. CS's refraction step copies back into kMAIN,
	* where the engine's refraction wrote kMAIN_COPY. Render owner.
	*/
	bool SceneInMain();
}
