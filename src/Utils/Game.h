// functions that get or set game data

#pragma once

#include <cstdint>
#include <functional>

namespace Util
{
	/** @brief Forces weather and refreshes its cloud passes and sky model. */
	void ForceWeather(RE::Sky* a_sky, RE::TESWeather* a_weather, bool a_override);

	/** @brief Pending celestial synchronization requests consumed by the sky update hook. */
	struct CelestialTransitionRequest
	{
		bool timeJump = false;
		bool gameLoad = false;
	};

	/** @brief Sets whether a sky update hook can synchronize celestial transitions. */
	void SetCelestialTransitionHandlerAvailable(bool a_available);
	/** @brief Requests celestial synchronization after an abrupt game-time change. */
	void RequestTimeJumpTransition();
	/** @brief Requests celestial synchronization after loading an existing save. */
	void RequestGameLoadTransition();
	/** @brief Consumes pending celestial synchronization requests. */
	[[nodiscard]] CelestialTransitionRequest ConsumeCelestialTransitionRequest();
	/** @brief Marks a celestial transition ready for dependent rendering updates. */
	void CompleteCelestialTransition();
	/** @brief Returns the latest completed celestial-transition generation. */
	[[nodiscard]] std::uint32_t GetCompletedCelestialTransitionGeneration();

	/**
	* @brief Water colour and absolute water height (w) of the exterior cell at a_position, or a height of -FLT_MAX without one.
	* Reads the game, for the snapshot's core capture.
	*/
	float4 TryGetWaterData(const RE::NiPoint3& a_position);
	/**
	* @brief far, near, far - near, far * near of the main camera, from the adopted snapshot's core block. Render owner.
	*/
	float4 GetCameraData();
	/** @brief Whether the TAA shader's flag is on: CS's copy of what SetTemporal last set (the engine's value before that). */
	bool GetTemporal();
	// Toggle the ISTemporalAA scene-resolve flag (companion to GetTemporal).
	void SetTemporal(bool enabled);
	// Disable vanilla TAA (bUseTAA:Display). CS drives TAA itself.
	void DisableVanillaTAA();
	/**
	* @brief The world FOV in degrees as drawn: the camera's worldFOV plus its fovOffset, from the adopted snapshot's core block. Render
	* owner.
	*/
	float GetWorldFOVDegrees();
	/** @brief The same, read from the game, for captures. Game thread. */
	float GetGameWorldFOVDegrees();
	float GetVerticalFOVRad();
	/** @brief The display size the frame renders for: the adopted DisplaySize frame variable. Render owner. */
	float2 DisplaySize();

	/** @brief The eye the frame draws with (posAdjust): native's frame camera on the render owner, else the engine's renderer state. */
	RE::NiPoint3 GetEyePosition();

	/** @brief The size the world renders at before the upscale: the adopted RenderSize frame variable. Render owner. */
	float2 RenderSize();

	// Game unit conversions
	namespace Units
	{
		// Conversion constants
		constexpr float GAME_UNIT_TO_CM = 1.428f;
		constexpr float GAME_UNIT_TO_M = GAME_UNIT_TO_CM / 100.0f;
		constexpr float GAME_UNIT_TO_KM = GAME_UNIT_TO_M / 1000.0f;
		constexpr float GAME_UNIT_TO_FEET = GAME_UNIT_TO_CM / 30.48f;
		constexpr float GAME_UNIT_TO_INCHES = GAME_UNIT_TO_CM / 2.54f;

		// Wind speed conversions
		constexpr float WIND_RAW_TO_NORMALIZED = 1.0f / 255.0f;  // Raw to 0-1 scale
		constexpr float WIND_RAW_TO_PERCENT = 100.0f / 255.0f;   // Raw to percentage

		// Direction conversions
		constexpr float DIR_RAW_TO_DEGREES = 360.0f / 256.0f;    // Raw 0-256 to 0-360 degrees
		constexpr float DIR_RANGE_TO_DEGREES = 180.0f / 256.0f;  // Range 0-256 to 0-180 degrees
		constexpr float RADIANS_TO_DEGREES = 180.0f / DirectX::XM_PI;

		// Distance conversions
		inline float GameUnitsToMeters(float gameUnits) { return gameUnits * GAME_UNIT_TO_M; }
		inline float GameUnitsToCm(float gameUnits) { return gameUnits * GAME_UNIT_TO_CM; }
		inline float GameUnitsToFeet(float gameUnits) { return gameUnits * GAME_UNIT_TO_FEET; }
		inline float GameUnitsToInches(float gameUnits) { return gameUnits * GAME_UNIT_TO_INCHES; }

		// Wind speed conversions
		inline float WindRawToNormalized(uint8_t rawWind) { return rawWind * WIND_RAW_TO_NORMALIZED; }
		inline float WindRawToPercent(uint8_t rawWind) { return rawWind * WIND_RAW_TO_PERCENT; }

		// Direction conversions
		inline float DirectionRawToDegrees(uint8_t rawDirection) { return rawDirection * DIR_RAW_TO_DEGREES; }
		inline float DirectionRangeToDegrees(uint8_t rawRange) { return rawRange * DIR_RANGE_TO_DEGREES; }
		inline float RadiansToDegrees(float radians) { return radians * RADIANS_TO_DEGREES; }

		// Angle normalization helpers
		inline float NormalizeDegrees0To360(float degrees)
		{
			if (!std::isfinite(degrees))
				return 0.0f;
			degrees = std::fmod(degrees, 360.0f);
			if (degrees < 0.0f)
				degrees += 360.0f;
			// A tiny negative value plus 360.0f rounds to exactly 360.0f.
			if (degrees >= 360.0f)
				degrees -= 360.0f;
			return degrees;
		}

		inline float NormalizeDegreesToSignedRange(float degrees)
		{
			if (!std::isfinite(degrees))
				return 0.0f;
			degrees = std::fmod(degrees, 360.0f);
			if (degrees > 180.0f)
				degrees -= 360.0f;
			if (degrees < -180.0f)
				degrees += 360.0f;
			return degrees;
		}

		// Formatted string helpers for tooltips
		inline std::string FormatDistance(float gameUnits)
		{
			return std::format("{:.1f} units ({:.2f} m, {:.1f} ft)",
				gameUnits, GameUnitsToMeters(gameUnits), GameUnitsToFeet(gameUnits));
		}
		inline std::string FormatWindSpeed(uint8_t rawWind)
		{
			return std::format("{:.1f}% (raw {}, {:.2f} normalized)",
				WindRawToPercent(rawWind), rawWind, WindRawToNormalized(rawWind));
		}

		inline std::string FormatDirection(uint8_t rawDirection)
		{
			return std::format("{:.1f}° (raw {})",
				DirectionRawToDegrees(rawDirection), rawDirection);
		}
	}

	struct DispatchCount
	{
		uint x;
		uint y;
	};
	/** @brief 8x8 thread groups that cover the render size. */
	DispatchCount RenderDispatchCount();

	/** @brief Pixel rectangle with an inclusive minimum and an exclusive maximum. */
	struct ScreenRect
	{
		uint left = 0;
		uint top = 0;
		uint right = 0;
		uint bottom = 0;

		[[nodiscard]] bool Empty() const { return right <= left || bottom <= top; }
		[[nodiscard]] uint Width() const { return right - left; }
		[[nodiscard]] uint Height() const { return bottom - top; }
		/** @brief Grows to also cover a rectangle; empty rectangles are ignored. */
		void Include(const ScreenRect& a_other);
	};

	/**
	 * @brief Projects a world-space box to the pixel rectangle it covers, widened by one pixel.
	 * @param a_center Box center in world space.
	 * @param a_halfExtent Box half extents in world space.
	 * @param a_size Target size in pixels; a fractional size is clamped to its ceiling.
	 * @return The clamped rectangle, empty when the box is outside the view, or the whole target when it crosses the eye plane.
	 */
	ScreenRect ProjectBoxToScreenRect(const float3& a_center, const float3& a_halfExtent, float2 a_size);

	/**
	 * Usage:
	 * static FrameChecker frame_checker;
	 * if(frame_checker.isNewFrame())
	 *     ...
	*/
	class FrameChecker
	{
	private:
		uint32_t last_frame = UINT32_MAX;

	public:
		bool IsNewFrame(uint32_t frame)
		{
			bool retval = last_frame != frame;
			last_frame = frame;
			return retval;
		}
		bool IsNewFrame();
	};

	/**
	 * @brief Limits a graph to one sample per frame. Graphs only sample while drawn, so
	 * after a skipped frame the next samples carry the hidden gap and the open hitch;
	 * the first kWarmupFrames are dropped so they don't dominate the graph's scale.
	 */
	class GraphSampleGate
	{
	private:
		uint32_t lastFrame = UINT32_MAX;
		uint32_t warmupFrames = 0;

	public:
		// Covers the open hitch plus the profiler's 3-frame readback latency.
		static constexpr uint32_t kWarmupFrames = 10;

		/**
		 * @brief Whether the graph should record a sample this frame.
		 * @param frame Current frame number.
		 * @return False for repeat calls within a frame and while warming up after a skipped frame.
		 */
		bool ShouldSample(uint32_t frame)
		{
			if (frame == lastFrame)
				return false;
			if (frame != lastFrame + 1)
				warmupFrames = kWarmupFrames;
			lastFrame = frame;
			if (warmupFrames == 0)
				return true;
			warmupFrames--;
			return false;
		}

		/** @brief ShouldSample() for the current render frame. */
		bool ShouldSample();
	};

	/**
     * @brief Retrieves the seasonal texture swap for a given texture set, if available.
     *
     * This function checks if a given texture set has been swapped by Seasons of Skyrim.
     * If swapped, pad12C will be > 0 and will be the formid of the swapped texture set.
     *
     * @param textureSet Pointer to the original BGSTextureSet to check for seasonal swaps.
     *                   Can be nullptr.
     *
     * @return Pointer to the seasonal swap texture set if found and valid, otherwise
     *         returns the original textureSet parameter. Returns nullptr if the input
     *         textureSet is nullptr.
     */
	[[nodiscard]] RE::BGSTextureSet* GetSeasonalSwap(RE::BGSTextureSet* textureSet);

	/** @brief Whether Seasons of Skyrim (po3_SeasonsOfSkyrim.dll) is loaded. */
	[[nodiscard]] inline bool IsSeasonsOfSkyrimLoaded()
	{
		static const bool loaded = GetModuleHandle(L"po3_SeasonsOfSkyrim.dll") != nullptr;
		return loaded;
	}

	/**
	 * @brief GetSeasonalSwap for land that may never have loaded. Seasons of Skyrim writes pad12C only when the engine
	 * sets up a loaded cell's land, so this asks it for the swap in the current season and worldspace instead.
	 */
	[[nodiscard]] RE::BGSTextureSet* ResolveSeasonalSwap(RE::BGSTextureSet* textureSet);

	// TESForm formatting helpers
	std::string FormatTESForm(const RE::TESForm* form);
	std::string FormatWeather(const RE::TESWeather* weather);

	/** @brief Tangent of a sky billboard angular half-width, or the fallback when its bound is unavailable. */
	float GetBillboardHalfTan(const RE::NiAVObject* a_billboard, const RE::NiPoint3& a_viewer, float a_fallback);

	/**
	* @brief Whether the main view shows an interior cell, or a worldspace without sky or with fixed dimensions. The world map shows its
	* worldspace, also in an interior; the graph's size follows the loaded cell instead (Frame::Vars::Interior). From the adopted
	* snapshot (Snapshot::CoreFrame::noSky). Render owner.
	*/
	bool IsInterior();
	/** @brief The same, read from the game, for captures and the sky's update. Game thread. */
	bool IsGameInterior();

	/**
	* @brief Whether the main view shows this interior cell. False for an exterior cell, and for the player's interior while the world map
	* opened in it draws a worldspace. Inside a snapshot capture only.
	*/
	bool ShowsInterior(const RE::TESObjectCELL* a_cell);

	/** @brief Sun disc visibility in [0, 1] from its sky shader blend alpha; 0 when the sun is missing or hidden. */
	float GetSunVisibility(const RE::Sun* a_sun);

	/**
	 * @brief Resolves the worldspace supplying LAND data through parent inheritance.
	 * @return The LAND owner, or nullptr for a null input.
	 */
	RE::TESWorldSpace* GetLandDataWorldspace(RE::TESWorldSpace* worldSpace);

	/** @brief Calls `visit` with every cell of the loaded exterior grid and its absolute cell coordinates. */
	void ForEachGridCell(const std::function<void(RE::TESObjectCELL& cell, int32_t x, int32_t y)>& visit);

	/**
	 * @brief Converts a 2D world position to cell coordinates.
	 *
	 * @param worldPos The world position as a 2D point.
	 * @param x Output parameter for the cell X coordinate.
	 * @param y Output parameter for the cell Y coordinate.
	 */
	void WorldToCell(const RE::NiPoint2& worldPos, int32_t& x, int32_t& y);

	/**
	 * @brief Converts a 3D world position to cell coordinates.
	 *
	 * @param worldPos The world position as a 3D point.
	 * @param x Output parameter for the cell X coordinate.
	 * @param y Output parameter for the cell Y coordinate.
	 */
	void WorldToCell(const RE::NiPoint3& worldPos, int32_t& x, int32_t& y);

	/**
	 * @brief Derives inward-facing world-space frustum planes from a camera frustum and transform.
	 * @param edgePadding World units the four side planes are pushed outward.
	 */
	void ComputeFrustumPlanes(RE::NiFrustumPlanes& out, const RE::NiFrustum& viewFrustum, const RE::NiTransform& transform, float edgePadding = 0.0f);

	/** @brief True when a sphere is not fully outside any of the frustum's planes. */
	[[nodiscard]] bool IsSphereInFrustum(const RE::NiFrustumPlanes& frustum, const RE::NiPoint3& center, float radius);

	/**
	 * @brief Converts a four-character string to a uint32_t for efficient comparison.
	 *
	 * Four Character Code (FCC) allows representing section names in plugin files
	 * as human-readable strings in code, while compiling to simple integer comparisons
	 * with no runtime cost compared to string comparisons.
	 *
	 * @param s A null-terminated array of exactly 4 characters.
	 * @return The four characters packed into a uint32_t (little-endian).
	 */
	constexpr uint32_t FCC(const char s[4]) noexcept
	{
		return s[0] | s[1] << 8 | s[2] << 16 | s[3] << 24;
	}
}  // namespace Util
