#ifndef RAIN_REFRACTION_RAINDROP_HLSLI
#define RAIN_REFRACTION_RAINDROP_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/Game.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

/**
 * Physical model of the rain shared by the near drops (Particle.hlsl) and the rain shells (RainRefraction/Layers.hlsl):
 * drop sizes, fall speeds, how many drops a volume holds and how much light they block.
 */
namespace Raindrop
{
	// Exposure a drop is streaked over at a MotionStretch of 1: a film camera's 180 degree shutter at 25 fps, close to
	// how long the eye gathers light. The streak follows the rain's measured motion, so drops slow down with game time,
	// lengthen in gusts and keep their length at any frame rate.
	static const float ShutterTime = 1.0 / 50.0;
	// Smallest detail the eye resolves: one arcminute, 20/20 vision. A screen pixel spans several, so a drop is shaded
	// with the coverage the eye would see across its own footprint rather than diluted over the whole pixel.
	static const float EyeAcuity = 2.909e-4;  // radians

	// Drop sizes follow Marshall-Palmer, N(D) = N0 exp(-lambda D) with lambda = 4.1 R^-0.21 per mm at a rain rate R in
	// mm/h: many small drops and few large ones. Truncated to drops of at least 0.5 mm, below which a drop never covers
	// enough of a pixel to show, and to the 5 mm at which falling drops break up.
	/** @brief Marshall-Palmer's lambda in 1/mm at the rain rate the settings give (or scene settings, per weather). */
	float DiameterRate()
	{
		return 4.1 * pow(max(SharedData::rainRefractionSettings.RainRate, 0.1), -0.21);
	}
	static const float InterceptDensity = 8000.0;  // N0, drops per m^3 per mm of diameter
	static const float MinimumDiameter = 0.5;
	static const float MaximumDiameter = 5.0;
	// The drop the engine's fall speed stands for: the one falling at the mean speed of heavy rain's drops
	static const float ReferenceDiameter = 0.92;
	static const float SpeedSteps = 8.0;  // Mirrors RainRefraction::kFallSpeedSteps

	// Sphere-averaged Schlick terms for water: the share of light a sub-pixel drop passes through (twice through an
	// interface) and the share it reflects
	static const float MeanTransmittance = 0.883;
	static const float MeanReflectance = 0.067;

	/** @brief Terminal fall speed in m/s of a drop of the given diameter in mm (Gunn-Kinzer fit, Atlas et al. 1973). */
	float TerminalVelocity(float diameter)
	{
		return 9.65 - 10.3 * exp(-0.6 * diameter);
	}

	/** @brief Diameter in mm at uniform random u in [0, 1), drawn from the size distribution truncated to [minimum, maximum]. */
	float SampleDiameter(float u, float minimum, float maximum)
	{
		const float span = 1.0 - exp(-DiameterRate() * (maximum - minimum));
		return minimum - log(1.0 - u * span) / DiameterRate();
	}

	/**
	 * @brief Diameter in mm of a drop drawn in proportion to its cross-section, N(D) D^2, truncated to [minimum, maximum]:
	 * the drops one sees, each as often as the share of light it blocks. Small drops are many but nearly invisible, so a
	 * few drops standing for the rain one sees are drawn this way, while the drop count is carried by the rain shells.
	 * @param seed Hash input the drop's draws come from.
	 */
	float SampleVisibleDiameter(uint3 seed, float minimum, float maximum)
	{
		// N(D) D^2 is a gamma distribution of shape 3, the sum of three exponential draws; draws outside the
		// truncation (about one in eleven) are drawn again
		float diameter = minimum;
		[unroll] for (uint i = 0; i < 4; ++i)
		{
			const float3 u = ((Random::pcg3d(seed + i) >> 8) + 1) / 16777217.0;  // (0, 1]
			diameter = -log(u.x * u.y * u.z) / DiameterRate();
			if (diameter >= minimum && diameter <= maximum)
				break;
		}
		return clamp(diameter, minimum, maximum);
	}

	/** @brief Mean diameter in mm of the drops between minimum and maximum. */
	float MeanDiameter(float minimum, float maximum)
	{
		const float range = maximum - minimum;
		const float tail = exp(-DiameterRate() * range);
		return minimum + 1.0 / DiameterRate() - range * tail / (1.0 - tail);
	}

	/** @brief Fall speed of a drop relative to the reference drop, in multiples of 1 / SpeedSteps so its extra fall wraps with the fall phase. */
	float SpeedScale(float diameter)
	{
		return max(1.0, round(TerminalVelocity(diameter) / TerminalVelocity(ReferenceDiameter) * SpeedSteps)) / SpeedSteps;
	}

	/** @brief Drops per m^3 with diameters between minimum and maximum. */
	float NumberDensity(float minimum, float maximum)
	{
		return InterceptDensity / DiameterRate() * (exp(-DiameterRate() * minimum) - exp(-DiameterRate() * maximum));
	}

	/** @brief Summed cross-section in m^2 of the drops in one m^3 with diameters between minimum and maximum: the share of light a metre of rain blocks. */
	float CrossSection(float minimum, float maximum)
	{
		// Integral of D^2 exp(-lambda D) dD, so the sum of pi D^2 / 4 over the distribution, in mm^2
		const float l = DiameterRate();
		const float lower = exp(-l * minimum) * (minimum * minimum / l + 2.0 * minimum / (l * l) + 2.0 / (l * l * l));
		const float upper = exp(-l * maximum) * (maximum * maximum / l + 2.0 * maximum / (l * l) + 2.0 / (l * l * l));
		return InterceptDensity * 0.25 * 3.14159265 * (lower - upper) * 1e-6;
	}

	/**
	 * @brief Share of a streak's area its drop covers over the exposure, once the streak is at least a pixel wide.
	 * A drop of radius r sweeping a streak of length L always covers pi r^2, spread over the w (L + w) the streak spans.
	 * @param radius Drop radius.
	 * @param length Streak length, in the same units.
	 * @param width Drawn streak width: the drop's diameter, or the pixel it widens to.
	 */
	float StreakCoverage(float radius, float length, float width)
	{
		return 3.14159265 * radius * radius / max(width * (length + width), 1e-12);
	}

#if defined(PSHADER)
	static const float GroundAlbedo = 0.2;  // Typical albedo of grass, soil and rock
	static const float HorizonBlend = 0.1;  // Sine of the elevation over which the view through the drop turns from ground to sky

	/**
	 * @brief Light a drop passes on from behind it: a drop seen at a pixel or less averages its inverted ~165 degree view
	 * around the view direction. Above the horizon that is the sky, whose light the weather's directional ambient carries;
	 * below it the ground, which returns only its albedo's share of that light. Under overcast the drops pick up the bright
	 * cloud deck above and the dark ground below, and at night the boosted ambient fill does not make them glow.
	 * @param direction View direction from the camera through the drop.
	 * @return Linear radiance.
	 */
	float3 SkyLight(float3 direction)
	{
		const float sky = smoothstep(-HorizonBlend, HorizonBlend, direction.z);
		return lerp(GroundAlbedo, 1.0, sky) * ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(direction))));
	}
#endif
}

#endif
