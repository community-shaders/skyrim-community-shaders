#pragma once

#include "Snapshot/FrameSnapshot.h"

#include "RE/B/BSLensFlareRenderData.h"

#include <array>
#include <cstdint>
#include <string>

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief The game data the native post chain computes its ImageSpace effects from: the blended ImageSpace data, the effect
	* selection the game decides (the end-of-frame slots), and the settings the formulas read. One function fills it
	* (ReadGameA and ReadGameB in NativePost.cpp), in the snapshot capture.
	*/
	struct GameInputs
	{
		bool read = false;  // the ImageSpace manager exists
		// ImageSpaceManager +0xC8 to +0x15C: the blended ImageSpace data (HDR, cinematic, tint, fade, blurs, depth of field).
		std::array<float, 37> data{};
		// HDR and adaptation settings (:Display), with the world map forms already picked.
		bool filmic = false, worldMap = false, adaptOff = false, stopAt2 = false, menu = false;
		float reinhardWhite = 0, filmicWhite = 0, saturationBoost = 0, contrastBoost = 0, brightnessBoost = 0, adaptSpeed = 0, adaptStrength = 0, bloomBoost = 0;
		float frameTime = 0, menuTimer = 0, range = 1;
		// The bloom's blur effects (0x17 + r): their radius (+0x90) and bright pass flag (+0x94).
		std::array<std::int32_t, 7> blurRadius{};
		std::array<bool, 7> blurBright{};
		bool hdr = false, eof = false, usesLdr = false, sil = false, iblf = false;
		bool taaWater = false;  // TAA's water form (manager +0x1f0 -> +0x38), which the console can switch
		float taaK = 1, taaThreshold = 0;
		std::array<float, 4> taaBlend{};
		// The end-of-frame slots the game turns on (bit per slot). Refraction (bit 1) is not here: its geometry turns it on.
		std::uint8_t gameSlots = 0;
		bool screenshot = false;  // a save asks for a frame (manager +0x211)
		std::uint32_t frameCounter = 0;
		// The slot effects' inputs.
		std::array<float, 4> refractionTint{};  // manager +0x98
		bool dofCompute = false;
		std::array<bool, 5> dofSteps{};  // the depth of field's step flags (its +0x98 array): downsample, blur, composites 2 to 4
		std::int32_t underwater = 0;
		bool underwaterData = false;  // manager +0xB8, the underwater depth of field
		std::array<float, 4> underwaterDof{};
		// The underwater fog TESWaterSystem::Update writes (415121..), captured after the water update; the DoF's custom range.
		std::array<float, 7> underwaterFog{}, dofCustom{};
		std::int32_t radialEffect = -1;  // the radial blur's shader (by quality), a kEffects index
		std::int32_t worldMapEffect = -1;    // the world map's shader (with or without the sky blur), a kEffects index
		std::array<float, 4> worldMapDof{};  // the world map's blur row, which MapMenu writes (415301)
		bool worldMapDynamic = false;
		bool dofDynamic = false, radialDynamic = false;
		std::array<std::int32_t, 7> slotBlurRadius{};
		std::array<bool, 7> slotBlurDynamic{};
		bool fullBlurDynamic = false, fullBlurLegacy = false, getHitDynamic = false;
		float getHitScale = 0, getHitAmount = 0, timer = 0;

		/** @brief The ImageSpace data at the manager offset a_offset (+0xC8 to +0x158). */
		float At(std::uintptr_t a_offset) const { return data[(a_offset - 0xC8) / 4]; }

		/** @brief Whether the depth of field's range may follow the depth in view (mode bit 7). Its composite then reads a coarse mip of SAO's camera depth. */
		bool FocusFromDepth() const
		{
			const auto dynamic = [](float a_mode) { return (static_cast<std::uint64_t>(static_cast<std::int64_t>(a_mode)) & 0x80u) != 0; };
			return dynamic(At(0x158)) || (underwaterData && dynamic(underwaterDof[3]));
		}

		bool operator==(const GameInputs&) const = default;
	};

	/** @brief The reflections pass's and RenderSSAO's settings (INI values the engine keeps in globals). */
	struct WorldSettings
	{
		bool ssrBlur = false, ssrDownsample = false;
		std::int32_t ssrDivider = 0;
		std::array<float, 3> ssrRay{};
		float saoPower = 0, saoBias = 0, saoRadius = 0, saoRow3x = 0, saoRow3z = 0, saoContrast = 0, saoCameraZw = 0;
		bool saoHalf = false, saoContrastOn = false, saoFog = false, saoTemporal = false;
		bool blurCameraGate = false;  // the full-screen blur follows the world camera's movement (414598)
		std::uint32_t saoLevels = 0;
		bool sparkleToggle = false, sparkleOnly = false, sparkleNoAo = false, sparkleNoise = false;
		std::array<float, 6> sparkle{};
		float sparkleMaxDistance = 0, sparkleShadow = 0;
		std::int32_t sparkleColourMode = 0;
		std::array<float, 3> sparkleColour{};
		float ssrCompositeA = 0, ssrCompositeB = 0;
		// The SAO composite's sun: the sun shadow light's direction (zero without one) and the sun light's diffuse.
		std::array<float, 3> sunDirection{}, sunColour{};
		// The scope helpers' active flags, which only the console's toggles write: the reflections' (manager +0x1c0 +0x10) and SAO's
		// (+0x1c8 +0x50).
		bool ssrOn = false, saoOn = false;
		// The composite's fog: the current portal graph's fog property (SE 98984 / AE 105637), and its values at +0x38 to +0x54
		// (the two colours, the near and far range) and +0x84, +0x88.
		bool portalFog = false;
		std::array<float, 10> portalFogValues{};

		bool operator==(const WorldSettings&) const = default;
	};

	/** @brief The lens flares' game inputs (the gather's, SE 100274 / AE 106988): the sun's flare as Sun::Update and the weather set it. */
	struct LensFlareInputs
	{
		bool on = false;                                 // ToggleLensFlare's flag
		const RE::BSLensFlareRenderData* sun = nullptr;  // the weather's sun flare, a form's data
		std::array<float, 3> sunDirection{};             // to the sun
		float sunVisibility = 0.0f;                      // the sun flare's strength, 0 when the sun is hidden
		std::array<float, 3> sunTint{};                  // the sky's sun flare colour
		float fadeDistance = 0.0f;                       // a light flare fades out over this distance past its radius
		float intensity = 0.0f;                          // SetLensFlareGlobalIntensity

		bool operator==(const LensFlareInputs&) const = default;
	};

	/** @brief The ImageSpace block of a snapshot, which the post chain reads. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ImageSpace;

		GameInputs inputs{};
		WorldSettings world{};
		// Adaptation resets the game asked for so far (Sky::Update sets the engine's flag; the capture takes it). The render side
		// resets once when the count moves, so a repeated snapshot does not reset again and a dropped one is not lost.
		std::uint32_t adaptResets = 0;
		// TAA history resets the game asked for so far (the loading menu sets the engine's flag as it opens and closes; the capture
		// takes it). The first native world render after the count moves resets the histories (State::ShouldResetHistory).
		std::uint32_t taaResets = 0;
		// Clears of the water blend's history the game asked for so far (its effect's +0x0C, bit 0; the capture takes it). The first
		// native water blend after the count moves starts without a history.
		std::uint32_t waterClears = 0;
		// Save screenshots asked for so far: the capture takes the manager's request (+0x211) as a count. The render side copies the
		// frame into kSAVE_GAME_SCREENSHOT once the count moves (NativePost::SaveShot). The capture after the copy's submission completes
		// the request.
		std::uint32_t saveShots = 0;
		// Vanilla screenshots asked for so far (PrintScreen, the capture mode, Papyrus's TakeScreenshot), and the newest files, request
		// n at n % kScreenshotRing. The render side hands each new one to the Screenshot feature.
		static constexpr std::uint32_t kScreenshotRing = 4;
		std::uint32_t screenshots = 0;
		std::array<std::string, kScreenshotRing> screenshotPaths{};
		LensFlareInputs lensFlares{};

		bool operator==(const Block&) const = default;
	};
}
