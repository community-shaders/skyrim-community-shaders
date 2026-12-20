#ifndef WINDOW_SHADOW_HLSLI
#define WINDOW_SHADOW_HLSLI

#if defined(CS_ORG_BINDLESS) || defined(DCLF_BINDLESS)
// ORG and Drawcall Limit Fix builds bind no window entry maps, and t75, t104, t107 and t108 are other resources there.
// Every cascade reads as an unwritten map does in D3D11: inactive, and fully visible.
namespace WindowShadow
{
	bool Active(uint cascade) { return false; }
	bool AnyActive() { return false; }
	float Visibility(uint cascade, float3 positionLS, bool filtered = true) { return 1; }
	float ActiveVisibility(uint cascade, float3 positionLS, bool filtered = true) { return 0; }
}
#else
namespace WindowShadow
{
	// Slots no other shader declares: the receiver entries stay bound to PS and CS from
	// the end of the shadow maps until the next frame's shadow maps.
	Texture2D<float> NearEntry : register(t75);
	Texture2D<float> FarEntry : register(t104);
	Texture2D<float> DistantEntry : register(t107);
	Texture2D<float> CasterEntry : register(t108);

	static const uint CoverageLevels = 15u;
	static const uint OpenCoverageMask = (CoverageLevels << 1u) | 1u;
	static const uint TransmitOnlyBit = OpenCoverageMask + 1u;
	static const uint EntryDepthMask = ~(OpenCoverageMask | TransmitOnlyBit);

	float EntryDepth(float entry)
	{
		return asfloat(asuint(entry) & EntryDepthMask);
	}

	// MAX blending selects the furthest entry, with its coverage and alpha-test result in the low bits.
	float Encode(float depth, bool open)
	{
		float ordered = depth < 0 ? rcp(1.0 - depth) : 1.0 + depth;
		return asfloat((asuint(ordered) & EntryDepthMask) | (open ? OpenCoverageMask : 0u));
	}

	float EncodePane(float depth, float alpha, float threshold, bool transmitOnly = false)
	{
		bool open = alpha < threshold;
		float coverage = float(open);
		if (threshold > 0 && threshold < 1)
			coverage = open ? 1.0 - 0.5 * alpha / threshold : 0.5 * (1.0 - alpha) / (1.0 - threshold);
		uint levels = (uint)round(saturate(coverage) * CoverageLevels);
		return asfloat(asuint(Encode(depth, false)) | (transmitOnly ? TransmitOnlyBit : 0u) | (levels << 1u) | uint(open));
	}

	float Coverage(float entry)
	{
		return float((asuint(entry) >> 1u) & CoverageLevels) / CoverageLevels;
	}

	bool Open(float entry)
	{
		return (asuint(entry) & 1u) != 0;
	}

	bool ReachesPane(float depth, float entry)
	{
		return Encode(depth, false) >= EntryDepth(entry);
	}

	// A transmit-only pane (a trellis or grate) lets its own geometry keep casting shadows.
	bool KeepCaster(float depth, float entry)
	{
		return (asuint(entry) & TransmitOnlyBit) != 0u || ReachesPane(depth, entry);
	}

	void ClipSunwardCaster(float2 rasterPosition, float casterDepth)
	{
		float entry = CasterEntry.Load(int3(int2(rasterPosition.xy), 0));
		if (!KeepCaster(casterDepth, entry))
			discard;
	}

	float TexelVisibility(Texture2D<float> entries, int2 texel, float receiver)
	{
		float entry = entries.Load(int3(texel, 0));
		return receiver >= EntryDepth(entry) ? Coverage(entry) : 0;
	}

	float ReceiverVisibility(Texture2D<float> entries, float3 positionLS, bool filtered)
	{
		uint width, height;
		entries.GetDimensions(width, height);
		if (width == 0)
			return 1;
		float2 texel = positionLS.xy * float2(width, height);
		float receiver = Encode(positionLS.z, false);
		if (!filtered) {
			float entry = entries.Load(int3(int2(floor(texel)), 0));
			return Open(entry) && receiver >= EntryDepth(entry);
		}
		texel -= 0.5;
		int2 base = int2(floor(texel));
		float2 fraction = frac(texel);
		float4 weightX = float4(1.0 - fraction.x, 1, 1, fraction.x);
		float4 weightY = float4(1.0 - fraction.y, 1, 1, fraction.y);
		// A 3x3 PCF footprint has four bilinear contributions per axis.
		float visibility = 0;
		[unroll] for (int y = 0; y < 4; ++y)
			[unroll] for (int x = 0; x < 4; ++x)
				visibility += weightX[asuint(x)] * weightY[asuint(y)] * TexelVisibility(entries, base + int2(x - 1, y - 1), receiver);
		return visibility / 9.0;
	}

	float Visibility(uint cascade, float3 positionLS, bool filtered = true)
	{
		float visibility = 1.0;
		if (cascade == 0)
			visibility = ReceiverVisibility(NearEntry, positionLS, filtered);
		else if (cascade == 1)
			visibility = ReceiverVisibility(FarEntry, positionLS, filtered);
		else
			visibility = ReceiverVisibility(DistantEntry, positionLS, filtered);
		return visibility;
	}

	/// True when the cascade's window entry map was written this frame.
	bool Active(uint cascade)
	{
		uint width, height;
		if (cascade == 0)
			NearEntry.GetDimensions(width, height);
		else if (cascade == 1)
			FarEntry.GetDimensions(width, height);
		else
			DistantEntry.GetDimensions(width, height);
		return width != 0;
	}

	/// With no window entry map written, the sun keeps its legacy unmasked path.
	bool AnyActive()
	{
		return Active(0) || Active(1) || Active(2);
	}

	/// Once any cascade has window entries, a cascade without them admits no sunlight.
	float ActiveVisibility(uint cascade, float3 positionLS, bool filtered = true)
	{
		return Active(cascade) ? Visibility(cascade, positionLS, filtered) : 0;
	}
}
#endif  // CS_ORG_BINDLESS || DCLF_BINDLESS
#endif
