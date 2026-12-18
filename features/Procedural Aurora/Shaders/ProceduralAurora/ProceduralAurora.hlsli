#ifndef __PROCEDURAL_AURORA_DEPENDENCY_HLSL__
#define __PROCEDURAL_AURORA_DEPENDENCY_HLSL__

// Procedural aurora, drawn into the sky dome by Sky.hlsl. Each sky pixel finds where it falls on the aurora ribbons
// (see Render) and shades the curtain there. The vanilla ribbons are culled on the CPU while the feature is on.

namespace ProceduralAurora
{
#if defined(PSHADER)
	static const float FoldStrength = 0.9;  // broad folds and whole-ribbon waves
	static const float RayDetail = 0.85;

	float Hash11(float p)
	{
		p = frac(p * 0.1031);
		p *= p + 33.33;
		p *= p + p;
		return frac(p);
	}

	float Hash21(float2 p)
	{
		float3 p3 = frac(p.xyx * 0.1031);
		p3 += dot(p3, p3.yzx + 33.33);
		return frac((p3.x + p3.y) * p3.z);
	}

	float Noise(float2 p)
	{
		float2 i = floor(p);
		float2 f = frac(p);
		float2 w = f * f * (3.0 - 2.0 * f);
		float a = Hash21(i);
		float b = Hash21(i + float2(1.0, 0.0));
		float c = Hash21(i + float2(0.0, 1.0));
		float d = Hash21(i + float2(1.0, 1.0));
		return lerp(lerp(a, b, w.x), lerp(c, d, w.x), w.y);
	}

	// Value noise plus its derivative along x
	float2 NoiseDx(float2 p)
	{
		float2 i = floor(p);
		float2 f = frac(p);
		float2 w = f * f * (3.0 - 2.0 * f);
		float dw = 6.0 * f.x * (1.0 - f.x);
		float a = Hash21(i);
		float b = Hash21(i + float2(1.0, 0.0));
		float c = Hash21(i + float2(0.0, 1.0));
		float d = Hash21(i + float2(1.0, 1.0));
		float value = lerp(lerp(a, b, w.x), lerp(c, d, w.x), w.y);
		float dx = lerp(b - a, d - c, w.y) * dw;
		return float2(value, dx);
	}

	// Three-octave fbm plus its derivative along x
	float2 FbmDx(float2 p)
	{
		float2 result = 0.0;
		float amplitude = 0.5;
		float scale = 1.0;
		[unroll] for (int i = 0; i < 3; i++)
		{
			float2 n = NoiseDx(p);
			result += amplitude * float2(n.x, n.y * scale);
			p = p * 2.03 + float2(17.1, 3.7);
			scale *= 2.03;
			amplitude *= 0.5;
		}
		return result / 0.875;
	}

	float Fbm2(float2 p)
	{
		return (0.5 * Noise(p) + 0.25 * Noise(p * 2.03 + float2(17.1, 3.7))) / 0.75;
	}

	// Each octave fades to its mean once it is finer than about a pixel, so distant rays do not sparkle
	float Rays(float x, float t, float pixelWidth, float sharpnessScale)
	{
		float rays = 0.0;
		float octaveScale[3] = { 1.0, 2.37, 5.11 };
		float octaveWeight[3] = { 0.55, 0.30, 0.15 };
		float octaveSharpness[3] = { 6.0, 8.0, 11.0 };
		float octaveSpeed[3] = { 0.05, 0.1, 0.2 };

		[unroll] for (int i = 0; i < 3; i++)
		{
			float scale = octaveScale[i];
			float lod = saturate(1.5 - pixelWidth * scale * 1.5);
			float sharpness = octaveSharpness[i] * sharpnessScale;
			float octave = 1.0 / (sharpness + 1.0);
			[branch] if (lod > 0.0)
			{
				float ridge = 1.0 - abs(Noise(float2(x * scale + 11.3 * i, t * octaveSpeed[i])) * 2.0 - 1.0);
				octave = lerp(octave, pow(saturate(ridge), sharpness), lod);
			}
			rays += octaveWeight[i] * octave;
		}
		return rays * 2.2;
	}

	// The middle and lower edge colors arrive as OKLCh, so the lower edge tint can blend through hue. The middle and top
	// colors also arrive in display space, converted once on the CPU (see ProceduralAurora::GetCommonBufferData).
	float3 LchToLab(float3 lch)
	{
		float s, c;
		sincos(lch.z, s, c);
		return float3(lch.x, lch.y * c, lch.y * s);
	}

	float3 OkLabToLinear(float3 lab)
	{
		float l = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
		float m = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
		float s = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;
		l = l * l * l;
		m = m * m * m;
		s = s * s * s;
		return max(float3(
					   4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
					   -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
					   -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s),
			0.0);
	}

	// The sky dome is shaded in display space
	float3 OkLabToDisplay(float3 lab)
	{
		return pow(OkLabToLinear(lab), 1.0 / 2.2);
	}

	// One curtain, shaded as glowing gas lit from its lower edge. Time runs through the noise rather than along the
	// curtain, so the pattern evolves in place instead of sliding sideways.
	// u: position along the ribbon, uWidth: its screen-space width, h: 0 lower edge .. 1 upper edge,
	// mask: fade toward the ribbon ends, zenith: 0 horizon .. 1 straight up, far: 0 near .. 1 far away, surge: 0 calm .. 1 breakup.
	// Returns display-space color.
	float3 Shade(float u, float uWidth, float ribbon, float h, float mask, float zenith, float far, float surge)
	{
		const float storm = SharedData::proceduralAuroraSettings.BodyColor.w;  // 0 quiet night .. 1 great storm
		const float t = SharedData::proceduralAuroraSettings.Time;
		const float seed = SharedData::proceduralAuroraSettings.Seed;
		const float brightness = SharedData::proceduralAuroraSettings.Brightness * lerp(0.85, 1.0, storm) * (1.0 + 0.6 * surge);
		// Seen from straight below, a curtain would read as a stripe, so soften it there
		const float softness = saturate(SharedData::proceduralAuroraSettings.Softness + zenith * 0.6 + far * 0.35);
		const float haze = SharedData::proceduralAuroraSettings.Atmosphere.y;
		const float nebula = SharedData::proceduralAuroraSettings.Atmosphere.z;

		const float rseed = frac(seed * 0.0713 + ribbon * 0.317) * 64.0;  // small, so noise coordinates keep precision

		// Quiet nights dim some ribbons
		float ribbonRoll = Hash11(ribbon * 12.9898 + seed * 78.233);
		float ribbonStrength = lerp(0.55, 1.0, smoothstep(lerp(0.45, -0.2, storm), lerp(0.75, 0.15, storm), ribbonRoll)) * lerp(0.8, 1.15, Hash11(ribbon * 4.17 + seed * 3.31));

		// Broad folds: where the bend compresses the curtain, the sheet is seen edge-on and brightens
		const float foldStrength = FoldStrength * lerp(0.7, 1.2, storm);
		float2 fold = FbmDx(float2(u * 0.4 + rseed + t * 0.03, t * 0.03));  // folds evolve and travel along the arc
		float xs = u + (fold.x - 0.5) * 1.8 * foldStrength;
		float compression = abs(1.0 + fold.y * 0.4 * 1.8 * foldStrength);
		float foldGlow = clamp(1.0 / max(compression, 0.35), 0.55, 1.8);

		float meander = smoothstep(0.25, 0.75, Fbm2(float2(u * 0.18 + rseed * 2.3 + t * 0.005, t * 0.01)));
		float edge = 0.04 + 0.08 * Noise(float2(xs * 0.9 + rseed, t * 0.03)) + 0.22 * meander * FoldStrength;
		const float d = h - edge;

		// Patches of activity along the ribbon with dark gaps between them, wider on stormy nights
		float activity = smoothstep(lerp(0.5, 0.15, storm), lerp(0.85, 0.55, storm), Fbm2(float2(u * 0.5 + rseed * 1.7, t * 0.015)));
		activity = lerp(ribbon == 0.0 ? lerp(lerp(0.65, 0.4, storm), 0.12, zenith) : lerp(0.15, 0.04, zenith), 1.0, activity * sqrt(activity));  // the lead arc only breaks up overhead

		// Faint glow around the band, cheap and gas free
		float3 shaded = 0.0;
		const float ends = saturate(mask) * saturate(mask);
		const float rim = smoothstep(-0.4, -0.15, h) * (1.0 - smoothstep(0.95, 1.2, h)) * ends * ribbonStrength * foldGlow * brightness * activity * (1.0 + 0.4 * far);
		shaded += SharedData::proceduralAuroraSettings.BodyDisplayColor * ((exp(-abs(d - 0.15) * 2.2) * 0.18 + exp(-abs(d - 0.3) * 1.3) * 0.08) * haze * rim);
		shaded += SharedData::proceduralAuroraSettings.CrownColor.xyz * (exp(-abs(d - 0.85) * 1.6) * nebula * lerp(0.06, 0.12, storm) * rim);

		const float borderStart = -0.07 - 0.05 * softness;
		const float gasLift = lerp(0.12, 0.22, softness);
		// Below the reach of the gas wisps the border is 0 whatever the gas, so skip the gas noise there
		[branch] if (d + 0.5 * gasLift > borderStart)
		{
			// Domain-warped noise for the gas, drifting upwards
			float2 p = float2(xs * 3.0 + rseed, h * 1.4);
			float2 q = float2(Noise(p * 0.6 + float2(0.0, -t * 0.035)), Noise(p * 0.6 + float2(3.1, 7.7 - t * 0.045)));
			float gas = Fbm2(p + (q - 0.5) * 2.0 + float2(0.0, -t * 0.06));
			float smoke = smoothstep(0.3, 0.72, gas);

			float border = smoothstep(borderStart, 0.035 + 0.03 * softness + 0.06 * zenith, d + (saturate(gas) - 0.5) * gasLift);
			[branch] if (border > 0.0)
			{
				float hp = max(d, 0.0);

				// Ragged fade toward the ribbon ends
				mask = pow(saturate(mask), 1.0 + softness);
				[branch] if (mask < 1.0)
					mask *= lerp(Noise(float2(u * 3.0 + rseed, h * 2.0 - t * 0.03)), 1.0, mask * mask);

				// Soft vertical structure: long faint rays that only vary along the curtain
				// Rays slide along the curtain, each ribbon its own way, faster on stormy nights
				const float slide = frac(t / 4096.0) * 4096.0 * lerp(0.25, 0.7, storm) * (Hash11(ribbon * 7.31 + seed) > 0.5 ? 1.0 : -1.0);
				float s1 = 1.0 - abs(Noise(float2(xs * 7.0 + rseed + slide * 0.35, t * 0.03)) * 2.0 - 1.0);
				float s2 = 1.0 - abs(Noise(float2(xs * 19.0 + rseed * 1.7 - slide * 0.25, t * 0.03)) * 2.0 - 1.0);
				// Stripes finer than a pixel fade to their average, so small or low-res views don't sparkle
				const float fine = saturate(1.5 - uWidth * 7.0 * 1.5);
				s1 = lerp(0.33, s1 * s1, fine);
				s2 = lerp(0.33, s2 * s2, saturate(1.5 - uWidth * 19.0 * 1.5));
				// Far curtains lose their ray detail to distance
				float stripes = lerp(0.18 + 1.05 * s1 + 0.45 * s2, 0.62, far * 0.7);

				// Sharp ray streaks, only paid for when the slider asks for them
				const float rayStrength = SharedData::proceduralAuroraSettings.RayStrength * lerp(0.7, 1.15, storm);
				float rays = 0.0;
				[branch] if (rayStrength > 0.01)
				{
					float rayFrequency = 28.0 * RayDetail * SharedData::proceduralAuroraSettings.CurtainSize;
					float rayCoord = (xs + (q.x - 0.5) * 0.05 * saturate(h)) * rayFrequency + rseed * 3.0;
					rays = Rays(rayCoord, t, uWidth * rayFrequency * max(compression, 0.05), lerp(0.5, 0.3, softness));
					rays *= 0.3 + 1.4 * smoothstep(0.3, 0.8, Noise(float2(rayCoord / 7.0 + 3.1, t * 0.03)));
				}

				// Light fades up the curtain; rays and stripes carry it higher
				float decay = (2.0 - 0.8 * saturate(stripes - 0.5 + rays * rayStrength) * (0.4 + 0.6 * smoke)) * lerp(1.0, 1.15, softness);
				// Ends below the h < 1.2 cut-off in Render
				float curtainTop = (1.0 - smoothstep(0.4 - 0.1 * softness, 0.9, hp + (saturate(gas) - 0.5) * 0.35)) * (1.0 - smoothstep(0.85, 1.1, h));
				float curtain = exp(-hp * decay) * curtainTop * (0.35 + 0.65 * smoke) * 1.3 * stripes * (lerp(0.75, 0.65, softness) + rayStrength * 0.5 * rays);
				// Pulses of light climb the rays
				curtain *= 0.75 + (0.5 + 0.3 * surge) * lerp(0.5, Noise(float2(xs * 7.0 + rseed + slide * 0.35, hp * 2.5 - t * 0.12)), fine);
				// Bright, thin lower edge that flares in places; seen face-on overhead it widens and dims
				float edgeFlare = smoothstep(0.2, 0.8, Noise(float2(xs * 0.8 + rseed + 11.0, t * 0.02)));
				float band = exp(-hp * lerp(14.0, 8.0, zenith)) * (0.45 + 0.55 * smoke) * (0.8 + 0.2 * saturate(rays + stripes - 0.6)) * lerp(0.35, lerp(1.9, 1.1, zenith), edgeFlare);
				// Bright knots run along the edge like a fuse
				band *= lerp(0.75, 1.6, smoothstep(0.55, 0.85, Noise(float2(xs * 3.0 + rseed + slide * 0.1, rseed + 7.0))));
				float glow = exp(-hp * 1.1) * curtainTop * (0.35 + 0.65 * smoke) * haze * 0.3;
				// Top color glow
				const float crownStart = SharedData::proceduralAuroraSettings.CrownColor.w;
				float crown = smoothstep(crownStart * 0.6, crownStart + 0.6, hp) * (1.0 - smoothstep(0.6, 1.15, hp + (saturate(gas) - 0.5) * 0.2)) * (1.0 - smoothstep(0.9, 1.15, h)) * (0.75 + 0.25 * smoke) * nebula * lerp(0.3, 0.7, storm);

				float pulse = 0.85 + 0.15 * Noise(float2(xs * 2.5 + rseed, t * 0.08));
				// Now and then a surge of light runs along the arc
				pulse *= 1.0 + lerp(0.4, 1.0, storm) * smoothstep(0.62, 0.95, Noise(float2(u * 0.25 + slide * 0.05, rseed + 3.0)));
				float intensity = border * activity * pulse * foldGlow * ribbonStrength * lerp(1.0, 0.7, zenith) * brightness;

				// The top color is added as its own light rather than blended through the hue range, which would show
				// rainbow stripes between distant hues
				float fringe = saturate((1.0 - smoothstep(0.02, 0.2, hp + (gas - 0.5) * 0.1)) * SharedData::proceduralAuroraSettings.FringeColor.w * lerp(0.45, 1.25, storm) * Noise(float2(xs * 0.9 + rseed + 5.0, t * 0.02)));
				float up = smoothstep(crownStart, crownStart + 0.5, hp);
				// Green gives way where the red takes over, so the two don't mix to brown
				float lowerLight = curtain * (1.0 - 0.45 * up) + band + glow * (1.0 - 0.7 * up);
				float upperLight = crown + glow * 0.6 * up;
				// Only the tinted lower band needs a per-pixel conversion; elsewhere the middle color is used as converted
				float3 lowerColor = SharedData::proceduralAuroraSettings.BodyDisplayColor;
				[branch] if (fringe > 0.0)
					lowerColor = OkLabToDisplay(LchToLab(lerp(SharedData::proceduralAuroraSettings.BodyColor.xyz, SharedData::proceduralAuroraSettings.FringeColor.xyz, fringe)));
				// The brightest part of the edge runs hot and pales a little
				lowerColor = lerp(lowerColor, 1.0, saturate(band * lerp(0.12, 0.04, zenith)));
				// Breakups paint the lower edge pink
				lowerColor = lerp(lowerColor, float3(0.95, 0.4, 0.75) * max(lowerColor.g, 0.5), surge * 0.6 * (1.0 - smoothstep(0.0, 0.12, hp)));
				float3 color = (lowerColor * lowerLight + SharedData::proceduralAuroraSettings.CrownColor.xyz * upperLight) * intensity;

				// Soft limit so bright folds keep their hue instead of clipping to white
				float peak = max(color.r, max(color.g, color.b));
				color /= 1.0 + peak * 0.8;

				// Near curtains stay bright and crisp, far ones sink into their haze
				shaded += color * (mask * lerp(1.0, 0.8, softness) * lerp(1.0, 0.8, far));
			}
		}
		return shaded;
	}
	// Ribbon layout traced from the vanilla aurora meshes (meshes\sky\skyrimaurora*.nif). Each ribbon runs one way
	// around the sky, so its edges are stored as elevations sampled evenly by azimuth: one lookup per ribbon, no seams.
	static const uint RibbonCount = 5;
	static const uint RibbonPoints = 24;
	static const float UPerRadian = 1.5;  // pattern density along a ribbon, per radian of its lower edge
	static const float PatternScale = 0.8;
	static const float HeightScale = 1.15;  // curtains are taller than the vanilla ribbons; the lower edge stays put
	static const float TopCap = 1.4;        // highest elevation a grown upper edge may reach, keeping clear of the zenith
	// x: start azimuth (radians, clockwise from north), y: azimuth span, z/w: elevation bounds for a quick reject
	static const float4 RibbonRange[RibbonCount] = {
		float4(-7.95048, 6.14505, 0.37891, 1.57945),
		float4(-1.50435, 2.83411, 0.18368, 0.92936),
		float4(-1.13323, 1.85635, 0.14106, 0.61399),
		float4(1.48162, 3.03386, 0.20890, 1.24834),
		float4(-4.92460, 2.83661, 0.15720, 0.76510)
	};
	// x: lower edge elevation, y: upper edge elevation (radians), z: distance along the lower edge times UPerRadian
	static const float3 RibbonTable[RibbonCount * RibbonPoints] = {
		// ribbon 0
		float3(0.49331, 0.71438, 0.0000), float3(0.58937, 0.86336, 0.3720), float3(0.68868, 0.97647, 0.7258), float3(0.78446, 1.05185, 1.0549),
		float3(0.85950, 1.09901, 1.3494), float3(0.90078, 1.12119, 1.6116), float3(0.90796, 1.12335, 1.8591), float3(0.88673, 1.11351, 2.1106),
		float3(0.84424, 1.09955, 2.3776), float3(0.79336, 1.09130, 2.6612), float3(0.75618, 1.10077, 2.9525), float3(0.75680, 1.13733, 3.2435),
		float3(0.80386, 1.20286, 3.5365), float3(0.88116, 1.28696, 3.8266), float3(0.96097, 1.37025, 4.0963), float3(1.02428, 1.43650, 4.3343),
		float3(1.06505, 1.47546, 4.5441), float3(1.08301, 1.48016, 4.7365), float3(1.07810, 1.44981, 4.9249), float3(1.04762, 1.38863, 5.1246),
		float3(0.98403, 1.29724, 5.3556), float3(0.87364, 1.15851, 5.6461), float3(0.70390, 0.93774, 6.0251), float3(0.48714, 0.63762, 6.4883),
		// ribbon 1
		float3(0.28759, 0.41008, 0.0000), float3(0.29577, 0.44456, 0.1774), float3(0.30462, 0.47951, 0.3545), float3(0.31934, 0.51991, 0.5318),
		float3(0.34844, 0.57281, 0.7118), float3(0.39313, 0.63388, 0.8966), float3(0.44259, 0.68808, 1.0810), float3(0.48517, 0.72963, 1.2582),
		float3(0.51699, 0.76523, 1.4272), float3(0.53832, 0.79613, 1.5900), float3(0.54927, 0.81368, 1.7490), float3(0.54904, 0.81273, 1.9066),
		float3(0.53536, 0.79429, 2.0662), float3(0.50432, 0.75646, 2.2332), float3(0.45574, 0.69783, 2.4126), float3(0.40150, 0.63059, 2.5993),
		float3(0.35876, 0.57444, 2.7825), float3(0.33281, 0.53691, 2.9607), float3(0.31696, 0.51268, 3.1374), float3(0.30445, 0.49308, 3.3144),
		float3(0.29228, 0.46991, 3.4920), float3(0.27912, 0.44022, 3.6704), float3(0.26434, 0.40691, 3.8499), float3(0.24825, 0.37302, 4.0303),
		// ribbon 2
		float3(0.21645, 0.31312, 0.0000), float3(0.22030, 0.32917, 0.1183), float3(0.22370, 0.34527, 0.2365), float3(0.22651, 0.36165, 0.3546),
		float3(0.22885, 0.37817, 0.4726), float3(0.23088, 0.39386, 0.5905), float3(0.23283, 0.40708, 0.7084), float3(0.23497, 0.41643, 0.8262),
		float3(0.23776, 0.42264, 0.9440), float3(0.24202, 0.42982, 1.0617), float3(0.24876, 0.44480, 1.1796), float3(0.25777, 0.47152, 1.2976),
		float3(0.26583, 0.49978, 1.4152), float3(0.26844, 0.50882, 1.5320), float3(0.26442, 0.49162, 1.6489), float3(0.25675, 0.46265, 1.7665),
		float3(0.24889, 0.43769, 1.8843), float3(0.24241, 0.41915, 2.0021), float3(0.23737, 0.40151, 2.1200), float3(0.23327, 0.38175, 2.2378),
		float3(0.22953, 0.36153, 2.3558), float3(0.22568, 0.34288, 2.4739), float3(0.22138, 0.32576, 2.5921), float3(0.21668, 0.30930, 2.7105),
		// ribbon 3
		float3(0.31596, 0.50836, 0.0000), float3(0.36664, 0.60755, 0.2013), float3(0.41265, 0.70869, 0.3969), float3(0.45132, 0.80033, 0.5857),
		float3(0.48188, 0.86363, 0.7682), float3(0.50503, 0.89162, 0.9458), float3(0.52359, 0.89848, 1.1203), float3(0.54195, 0.90937, 1.2929),
		float3(0.56305, 0.94163, 1.4642), float3(0.58562, 0.99188, 1.6337), float3(0.60536, 1.03745, 1.8001), float3(0.61814, 1.05654, 1.9632),
		float3(0.62167, 1.04782, 2.1243), float3(0.61510, 1.02413, 2.2858), float3(0.59811, 0.99573, 2.4503), float3(0.57069, 0.96305, 2.6203),
		float3(0.53355, 0.91612, 2.7977), float3(0.48919, 0.84475, 2.9826), float3(0.44248, 0.75436, 3.1727), float3(0.39895, 0.66241, 3.3647),
		float3(0.36147, 0.58036, 3.5568), float3(0.32886, 0.50854, 3.7493), float3(0.29806, 0.44291, 3.9431), float3(0.26719, 0.37983, 4.1386),
		// ribbon 4
		float3(0.22767, 0.32473, 0.0000), float3(0.23491, 0.34757, 0.1804), float3(0.24127, 0.37176, 0.3604), float3(0.24666, 0.39761, 0.5401),
		float3(0.25158, 0.42295, 0.7195), float3(0.25663, 0.44449, 0.8987), float3(0.26242, 0.46190, 1.0778), float3(0.26946, 0.47920, 1.2565),
		float3(0.27805, 0.50131, 1.4351), float3(0.28807, 0.53065, 1.6134), float3(0.29883, 0.56647, 1.7912), float3(0.30909, 0.60260, 1.9684),
		float3(0.31743, 0.62695, 2.1448), float3(0.32274, 0.63047, 2.3206), float3(0.32452, 0.61520, 2.4960), float3(0.32287, 0.59097, 2.6713),
		float3(0.31812, 0.56662, 2.8471), float3(0.31057, 0.54292, 3.0233), float3(0.30035, 0.51382, 3.2004), float3(0.28750, 0.47584, 3.3785),
		float3(0.27196, 0.43222, 3.5578), float3(0.25366, 0.38750, 3.7386), float3(0.23272, 0.34324, 3.9208), float3(0.21002, 0.29918, 4.1045)
	};

	// Distant arcs near the horizon: copies of lower ribbons turned to the other side of the sky.
	// x: ribbon to copy, y: azimuth turn (radians), z: elevation scale, w: pattern seed
	static const uint DistantCount = 2;
	static const float4 DistantArcs[DistantCount] = {
		float4(1.0, 3.14159, 0.42, 6.0),
		float4(4.0, 3.14159, 0.42, 7.0)
	};
	// Curtains in the order the Curtains setting adds them: the large ribbons first, the faint distant arcs last
	static const uint CurtainOrder[RibbonCount + DistantCount] = { 0, 3, 1, 4, 2, 5, 6 };
	static const float DistantPatternScale = 1.6;
	static const float DistantBrightness = 0.6;
	static const float WaveAmplitude = 0.1;  // radians
	static const float WaveDensity = 2.5;

	float CatmullRom(float p0, float p1, float p2, float p3, float t)
	{
		return 0.5 * (2.0 * p1 + (p2 - p0) * t + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t * t + (3.0 * (p1 - p2) + p3 - p0) * t * t * t);
	}

	// Elevation bounds of a ribbon whose curtains are grown by size. RibbonRange covers size 1: from the wisps 0.4 below
	// the lower edge to h 1.2, so a size above 1 widens the bounds by the extra height, a third of it below.
	float2 RibbonBounds(float4 range, float size)
	{
		const float growth = (range.w - range.z) * max(size - 1.0, 0.0);
		return float2(range.z - growth / 3.0, min(range.w + growth, 1.5708));
	}

	// size: curtain height relative to the default.
	// Returns x: u, y: h (0 lower edge .. 1 upper edge, may run past either), z: fade toward the ends (0 off the ribbon)
	float3 LookupRibbon(uint i, float azimuth, float elevation, float size)
	{
		const float4 range = RibbonRange[i];
		const float2 bounds = RibbonBounds(range, size);
		if (elevation < bounds.x || elevation > bounds.y)
			return 0.0;
		float a = azimuth - range.x;
		a -= 6.2831853 * floor(a / 6.2831853);
		const float s = a / range.y;  // 0 .. 1 along the ribbon
		if (s > 1.0)
			return 0.0;

		const float f = s * (RibbonPoints - 1);
		const uint k = min((uint)f, RibbonPoints - 2);
		const float t = f - k;
		const uint base = i * RibbonPoints;
		const float3 p1 = RibbonTable[base + k];
		const float3 p2 = RibbonTable[base + k + 1];
		const float3 p0 = RibbonTable[base + (k > 0 ? k - 1 : k)];
		const float3 p3 = RibbonTable[base + min(k + 2, RibbonPoints - 1)];
		const float lower = CatmullRom(p0.x, p1.x, p2.x, p3.x, t);
		const float vanillaUpper = CatmullRom(p0.y, p1.y, p2.y, p3.y, t);
		const float upper = min(lower + (vanillaUpper - lower) * HeightScale * size, max(vanillaUpper, TopCap));
		const float h = (elevation - lower) / max(upper - lower, 0.02);
		const float ends = smoothstep(0.0, 0.07, s) * (1.0 - smoothstep(0.93, 1.0, s));
		return float3(lerp(p1.z, p2.z, t) * PatternScale, h, ends);
	}

	float HorizonFade(float3 dir)
	{
		return smoothstep(-0.03, 0.06, dir.z);
	}

	// dir: normalized world-space view direction. pixelAngle: length(fwidth(dir)), taken by the caller in uniform
	// control flow; the caller skips directions below the horizon (dir.z <= -0.03). Returns display-space color to add
	// onto the sky.
	float3 Render(float3 dir, float pixelAngle)
	{
		const float fade = SharedData::proceduralAuroraSettings.Atmosphere.x;  // vanilla aurora visibility, 0..1

		const float t = SharedData::proceduralAuroraSettings.Time;
		const float seed = SharedData::proceduralAuroraSettings.Seed;
		// Curtains converge on a magnetic zenith a little off straight up, new each night, shared with the corona
		const float cseed = frac(seed * 0.0713) * 64.0;
		float offSin, offCos;
		sincos(Hash11(cseed + 1.3) * 6.2832, offSin, offCos);
		const float2 magZenith = float2(offCos, offSin) * lerp(0.12, 0.3, Hash11(cseed + 7.1));
		const float3 cdir = normalize(float3(dir.xy - magZenith * (dir.z * abs(dir.z)), dir.z));
		// The night has a story: long calm stretches, now and then a breakup that brightens and stirs everything
		const float storm = SharedData::proceduralAuroraSettings.BodyColor.w;
		const float surge = SharedData::proceduralAuroraSettings.SkyMotion.x;

		const float uWidth = UPerRadian * PatternScale * pixelAngle;
		const float azimuth = atan2(cdir.x, cdir.y);
		const float elevation = asin(saturate(cdir.z));
		const float zenith = smoothstep(0.7, 0.97, cdir.z);
		const float far = 1.0 - smoothstep(0.12, 0.9, elevation);  // low in the sky means far away
		// Whole ribbons snake up and down. The waves are read around a ring, which has no seam, and fade out before
		// the zenith, where every azimuth meets.
		const float2 ring = cdir.xy * (WaveDensity / max(length(cdir.xy), 1e-4));
		const float waveScale = WaveAmplitude * FoldStrength * (1.0 - smoothstep(1.2, 1.45, elevation)) * (1.0 + 0.3 * surge);
		// Bigger curtains stretch the pattern along the ribbon too, so fewer, wider folds fill the same length
		const float size = SharedData::proceduralAuroraSettings.CurtainSize;
		const float curtainCount = clamp(SharedData::proceduralAuroraSettings.CurtainCount, 0.0, (float)(RibbonCount + DistantCount));
		const uint curtainLoops = (uint)ceil(curtainCount);

		float3 color = 0.0;
		// One loop for ribbons and distant arcs, so Shade is only inlined once
		[loop] for (uint k = 0; k < curtainLoops; k++)
		{
			const uint j = CurtainOrder[k];
			const bool distant = j >= RibbonCount;
			const float4 arc = distant ? DistantArcs[distant ? j - RibbonCount : 0] : float4((float)j, 0.0, 1.0, (float)j);
			const float ribbonElevation = elevation / arc.z;
			const float4 range = RibbonRange[(uint)arc.x];
			const float2 bounds = RibbonBounds(range, size * 1.15);
			[branch] if (ribbonElevation < bounds.x - WaveAmplitude * 1.5 || ribbonElevation > bounds.y + WaveAmplitude * 1.5) continue;
			// Each ribbon sways up to 0.125 radians sideways; the waves only move it up and down, so pixels off its span skip both
			float a = azimuth - arc.y - range.x;
			a -= 6.2831853 * floor(a / 6.2831853);
			[branch] if (a > range.y + 0.125 && a < 6.2831853 - 0.125) continue;
			const float4 motion = SharedData::proceduralAuroraSettings.RibbonMotion[j];
			const float sway = motion.x;
			a = azimuth - arc.y - sway - range.x;
			a -= 6.2831853 * floor(a / 6.2831853);
			[branch] if (a > range.y) continue;
			// Ripples travel along the ribbon
			float rs, rc;
			sincos(motion.w, rs, rc);
			const float2 waveRing = float2(ring.x * rc - ring.y * rs, ring.x * rs + ring.y * rc);
			const float waveSeed = frac(seed * 0.0713 + arc.w * 0.317) * 64.0;
			const float wave = (Fbm2(waveRing + float2(waveSeed, waveSeed * 0.37 + t * 0.03)) - 0.5) * 2.0 * waveScale;
			// Each ribbon slowly grows and shrinks
			const float breathe = motion.y;
			const float3 hit = LookupRibbon((uint)arc.x, azimuth - arc.y - sway, ribbonElevation - wave, size * breathe);
			[branch] if (hit.z > 0.001 && hit.y > -0.4 && hit.y < 1.2)
			{
				// Squeezed toward the horizon, distant arcs need the extra softness of an overhead curtain
				const float patternScale = (distant ? DistantPatternScale : 1.0) / size;
				// One arc leads and the rest stay faint unless the night is stormy; the last fades with the count
				// Overhead, calmer nights thin the followers so the sky isn't packed
				const float lead = k == 0 ? 1.0 : (k == 1 ? 0.7 : lerp(0.2, 0.7, storm)) * (1.0 - 0.7 * zenith * (1.0 - storm));
				// and swells brighter and dimmer as a whole
				const float swell = motion.z;
				const float weight = lead * swell * (distant ? DistantBrightness : 1.0) * saturate(curtainCount - (float)k);
				color += Shade(hit.x * patternScale, uWidth * patternScale, arc.w, hit.y, hit.z, distant ? max(zenith, 0.5) : zenith, distant ? max(far, 0.7) : far, surge) * weight;
			}
		}

		// Corona: soft rays fan out from a point 7 to 20 degrees off straight up, in a new direction each night
		const float coronaAmount = SharedData::proceduralAuroraSettings.CoronaAmount;
		[branch] if (dir.z > 0.1 && coronaAmount > 0.0)
		{
			// The convergence point wanders slowly
			const float2 drift = SharedData::proceduralAuroraSettings.CoronaMotion.xy;
			const float2 p = dir.xy - magZenith - drift * 0.12;
			const float r = length(p);
			// The whole fan breathes, and opens wide in a breakup; past the tip of the longest ray nothing shows
			const float rr = r / SharedData::proceduralAuroraSettings.CoronaMotion.z;
			[branch] if (rr < 1.0)
			{
				// The rays rock gently back and forth, never spinning
				float rockSin, rockCos;
				sincos(SharedData::proceduralAuroraSettings.CoronaMotion.w, rockSin, rockCos);
				const float2 spoke = mul(float2x2(rockCos, -rockSin, rockSin, rockCos), p / max(r, 1e-4));
				// Each ray grows and shrinks on its own
				const float tip = lerp(0.35, 1.0, smoothstep(0.2, 0.8, Noise(spoke * 2.3 + float2(cseed + 8.0, t * 0.06))));
				[branch] if (rr < tip)
				{
					float fan = Fbm2(spoke * (2.5 + 1.5 * Noise(spoke * 0.7 + cseed)) + float2(cseed, t * 0.09));
					// Light flows slowly outward along the rays
					fan = smoothstep(0.35, 0.85, fan) * smoothstep(0.05, 0.5, Noise(spoke * 1.7 + float2(cseed, -t * 0.012))) * (0.55 + 0.45 * Noise(spoke * 9.0 + float2(r * 3.0 - t * 0.09, cseed)));
					fan *= SharedData::proceduralAuroraSettings.SkyMotion.z;
					// Fine streaks brushed along each ray
					fan *= 0.7 + 0.45 * Noise(spoke * 18.0 + float2(cseed + 3.0, t * 0.03));
					const float lobes = 0.6 + 0.4 * smoothstep(0.3, 0.75, Noise(spoke * 1.1 + float2(cseed + 5.0, t * 0.03)));
					// The light piles up on one side of the fan, and that side slowly drifts
					float sideSin, sideCos;
					sincos(SharedData::proceduralAuroraSettings.SkyMotion.y, sideSin, sideCos);
					fan *= 0.6 + 0.5 * saturate(0.5 + 0.5 * dot(spoke, float2(sideCos, sideSin)));
					const float reach = lobes * smoothstep(0.06, 0.25, rr) * (1.0 - smoothstep(0.12, tip, rr)) * smoothstep(0.1, 0.25, dir.z) * coronaAmount;
					// Now and then a wave of light bursts outward along the rays
					const float flarePhase = frac(t * 0.03 + cseed);
					const float flare = exp(-abs(rr - flarePhase * 0.7) * 10.0) * smoothstep(0.0, 0.1, flarePhase) * (1.0 - flarePhase) * lerp(0.3, 0.8, surge);
					const float3 coronaColor = lerp(SharedData::proceduralAuroraSettings.CrownColor.xyz, SharedData::proceduralAuroraSettings.BodyDisplayColor, smoothstep(0.1, 0.45, r));
					color += coronaColor * (fan * reach * (1.0 + 1.2 * flare) * SharedData::proceduralAuroraSettings.Brightness * 0.9);
				}
			}
		}

		// Faint diffuse aurora the curtains sit in: a green veil low in the sky and a dim red one higher up
		const float veilNoise = Fbm2(ring * 0.35 + float2(cseed, t * 0.004));
		// Patches of it slowly pulse in and out
		const float veil = smoothstep(0.02, 0.25, elevation) * (1.0 - smoothstep(0.6, 1.3, elevation)) * smoothstep(0.4, 0.85, veilNoise) * lerp(0.4, 1.3, smoothstep(0.3, 0.7, Noise(ring * 1.5 + float2(cseed, t * 0.06))));
		color += (SharedData::proceduralAuroraSettings.BodyDisplayColor * veil * SharedData::proceduralAuroraSettings.Atmosphere.y + SharedData::proceduralAuroraSettings.CrownColor.xyz * smoothstep(0.5, 1.1, elevation) * smoothstep(0.3, 0.7, veilNoise) * 0.7 * SharedData::proceduralAuroraSettings.Atmosphere.z) * (0.06 * SharedData::proceduralAuroraSettings.Brightness * lerp(0.6, 1.2, storm));
		// Far-off curtains pile up into a glow just over the horizon, the part of the sky water reflects most
		// Seen edge-on from afar they read as faint upright rays, green at the base and red above
		const float horizonRays = 0.5 + Noise(ring * 9.6 + float2(cseed, t * 0.03));
		const float horizonGlow = smoothstep(0.0, 0.04, elevation) * (1.0 - smoothstep(0.12, 0.45, elevation)) * smoothstep(0.35, 0.8, veilNoise) * horizonRays;
		const float3 horizonColor = lerp(SharedData::proceduralAuroraSettings.BodyDisplayColor, SharedData::proceduralAuroraSettings.CrownColor.xyz, smoothstep(0.06, 0.3, elevation));
		color += horizonColor * (horizonGlow * 0.9 * SharedData::proceduralAuroraSettings.Atmosphere.y * SharedData::proceduralAuroraSettings.Brightness * lerp(0.6, 1.2, storm));

		float peak = max(color.r, max(color.g, color.b));
		color /= 1.0 + peak * 0.5;
		// Low in the sky the light crosses more air, so it dims and warms; real aurora is a little less saturated than neon
		const float airmass = 1.0 / (saturate(dir.z) + 0.15);
		color *= exp(-float3(0.08, 0.11, 0.18) * (airmass - 1.0));
		color = lerp(dot(color, float3(0.2126, 0.7152, 0.0722)), color, 0.85);
		// Drop non-finite colors so bad input can't paint a band
		const float3 result = color * saturate(fade) * HorizonFade(dir);
		return all(isfinite(result)) ? result : 0.0;
	}
#endif
}

#endif  // __PROCEDURAL_AURORA_DEPENDENCY_HLSL__
