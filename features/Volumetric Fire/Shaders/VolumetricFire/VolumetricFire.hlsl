// Volumetric Fire: one fire's baked volume ray-marched against the scene depth and blended into the HDR main target.
// Written for Community Shaders from published volume-rendering techniques: front-to-back emission-absorption
// integration, unsharp masking against a coarser mip, mip-blurred in-scattering and a short shadow march.
//
// The volume (two neighbouring frames of the loop, blended; BC1 3D textures with mips, uvw = x, y, z-up over the fire's box):
//   r = temperature remapped to 0..1 of the colour gradient, g = sqrt(flames / flamePeak), b = sqrt(density / densityPeak)
//   (the flames in green, BC1's 6-bit channel)
// Output: rgb = the fire's radiance along the pixel's ray, a = the smoke's transmittance (the scene behind is multiplied by it)

#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"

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
	float4 P11;        // x 1 = the plain look (the baked fire's own math: no top fade, no cool tint or fade)
	float4 Grad[16];   // t, linear rgb
	float4 Misc;       // x gradient stops, y blend toward the next frame, z 1 = a volume's outline box (P8.yzw its colour), w noise frame
};

Texture2D<float> DepthTexture : register(t0);
Texture3D<float4> Volume : register(t1);
Texture3D<float4> VolumeNext : register(t2);
SamplerState VolumeSampler : register(s0);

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
	const float depth = DepthTexture.Load(int3(pix, 0));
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

	const float voxPerUnit = length(Du * VolRes.xyz);
	const float dt = P6.x / max(voxPerUnit, 1e-6);  // the step (game units)
	const float dtCm = dt * VolRes.w;               // ... in the source's cm (the look's per-cm values)
	const float3 downUVW = float3(0, 0, -1.0 / VolRes.z);
	const float shadowStepCm = P5.w * VolRes.w * BoxSize.z / VolRes.z;
	// level of detail: where a voxel is smaller than the pixel it lands in, a coarser mip (a far fire stays clean, not shimmering)
	const float pixelUnits = 2.0 * Screen.w / max(abs(FrameBuffer::CameraProjUnjittered[1][1]), 1e-4);  // a pixel's size 1 unit away
	const float lod = clamp(log2(max(tIn, 1.0) * pixelUnits * VolRes.z / BoxSize.z), 0.0, P10.w);

	float T = 1.0;
	float3 L = 0;
	float t = tIn + dt * Random::InterleavedGradientNoise(pix, (uint)Misc.w);
	const int maxSteps = (int)P6.y;
	[loop] for (int i = 0; i < maxSteps && t < tOut; ++i)
	{
		const float3 uvw = Ou + Du * t;
		const float4 s0 = Fetch(uvw, lod);
		if (s0.g + s0.b < 0.004)  // empty air
		{
			t += dt;
			continue;
		}
		const float4 s1 = Fetch(uvw, lod + P2.w);
		// the cooler top of the flames and the smoke above them fade out toward the box top (no translucent curtain)
		const float plain = P11.x;
		float topFade = lerp(1.0 - smoothstep(P9.x, 1.0, uvw.z), 1.0, plain);
		// a line's end piece fades toward its outer end
		topFade *= lerp(1.0, smoothstep(0.05, 0.6, uvw.y), P9.z) * lerp(1.0, smoothstep(0.05, 0.6, 1.0 - uvw.y), P9.w);

		// flames: emission coloured by the temperature through the gradient
		const float fl = Sharpen(Flames(s0) * P0.x, Flames(s1) * P0.x, P2.x);
		const float tk = Sharpen(Temperature(s0), Temperature(s1), P2.y);
		const float u = pow(saturate(tk), P1.z) * P1.w;
		// a lick's hotter inside turns yellow, its cooler edge stays orange; CoreKnee compresses the brightest emission
		float3 col = FireGradient(u);
		col.g = max(col.g, lerp(col.g, 0.6 * col.r, P7.x * smoothstep(P7.z, P7.w, u)));
		// the cool end of the ramp (the tongues' tips, the wisps above) is a dark orange-brown, not a saturated red, and it
		// fades out faster with height: above ~30 % of the box (the flames' upper half) the cool parts lose most of their light
		const float cool = 1.0 - smoothstep(0.04, 0.22, u);
		col = lerp(col, float3(0.22, 0.09, 0.03), 0.7 * cool * (1.0 - plain));
		const float coolFade = lerp(1.0, 0.2, cool * smoothstep(0.22, 0.45, uvw.z) * (1.0 - plain));
		float3 ef = col * pow(fl, P0.z) * P0.y * topFade * coolFade;
		ef *= rcp(1.0 + P7.y * max(ef.r, max(ef.g, ef.b)));
		// the hot core: the hottest flame in the lower part of the box (where the fire sits on its fuel) glows brighter
		ef *= 1.0 + P1.y * smoothstep(0.35, 0.75, u) * (1.0 - smoothstep(0.12, 0.45, uvw.z));

		// smoke: absorbs; lit by the flames' light scattered over a radius (shadowed toward the flames below) and a little ambient
		const float d = Sharpen(Smoke(s0), Smoke(s1), P2.z) * rcp(1.0 + P6.w * fl) * P9.y * topFade;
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
			ls = P3.y * (P3.z + P5.rgb * flB * P4.x * shadow);
		}
		L += T * (ef * dtCm + ls * (1.0 - tr));
		T *= tr;
		if (T < 0.003) {
			T = 0;
			break;
		}
		t += dt;
	}
	L *= P0.w * P8.yzw;
	// the brightest channel softly limited to the highlight, the others scaled with it: the hue survives the tone curve, so a
	// dense core stays yellow and the tongues orange instead of all clipping to white
	const float m = max(L.r, max(L.g, L.b));
	if (P8.x > 0.0 && m > 1e-6)
		L *= P8.x * (1.0 - exp(-m / P8.x)) / m;
	return float4(L, T);
}
