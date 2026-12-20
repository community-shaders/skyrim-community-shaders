#ifndef __GBUFFER_DEPENDENCY_HLSL__
#define __GBUFFER_DEPENDENCY_HLSL__

// https://knarkowicz.wordpress.com/2014/04/16/octahedron-normal-vector-encoding/

// A per-component choice: HLSL 2021 (DXC) takes no vector condition in ?:, and FXC has no select().
#if defined(__hlsl_dx_compiler)
#	define GBUFFER_SELECT(c, a, b) select(c, a, b)
#else
#	define GBUFFER_SELECT(c, a, b) ((c) ? (a) : (b))
#endif

namespace GBuffer
{
	// Masks2.y marks landscape. Masks2.x stores 1 - AO (skin AO on subsurface skin, vertex AO elsewhere).
	static const float LandscapeMask = 1.0f;

	half2 OctWrap(half2 v)
	{
		return (1.0h - abs(v.yx)) * GBUFFER_SELECT(v.xy >= 0.0h, 1.0h, -1.0h);
	}

	half2 EncodeNormal(half3 n)
	{
		n = -n;
		n /= (abs(n.x) + abs(n.y) + abs(n.z));
		n.xy = n.z >= 0.0h ? n.xy : OctWrap(n.xy);
		n.xy = n.xy * 0.5h + 0.5h;
		return n.xy;
	}

	half3 DecodeNormal(half2 f)
	{
		f = f * 2.0h - 1.0h;
		// https://twitter.com/Stubbesaurus/status/937994790553227264
		half3 n = half3(f.x, f.y, 1.0h - abs(f.x) - abs(f.y));
		half t = saturate(-n.z);
		n.xy += GBUFFER_SELECT(n.xy >= 0.0h, -t, t);
		return -normalize(n);
	}

	half2 EncodeNormalVanilla(half3 n)
	{
		n.z = max(1.0h / 1000.0h, sqrt(8.0h + -8.0h * n.z));
		n.xy /= n.z;
		return n.xy + 0.5h;
	}

}

#endif  // __GBUFFER_DEPENDENCY_HLSL__
