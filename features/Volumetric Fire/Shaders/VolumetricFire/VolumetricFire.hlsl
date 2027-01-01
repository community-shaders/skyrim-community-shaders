// Volumetric Fire: one fire's baked volume ray-marched against the scene depth and blended into the HDR main target.
// Written for Community Shaders from published volume-rendering techniques: front-to-back emission-absorption
// integration, unsharp masking against a coarser mip, mip-blurred in-scattering and a short shadow march.
//
// The volume (two neighbouring frames of the loop, blended; BC1 3D textures with mips, uvw = x, y, z-up over the fire's box):
//   r = temperature remapped to 0..1 of the colour gradient, g = sqrt(flames / flamePeak), b = sqrt(density / densityPeak)
//   (the flames in green, BC1's 6-bit channel)
// Optional, per frame (a pack supplies them or not; absent = never sampled, no cost):
//   aux:    rgb = velocity (0.5 = still, 0 / 1 = -/+ VelocityMax voxels per second), a = fuel (0..1 of its peak)
//   colour: rgb = the simulation's own colour (EmberGen's coloured smoke / an RGB grid), mixed over the gradient
// Output: rgb = the fire's radiance along the pixel's ray, a = the smoke's transmittance (the scene behind is multiplied by it)

#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"

#define kMaxCopies 12

cbuffer FireCB : register(b0)
{
	float4 BoxCenter;  // xyz camera-relative bottom-centre of the box, w = yaw cos
	float4 BoxSize;    // xyz size (game units), w = yaw sin
	float4 VolRes;     // xyz voxels, w = source cm per game unit
	float4 Screen;     // xy dynamic-resolution size, zw its inverse
	float4 P0;         // FlameGain, Emission, ShapePow, Intensity
	float4 P1;         // FlamePeak, CoreBoost (the hot core), RemapRamp, GradEnd
	float4 P2;         // SharpFlames, SharpTemp, SharpSmoke, SharpMip
	float4 P3;         // SmokeAbsorb, SmokeAlbedo, SmokeAmbient, FlameAbsorb
	float4 P4;         // ScatterGain, ScatterMip, ShadowDensity, ShadowSteps
	float4 P5;         // ScatterColour rgb, ShadowVox
	float4 P6;         // StepVox, MaxSteps, DensityPeak, SmokeClear
	float4 P7;         // Yellow, CoreKnee, YellowLo, YellowHi
	float4 P8;         // x highlight limit (0 = none), yzw the cards' tint
	float4 P9;         // x top fade start (box height 0..1), y smoke scale (indoors less), z/w fade at the y=0 / y=1 end
	float4 P10;        // CoolAbsorb, CoolLo, CoolHi, the coarsest mip a far fire samples
	float4 P11;        // x 1 = the plain look (no top fade, no cool tint or fade), y depth pixels per target pixel (2 = half
					   // resolution), z copies, w the smallest copy's voxel (game units)
	float4 Grad[16];   // t, linear rgb
	float4 Misc;       // x gradient stops, y blend toward the next frame, z 1 = a volume's outline box (P8.yzw its colour), w noise frame
	// the fire's copies (one march over the box around them all): bottom centre (camera-relative) + yaw cos, size + yaw sin,
	// x source cm per game unit, y brightness
	float4 CopyA[kMaxCopies];
	float4 CopyB[kMaxCopies];
	float4 CopyC[kMaxCopies];
	// the optional channels and the detail motion (all 0 = the plain baked fire):
	// Ext0: x aux present, y VelocityMax (voxels / s at the channel's end), z colour grid mix, w fuel glow
	// Ext1: x 1 = blackbody colour, y / z the Kelvin at temperature 0 / 1, w the gradient's share kept under blackbody
	// Ext2: x turbulence (voxels of displacement), y its scale (voxels per noise cell), z upward scroll (cells, wrapped),
	//       w the height (0..1) where it starts
	// Ext3: x the flow phase (0..1), y the flow period x speed (noise cells a voxel/s of velocity moves per period), z the
	//       height where it is full, w 1 = a second, finer octave
	// Ext4: x tip softness (0 = as baked: the sharpening fades out at the flames' thin edges and the tips' falloff softens),
	//       y the smooth union's width (a fuel-anchored fire's copies marched together; 0 = the densest copy)

	float4 Ext[5];
};

Texture2D<float> DepthTexture : register(t0);
Texture3D<float4> Volume : register(t1);
Texture3D<float4> VolumeNext : register(t2);
Texture2D<float4> FireTexture : register(t3);  // the composite pass: the fires marched at half resolution (rgb light, a transmittance)
SamplerState VolumeSampler : register(s0);
// the translated look (TranslatedPS): the fire's own flame cards' textures, as the game has them loaded
Texture2D<float4> CardTexture : register(t4);    // the main card's flame texture
Texture2D<float4> CardPalette : register(t5);    // its palette (greyscale -> colour / alpha)
Texture2D<float4> SecondTexture : register(t6);  // the second card (the haze / glow under the flames), when the fire has one
Texture2D<float4> SecondPalette : register(t7);
SamplerState CardSampler : register(s1);  // wraps: the cards scroll through their texture
// the optional channels (bound only when the pack has them)
Texture3D<float4> AuxVolume : register(t8);          // velocity + fuel (this frame)
Texture3D<float4> ColourVolume : register(t9);       // the simulation's colour (this frame)
Texture3D<float4> ColourVolumeNext : register(t10);  // (the next frame)

struct VS_OUTPUT
{
	float4 pos: SV_POSITION;
};

// a full-screen triangle; the scissor rectangle limits it to the fire's box
VS_OUTPUT MainVS(uint id : SV_VertexID)
{
	VS_OUTPUT o;
	float2 uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}

float3 FireGradient(float u)
{
	float3 c = Grad[0].yzw;
	const int n = (int)Misc.x;
	[loop] for (int i = 1; i < n; ++i)
	{
		if (u > Grad[i - 1].x)
			c = lerp(Grad[i - 1].yzw, Grad[i].yzw, saturate((u - Grad[i - 1].x) / max(1e-4, Grad[i].x - Grad[i - 1].x)));
	}
	return c;
}

// unsharp mask: the value pushed away from its blurred surroundings (never below 0)
float Sharpen(float v, float vBlur, float amount)
{
	return max(0.0, v + amount * (v - vBlur));
}

// the shape: this frame blended toward the next
float4 Fetch(float3 uvw, float mip)
{
	return lerp(Volume.SampleLevel(VolumeSampler, uvw, mip), VolumeNext.SampleLevel(VolumeSampler, uvw, mip), Misc.y);
}

// the smoke's lighting taps (coarse mips, already blurred): one frame is enough
float4 FetchLight(float3 uvw, float mip)
{
	return Volume.SampleLevel(VolumeSampler, uvw, mip);
}

// a vector value noise in -1..1, periodic every 64 cells (the scroll wraps there without a seam)
float3 Hash3(int3 c)
{
	uint3 q = uint3(c & 63);
	uint h = q.x * 73856093u ^ q.y * 19349663u ^ q.z * 83492791u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return float3(h & 1023u, (h >> 10) & 1023u, (h >> 20) & 1023u) / 511.5 - 1.0;
}

float3 Noise3(float3 p)
{
	const int3 i = (int3)floor(p);
	const float3 f = p - floor(p);
	const float3 w = f * f * (3.0 - 2.0 * f);
	const float3 x00 = lerp(Hash3(i), Hash3(i + int3(1, 0, 0)), w.x);
	const float3 x10 = lerp(Hash3(i + int3(0, 1, 0)), Hash3(i + int3(1, 1, 0)), w.x);
	const float3 x01 = lerp(Hash3(i + int3(0, 0, 1)), Hash3(i + int3(1, 0, 1)), w.x);
	const float3 x11 = lerp(Hash3(i + int3(0, 1, 1)), Hash3(i + int3(1, 1, 1)), w.x);
	return lerp(lerp(x00, x10, w.y), lerp(x01, x11, w.y), w.z);
}

// the detail motion at a point (in voxels): noise scrolled upward, or carried along the exported velocity (two noise
// phases half a period apart, crossfaded: the detail flows with the fire and never stretches or jumps), strongest at the tips
float3 Turbulence(float3 uvw)
{
	const float tip = smoothstep(Ext[2].w, max(Ext[3].z, Ext[2].w + 1e-3), uvw.z);
	if (tip <= 0.0)
		return 0;
	float3 q = uvw * VolRes.xyz / max(Ext[2].y, 1e-3);
	q.z -= Ext[2].z;
	float3 n;
	if (Ext[0].x > 0.5 && Ext[0].y > 0.0) {
		const float3 vel = (AuxVolume.SampleLevel(VolumeSampler, uvw, 0).rgb * 2.0 - 1.0) * Ext[0].y / max(Ext[2].y, 1e-3);
		const float a = Ext[3].x, b = frac(a + 0.5);
		const float3 na = Noise3(q - vel * a * Ext[3].y);
		const float3 nb = Noise3(q - vel * b * Ext[3].y + 17.0);
		n = lerp(na, nb, abs(2.0 * a - 1.0));
	} else
		n = Noise3(q);
	if (Ext[3].w > 0.5)
		n += 0.5 * Noise3(q * 2.03 + 31.0);
	return n * Ext[2].x * tip;
}

// a blackbody's hue at a temperature (Planck's law at three wavelengths, brightest channel 1): the brightness stays the
// flames' own
// the smooth maximum of two densities (a polynomial k-blend): equal to max() where they differ by more than k, up to k / 4
// above it where they are equal - two overlapping copies merge into one mass without a seam
float SmoothMax(float a, float b, float k)
{
	const float h = saturate(0.5 + 0.5 * (b - a) / k);
	return lerp(a, b, h) + k * h * (1.0 - h);
}

float3 Blackbody(
	float kelvin)
{
	const float3 lambda = float3(610e-9, 550e-9, 465e-9);
	const float3 e = exp(min(1.4388e-2 / (lambda * max(kelvin, 500.0)), 80.0)) - 1.0;
	const float3 b = 1.0 / (pow(lambda / 465e-9, 5.0) * e);
	return b / max(b.r, max(b.g, b.b));
}

// the highlight roll-off: the brightest channel compressed softly toward the limit (the hue kept below it, never clipped).
// a_white > 0: the more a pixel is compressed the more it is graded toward white - a baked fire's orange core goes orange,
// yellow, then a little white, instead of every core clipping to white or staying flat orange. The translated look passes
// 0: its colour is the card's own palette, and grading it lifted the blue with the green - a thin flame (a brazier, the
// kitchen hearth) turned a pale salmon haze against the fire-lit wall behind it
float3 Rolloff(float3 L, float limit, float a_white)
{
	const float m = max(L.r, max(L.g, L.b));
	if (limit <= 0.0 || m <= 1e-6)
		return L;
	const float k = limit * (1.0 - exp(-m / limit)) / m;  // 1 for dim light, toward limit / m for bright
	const float3 graded = L * k;
	return lerp(graded, max(graded.r, max(graded.g, graded.b)), a_white * (1.0 - k));
}

float Temperature(float4 s) { return s.r; }
float Flames(float4 s) { return s.g * s.g * P1.x; }
float Smoke(float4 s) { return s.b * s.b * P6.z; }

float3 Unproject(float2 ndc, float depth)
{
	float4 p = mul(FrameBuffer::CameraViewProjInverse, float4(ndc, depth, 1));
	return p.xyz / p.w;
}

// a volume's outline box (a debug view): the box's edges, seen through the scene - dimmer where something is in front
float4 DebugOutline(float3 Ou, float3 Du, float3 tlo, float3 thi, float sceneDist)
{
	const float tNear = max(max(tlo.x, tlo.y), tlo.z);
	const float tFar = min(min(thi.x, thi.y), thi.z);
	if (tFar <= max(tNear, 0.0))
		discard;
	float glow = 0.0;
	[unroll] for (int k = 0; k < 2; ++k)
	{
		const float t = k == 0 ? tNear : tFar;
		if (t <= 0.0)
			continue;
		const float3 p = Ou + Du * t;
		const float3 widthUVW = 2.5 * t * Screen.w / BoxSize.xyz;  // about two pixels at this distance
		const float3 nearEdge = step(min(p, 1.0 - p), widthUVW);
		if (dot(nearEdge, 1.0) >= 2.0)
			glow = max(glow, t > sceneDist ? 0.45 : 1.0);
	}
	if (glow <= 0.0)
		discard;
	return float4(P8.yzw * glow * 4.0, 1.0);
}

float4 MainPS(VS_OUTPUT input) : SV_Target0
{
	const float2 pix = input.pos.xy;
	const float2 uv = pix * Screen.zw;
	const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);

	// the pixel's ray, camera-relative (game units)
	const float depth = DepthTexture.Load(int3(pix * P11.y, 0));
	const float3 eye = mul(FrameBuffer::CameraViewInverse, float4(0, 0, 0, 1)).xyz;
	const float3 scenePos = Unproject(ndc, depth);
	const float sceneDist = length(scenePos - eye);
	const float3 dir = (scenePos - eye) / max(sceneDist, 1e-4);

	// into the box's uvw: yaw undone, x/y centred, z up from the bottom
	const float c = BoxCenter.w, s = BoxSize.w;
	const float3 rel = eye - BoxCenter.xyz;
	const float3 Ou = float3((c * rel.x + s * rel.y) / BoxSize.x + 0.5, (-s * rel.x + c * rel.y) / BoxSize.y + 0.5, rel.z / BoxSize.z);
	float3 Du = float3((c * dir.x + s * dir.y) / BoxSize.x, (-s * dir.x + c * dir.y) / BoxSize.y, dir.z / BoxSize.z);
	Du += 1e-9 * (step(0.0, Du) * 2.0 - 1.0);
	const float3 invDu = rcp(Du);
	const float3 ta = (0.0 - Ou) * invDu, tb = (1.0 - Ou) * invDu;
	const float3 tlo = min(ta, tb), thi = max(ta, tb);
	if (Misc.z > 0.5)
		return DebugOutline(Ou, Du, tlo, thi, sceneDist);
	const float tIn = max(max(tlo.x, tlo.y), max(tlo.z, 0.0));
	const float tOut = min(min(min(thi.x, thi.y), thi.z), sceneDist);
	if (tOut <= tIn)
		discard;

	const int copies = (int)P11.z;
	const float dt = P6.x * P11.w;  // the step (game units): the smallest copy's voxel
	// level of detail: where a voxel is smaller than the pixel it lands in, a coarser mip (a far fire stays clean, not shimmering)
	const float pixelUnits = 2.0 * Screen.w / max(abs(FrameBuffer::CameraProjUnjittered[1][1]), 1e-4);  // a pixel's size 1 unit away
	const float lod = clamp(log2(max(tIn, 1.0) * pixelUnits / max(P11.w, 1e-3)), 0.0, P10.w);
	const float plain = P11.x;

	float T = 1.0;
	float3 L = 0;
	float t = tIn + dt * Random::InterleavedGradientNoise(pix, (uint)Misc.w);
	const int maxSteps = (int)P6.y;
	[loop] for (int i = 0; i < maxSteps && t < tOut; ++i)
	{
		// where the copies overlap the densest one is taken (not their sum): an overlap is no brighter than one flame. A
		// fuel-anchored fire (Ext4.y > 0, its copies marched together) merges them by a smooth union of that width instead:
		// where a lick meets the body the density rises smoothly (by at most a quarter of the width) - no seam, one fire
		const float3 p = eye + dir * t;
		float3 uvw = 0;
		float4 s0 = 0;
		int best = -1;
		float bestDensity = 0.004;  // below this: empty air
		const float blend = Ext[4].y;
		// FuelGlow: hot unburnt fuel draws with no flame or smoke in it - where no copy has flame or smoke, the hottest fuel
		// copy is sampled instead (a flame copy always wins over it)
		const bool fuelGlow = Ext[0].x > 0.5 && Ext[0].w > 0.0;
		int fuelBest = -1;
		float fuelPick = 0.004;
		float3 fuelUVW = 0;
		float4 fuelS0 = 0;
		float merged = 0.0;  // the smooth union of the copies' densities here
		[loop] for (int k = 0; k < copies; ++k)
		{
			const float3 r = p - CopyA[k].xyz;
			const float ck = CopyA[k].w, sk = CopyB[k].w;
			const float3 u = float3((ck * r.x + sk * r.y) / CopyB[k].x + 0.5, (-sk * r.x + ck * r.y) / CopyB[k].y + 0.5, r.z / CopyB[k].z);
			if (any(u < 0.0) || any(u > 1.0))
				continue;
			const float4 sk0 = Fetch(u, lod);
			const float density = sk0.g + sk0.b;
			if (blend > 0.0 && density > 0.004)
				merged = merged > 0.0 ? SmoothMax(merged, density, blend) : density;
			if (density > bestDensity) {
				bestDensity = density;
				best = k;
				uvw = u;
				s0 = sk0;
			} else if (fuelGlow && best < 0) {
				const float fuel = AuxVolume.SampleLevel(VolumeSampler, u, lod).a * saturate(Temperature(sk0));
				if (fuel > fuelPick) {
					fuelPick = fuel;
					fuelBest = k;
					fuelUVW = u;
					fuelS0 = sk0;
				}
			}
		}
		if (best < 0 && fuelBest >= 0) {
			best = fuelBest;
			uvw = fuelUVW;
			s0 = fuelS0;
		}
		if (best < 0) {
			t += 3.0 * dt;  // empty air: a longer step (most of a box above the flames is air)
			continue;
		}
		// the detail motion: the sample displaced by animated noise, mostly at the tips (the box itself never moves)
		if (Ext[2].x > 0.0) {
			const float3 off = Turbulence(uvw);
			if (any(off != 0.0)) {
				uvw = saturate(uvw + off / VolRes.xyz);
				s0 = Fetch(uvw, lod);
			}
		}
		// the smooth union: the densest copy's flame and smoke raised to the merged density (never lowered)
		const float unionScale = blend > 0.0 ? clamp(merged / max(bestDensity, 1e-4), 1.0, 1.0 + blend) : 1.0;
		s0.gb *= unionScale;
		const float dtCm = dt * CopyC[best].x;  // the step in the source's cm (the look's per-cm values)
		const float3 downUVW = float3(0, 0, -1.0 / VolRes.z);
		const float shadowStepCm = P5.w * CopyC[best].x * CopyB[best].z / VolRes.z;
		float4 s1 = Fetch(uvw, lod + P2.w);
		s1.gb *= unionScale;

		// the cooler top of the flames and the smoke above them fade out toward the box top (no translucent curtain)
		float topFade = lerp(1.0 - smoothstep(P9.x, 1.0, uvw.z), 1.0, plain);

		// the box's faces: whatever reaches them (the smoke above a plain-look fire, which has no top fade) fades out over the
		// last few voxels instead of being cut off - a hard-edged rectangle in the smoke otherwise
		// (wider at a coarser mip: its texels spread the smoke toward the faces - a far or half-resolution fire's edge showed)
		const float2 side = min(uvw.xy, 1.0 - uvw.xy);
		const float3 texel = 1.5 * exp2(lod) / VolRes.xyz;
		const float edge = smoothstep(0.0, 0.08 + texel.x, side.x) * smoothstep(0.0, 0.08 + texel.y, side.y) * smoothstep(0.0, 0.3 + texel.z, 1.0 - uvw.z);

		// flames: emission coloured by the temperature through the gradient
		// soft edges and tips (Ext4.x): the unsharp mask fades out where the flame is thin, so a tongue's edge falls off
		// smoothly instead of ending in a cut-out line
		const float flBlur = Flames(s1) * P0.x;
		const float soft = Ext[4].x;
		const float fl = Sharpen(Flames(s0) * P0.x, flBlur, P2.x * lerp(1.0, smoothstep(0.02, 0.3, flBlur), soft)) * edge;
		const float tk = Sharpen(Temperature(s0), Temperature(s1), P2.y);
		const float u = pow(saturate(tk), P1.z) * P1.w;
		// a lick's hotter inside turns yellow, its cooler edge stays orange; CoreKnee compresses the brightest emission
		float3 col = FireGradient(u);
		col.g = max(col.g, lerp(col.g, 0.6 * col.r, P7.x * smoothstep(P7.z, P7.w, u)));
		// colour by temperature, physically: the blackbody hue at the voxel's temperature (the gradient's share kept by Ext1.w)
		if (Ext[1].x > 0.5)
			col = lerp(Blackbody(lerp(Ext[1].y, Ext[1].z, saturate(tk))), col, Ext[1].w);
		// the simulation's own colour (an RGB grid), over the gradient; it tints the smoke's lighting too (coloured smoke)
		float3 smokeTint = 1.0;
		if (Ext[0].z > 0.0) {
			const float3 grid = lerp(ColourVolume.SampleLevel(VolumeSampler, uvw, lod).rgb, ColourVolumeNext.SampleLevel(VolumeSampler, uvw, lod).rgb, Misc.y);
			col = lerp(col, grid, Ext[0].z);
			smokeTint = lerp(1.0, grid, Ext[0].z);
		}
		// the cool end of the ramp (the tongues' tips, the wisps above) is a dark orange-brown, not a saturated red, and it
		// fades out faster with height: above ~30 % of the box (the flames' upper half) the cool parts lose most of their light
		const float cool = 1.0 - smoothstep(0.04, 0.22, u);
		col = lerp(col, float3(0.22, 0.09, 0.03), 0.7 * cool * (1.0 - plain));
		const float coolFade = lerp(1.0, 0.2, cool * smoothstep(0.22, 0.45, uvw.z) * (1.0 - plain));
		// ... and the emission's shaping power eases toward 1 up the box: the tips fade out as a glow, not a hard tongue
		float3 ef = col * pow(fl, lerp(P0.z, min(P0.z, 1.2), soft * smoothstep(0.25, 0.75, uvw.z))) * P0.y * topFade * coolFade * CopyC[best].y;
		// unburnt fuel glows faintly where it is hot (FuelGlow; the aux channel's alpha)
		if (Ext[0].x > 0.5 && Ext[0].w > 0.0)
			ef += col * AuxVolume.SampleLevel(VolumeSampler, uvw, 0).a * saturate(tk) * Ext[0].w * topFade * CopyC[best].y;

		ef *= rcp(1.0 + P7.y * max(ef.r, max(ef.g, ef.b)));
		// the hot core: the hottest flame in the lower part of the box (where the fire sits on its fuel) glows brighter
		ef *= 1.0 + P1.y * smoothstep(0.35, 0.75, u) * (1.0 - smoothstep(0.12, 0.45, uvw.z));

		// smoke: absorbs; lit by the flames' light scattered over a radius (shadowed toward the flames below) and a little ambient
		const float d = Sharpen(Smoke(s0), Smoke(s1), P2.z) * rcp(1.0 + P6.w * fl) * P9.y * topFade * edge;
		// the flame itself absorbs (FlameAbsorb, per cm at flame 1), its cool parts more (dark shading: the remapped temperature
		// under CoolLo .. CoolHi): it is no longer see-through, and the hot parts stand out against a bright scene
		const float coolAbsorb = 1.0 - smoothstep(P10.y, max(P10.y + 1e-3, P10.z), u);
		const float sigma = d * P3.x + fl * (P3.w + P10.x * coolAbsorb) * topFade;
		const float tr = exp(-sigma * dtCm);
		float3 ls = 0;
		if (d * P3.x > 1e-5) {
			const float flB = Flames(FetchLight(uvw, P4.y)) * P0.x;
			float occ = 0;
			[loop] for (float k = 1.0; k <= P4.w; k += 1.0)
				occ += Smoke(FetchLight(saturate(uvw + downUVW * P5.w * k), 1));
			const float shadow = exp(-P4.z * P3.x * occ * shadowStepCm);
			ls = P3.y * (P3.z + P5.rgb * flB * P4.x * shadow) * smokeTint;
		}
		L += T * (ef * dtCm + ls * (1.0 - tr));
		T *= tr;
		if (T < 0.01) {  // nothing behind shows any more (1 %): the rest of the ray is not marched
			T = 0;
			break;
		}
		t += dt;
	}
	L *= P0.w * P8.yzw;
	// the brightest channel softly limited to the highlight, the others scaled with it: the hue survives the tone curve, so a
	// dense core stays yellow and the tongues orange instead of all clipping to white
	L = Rolloff(L, P8.x, 0.3);
	return float4(L, T);
}

// ---------------------------------------------------------------------------------------------------------------------
// The translated look: the fire's OWN flame, drawn as a volume. Each fire mesh's flame card (its texture, palette, vertex
// colour ramps, texture window and V scroll, read offline into FireMeshes.json) is extruded toward the camera - the way the
// game turns its cards to the camera - inside a round envelope that narrows with height, and scrolled at the card's own
// speed; its colour and alpha come through the card's own palette exactly as the effect shader maps them
// (GrayscaleToColor / GrayscaleToAlpha). The volume then absorbs (dark where the flame texture is dim: the cool edge) so it
// is solid, not additive. One copy per draw (CopyA/B[0]); the box is the copy's own.
//   P0  main card: u0, u1, v0, v1 (its texture window)       P5  second card: the same
//   P1  main card: vertex alpha at 0, 1/3, 2/3, 1 of the height (the palette's alpha row)   P6  second
//   P2  main card: vertex red at those heights (the palette's colour row)                    P7  second
//   P3  main card: x loop position (0..1, scroll), y emissive multiple, z width / height, w 1 = particle atlas (8 tiles)
//   P8  second card: the same
//   P4  main card: base colour red, alpha, the layer's weight   P9 second card: the same (weight 0 = no second card)
//   P10 x emission, y absorption, z cool absorption, w the envelope's taper (its radius at the top against the bottom)
//   P11 y depth pixels per target pixel, z step (game units), w steps at most;  Misc.w noise frame
//   Grad[0] x the horizontal across-the-card axis (camera-relative, toward the camera's right), y the same, z highlight limit

float Ramp4(float4 v, float h)
{
	const float x = saturate(h) * 3.0;
	return x < 1.0 ? lerp(v.x, v.y, x) : (x < 2.0 ? lerp(v.y, v.z, x - 1.0) : lerp(v.z, v.w, x - 2.0));
}

// one card layer at card-width coordinate q (a wider copy repeats the card, a turn of its texture further on), height h:
// a = the palette alpha, col = the palette colour x the emissive multiple, grey = the texture's greyscale
void CardLayer(Texture2D<float4> tex, Texture2D<float4> pal, float4 win, float4 aRamp, float4 rRamp, float4 info, float4 base,
	float q, float h, out float a, out float3 col, out float grey)
{
	float4 t;
	if (info.w > 0.5) {
		// a particle flame's atlas (4 x 2 tiles): the tiles in turn over the loop, cross-faded
		const float f = info.x * 8.0;
		const float fi = floor(f);
		const float ff = f - fi;
		const float2 inTile = float2(frac(q), 1.0 - h);
		t = 0;
		[unroll] for (int j = 0; j < 2; ++j)
		{
			const float tile = fmod(fi + j + 3.0 * floor(q), 8.0);
			const float2 corner = float2(fmod(tile, 4.0) * 0.25, floor(tile / 4.0) * 0.5);
			const float2 uv = corner + clamp(inTile * float2(0.25, 0.5), 0.002, float2(0.248, 0.498));
			t += tex.SampleLevel(CardSampler, uv, 0) * (j == 0 ? 1.0 - ff : ff);
		}
	} else {
		const float2 uv = float2(lerp(win.x, win.y, frac(q)), lerp(win.w, win.z, h) + info.x + 0.37 * floor(q));
		t = tex.SampleLevel(CardSampler, uv, 0);
	}
	const float aRow = clamp(Ramp4(aRamp, h) * base.y, 0.01, 0.99);
	const float rRow = clamp(Ramp4(rRamp, h) * base.x, 0.01, 0.99);
	a = pal.SampleLevel(VolumeSampler, float2(t.a, aRow), 0).a;
	col = pal.SampleLevel(VolumeSampler, float2(t.g, rRow), 0).rgb * info.y;
	grey = t.g;
}

float4 TranslatedPS(VS_OUTPUT input) : SV_Target0
{
	const float2 pix = input.pos.xy;
	const float2 uv = pix * Screen.zw;
	const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
	const float depth = DepthTexture.Load(int3(pix * P11.y, 0));
	const float3 eye = mul(FrameBuffer::CameraViewInverse, float4(0, 0, 0, 1)).xyz;
	const float3 scenePos = Unproject(ndc, depth);
	const float sceneDist = length(scenePos - eye);
	const float3 dir = (scenePos - eye) / max(sceneDist, 1e-4);

	const float c = BoxCenter.w, s = BoxSize.w;
	const float3 rel = eye - BoxCenter.xyz;
	const float3 Ou = float3((c * rel.x + s * rel.y) / BoxSize.x + 0.5, (-s * rel.x + c * rel.y) / BoxSize.y + 0.5, rel.z / BoxSize.z);
	float3 Du = float3((c * dir.x + s * dir.y) / BoxSize.x, (-s * dir.x + c * dir.y) / BoxSize.y, dir.z / BoxSize.z);
	Du += 1e-9 * (step(0.0, Du) * 2.0 - 1.0);
	const float3 invDu = rcp(Du);
	const float3 ta = (0.0 - Ou) * invDu, tb = (1.0 - Ou) * invDu;
	const float3 tlo = min(ta, tb), thi = max(ta, tb);
	const float tIn = max(max(tlo.x, tlo.y), max(tlo.z, 0.0));
	const float tOut = min(min(min(thi.x, thi.y), thi.z), sceneDist);
	if (tOut <= tIn)
		discard;

	const float2 across = Grad[0].xy;  // toward the camera's right, horizontal
	const float height = BoxSize.z;
	const float halfWidth = 0.5 * BoxSize.x;                                       // the envelope's radius at the bottom
	const float card0 = max(height * P3.z, 1.0), card1 = max(height * P8.z, 1.0);  // each card's own width at this height
	const float dt = P11.z;
	const float dtNorm = dt / max(halfWidth, 1.0);  // the look's values are per half-width of the flame

	float T = 1.0;
	float3 L = 0;
	float t = tIn + dt * Random::InterleavedGradientNoise(pix, (uint)Misc.w);
	const int maxSteps = (int)P11.w;
	[loop] for (int i = 0; i < maxSteps && t < tOut; ++i)
	{
		const float3 r = eye + dir * t - BoxCenter.xyz;  // from the bottom centre
		const float h = r.z / height;
		const float2 l = float2(c * r.x + s * r.y, -s * r.x + c * r.y) / halfWidth;
		const float radius = length(l) / (1.0 - P10.w * saturate(h));
		const float env = saturate((1.0 - radius) / 0.3) * saturate(h / 0.04) * saturate((1.0 - h) / 0.3);
		if (env <= 0.0) {
			t += dt;
			continue;
		}
		const float side = dot(r.xy, across);
		float a0, g0, a1 = 0.0, g1 = 0.0;
		float3 c0, c1 = 0;
		CardLayer(CardTexture, CardPalette, P0, P1, P2, P3, P4, side / card0 + 0.5, h, a0, c0, g0);
		if (P9.z > 0.0)
			CardLayer(SecondTexture, SecondPalette, P5, P6, P7, P8, P9, side / card1 + 0.5, h, a1, c1, g1);
		const float d0 = a0 * env * P4.z, d1 = a1 * env * P9.z;
		const float density = d0 + d1;
		const float sigma = density * P10.y + (d0 * (1.0 - g0) + d1 * (1.0 - g1)) * P10.z;
		L += T * (c0 * d0 + c1 * d1) * P10.x * dtNorm;
		T *= exp(-sigma * dtNorm);
		if (T < 0.01) {
			T = 0;
			break;
		}
		t += dt;
	}
	L = Rolloff(L, Grad[0].z, 0.0);

	return float4(L, T);
}

// the half-resolution fires onto the full-resolution scene: a joint bilateral upsample (as Effects11's volumetric rays) -
// four bilinear taps weighted by how close each tap's scene distance is to this pixel's, so a fire's edge against a nearer
// wall or a person does not bleed
float SceneDistance(int2 a_pixel, float2 a_size)
{
	const float depth = DepthTexture.Load(int3(a_pixel, 0));
	const float2 uv = (a_pixel + 0.5) / a_size;
	const float3 eye = mul(FrameBuffer::CameraViewInverse, float4(0, 0, 0, 1)).xyz;
	return length(Unproject(float2(uv.x * 2 - 1, 1 - uv.y * 2), depth) - eye);
}

float4 CompositePS(VS_OUTPUT input) : SV_Target0
{
	// Screen: xy the full-resolution size, zw the half-resolution size
	const float2 pix = input.pos.xy;
	const float reference = SceneDistance(int2(pix), Screen.xy);
	const float2 halfPixel = pix * 0.5 - 0.5;
	const int2 base = int2(floor(halfPixel));
	const float2 f = halfPixel - base;
	const int2 offsets[4] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };
	const float4 bilinear = float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y);
	// taps whose scene lies at another depth (a chair's edge in front of the fire, or the wall behind its edge) are left out;
	// where none matches, the nearest-depth tap alone (no halo of the other side's fire)
	float4 sum = 0;
	float weights = 0;
	float4 nearest = float4(0, 0, 0, 1);
	float nearestDelta = 1e9;
	[unroll] for (int i = 0; i < 4; i++)
	{
		const int2 tap = clamp(base + offsets[i], int2(0, 0), int2(Screen.zw) - 1);
		// the depth pixel the march used for this tap (MainPS at half resolution: its pixel x 2)
		const float tapDistance = SceneDistance(min(tap * 2 + 1, int2(Screen.xy) - 1), Screen.xy);
		const float delta = abs(reference - tapDistance) / max(reference, 1e-3);
		const float4 value = FireTexture[tap];
		if (delta < nearestDelta) {
			nearestDelta = delta;
			nearest = value;
		}
		const float w = bilinear[i] * (delta < 0.03 ? 1.0 : 0.0);
		sum += w * value;
		weights += w;
	}
	const float4 fire = weights > 1e-4 ? sum / weights : nearest;
	if (fire.a > 0.999 && max(fire.r, max(fire.g, fire.b)) < 1e-5)
		discard;
	return fire;
}
