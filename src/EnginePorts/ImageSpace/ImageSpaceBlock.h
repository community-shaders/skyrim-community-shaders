#pragma once

#include "Compat/LocalMapLook.h"
#include "EnginePorts/ImageSpace/LensFlareData.h"
#include "Snapshot/FrameSnapshot.h"

#include "RE/I/ImageSpaceData.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief The engine's ImageSpace values, comparable so that an unchanged block is recognised. They have no padding. */
	struct ImageSpaceBase : RE::ImageSpaceBaseData
	{
		bool operator==(const ImageSpaceBase& a_other) const { return std::memcmp(this, &a_other, sizeof(*this)) == 0; }
	};
	static_assert(sizeof(ImageSpaceBase) == sizeof(RE::ImageSpaceBaseData));

	/** @brief What the post chain computes its effects from. ReadGameA and ReadGameB fill it in the snapshot capture. */
	struct GameInputs
	{
		bool read = false;  // the ImageSpace manager exists
		// The blended ImageSpace data, and its modifiers up to the last one that is read.
		ImageSpaceBase base{};
		std::array<float, RE::ImageSpaceModData::kDOFMode + 1> mod{};
		// HDR and adaptation settings (:Display), or their world map forms.
		bool filmic = false, worldMap = false, adaptOff = false, menu = false;
		float reinhardWhite = 0, filmicWhite = 0, saturationBoost = 0, brightnessBoost = 0, contrastBoost = 0, adaptSpeed = 0, adaptStrength = 0, bloomBoost = 0;
		float frameTime = 0, menuTimer = 0, range = 1;
		// The bloom's blur effects (Slot::kFirstBloomBlur + r).
		std::array<std::int32_t, 7> blurRadius{};
		std::array<bool, 7> blurBright{};
		bool hdr = false, eof = false, usesLdr = false, sil = false, iblf = false;
		bool taaWater = false;  // TAA's water form (manager +0x1f0 -> +0x38), which the console can switch
		float taaK = 1, taaThreshold = 0;
		std::array<float, 4> taaBlend{};
		// A bit per end-of-frame slot, but for refraction, which its geometry turns on.
		std::uint8_t gameSlots = 0;
		bool screenshot = false;  // a save asks for a frame (manager +0x211)
		std::uint32_t frameCounter = 0;
		std::array<float, 4> refractionTint{};  // manager +0x98
		std::array<bool, 5> dofSteps{};         // its +0x98 array: downsample, blur, composites 2 to 4
		std::int32_t underwater = 0;
		bool underwaterData = false;  // manager +0xB8, the underwater depth of field
		std::array<float, 4> underwaterDof{};
		// The underwater fog (Globals::underwaterFog), and the depth of field's custom range.
		std::array<float, 7> underwaterFog{}, dofCustom{};
		std::int32_t radialEffect = -1;      // a kEffects index
		std::int32_t worldMapEffect = -1;    // a kEffects index
		std::array<float, 4> worldMapDof{};  // MapMenu's blur row (415301)
		bool worldMapDynamic = false;
		bool dofDynamic = false, radialDynamic = false;
		std::array<std::int32_t, 7> slotBlurRadius{};
		bool fullBlurDynamic = false, getHitDynamic = false;
		float getHitScale = 0, getHitAmount = 0, timer = 0;

		/** @brief By RE::ImageSpaceModData index. */
		float Mod(std::size_t a_index) const { return mod[a_index]; }

		/** @brief Whether the depth of field may follow the depth in view (mode bit 7). Its composite then reads a coarse mip of the camera depth. */
		bool FocusFromDepth() const
		{
			const auto dynamic = [](float a_mode) { return (static_cast<std::uint64_t>(static_cast<std::int64_t>(a_mode)) & 0x80u) != 0; };
			return dynamic(Mod(RE::ImageSpaceModData::kDOFMode)) || (underwaterData && dynamic(underwaterDof[3]));
		}

		bool operator==(const GameInputs&) const = default;
	};

	/** @brief The reflections pass's and RenderSSAO's settings. */
	struct WorldSettings
	{
		bool ssrBlur = false, ssrDownsample = false;
		std::int32_t ssrDivider = 0;
		std::array<float, 3> ssrRay{};
		float saoPower = 0, saoBias = 0, saoRadius = 0, saoRow3x = 0, saoRow3z = 0, saoContrast = 0, saoCameraZw = 0;
		bool saoHalf = false, saoContrastOn = false, saoFog = false, saoTemporal = false;
		bool blurCameraGate = false;  // 414598: the full-screen blur follows the camera's movement
		float ssrCompositeA = 0, ssrCompositeB = 0;
		std::array<float, 3> sunColour{};  // the sun light's diffuse
		// The effects' active flags, which only the console changes: manager +0x1c0 +0x10, +0x1c8 +0x50 and +0x200 +0x08.
		bool ssrOn = false, saoOn = false, waterBlend = false;
		// The current portal graph's fog property (SE 98984 / AE 105637): the two colours, near and far (+0x38 to +0x54), and +0x84, +0x88.
		bool portalFog = false;
		std::array<float, 10> portalFogValues{};

		bool operator==(const WorldSettings&) const = default;
	};

	/** @brief What the lens flare gather (SE 100274 / AE 106988) reads. */
	struct LensFlareInputs
	{
		bool on = false;                      // ToggleLensFlare's flag
		std::optional<LensFlareData> sun;     // the weather's
		std::array<float, 3> sunDirection{};  // to the sun
		float sunVisibility = 0.0f;           // 0 when the sun is hidden
		std::array<float, 3> sunTint{};       // the sky's sun flare colour
		float fadeDistance = 0.0f;            // a light flare fades out over this distance past its radius
		float intensity = 0.0f;               // SetLensFlareGlobalIntensity

		bool operator==(const LensFlareInputs&) const = default;
	};

	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ImageSpace;

		GameInputs inputs{};
		WorldSettings world{};
		// The game's requests come as counts of all it has made. The render side acts once when a count moves, so a snapshot may repeat or drop.
		// These are the adaptation's resets: Sky::Update's flag, and the menus that clear the adapted target.
		std::uint32_t adaptResets = 0;
		// TAA history resets: the loading menu sets the engine's flag as it opens and closes.
		std::uint32_t taaResets = 0;
		// Clears of the water blend's history (its effect's +0x0C, bit 0).
		std::uint32_t waterClears = 0;
		// Save screenshots (manager +0x211; Screenshots.cpp).
		std::uint32_t saveShots = 0;
		LensFlareInputs lensFlares{};
		Compat::LocalMapLook mapLook{};  // how the map menu's local map is drawn

		bool operator==(const Block&) const = default;
	};
}
