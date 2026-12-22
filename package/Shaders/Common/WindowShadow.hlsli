#ifndef WINDOW_SHADOW_HLSLI
#define WINDOW_SHADOW_HLSLI

#if (defined(CS_ORG_BINDLESS) || defined(DCLF_BINDLESS)) && !defined(INTERIOR_SUN_WINDOWS)
// The render graph's builds without window shadows (CS_INTERIOR_SUN_WINDOWS off): there are no window entry maps, and t75, t104, t107
// and t108 are other resources there. Every cascade reads as an unwritten map does in D3D11: inactive, and fully visible.
namespace WindowShadow
{
	bool Active(uint cascade) { return false; }
	bool AnyActive() { return false; }
	float Visibility(uint cascade, float3 positionLS, bool filtered = true) { return 1; }
	float ActiveVisibility(uint cascade, float3 positionLS, bool filtered = true) { return 0; }
}
#else
// The window entry maps' declarations, by build:
// - D3D11: the receivers on t75, t104 and t107 and the caster entries on t108. Slots no other shader declares: the receiver entries
//   stay bound to PS and CS from the end of the shadow maps until the next frame's shadow maps.
// - Drawcall Limit Fix's Lighting (the includer defines WINDOW_SHADOW_FRAME_TEXTURES): its frame textures t34, t40 and t41
//   (DCLF::Integrations::InteriorSun).
// - The native shadow mask (UTILITY_ORG): heap indices of its draw's spare texture slots t1, t3 and t7.
// - The native volumetric lighting (ISVolumetricLightingGenerateCS): its own resources.
// - Every other build reads none: every cascade reads as an unwritten map does in D3D11, inactive and fully visible.
// A cascade the frame wrote no entries for reads as at most one texel: unbound on D3D11 (0 by 0), the graph's null texture or an
// entry map that does not exist (1 by 1). So Active and ReceiverVisibility take a map of one texel or less as none.
// Pulled shadow casters (DCLF_PULLED) take their caster entries from their view (ClipSunwardCaster's argument).
#if !defined(CS_ORG_BINDLESS) && !defined(DCLF_BINDLESS)
#	define WINDOW_SHADOW_RECEIVERS
#	define WINDOW_SHADOW_CASTER_REGISTER
// An unwritten map.
#	define WINDOW_ENTRIES_MISSING(width) width == 0
#	define WINDOW_ENTRIES_WRITTEN(width) width != 0
#elif defined(DCLF_BINDLESS) && defined(WINDOW_SHADOW_FRAME_TEXTURES)
#	define WINDOW_SHADOW_RECEIVERS
namespace WindowShadow
{
	Texture2D<float> NearEntry : register(t34);
	Texture2D<float> FarEntry : register(t40);
	Texture2D<float> DistantEntry : register(t41);
}
#elif defined(UTILITY_ORG) && !defined(UTILITY_ORG_SCENE) && defined(PSHADER)
#	define WINDOW_SHADOW_RECEIVERS
namespace WindowShadow
{
	static Texture2D<float> NearEntry = ResourceDescriptorHeap[ShadowMaskDraw.Textures[0].y];
	static Texture2D<float> FarEntry = ResourceDescriptorHeap[ShadowMaskDraw.Textures[0].w];
	static Texture2D<float> DistantEntry = ResourceDescriptorHeap[ShadowMaskDraw.Textures[1].w];
}
#elif defined(CS_ORG_BINDLESS) && defined(VL_GENERATE_RESOURCES)
#	define WINDOW_SHADOW_RECEIVERS
namespace WindowShadow
{
	static Texture2D<float> NearEntry = WindowEntriesNear;
	static Texture2D<float> FarEntry = WindowEntriesFar;
	static Texture2D<float> DistantEntry = WindowEntriesDistant;
}
#endif
#if !defined(WINDOW_ENTRIES_MISSING)
#	define WINDOW_ENTRIES_MISSING(width) width <= 1
#	define WINDOW_ENTRIES_WRITTEN(width) width > 1
#endif

namespace WindowShadow
{
#if defined(WINDOW_SHADOW_CASTER_REGISTER)
	Texture2D<float> NearEntry : register(t75);
	Texture2D<float> FarEntry : register(t104);
	Texture2D<float> DistantEntry : register(t107);
	Texture2D<float> CasterEntry : register(t108);
#endif

#if defined(CS_ORG_BINDLESS) || defined(DCLF_BINDLESS)
	// The graph's entry maps are R16_UNORM, one texel to 2x2 of the cascade's. A texel holds 12 bits of depth over 4 bits of
	// coverage, so MAX blending keeps the furthest pane with its own coverage. Depth 0 is no pane.
	static const float EntryMax = 65535.0;
	static const float DepthCodes = 4095.0;
	// The first codes order the panes sunward of the cascade's near plane; the rest cover its depth range.
	static const float SunwardCodes = 63.0;
	// Coverage codes 0 to 11 are an ordinary pane's, from closed to open. 12 to 15 are a transmit-only pane's, whose own geometry
	// keeps casting. The upper half of either passes the alpha test.
	static const uint PlainLevels = 11u;
	static const uint TransmitOnlyCode = 12u;
	static const uint TransmitOnlyLevels = 3u;

	/// The depth as a code with its fraction, which entries round up: towards the room, so a wall just behind its pane is cut.
	float DepthCode(float depth)
	{
		return depth < 0 ? SunwardCodes * rcp(1.0 - depth) : SunwardCodes + saturate(depth) * (DepthCodes - SunwardCodes);
	}

	uint EntryCode(float entry) { return (uint)round(entry * EntryMax); }
	float EntryDepthCode(float entry) { return float(EntryCode(entry) >> 4u); }

	/// `depth` is the furthest the pane reaches inside the texel.
	float EncodePane(float depth, float alpha, float threshold, bool transmitOnly = false)
	{
		const bool open = alpha < threshold;
		float coverage = float(open);
		if (threshold > 0 && threshold < 1)
			coverage = open ? 1.0 - 0.5 * alpha / threshold : 0.5 * (1.0 - alpha) / (1.0 - threshold);
		const uint levels = transmitOnly ? TransmitOnlyLevels : PlainLevels;
		// A level on the alpha test's side of one half, so the level alone tells whether the pane is open.
		const uint passing = (levels + 1u) / 2u;
		uint level = (uint)round(saturate(coverage) * levels);
		level = open ? max(level, passing) : min(level, passing - 1u);
		const uint code = ((uint)clamp(ceil(DepthCode(depth)), 1.0, DepthCodes) << 4u) | (level + (transmitOnly ? TransmitOnlyCode : 0u));
		return float(code) / EntryMax;
	}

	float Coverage(float entry)
	{
		const uint code = EntryCode(entry) & 0xFu;
		return code < TransmitOnlyCode ? float(code) / PlainLevels : float(code - TransmitOnlyCode) / TransmitOnlyLevels;
	}

	bool Open(float entry)
	{
		return Coverage(entry) > 0.5;
	}

	bool ReachesPane(float depth, float entry)
	{
		return DepthCode(depth) >= EntryDepthCode(entry);
	}

	// A transmit-only pane (a trellis or grate) lets its own geometry keep casting shadows.
	bool KeepCaster(float depth, float entry)
	{
		return (EntryCode(entry) & 0xFu) >= TransmitOnlyCode || ReachesPane(depth, entry);
	}
#else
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
#endif

#if defined(WINDOW_SHADOW_CASTER_REGISTER)
	void ClipSunwardCaster(float2 rasterPosition, float casterDepth)
	{
		float entry = CasterEntry.Load(int3(int2(rasterPosition.xy), 0));
		if (!KeepCaster(casterDepth, entry))
			discard;
	}
#else
	void ClipSunwardCaster(Texture2D<float> casterEntries, float2 rasterPosition, float casterDepth)
	{
		float entry = casterEntries.Load(int3(int2(rasterPosition.xy), 0));
		if (!KeepCaster(casterDepth, entry))
			discard;
	}
#endif

#if defined(CS_ORG_BINDLESS) || defined(DCLF_BINDLESS)
	float TexelVisibility(Texture2D<float> entries, int2 texel, float receiverDepth)
	{
		const float entry = entries.Load(int3(texel, 0));
		return ReachesPane(receiverDepth, entry) ? Coverage(entry) : 0;
	}

	float ReceiverVisibility(Texture2D<float> entries, float3 positionLS, bool filtered)
	{
		uint width, height;
		entries.GetDimensions(width, height);
		if (WINDOW_ENTRIES_MISSING(width))
			return 1;
		float2 texel = positionLS.xy * float2(width, height);
		if (!filtered) {
			const float entry = entries.Load(int3(int2(floor(texel)), 0));
			return Open(entry) && ReachesPane(positionLS.z, entry);
		}
		// Two texels a side span four of the cascade's, the footprint of the 3x3 filter its shadow gets.
		texel -= 0.5;
		const int2 base = int2(floor(texel));
		const float2 fraction = frac(texel);
		const float2 top = float2(TexelVisibility(entries, base, positionLS.z), TexelVisibility(entries, base + int2(1, 0), positionLS.z));
		const float2 bottom = float2(TexelVisibility(entries, base + int2(0, 1), positionLS.z), TexelVisibility(entries, base + int2(1, 1), positionLS.z));
		const float2 rows = lerp(top, bottom, fraction.y);
		return lerp(rows.x, rows.y, fraction.x);
	}
#else
	float TexelVisibility(Texture2D<float> entries, int2 texel, float receiver)
	{
		float entry = entries.Load(int3(texel, 0));
		return receiver >= EntryDepth(entry) ? Coverage(entry) : 0;
	}

	float ReceiverVisibility(Texture2D<float> entries, float3 positionLS, bool filtered)
	{
		uint width, height;
		entries.GetDimensions(width, height);
		if (WINDOW_ENTRIES_MISSING(width))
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
#endif

#if defined(WINDOW_SHADOW_RECEIVERS)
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
		return WINDOW_ENTRIES_WRITTEN(width);
	}
#else
	float Visibility(uint cascade, float3 positionLS, bool filtered = true) { return 1; }
	bool Active(uint cascade) { return false; }
#endif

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
#endif  // no INTERIOR_SUN_WINDOWS
#endif
