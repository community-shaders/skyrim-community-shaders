#pragma once

#include "RenderGraph/Frame/FrameDescription.h"

#include <array>
#include <cstdint>

namespace RenderGraph::Frame
{
	class OneShot;
}

/**
 * @brief CS's world post chain, in place of ImageSpaceManager::RenderWorldPostProcess (SE 100430, AE 107148) with its
 * RenderPreTonemapComposites (99024 / 105675) and RenderEndOfFrameEffects (99023 / 105674). Render owner.
 */
namespace RenderGraph::Engine::PostChain
{
	/** @brief Which of the world post chain's effects are on this frame (Read). */
	struct PostFields
	{
		bool read = false;
		bool ldr = false;        // usesLDR (+0x210): slots 3 to 7 run after the tonemap
		std::uint8_t slots = 0;  // a bit per active end-of-frame slot 0 to 7
		bool hdr = false;        // else a copy takes its place
		bool effects11 = false;  // Effects11 owns the tonemap
		std::uint8_t bloom = 0;  // 0 to 6
		bool taa = false;
		bool upscaler = false;  // DLSS, FSR or XeSS

		friend bool operator==(const PostFields&, const PostFields&) = default;
	};

	/** @brief RenderWorld's image space scopes: SAO (SE 100520 / AE 107245), SSR (100428 / 107146) and the water blend. */
	struct WorldFields
	{
		bool saoDraws = true;   // the camera depth's mips, the raw AO and its blurs
		bool saoFocus = false;  // the depth of field's focus distance is dispatched on its own, without the SAO draws
		bool saoTemporal = false;
		std::uint8_t saoForm = 0;  // 0 SAO, 1 SAO and fog, 2 fog, 3 a copy
		bool saoComposite = true;  // the composite and the copy it reads
		bool ssr = false;
		std::uint8_t ssrDownsample = 0;  // 0 none, 1 raster, 2 compute
		bool ssrBlur = false;

		friend bool operator==(const WorldFields&, const WorldFields&) = default;
	};

	/** @brief The copy of the world into kMENUBG behind a menu that freezes it. While it is due, a frozen frame draws the world again. */
	Frame::OneShot& MenuBackground();

	void RunWorld(std::uint32_t a_target);

	/** @brief The end-of-frame effects from a_source into a_final, inside RunWorld. Their end ends the post stage. */
	void RunEndOfFrame(std::int32_t a_source, std::int32_t a_final);
	/** @brief The game's depth of field among the end-of-frame slots. The render side replaces it with Post Processing's. */
	constexpr std::uint8_t kDepthOfFieldSlot = 1u << 3;

	/** @brief This frame's fields: the game's part from the snapshot, the rest from render state. */
	PostFields Read();

	/** @brief Which image space scopes of RenderWorld are on, from the snapshot. The defaults without one. */
	WorldFields ReadWorld();

	/** @brief Refraction geometry's normals were drawn this frame, which turns the refraction effect on. */
	void NoteRefractionDrawn();
	bool RefractionDrawn();
	/** @brief The refraction effect ran, so the next needs new normals. */
	void ClearRefractionDrawn();

	/**
	 * @brief The luminance chain's level count, as ImageSpaceEffectHDR::Render (100465 / 107183) loops: a quarter per level down to 1x1, or
	 * to 2x2 with the option (513488 / 391336) and without its override (528106 / 415051).
	 */
	std::uint32_t LuminanceLevels();

	/**
	 * @brief The engine's jitter sequence, computed by CS in place of the engine's (AE 77245 +0xE2): the next of State's eight table entries
	 * (+0xC0 the index, +0xC4 and +0xE4 the tables), scaled to the screen, or zero without TAA. The engine's State stays unjittered.
	 */
	std::array<float, 2> UpdateJitter(RE::BSGraphics::State* a_state);

	/** @brief At Renderer::Begin, before anything describes a_frame. */
	void OnBegin(const Frame::Description& a_frame);

	/** @brief The current frame's fields: as read at its Begin, or as the last frame that drew the chain had them. */
	const PostFields& Current();
}
