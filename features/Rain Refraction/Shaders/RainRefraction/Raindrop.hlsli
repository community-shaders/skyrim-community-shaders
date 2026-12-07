#ifndef RAIN_REFRACTION_RAINDROP_HLSLI
#define RAIN_REFRACTION_RAINDROP_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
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

	// Drop sizes follow N(D) = N0 exp(-lambda D) with lambda = a R^-0.21 per mm at a rain rate R in mm/h: many small drops
	// and few large ones. Steady rain takes Marshall-Palmer's a = 4.1; thunderstorms take Joss et al.'s (1968) a = 3.0, a
	// flatter spread with far more large drops. Truncated to drops of at least 0.5 mm, below which a drop never covers
	// enough of a pixel to show, and to the 5 mm at which falling drops break up.
	static const float SteadySlope = 4.1;
	static const float StormSlope = 3.0;
	static const float SteadyIntercept = 8000.0;  // Marshall-Palmer's N0, drops per m^3 per mm of diameter
	static const float MinimumDiameter = 0.5;
	static const float MaximumDiameter = 5.0;

	float RainRate()
	{
		return max(SharedData::rainRefractionSettings.RainRate, 0.1);
	}

	/** @brief Lambda in 1/mm at the current rain rate, between steady rain's and a thunderstorm's by the weather's storminess. */
	float DiameterRate()
	{
		return lerp(SteadySlope, StormSlope, saturate(SharedData::rainRefractionSettings.Storminess)) * pow(RainRate(), -0.21);
	}

	/**
	 * @brief N0 in drops per m^3 per mm of diameter. A thunderstorm's N0 (1400) would hold about half the drops of steady
	 * rain at the same rate, its water carried by fewer, larger drops; storms keep steady rain's count of drops between
	 * MinimumDiameter and MaximumDiameter instead, so they read as heavier rain, and only their sizes shift.
	 */
	float InterceptDensity()
	{
		const float steady = SteadySlope * pow(RainRate(), -0.21);
		const float count = SteadyIntercept / steady * (exp(-steady * MinimumDiameter) - exp(-steady * MaximumDiameter));
		const float l = DiameterRate();
		return count * l / max(exp(-l * MinimumDiameter) - exp(-l * MaximumDiameter), 1e-6);
	}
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
		return InterceptDensity() / DiameterRate() * (exp(-DiameterRate() * minimum) - exp(-DiameterRate() * maximum));
	}

	/** @brief Summed cross-section in m^2 of the drops in one m^3 with diameters between minimum and maximum: the share of light a metre of rain blocks. */
	float CrossSection(float minimum, float maximum)
	{
		// Integral of D^2 exp(-lambda D) dD, so the sum of pi D^2 / 4 over the distribution, in mm^2
		const float l = DiameterRate();
		const float lower = exp(-l * minimum) * (minimum * minimum / l + 2.0 * minimum / (l * l) + 2.0 / (l * l * l));
		const float upper = exp(-l * maximum) * (maximum * maximum / l + 2.0 * maximum / (l * l) + 2.0 / (l * l * l));
		return InterceptDensity() * 0.25 * 3.14159265 * (lower - upper) * 1e-6;
	}

	// Gusts: bursts of faster air that gather the rain into sheets and sweep them across the land with the wind. Each
	// sheet is one gust with a life: it forms quickly as a sharp curtain lying across the wind, then slows, spreads along
	// the wind and thins out as its rain disperses, and a new one forms elsewhere. Sheets ride the air the wind carries, so
	// they travel with it, and each turns about its own centre when the wind shifts. A sheet shows as a shape only from
	// afar, where the eye looks through it side on. Close by there is no shape to see: a sheet passing over the camera is
	// felt as the rain around it bursting heavier and being driven sideways, so near the camera the rain takes the gust
	// at the camera, which RainRefraction also uses to push the drops, and the shapes take over with distance.
	// Mirrors RainRefraction's GustSheets on the CPU.
	static const float GustCell = 300.0;       // m: at most one sheet forms in each square of air this wide per lifetime
	static const float GustChance = 0.65;      // Share of squares that form a sheet each lifetime
	static const float GustLifetime = 60.0;    // s from a sheet forming to dispersing
	static const float GustMinLength = 120.0;  // m: half the length of the shortest sheet, across the wind
	static const float GustMaxLength = 280.0;  // m: half the longest; below GustCell so the 3x3 squares around a point hold every sheet over it
	static const float GustThickness = 25.0;   // m: a newly formed sheet's depth along the wind
	static const float GustSpread = 2.0;       // How many times its depth a sheet spreads by as it disperses
	// A gust front bows gently ahead in its middle, where the gust is strongest, runs deepest there and tapers to
	// nothing at its tips
	static const float GustBow = 0.08;           // Share of its half length the middle of a sheet leads its tips by: a shallow arc
	static const float GustTipDepth = 0.3;       // Share of the middle's depth left at the tips
	static const float GustNearDistance = 10.0;  // m within which the rain takes the gust at the camera
	static const float GustFarDistance = 30.0;   // m from which the rain takes the sheets' shapes
	// A gust sweeps up the rain in its path and leaves a lull behind it: a full-strength gust gathers up to four and a
	// half times the rain into a newly formed sheet, and the air it has swept, trailing upwind of it over three times
	// its depth, holds down to about half the rain before it fills back in. Away from the gusts the rain is the weather's.
	static const float GustWake = 0.15;       // Share of the rain a full-strength gust takes from its wake: a storm stays heavy behind it
	static const float GustWakeOffset = 2.0;  // Sheet depths upwind of its leading edge the wake is deepest
	static const float GustWakeLength = 3.0;  // Sheet depths the wake trails over
	static const float GustGathering = 3.5;
	// A gust thickens the near rain with more drops, not darker ones: a lone drop streaking past close to the eye stays
	// faint, so a drop's own opacity takes at most this much of the burst
	static const float DropBurst = 1.5;
	// Sheets are not straight walls. A gust front bows out where its wind is strongest, so the air is warped over a scale
	// wider than a sheet, bending each one along its length. The rain drifts with the same air the sheets ride, so a curtain
	// stands nearly upright in it; it leans only by the wind's shear, faster aloft, which carries its top downwind of its foot.
	static const float GustBendScale = 600.0;  // m over which a sheet bends
	static const float GustBend = 80.0;        // m the bend shifts a sheet by at most
	static const float GustLean = 0.4;         // m a storm's curtain leans per m of height, about 22 degrees
	// A curtain's body is smooth: the gust front's leading edge is where its air drives into the rain. Behind it the
	// gathered rain falls out through churning air in threads, wisps hanging from the cloud and sliding down, each long in
	// height, thin across the sheet, and breaking off at its own distance into the wake, as virga trails off a real shaft
	static const float ThreadWidth = 16.0;    // m between the broad threads, across the sheet
	static const float ThreadFine = 7.0;      // m between the fine ones
	static const float ThreadLength = 220.0;  // m a thread runs down before it changes
	static const float ThreadBreak = 90.0;    // m into the wake over which a thread breaks off
	static const float ThreadFall = 4.0;      // m/s the wisps slide down
	static const float WispReach = 2.0;       // Times its trailing depth the threads trail out to
	static const float StormWind = 12.0;      // m/s at which curtains take their full lean
	// Where a gust's downdraft meets the ground it spreads out ahead of the curtain, sweeping the curtain's foot forward
	// in a soft hook, so a curtain bends like a J near the ground. The ground is taken at the camera's height.
	static const float FootReach = 40.0;   // m the foot is swept forward by, against the straight lean above it
	static const float FootHeight = 60.0;  // m over which the foot curves into the lean
	// The outflow also spreads the curtain's rain along the ground: its foot widens into a skirt that rolls out ahead of it
	static const float FootSpread = 1.5;   // Times its depth a curtain's foot widens by at the ground
	static const float SkirtHeight = 25.0;  // m over which the skirt thins out above the ground, so the column above stays straight

	/**
	 * @brief Where a storm's wind is in its swing about its mean direction at a gust time, -1 to 1: two incommensurate
	 * periods of 10-25 s so the swings never repeat. Mirrors RainRefraction::StormSwing.
	 */
	float StormSwing(float time)
	{
		return 0.6 * sin(time * 0.27) + 0.4 * sin(time * 0.63 + 1.3);
	}

	/** @brief The wind's mean direction, which the storm swings about, as a unit vector. */
	float2 MeanWind()
	{
		const float2 mean = SharedData::rainRefractionSettings.WindSwing.xy;
		return dot(mean, mean) > 1e-6 ? normalize(mean) : float2(1.0, 0.0);
	}

	/** @brief The unit direction the wind blew towards at a gust time. */
	float2 WindAt(float time)
	{
		const float2 mean = MeanWind();
		float s, c;
		sincos(SharedData::rainRefractionSettings.WindSwing.z * StormSwing(time), s, c);
		return float2(mean.x * c - mean.y * s, mean.x * s + mean.y * c);
	}

	/** @brief Uniform [0, 1) draws hashed from a seed. */
	float3 GustRandom(uint3 seed)
	{
		return (Random::pcg3d(seed) >> 8) / 16777216.0;
	}

	/** @brief Smooth value noise in [-1, 1] over a unit lattice. */
	float GustNoise(float3 position, uint seed)
	{
		const float3 lattice = floor(position);
		const float3 f = position - lattice;
		const float3 u = f * f * (3.0 - 2.0 * f);
		float corners[8];
		[unroll] for (uint k = 0; k < 8; ++k)
		{
			const int3 corner = int3(lattice) + int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
			corners[k] = (Random::pcg3d(asuint(corner) ^ seed).x >> 8) / 8388608.0 - 1.0;
		}
		return lerp(lerp(lerp(corners[0], corners[1], u.x), lerp(corners[2], corners[3], u.x), u.y),
			lerp(lerp(corners[4], corners[5], u.x), lerp(corners[6], corners[7], u.x), u.y), u.z);
	}

	/**
	 * @brief The rain the sheets over a point gather (x) and the rain their wakes have swept away (y), both 0 away from them.
	 * A sheet lies across the wind it formed in and keeps that heading as the storm's wind swings, as a gust front does;
	 * only the sheets that form later take the new wind.
	 * @param air Position in the air the wind has carried along, in m.
	 * @param time Gust time in s.
	 * @param chance Share of the squares that hold a sheet: GustChance, or less for only the strongest.
	 * @param erosion How far the trailing side breaks into threads and the foot spreads, 0 for a clean sheet.
	 * @param height m above the camera, taken as the ground.
	 * @param blur m the sheets' depth is spread over, keeping the rain each holds: a reading that stands for a stretch of
	 * air that long sees the sheet's mean over it rather than hitting or missing its core.
	 * @param scale Times a gust's size across the land and its lifetime the sheets take: 1 for gusts, more for the rain of
	 * whole storm cells. Heights stay as they are, set by the cloud and the ground.
	 */
	float2 GustSheets(float2 air, float time, float chance, float erosion, float height, float blur = 0.0, float scale = 1.0)
	{
		const float cell = GustCell * scale;
		const float lifetime = GustLifetime * scale;
		const int2 home = int2(floor(air / cell));
		float2 sheets = 0.0;
		[unroll] for (int y = -1; y <= 1; ++y)
		{
			[unroll] for (int x = -1; x <= 1; ++x)
			{
				const int2 square = home + int2(x, y);
				const uint2 squareSeed = asuint(square);
				// Each square runs its own lifetimes, out of step with its neighbours, and draws a new sheet every lifetime
				const float phase = GustRandom(uint3(squareSeed, 0x51ED27u)).x;
				const float cycle = time / lifetime + phase;
				const float life = frac(cycle);
				const float3 draw = GustRandom(uint3(squareSeed, asuint(int(floor(cycle)))));
				const float3 shape = GustRandom(uint3(squareSeed, asuint(int(floor(cycle))) ^ 0x68E31DA4u));
				if (draw.z >= chance)
					continue;
				const float2 along = WindAt((floor(cycle) - phase) * lifetime);
				const float2 across = float2(-along.y, along.x);
				const float2 offset = air - (float2(square) + draw.xy) * cell;
				const float halfLength = lerp(GustMinLength, GustMaxLength, shape.x) * scale;
				const float side = dot(offset, across) / halfLength;  // Along the sheet: 0 at its middle, 1 at its tips
				const float arc = saturate(1.0 - side * side);
				const float depth = dot(offset, along) - GustBow * halfLength * arc;  // m downwind of the sheet's leading curve
				// Sharp where it leads and trailing off behind; both widen as the sheet disperses and narrow towards the tips
				const float sheetDepth = GustThickness * scale * (1.0 + GustSpread * life) * lerp(GustTipDepth, 1.0, arc);
				// Near the ground the foot spreads, most of all ahead where the outflow rolls out, keeping the rain it holds
				const float foot = erosion * FootSpread * exp(-max(height, 0.0) / SkirtHeight);
				const float sharpThickness = sheetDepth * (depth > 0.0 ? 0.6 * (1.0 + 1.2 * foot) : 1.6 * (1.0 + foot));
				const float footShare = 1.0 / (1.0 + 1.1 * foot);
				// A Gaussian widened by the blur keeps its integral when its peak drops by the same ratio
				const float thickness = sqrt(sharpThickness * sharpThickness + blur * blur);
				float profile = exp(-depth * depth / (thickness * thickness)) * sharpThickness / thickness;
				[branch] if (erosion > 0.0 && depth < 0.0)
				{
					// Behind the core the rain trails further out, drawn into threads that break off at their own distances
					const float wispSharp = sharpThickness * WispReach;
					const float wispThickness = sqrt(wispSharp * wispSharp + blur * blur);
					const float wisp = exp(-depth * depth / (wispThickness * wispThickness)) * sharpThickness / wispThickness * WispReach;
					// A reading that stands for more air than a break spans sees the breaks averaged
					const float threadWidth = ThreadWidth * scale;
					const float threadFine = ThreadFine * scale;
					const float3 thread = float3(dot(offset, across) + 97.0 * shape.z * threadWidth, height + ThreadFall * time + 53.0 * shape.x * ThreadLength, -depth / max(ThreadBreak * scale, 1.5 * blur));
					const float strands = 0.65 * GustNoise(float3(thread.x / threadWidth, thread.y / ThreadLength, thread.z), 0x85EBCA6Bu) +
					                      0.35 * GustNoise(float3(thread.x / threadFine, thread.y / (0.5 * ThreadLength), 2.0 * thread.z), 0xC2B2AE35u);
					// The core stays solid; the threads take over only in the outer part of the wake
					const float behind = smoothstep(0.5, 1.4, -depth / sharpThickness);
					profile = lerp(profile, wisp * smoothstep(-0.05, 0.3, strands), erosion * behind);
				}
				// Each point looks for sheets only in the squares around it, so a sheet's rain fades out before it reaches
				// past them rather than being cut off along a square's edge
				profile *= footShare * (1.0 - smoothstep(0.6, 1.0, abs(depth) / cell));
				const float wakeDistance = (depth + GustWakeOffset * sheetDepth) / (GustWakeLength * sheetDepth);
				const float wake = exp(-wakeDistance * wakeDistance);
				const float ends = 1.0 - smoothstep(0.5, 1.0, abs(side));
				// Forms within the first few seconds, then fades; its rain spreads over its widening depth
				const float envelope = smoothstep(0.0, 0.12, life) * (1.0 - smoothstep(0.3, 1.0, life)) / (1.0 + GustSpread * life);
				sheets += lerp(0.5, 1.0, shape.y) * envelope * ends * float2(profile, wake);
			}
		}
		return sheets;
	}

	/**
	 * @brief How much the gusts gather or thin the rain at a point: 1 is the rain's mean, more inside a sheet, less between.
	 * @param cameraRelative Camera-relative world position.
	 * @param chance Share of the squares that hold a sheet: GustChance, or less for only the strongest.
	 * @param erosion How far the trailing sides break into threads and the feet spread, 0 for clean sheets: only curtains
	 * seen from afar show it.
	 * @param blur m of air the reading stands for, over which the sheets' depth is averaged (see GustSheets).
	 * @param scale Size of the sheets relative to a gust's (see GustSheets): more reads the storm cells' rain, a field of
	 * its own, laid out apart from the gusts'.
	 */
	float Gust(float3 cameraRelative, float chance = GustChance, float erosion = 0.0, float blur = 0.0, float scale = 1.0)
	{
		const float4 gust = SharedData::rainRefractionSettings.Gust;
		// Horizontal distance: a sheet shows side on across the land; overhead the eye looks up it end on, where it reads
		// only as the rain thickening and easing
		const float shapes = smoothstep(GustNearDistance, GustFarDistance, length(cameraRelative.xy) * GAME_UNIT_TO_M);
		if (gust.w <= 0.0)
			return 1.0;
		if (shapes <= 0.0)
			return SharedData::rainRefractionSettings.Wind.w;
		const float4 wind = SharedData::rainRefractionSettings.Wind;
		// Leaning with the mean wind, so the swings turn no curtain's top about its foot, which hooks forward near the
		// ground. Zero at the camera's height, where RainRefraction::UpdateGusts reads the gust without it.
		const float height = cameraRelative.z * GAME_UNIT_TO_M;
		const float lean = (height * GustLean + FootReach * (exp(-max(height, 0.0) / FootHeight) - 1.0)) * saturate(wind.z / StormWind);
		// The air the wind has carried along, so the sheets travel with it
		// A larger field is shifted well clear of the gusts' layout, so its sheets fall where the gusts' do not line up
		float2 air = (cameraRelative.xy + FrameBuffer::CameraPosAdjust.xy) * GAME_UNIT_TO_M - gust.xy - MeanWind() * lean + (scale - 1.0) * 7919.0;
		const float3 bendCell = float3(air / (GustBendScale * scale), gust.z / (GustLifetime * scale) * 0.5);
		air += GustBend * scale * float2(GustNoise(bendCell, 0x2C9277B5u), GustNoise(bendCell, 0x9E3779B9u));
		const float2 sheets = GustSheets(air, gust.z, chance, erosion, height, blur, scale);
		const float gathered = max(1.0 + gust.w * (sheets.x * GustGathering - sheets.y * GustWake), 0.0);
		return lerp(wind.w, gathered, shapes);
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
	static const float GroundViewHeight = 128.0;  // Eye height over the ground the drop shows, in game units (about 1.8 m)

	/**
	 * @brief Light a drop passes on from behind it: a drop seen at a pixel or less averages its inverted ~165 degree view
	 * around the view direction. Above the horizon that is the sky, below it the ground, which returns only its albedo's
	 * share of the sky's light. The sky's light is the weather's ambient averaged over all directions: its directional
	 * part leans hard towards a low sun and would turn drops white looking towards it and black looking away, where the
	 * sky behind them is as bright. At night the boosted ambient fill does not make them glow.
	 * @param direction View direction from the camera through the drop.
	 * @return Linear radiance.
	 */
	float3 SkyLight(float3 direction)
	{
		const float sky = smoothstep(-HorizonBlend, HorizonBlend, direction.z);
		// The ambient is first order, so opposite directions average to its mean over the sphere
		const float3 ambient = 0.5 * (SharedData::GetAmbient(float3(0.0, 0.0, 1.0)) + SharedData::GetAmbient(float3(0.0, 0.0, -1.0)));
		return lerp(GroundAlbedo, 1.0, sky) * ColorManagement::SceneToLinear(Color::Ambient(max(0.0, ambient)));
	}
#endif
}

#endif
