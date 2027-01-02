#ifndef REAL_RAIN_RAINDROP_HLSLI
#define REAL_RAIN_RAINDROP_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

// Where the drop sizes read the rain rate and storminess from. A stage that takes no shared view names its own values
#ifndef REAL_RAIN_SIZE_SETTINGS
#	define REAL_RAIN_SIZE_SETTINGS SharedData::realRainSettings
#endif

/**
 * Rain model shared by the near drops (Particle.hlsl), the shells (Layers.hlsl) and the curtains (Curtains.hlsl): drop
 * sizes, fall speeds, drop counts, light blocked, and the gust field.
 */
namespace Raindrop
{
	// Streak exposure at MotionStretch 1: a 180 degree shutter at 25 fps, close to the eye's integration time. Streaks follow
	// the measured rain motion, so they keep their length at any frame rate
	static const float ShutterTime = 1.0 / 50.0;
	// One arcminute (20/20 vision). A pixel spans several, so drops are shaded with the coverage the eye would resolve,
	// not diluted over the whole pixel
	static const float EyeAcuity = 2.909e-4;  // radians

	// Drop size distribution N(D) = N0 exp(-lambda D), lambda = a R^-0.21 per mm at rain rate R in mm/h.
	// a = 4.1 for steady rain (Marshall-Palmer), 3.0 for thunderstorms (Joss et al. 1968, more large drops).
	// Truncated to 0.5 mm (smaller never shows) and 5 mm (larger drops break up)
	static const float SteadySlope = 4.1;         // Mirrors kSteadySlope
	static const float StormSlope = 3.0;          // Mirrors kStormSlope
	static const float SteadyIntercept = 8000.0;  // Mirrors kSteadyIntercept: Marshall-Palmer N0, drops per m^3 per mm of diameter
	static const float MinimumDiameter = 0.5;     // Mirrors kMinimumDiameter
	static const float MaximumDiameter = 5.0;     // Mirrors kMaximumDiameter

	float RainRate()
	{
		return max(REAL_RAIN_SIZE_SETTINGS.RainRate, 0.1);
	}

	/** @brief Lambda in 1/mm at the current rain rate, blended from steady to storm by storminess. */
	float DiameterRate()
	{
		return lerp(SteadySlope, StormSlope, saturate(REAL_RAIN_SIZE_SETTINGS.Storminess)) * pow(RainRate(), -0.21);
	}

	/**
	 * @brief N0 in drops per m^3 per mm of diameter. Keeps steady rain's drop count in [MinimumDiameter, MaximumDiameter]
	 * for every storminess, so storms only shift sizes. A real storm N0 (1400) would hold about half the drops and read
	 * lighter.
	 */
	float InterceptDensity()
	{
		const float steady = SteadySlope * pow(RainRate(), -0.21);
		const float count = SteadyIntercept / steady * (exp(-steady * MinimumDiameter) - exp(-steady * MaximumDiameter));
		const float l = DiameterRate();
		return count * l / max(exp(-l * MinimumDiameter) - exp(-l * MaximumDiameter), 1e-6);
	}
	static const float ReferenceDiameter = 0.92;  // Mirrors kReferenceDiameter. mm: the drop the engine's fall speed stands for (mean speed in heavy rain)
	static const float SpeedSteps = 8.0;          // Mirrors RainModel::kFallSpeedSteps

	// Sphere-averaged Schlick terms for water: light a sub-pixel drop transmits (two interfaces) and reflects
	static const float MeanTransmittance = 0.883;
	static const float MeanReflectance = 0.067;

	/** @brief Terminal fall speed in m/s for a diameter in mm (Gunn-Kinzer fit, Atlas et al. 1973). */
	float TerminalVelocity(float diameter)
	{
		return 9.65 - 10.3 * exp(-0.6 * diameter);
	}

	/**
	 * @brief Diameter in mm for uniform u in [0, 1), from the size distribution truncated to [minimum, maximum].
	 * @param inverseRate 1 / DiameterRate().
	 * @param span 1 - exp(-rate * (maximum - minimum)), the share of the untruncated distribution the range holds.
	 * Callers drawing many drops from one range pass both once, so a drop costs no division.
	 */
	float SampleDiameter(float u, float minimum, float inverseRate, float span)
	{
		// log(x) = log2(x) * ln 2; the ln 2 folds into the factor, which callers hold fixed over many drops
		return minimum - log2(1.0 - u * span) * (0.69314718 * inverseRate);
	}

	/** @brief Diameter in mm for uniform u in [0, 1), from the size distribution truncated to [minimum, maximum]. */
	float SampleDiameter(float u, float minimum, float maximum)
	{
		const float rate = DiameterRate();
		return SampleDiameter(u, minimum, 1.0 / rate, 1.0 - exp(-rate * (maximum - minimum)));
	}

	/**
	 * @brief Diameter in mm drawn in proportion to cross-section, N(D) D^2, truncated to [minimum, maximum]. Used where a
	 * few drops stand for the visible rain: small drops are numerous but nearly invisible, and the shells carry the count.
	 * @param seed Hash input for the drop's draws.
	 */
	float SampleVisibleDiameter(uint3 seed, float minimum, float maximum)
	{
		// N(D) D^2 is a gamma distribution of shape 3: the sum of three exponential draws. Out-of-range draws (~1 in 11) retry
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
		const float rate = DiameterRate();
		const float range = maximum - minimum;
		const float tail = exp(-rate * range);
		return minimum + 1.0 / rate - range * tail / (1.0 - tail);
	}

	/** @brief Fall speed relative to the reference drop, rounded to 1 / SpeedSteps so its extra fall wraps with the fall phase. */
	float SpeedScale(float diameter)
	{
		return max(1.0, round(TerminalVelocity(diameter) / TerminalVelocity(ReferenceDiameter) * SpeedSteps)) / SpeedSteps;
	}

	/** @brief Drops per m^3 with diameters between minimum and maximum. */
	float NumberDensity(float minimum, float maximum)
	{
		const float rate = DiameterRate();
		return InterceptDensity() / rate * (exp(-rate * minimum) - exp(-rate * maximum));
	}

	/** @brief Summed cross-section in m^2 per m^3 of drops between minimum and maximum: the light one metre of rain blocks. */
	float CrossSection(float minimum, float maximum)
	{
		// Integral of D^2 exp(-lambda D) dD, times pi / 4, in mm^2
		const float l = DiameterRate();
		const float lower = exp(-l * minimum) * (minimum * minimum / l + 2.0 * minimum / (l * l) + 2.0 / (l * l * l));
		const float upper = exp(-l * maximum) * (maximum * maximum / l + 2.0 * maximum / (l * l) + 2.0 / (l * l * l));
		return InterceptDensity() * 0.25 * Math::PI * (lower - upper) * 1e-6;
	}

	// Gusts gather rain into sheets that drift with the wind. Each sheet forms quickly as a sharp band across the wind, then
	// spreads and fades. From afar a sheet shows as a shape; near the camera it's felt as the rain thickening and being
	// pushed sideways, so close rain takes the gust at the camera instead. Mirrored on the CPU by GustField in RainModel.cpp.
	static const float GustCell = 300.0;         // m: grid square size; at most one sheet per square per lifetime
	static const float GustChance = 0.65;        // Share of squares that form a sheet each lifetime
	static const float GustLifetime = 60.0;      // s
	static const float GustMinLength = 120.0;    // m, half length across the wind
	static const float GustMaxLength = 280.0;    // m, half length; below GustCell so the 3x3 squares around a point hold every sheet over it
	static const float GustThickness = 25.0;     // m, depth along the wind when it forms
	static const float GustSpread = 2.0;         // Depth grows by this many times over the lifetime
	static const float GustBow = 0.08;           // The middle leads the tips by this share of the half length
	static const float GustTipDepth = 0.3;       // Depth at the tips, as a share of the middle's
	static const float GustNearDistance = 10.0;  // m: closer than this, rain takes the gust at the camera
	static const float GustFarDistance = 30.0;   // m: farther than this, rain takes the sheet shapes
	// A gust gathers rain into its sheet (up to ~4.5x) and leaves a thinner wake behind it
	static const float GustWake = 0.15;       // Share of rain a full-strength gust removes from its wake
	static const float GustWakeOffset = 2.0;  // Sheet depths upwind of the leading edge where the wake is deepest
	static const float GustWakeLength = 3.0;  // Sheet depths the wake trails over
	static const float GustGathering = 3.5;
	// Gusts add near drops rather than darkening them; a drop's own opacity takes at most this much of the burst
	static const float DropBurst = 1.5;
	// Sheets bend along their length with large-scale air warping, and lean downwind with height from wind shear
	static const float GustBendScale = 600.0;  // m
	static const float GustBend = 80.0;        // m, max shift
	static const float GustLean = 0.4;         // m of lean per m of height (~22 degrees) at StormWind
	// Behind the leading edge, rain falls out in threads that break off into the wake, like virga
	static const float ThreadWidth = 16.0;    // m between broad threads, across the sheet
	static const float ThreadFine = 7.0;      // m between fine threads
	static const float ThreadLength = 220.0;  // m a thread runs down before it changes
	static const float ThreadBreak = 90.0;    // m into the wake over which threads break off
	static const float ThreadFall = 4.0;      // m/s the threads slide down
	static const float WispReach = 2.0;       // Threads trail out to this many times the trailing depth
	static const float StormWind = 12.0;      // m/s for full lean
	// The downdraft spreads out at the ground, hooking the curtain's foot forward like a J. Ground = camera height
	static const float FootReach = 40.0;    // m the foot is pushed forward
	static const float FootHeight = 60.0;   // m over which the foot curves into the lean
	static const float FootSpread = 1.5;    // The foot widens by this many times its depth at the ground
	static const float SkirtHeight = 25.0;  // m over which that widening fades out
	// Eroded sheets (curtains) ripple: the front bulges a little, in bulges taller than wide, so it never runs as one
	// straight line yet still reads as rain falling straight down
	static const float FrontBillow = 20.0;         // m the front is pushed back and forth
	static const float FrontBillowScale = 120.0;   // m size of the bulges across the sheet
	static const float FrontBillowHeight = 400.0;  // m size of the bulges up the sheet
	static const float FrontBillowTime = 40.0;     // s for the bulges to change
	static const float LeanWobble = 12.0;          // m the lean drifts sideways and back over height
	static const float LeanWobbleScale = 180.0;    // m of height per wobble
	// Fall streaks over the whole of an eroded sheet: the rain thickens and thins in tall bands that slide down at about
	// the drops' fall speed, so a curtain reads as rain falling rather than a hanging veil. Broad enough to show at a few km
	static const float StreakWidth = 45.0;     // m across the sheet
	static const float StreakLength = 400.0;   // m up the sheet
	static const float StreakContrast = 0.35;  // Share the rain thickens and thins by
	static const float StreakFall = 7.0;       // m/s the streaks slide down

	/**
	 * @brief Storm wind swing at a gust time, -1 to 1. Two incommensurate 10-25 s periods so it never repeats.
	 * Must match RainModel::StormSwing.
	 */
	float StormSwing(float time)
	{
		return 0.6 * sin(time * 0.27) + 0.4 * sin(time * 0.63 + 1.3);
	}

	/** @brief Mean wind direction (unit), which the storm swings about. */
	float2 MeanWind()
	{
		const float2 mean = SharedData::realRainSettings.WindSwing.xy;
		return dot(mean, mean) > 1e-6 ? normalize(mean) : float2(1.0, 0.0);
	}

	/** @brief Unit wind direction at a gust time. */
	float2 WindAt(float time)
	{
		const float2 mean = MeanWind();
		float s, c;
		sincos(SharedData::realRainSettings.WindSwing.z * StormSwing(time), s, c);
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
	 * @brief Two independent smooth value noises in [-1, 1] over a unit lattice, from one hash per corner. x is
	 * GustNoise(position, seed). Must match GustField::Noise2 in RainModel.cpp.
	 */
	float2 GustNoise2(float3 position, uint seed)
	{
		const float3 lattice = floor(position);
		const float3 f = position - lattice;
		const float3 u = f * f * (3.0 - 2.0 * f);
		float2 corners[8];
		[unroll] for (uint k = 0; k < 8; ++k)
		{
			const int3 corner = int3(lattice) + int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
			corners[k] = (Random::pcg3d(asuint(corner) ^ seed).xy >> 8) / 8388608.0 - 1.0;
		}
		return lerp(lerp(lerp(corners[0], corners[1], u.x), lerp(corners[2], corners[3], u.x), u.y),
			lerp(lerp(corners[4], corners[5], u.x), lerp(corners[6], corners[7], u.x), u.y), u.z);
	}

	/**
	 * @brief Rain gathered by the sheets over a point (x) and removed by their wakes (y); both 0 away from sheets. A sheet
	 * keeps the heading of the wind it formed in.
	 * @param air Position in the wind-carried air, m.
	 * @param time Gust time, s.
	 * @param chance Share of squares holding a sheet: GustChance, or less for only the strongest.
	 * @param erosion How much the trailing side breaks into threads and the foot spreads; 0 for a clean sheet.
	 * @param height m above the camera, taken as the ground.
	 * @param blur m of view ray a reading stands for. Each sheet's depth is spread over the part of it that crosses the
	 * sheet, keeping its total rain, so a reading sees the average over its stretch instead of hitting or missing the core.
	 * Looking along a sheet the ray doesn't cross it, so it isn't spread sideways into copies.
	 * @param scale Size and lifetime multiplier: 1 for gusts, more for storm cells. Heights are unscaled.
	 * @param footprint m across the view the reading covers (a pixel's width there). Sheets are spread at least this much
	 * and threads finer than it fade to their average, instead of aliasing into hard stripes.
	 * @param rayDirection Horizontal direction of the view ray; zero spreads sheets by the whole blur whatever their heading.
	 * @param fallDelay s the rain here took to fall from the cloud. A sheet's life is read that long ago, so its rain front
	 * comes down from the cloud as it starts, and its top peels off the cloud base and falls out as it ends.
	 */
	float2 GustSheets(float2 air, float time, float chance, float erosion, float height, float blur = 0.0, float scale = 1.0, float footprint = 0.0,
		float2 rayDirection = 0.0, float fallDelay = 0.0)
	{
		const float cell = GustCell * scale;
		const float lifetime = GustLifetime * scale;
		const int2 home = int2(floor(air / cell));
		float2 sheets = 0.0;
		// A loop, not unrolled: unrolled, the curtain trace's two calls inline 18 copies and take minutes to compile
		[loop] for (uint searched = 0; searched < 9; ++searched)
		{
			const int2 square = home + int2(searched % 3, searched / 3) - 1;
			const uint2 squareSeed = asuint(square);
			// Each square runs its own lifetime phase and draws a new sheet every lifetime
			const float phase = GustRandom(uint3(squareSeed, 0x51ED27u)).x;
			const float cycle = (time - fallDelay) / lifetime + phase;
			const float life = frac(cycle);
			const float3 draw = GustRandom(uint3(squareSeed, asuint(int(floor(cycle)))));
			if (draw.z >= chance)
				continue;
			const float3 shape = GustRandom(uint3(squareSeed, asuint(int(floor(cycle))) ^ 0x68E31DA4u));
			const float2 along = WindAt((floor(cycle) - phase) * lifetime);
			const float2 across = float2(-along.y, along.x);
			const float2 offset = air - (float2(square) + draw.xy) * cell;
			const float halfLength = lerp(GustMinLength, GustMaxLength, shape.x) * scale;
			const float side = dot(offset, across) / halfLength;  // 0 at the middle, 1 at the tips
			// Past the tips the sheet and its wake are gone (ends below is 0)
			if (abs(side) >= 1.0)
				continue;
			const float arc = saturate(1.0 - side * side);
			const float billow = erosion * FrontBillow * scale *
			                     GustNoise(float3(dot(offset, across) / (FrontBillowScale * scale), height / FrontBillowHeight, time / FrontBillowTime), squareSeed.x ^ (squareSeed.y * 0x27D4EB2Fu));
			const float depth = dot(offset, along) - GustBow * halfLength * arc - billow;  // m downwind of the leading curve
			// Sharp in front, trailing behind; widens over the lifetime and narrows towards the tips
			const float sheetDepth = GustThickness * scale * (1.0 + GustSpread * life) * lerp(GustTipDepth, 1.0, arc);
			// Foot spread near the ground, mostly forward, keeping the total rain
			const float foot = erosion * FootSpread * exp(-max(height, 0.0) / SkirtHeight);
			const float sharpThickness = sheetDepth * (depth > 0.0 ? 0.6 * (1.0 + 1.2 * foot) : 1.6 * (1.0 + foot));
			const float footShare = 1.0 / (1.0 + 1.1 * foot);
			// Spread over the ray stretch's crossing of the sheet, and at least the pixel's width. Widening a Gaussian
			// and lowering its peak by the same ratio keeps its integral
			const float crossing = any(rayDirection != 0.0) ? blur * abs(dot(rayDirection, along)) * rsqrt(max(dot(rayDirection, rayDirection), EPSILON_LENGTH_SQ)) : blur;
			const float spread = sqrt(crossing * crossing + footprint * footprint);
			const float thickness = sqrt(sharpThickness * sharpThickness + spread * spread);
			float profile = exp(-depth * depth / (thickness * thickness)) * sharpThickness / thickness;
			[branch] if (erosion > 0.0 && depth < 0.0)
			{
				// Threads behind the core, breaking off at varying distances
				const float wispSharp = sharpThickness * WispReach;
				const float wispThickness = sqrt(wispSharp * wispSharp + spread * spread);
				const float wisp = exp(-depth * depth / (wispThickness * wispThickness)) * sharpThickness / wispThickness * WispReach;
				// Break distance never drops below the spread, so wide readings see the breaks averaged
				const float threadWidth = ThreadWidth * scale;
				const float threadFine = ThreadFine * scale;
				const float3 thread = float3(dot(offset, across) + 97.0 * shape.z * threadWidth, height + ThreadFall * time + 53.0 * shape.x * ThreadLength, -depth / max(ThreadBreak * scale, 1.5 * spread));
				// Each octave fades to its mean (0) once a reading spans a third of its spacing
				const float broad = 1.0 - smoothstep(0.2, 0.4, footprint / threadWidth);
				const float fine = 1.0 - smoothstep(0.2, 0.4, footprint / threadFine);
				const float strands = 0.65 * broad * GustNoise(float3(thread.x / threadWidth, thread.y / ThreadLength, thread.z), 0x85EBCA6Bu) +
				                      0.35 * fine * GustNoise(float3(thread.x / threadFine, thread.y / (0.5 * ThreadLength), 2.0 * thread.z), 0xC2B2AE35u);
				// Solid core; threads only in the outer wake. A wide band, so threads are thicker and thinner rain rather
				// than rain and gaps with hard sides
				const float behind = smoothstep(0.5, 1.4, -depth / sharpThickness);
				profile = lerp(profile, wisp * smoothstep(-0.5, 0.6, strands), erosion * behind);
			}
			[branch] if (erosion > 0.0)
			{
				// Fades to the mean once a reading spans a third of the streak spacing, as the threads do
				const float contrast = StreakContrast * erosion * (1.0 - smoothstep(0.2, 0.4, footprint / (StreakWidth * scale)));
				const float3 streakCell = float3(dot(offset, across) / (StreakWidth * scale), (height + StreakFall * time) / StreakLength, 31.0 * shape.z);
				profile *= 1.0 + contrast * GustNoise(streakCell, 0x7FEB352Du);
			}
			// Sheet and wake fade out before the edge of the 3x3 search, so neither is cut off along square edges, which
			// would show as straight vertical lines
			const float searchFade = 1.0 - smoothstep(0.6, 1.0, abs(depth) / cell);
			profile *= footShare * searchFade;
			const float wakeDistance = (depth + GustWakeOffset * sheetDepth) / (GustWakeLength * sheetDepth);
			const float wake = exp(-wakeDistance * wakeDistance) * searchFade;
			const float ends = 1.0 - smoothstep(0.5, 1.0, abs(side));
			// Quick to form, slow to fade; rain is spread over the growing depth
			const float envelope = smoothstep(0.0, 0.12, life) * (1.0 - smoothstep(0.3, 1.0, life)) / (1.0 + GustSpread * life);
			sheets += lerp(0.5, 1.0, shape.y) * envelope * ends * float2(profile, wake);
		}
		return sheets;
	}

	/**
	 * @brief Gust rain multiplier at a point: 1 is the mean, more inside a sheet, less in a wake.
	 * @param cameraRelative Camera-relative world position.
	 * @param chance Share of squares holding a sheet: GustChance, or less for only the strongest.
	 * @param erosion Thread and foot erosion (see GustSheets); 0 for clean sheets.
	 * @param blur m of air the reading covers (see GustSheets).
	 * @param scale Sheet size multiplier (see GustSheets). Each scale is a separate field, offset from the others.
	 * @param footprint m across the view the reading covers (see GustSheets).
	 * @param rayDirection Horizontal view ray direction (see GustSheets).
	 * @param fallDelay s the rain here took to fall from the cloud (see GustSheets).
	 */
	float Gust(float3 cameraRelative, float chance = GustChance, float erosion = 0.0, float blur = 0.0, float scale = 1.0, float footprint = 0.0,
		float2 rayDirection = 0.0, float fallDelay = 0.0)
	{
		const float4 gust = SharedData::realRainSettings.Gust;
		// By horizontal distance: overhead you look up a sheet end-on, so it only reads as rain thickening
		const float shapes = smoothstep(GustNearDistance, GustFarDistance, length(cameraRelative.xy) * GAME_UNIT_TO_M);
		if (gust.w <= 0.0)
			return 1.0;
		if (shapes <= 0.0)
			return SharedData::realRainSettings.Wind.w;
		const float4 wind = SharedData::realRainSettings.Wind;
		// Lean follows the mean wind, so storm swings don't rotate curtain tops about their feet. Zero at camera height,
		// where RealRain::UpdateGusts reads the gust
		const float height = cameraRelative.z * GAME_UNIT_TO_M;
		const float lean = (height * GustLean + FootReach * (exp(-max(height, 0.0) / FootHeight) - 1.0)) * saturate(wind.z / StormWind);
		const float2 world = (cameraRelative.xy + FrameBuffer::CameraPosAdjust.xy) * GAME_UNIT_TO_M;
		// Eroded sheets wobble about the lean with height, so their fronts don't rise as straight slants
		float2 wobble = 0.0;
		[branch] if (erosion > 0.0 && height > 0.0)
		{
			const float3 wobbleCell = float3(world / (GustBendScale * scale), height / LeanWobbleScale);
			wobble = erosion * LeanWobble * saturate(height / LeanWobbleScale) * GustNoise2(wobbleCell, 0x1B873593u);
		}
		// Position in the wind-carried air, so sheets drift with the wind. Larger fields are offset so they don't line up with the gusts
		float2 air = world - gust.xy - MeanWind() * lean + wobble + (scale - 1.0) * 7919.0;
		const float3 bendCell = float3(air / (GustBendScale * scale), gust.z / (GustLifetime * scale) * 0.5);
		air += GustBend * scale * GustNoise2(bendCell, 0x2C9277B5u);
		const float2 sheets = GustSheets(air, gust.z, chance, erosion, height, blur, scale, footprint, rayDirection, fallDelay);
		const float gathered = max(1.0 + gust.w * (sheets.x * GustGathering - sheets.y * GustWake), 0.0);
		return lerp(wind.w, gathered, shapes);
	}

	/**
	 * @brief Share of a streak's area its drop covers over the exposure, once the streak is at least a pixel wide: a drop
	 * of radius r covers pi r^2, spread over the w (L + w) a streak of length L spans.
	 * @param radius Drop radius.
	 * @param length Streak length, same units.
	 * @param width Drawn streak width: the drop's diameter, or the pixel it widens to.
	 */
	float StreakCoverage(float radius, float length, float width)
	{
		return Math::PI * radius * radius / max(width * (length + width), 1e-12);
	}

#if defined(PSHADER) || defined(CSHADER)
	static const float GroundAlbedo = 0.2;        // Typical grass, soil and rock
	static const float HorizonBlend = 0.1;        // sin(elevation) over which the view through a drop turns from ground to sky
	static const float GroundViewHeight = 128.0;  // Eye height over the ground, game units (~1.8 m)

	/**
	 * @brief Light a sub-pixel drop passes on from behind: the average of its inverted ~165 degree view, sky above the
	 * horizon and ground (albedo times sky) below. Uses the ambient's mean over all directions, because its directional
	 * part leans towards a low sun and would turn drops white towards it and black away from it.
	 * @param direction View direction through the drop.
	 * @return Linear radiance.
	 */
	float3 SkyLight(float3 direction)
	{
		const float sky = smoothstep(-HorizonBlend, HorizonBlend, direction.z);
		// First-order ambient: opposite directions average to the sphere mean
		const float3 ambient = 0.5 * (SharedData::GetAmbient(float3(0.0, 0.0, 1.0)) + SharedData::GetAmbient(float3(0.0, 0.0, -1.0)));
		return lerp(GroundAlbedo, 1.0, sky) * ColorManagement::SceneToLinear(Color::Ambient(max(0.0, ambient)));
	}
#endif
}

#endif
