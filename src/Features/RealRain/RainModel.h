#pragma once

#include <DirectXMath.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

/**
 * @brief Real Rain's rain model without any game access: wind, gusts, drop sizes, drop motion and the drops' light list.
 * Distances are in metres and times in seconds unless noted.
 */
namespace RainModel
{
	/** @brief Drop fall speeds are multiples of 1 / kFallSpeedSteps of the reference drop's. Mirrors Raindrop::SpeedSteps in Raindrop.hlsli. */
	constexpr int kFallSpeedSteps = 8;
	/** @brief Rain rate in mm/h (heavy rain) at which exactly DropDensity copies are drawn. */
	constexpr float kReferenceRainRate = 25.0f;

	/** @brief The wind the rain moves with. */
	struct Wind
	{
		DirectX::XMFLOAT2 direction{ 1.0f, 0.0f };  ///< Unit vector the wind blows towards, in world xy
		float speed = 0.0f;                         ///< m/s
		DirectX::XMFLOAT2 mean{ 1.0f, 0.0f };       ///< Unit mean direction the storm swings about
		float veer = 0.0f;                          ///< Swing amplitude, radians: direction = mean turned by veer * StormSwing(gust time)
	};

	/** @brief Storm wind swing at a gust time, -1 to 1; two incommensurate 10-25 s periods. Mirrors Raindrop::StormSwing. */
	float StormSwing(float a_time);
	/**
	 * @brief Wind blowing towards an angle, swinging back and forth in storms.
	 * @param a_angle Radians counter-clockwise from +X.
	 * @param a_gustiness Gust strength; scales the storm swing, up to 1.
	 */
	Wind MakeWind(float a_angle, float a_speed, float a_gustiness, float a_gustTime);

	/** @brief The air drift and gust clock that carry the gust sheets, and the gust at the camera. */
	struct Gusts
	{
		struct Input
		{
			float gustiness = 0.0f;        ///< Gust strength, 0 to the Wind Gusts setting
			float seconds = 0.0f;          ///< Game time step
			DirectX::XMFLOAT2 eye{};       ///< World camera position
			float engineDrift = 0.0f;      ///< Sideways speed the engine already gives the drops
			float windSensitivity = 1.0f;  ///< Multiplies how far the wind and gusts drive the rain sideways
			float volumeSize = 0.0f;       ///< Rain volume size; 0 until known
		};

		/** @brief Advances one frame, and reads the gust at the camera: its rain multiplier and its sideways push on the drops. */
		void Update(const Wind& a_wind, const Input& a_input);

		double drift[2]{};                 ///< Air drift with the wind; carries the gusts
		double time = 0.0;                 ///< Gust clock, game s; also drives the storm swing
		float atCamera = 1.0f;             ///< Gust at the camera, 1 = mean
		DirectX::XMFLOAT2 pushVelocity{};  ///< Sideways push on the drops, m/s
		double push[2]{};                  ///< Push so far, wrapped over the rain volume

	private:
		float pushedSheets = 0.0f;  ///< Sheet over the camera, eased over the push response
	};

	/** @brief Fall speed in m/s of the drop the engine's rain stands for. Mirrors Raindrop::TerminalVelocity(ReferenceDiameter). */
	float ReferenceFallSpeed();
	/**
	 * @brief Advances the reference drop's total fall one game time step. Wrapped over kFallSpeedSteps volumes, so every
	 * speed step's fall is a whole number of volumes at the wrap, which the shader's volume wrap hides.
	 */
	double AdvanceFall(double a_fall, float a_seconds, float a_volumeSize);
	/** @brief Rain volumes to draw for a drop density setting at a rain rate in mm/h. */
	float VolumeCopies(float a_dropDensity, float a_rainRate);

	/** @brief Rain shells' drop size statistics, which depend only on the rain rate and storminess. */
	struct SizeClasses
	{
		std::array<DirectX::XMFLOAT4, 3> classes{};  ///< x: fall speed scale; y: cross-section, m^2/m^3; z: drops per m^3; w: diameter span
		float slope = 0.0f;                          ///< Drop size distribution slope, 1/mm
		float crossSection = 0.0f;                   ///< All classes' cross-section, m^2/m^3
	};
	/** @brief Mirrors Raindrop.hlsli's DiameterRate, InterceptDensity, MeanDiameter, SpeedScale, NumberDensity and CrossSection. */
	SizeClasses GetSizeClasses(float a_rainRate, float a_storminess);

	/** @brief The camera's horizontal motion per real second. */
	class CameraMotion
	{
	public:
		/** @brief Starts the measurement afresh, for a switch to another camera. */
		void Reset() { measured = false; }
		/** @brief Takes this frame's world position. False on a teleport (fast travel, coc, a cut), which isn't counted as motion. */
		bool Update(DirectX::XMFLOAT2 a_position, float a_realSeconds);

		DirectX::XMFLOAT2 velocity{};  ///< Eased, for streak shape and for predicting drops above the anchor height
		DirectX::XMFLOAT2 step{};      ///< Displacement this frame; 0 on a teleport

	private:
		DirectX::XMFLOAT2 last{};
		bool measured = false;
	};

	/** @brief History of the drops' horizontal travel relative to the camera. Lengths are in the caller's units. */
	class MotionHistory
	{
	public:
		/** @brief Samples per real second. */
		static constexpr float kRate = 30.0f;
		/** @brief Length in samples (~34 s), enough for the slowest drop to fall through the shells. */
		static constexpr std::uint32_t kSize = 1024;
		/// Real s half-width of the window the drift rate is averaged over. Mirrors RainLayers::SlopeWindow in Layers.hlsl
		static constexpr float kSlopeWindow = 0.25f;
		/// The averaged rate bends where either end of its window crosses a history sample, half a sample off the samples
		/// themselves when the window spans a whole number and a half of samples: the table steps half a sample so it holds
		/// every bend
		static constexpr std::uint32_t kStepsPerWindow = 15;
		static_assert(kSlopeWindow * 2.0f * kRate == static_cast<float>(kStepsPerWindow));
		/// Entries in the drift table, reaching a window past the oldest sample. Mirrors RainLayers::DriftTableSize in Layers.hlsl
		static constexpr std::uint32_t kTableSize = 2 * kSize + 2 * kStepsPerWindow + 2;

		/** @brief Forgets the samples at the next Advance. */
		void Reset() { reset = true; }
		/** @brief Integrates one frame's travel relative to the camera and records the samples it holds. */
		void Advance(DirectX::XMFLOAT2 a_travel, float a_realSeconds);
		/** @brief Real s since the newest sample. */
		float Age() const { return age; }
		std::uint32_t Count() const { return count; }
		/**
		 * @brief Fills the drift table. The shells read each drop's path and lean from it at the drop's fall time, one
		 * interpolated lookup instead of three history walks. Entries hold the drops' travel relative to the camera since
		 * each table time (xy) and its rate averaged over kSlopeWindow (zw). Entry 0 is kSlopeWindow ahead of now; from
		 * entry 1, a window before the newest sample, entries are half a sample apart.
		 * @param a_velocity Current drop velocity relative to the camera, which predicts the drops ahead of now.
		 */
		void FillDriftTable(DirectX::XMFLOAT2 a_velocity, std::span<DirectX::XMFLOAT4, kTableSize> a_table) const;

	private:
		/// Element 0 is 0 (now), element k the travel since sample k - 1; past the filled samples it repeats the oldest
		std::array<DirectX::XMFLOAT2, kSize + 1> since{};
		std::array<std::array<double, 2>, kSize> samples{};  ///< travel at each sample, ring
		double travel[2]{};                                  ///< Travel so far
		std::uint32_t head = 0;
		std::uint32_t count = 0;
		float age = 0.0f;
		bool reset = true;
	};

	/** @brief The brightest lights at the camera, which light the drops. */
	class LightList
	{
	public:
		static constexpr std::uint32_t kMaxLights = 8;  ///< Mirrors MaxLights in DropLight.hlsli

		struct Candidate
		{
			const void* key = nullptr;  ///< Identifies the light; compared only, never dereferenced, as it may be gone
			float rank = 0.0f;          ///< Irradiance at the camera
			DirectX::XMFLOAT4 position{};
			DirectX::XMFLOAT4 color{};        ///< w: fade
			std::uint32_t slot = kMaxLights;  ///< Set by Update
		};

		/**
		 * @brief Once a frame: lights fade in and out of the list instead of popping, and a light in the list keeps its
		 * place until another clearly outranks it, so near-equal lights don't trade places every frame.
		 */
		void Update(std::vector<Candidate>& a_candidates, float a_realSeconds);
		void Clear() { count = 0; }
		/** @brief Writes the listed lights with their fades applied to color.w, and returns their number. */
		std::uint32_t Write(std::span<DirectX::XMFLOAT4, kMaxLights> a_positions, std::span<DirectX::XMFLOAT4, kMaxLights> a_colors) const;

	private:
		/// A light in the list, kept across frames so it can fade in and out
		struct Slot
		{
			const void* key = nullptr;
			float weight = 0.0f;           ///< How far it has faded in, 0-1
			DirectX::XMFLOAT4 position{};  ///< Last seen, so a light that disappears fades out where it was
			DirectX::XMFLOAT4 color{};     ///< Last seen
		};
		std::array<Slot, kMaxLights> slots{};
		std::uint32_t count = 0;
	};
}
