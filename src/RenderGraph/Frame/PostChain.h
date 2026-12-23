#pragma once

#include "RenderGraph/Frame/FrameDescription.h"

#include <array>
#include <cstdint>

namespace RenderGraph::Frame
{
	class OneShot;
}

/**
 * @brief Reads the world post chain's state for CS's own post passes.
 *
 * The chain is ImageSpaceManager::RenderWorldPostProcess (SE 100430, AE 107148), which runs the volumetric lighting,
 * RenderPreTonemapComposites (99024 / 105675) and RenderEndOfFrameEffects (99023 / 105674).
 * This file reads which effects are on at Renderer::Begin, the RenderWorld scopes' state, and runs the chain in its place.
 */
namespace RenderGraph::Frame::PostChain
{
	/**
	 * @brief The world's image behind a menu that freezes it: the post stage's copy of the final target into kMENUBG. While it is due,
	 * a frozen frame draws the world again. Render owner.
	 */
	OneShot& MenuBackground();

	/** @brief The world post chain into a_target, in place of the engine's RenderWorldPostProcess. Render owner. */
	void RunWorld(std::uint32_t a_target);

	/**
	 * @brief The chain's end-of-frame effects from a_source into a_final, in place of RenderEndOfFrameEffects. Their end ends the post
	 * stage. Render owner, inside RunWorld.
	 */
	void RunEndOfFrame(std::int32_t a_source, std::int32_t a_final);

	/** @brief The post fields of this frame: the game's part from the snapshot, the rest render state. Render owner. read is false without a snapshot of the ImageSpace manager. */
	PostFields Read();

	/** @brief The RenderWorld scopes (Main::RenderWorld, SE 100424 / AE 107142), in the order it runs them. */
	enum class Scope : std::uint8_t
	{
		Reflections,    // 100428 / 107146
		Ssao,           // RenderSSAO's first call, up to the raw AO and its blur
		SsaoComposite,  // RenderSSAO's second call, the composite into kMAIN
		WaterBlend,     // ISWaterBlend
		Count,
		None = Count
	};

	/** @brief Reads the fields a_scope selects from the engine at its entry. Render owner. */
	WorldFields ReadWorld(Scope a_scope, const WorldFields& a_base);

	/** @brief Whether the world post chain is running now. Render owner. */
	bool InChain();

	/**
	 * @brief The luminance chain's level count, as ImageSpaceEffectHDR::Render (100465 / 107183) loops. It goes down a quarter
	 * per level to 1x1, or to 2x2 with the option (513488 / 391336) and without its override (528106 / 415051).
	 */
	std::uint32_t LuminanceLevels();

	/**
	 * @brief The luminance chain's last-level parity (528109 / 415054). The engine flips it just before drawing the last level,
	 * which goes to target 27 + levels - 1 + 2 * parity.
	 */
	std::uint32_t LuminanceParity();

	/** @brief The VL target this frame is kIMAGESPACE_VOLUMETRIC_LIGHTING + (~counter & 1), by CS's counter. */
	std::uint32_t VolumetricParity();

	/**
	 * @brief Whether CS computes the TAA jitter: every graph mode (SE untested at runtime). Main_UpdateJitter then calls
	 * UpdateJitter in place of the engine's (AE 77245 +0xE2).
	 */
	bool OwnsJitter();

	/**
	 * @brief The engine's jitter sequence, computed by CS: with TAA on, the next of the eight State table entries (State +0xC0 the
	 * index, +0xC4 and +0xE4 the tables) scaled to the screen; else zero. Returns it. The engine's
	 * State stays unjittered: the jitter is kept render-side (Snapshot::FrameCamera). Render thread.
	 */
	std::array<float, 2> UpdateJitter(RE::BSGraphics::State* a_state);

	/**
	 * @brief AE 1.7.104's second jitter pair, State +0x4C / +0x50, or null on other runtimes. The engine's UpdateJitter writes it
	 * with +0x44 / +0x48 while TAA is on, and the ImageSpace geometry setup's caller (id 527784) passes it for one draw form.
	 */
	float* JitterCopy(RE::BSGraphics::State* a_state);

	/** @brief Fills a_frame.post at Renderer::Begin: the chain as read now, or as the last frame that drew it had it. Render owner. */
	void OnBegin(Description& a_frame);
}
