// Ray traces through a height field bounded by a height pyramid (ExtendedMaterialsHeightPyramid.hlsli),
// shared by every parallax source. Included once per source (no include guard), inside namespace
// ExtendedMaterials, with:
//   EM_TRACE_SUFFIX            appended to the function names (TraceParallaxMarch<Suffix>, ...)
//   EM_TRACE_PARAMS            the source's extra parameters, with a leading comma
//   EM_TRACE_BOUNDS(UV, LEVEL) normalized (min, max) height over the level-LEVEL cell at UV
//   EM_TRACE_HEIGHT(UV)        normalized height at UV
// Heights are the march's normalized units: the view ray enters at 1 and leaves at 0.
// The macros are undefined at the end.
//
// Traversal (maximum mipmaps, Tevs et al. 2008; quadtree displacement mapping, Drobot 2009):
// a cell whose maximum the ray clears is skipped whole and the trace steps up a level;
// otherwise the ray advances to the maximum's plane and steps down. A walked cell stays at its level. At the finest level the
// sample footprint allows, the segment is walked with real heights, and a crossing is
// refined by bisection, then a secant step.

#define EM_TRACE_CAT_(A, B) A##B
#define EM_TRACE_CAT(A, B) EM_TRACE_CAT_(A, B)

/// Parameter s in [0, 1] where the view ray first meets the height field. The ray is at UV
/// start + delta * s and height 1 - s. hit is false when it leaves the height range unmet.
/// texelsPerUV: height texels per UV at the sampled mip, which sets the fine walk's spacing.
float EM_TRACE_CAT(TraceParallaxMarch, EM_TRACE_SUFFIX)(float2 start, float2 delta, uint minLevel, float texelsPerUV, out bool hit EM_TRACE_PARAMS)
{
	hit = false;
	const uint startLevel = PyramidStartLevelOf(delta, minLevel, PyramidBaseCells, PyramidLevels);
	// Heights are sampled at multiples of 1 / steps along the ray, whatever cells it crosses, about eight to a cell. Counted from
	// the cells' borders they would jump where a groove crosses the grid, which draws the groove's edge as a comb.
	const float cellTexels = texelsPerUV / (float)(PyramidBaseCells >> minLevel);
	const float steps = max(ceil(length(delta) * texelsPerUV / max(cellTexels * 0.125, 2.0)), 1.0);
	uint level = startLevel;
	float s = 0.0;
	float sLo = 0.0;
	float sHi = 0.0;
	float fLo = 0.0;
	float fHi = 0.0;
	// The last sample above the surface, by its place.
	float kAbove = -2.0;
	float fAbove = 0.0;

	[loop] for (uint i = 0; i < ParallaxTraceMaxIterations && s < 1.0; i++)
	{
		const float2 uv = start + delta * s;
		const float n = (float)(PyramidBaseCells >> level);
		const float2 cellsPerParam = delta * n;
		const float sExit = min(s + PyramidCellExit(uv, n, cellsPerParam), 1.0);
		const float2 bounds = EM_TRACE_BOUNDS(uv, level);
		const float sTop = 1.0 - bounds.y;

		[branch] if (sTop >= sExit)
		{
			// The ray stays above this cell's maximum.
			s = sExit + PyramidCellNudge(cellsPerParam);
			level = min(level + 1, startLevel);
			continue;
		}

		s = max(s, sTop);
		[branch] if (level > minLevel)
		{
			level--;
			continue;
		}

		// Finest usable level: the ray's sample places in this cell, with real heights. The ray's end belongs to its last cell.
		const float sNext = sExit + PyramidCellNudge(cellsPerParam);
		[loop] for (float k = max(ceil(s * steps - 1e-3), 0.0); k <= steps && (k < sNext * steps || sExit >= 1.0); k += 1.0)
		{
			const float sk = k * rcp(steps);
			const float fk = EM_TRACE_HEIGHT(start + delta * sk) - (1.0 - sk);
			[branch] if (fk >= 0.0)
			{
				hit = true;
				// One step back the ray was above the surface: it was sampled there, or a cell it cleared was skipped.
				sLo = max(sk - rcp(steps), 0.0);
				fLo = fAbove;
				[branch] if (kAbove != k - 1.0)
					fLo = EM_TRACE_HEIGHT(start + delta * sLo) - (1.0 - sLo);
				sHi = sk;
				fHi = fk;
				break;
			}
			kAbove = k;
			fAbove = fk;
		}
		[branch] if (hit) break;

		// Stay at the finest level: on rough relief its neighbour needs walking too, and only a skipped cell climbs.
		s = sNext;
	}

	float result = saturate(s);
	[branch] if (hit)
	{
		[loop] for (uint j = 0; j < ParallaxTraceBisections; j++)
		{
			const float sMid = 0.5 * (sLo + sHi);
			const float fMid = EM_TRACE_HEIGHT(start + delta * sMid) - (1.0 - sMid);
			[flatten] if (fMid >= 0.0)
			{
				sHi = sMid;
				fHi = fMid;
			}
			else
			{
				sLo = sMid;
				fLo = fMid;
			}
		}
		result = lerp(sLo, sHi, saturate(-fLo * rcp(max(fHi - fLo, 1e-6))));
	}
	return result;
}

/// Light-cone visibility (before ParallaxShadowFinish) of the shadow ray from (uv0, h0); see
/// ParallaxShadowRay. Cells the ray clears by the whole cone are skipped, a cell whose minimum
/// covers the cone ends the trace dark, and only cells in between are sampled, about four times each,
/// at jittered places counted along the ray as in the view trace. maxIterations bounds the cells visited; the ray is taken as clear past it.
float EM_TRACE_CAT(TraceParallaxShadow, EM_TRACE_SUFFIX)(float2 uv0, float h0, ParallaxShadowRay ray, uint minLevel, uint maxIterations, float jitter EM_TRACE_PARAMS)
{
	const uint startLevel = PyramidStartLevelOf(ray.uvPerRise * ray.riseMax, minLevel, PyramidBaseCells, PyramidLevels);
	const float clearSlope = 1.0 - ParallaxShadowPenumbra;
	const float cellTexels = rcp(ray.texelUV * (float)(PyramidBaseCells >> minLevel));
	const float steps = clamp(ceil(length(ray.uvPerRise) * ray.riseMax / (ray.texelUV * max(cellTexels * 0.25, 2.0))), 1.0, 64.0);
	const float stepRise = ray.riseMax * rcp(steps);
	uint level = startLevel;
	float t = 0.0;
	float visibility = 1.0;

	[loop] for (uint i = 0; i < maxIterations && t < ray.riseMax; i++)
	{
		const float2 uv = uv0 + ray.uvPerRise * t;
		const float n = (float)(PyramidBaseCells >> level);
		const float2 cellsPerParam = ray.uvPerRise * n;
		const float tExit = min(t + PyramidCellExit(uv, n, cellsPerParam), ray.riseMax);
		const float2 bounds = EM_TRACE_BOUNDS(uv, level);

		// Fully lit across the cell: its maximum sits below the cone's lower edge, which is
		// lowest where the ray enters.
		[branch] if (bounds.y <= h0 + t * clearSlope)
		{
			t = tExit + PyramidCellNudge(cellsPerParam);
			level = min(level + 1, startLevel);
			continue;
		}
		// Fully dark: its minimum covers the cone even where the ray leaves, at its highest.
		[branch] if (bounds.x >= h0 + tExit + ray.footprint)
		{
			visibility = 0.0;
			break;
		}
		[branch] if (level > minLevel)
		{
			level--;
			continue;
		}

		const float tNext = tExit + PyramidCellNudge(cellsPerParam);
		// A steep ray's nudge can lead far past its end.
		const float tLast = min(tNext, ray.riseMax);
		[loop] for (float k = max(ceil(t * rcp(stepRise) - jitter), 0.0); (k + jitter) * stepRise < tLast && visibility > 0.0; k += 1.0)
		{
			const float tk = (k + jitter) * stepRise;
			visibility = min(visibility, ParallaxShadowTapVisibility(ray, h0, tk, EM_TRACE_HEIGHT(uv0 + ray.uvPerRise * tk)));
		}
		[branch] if (visibility <= 0.0) break;

		t = tNext;
	}
	return visibility;
}

#undef EM_TRACE_CAT
#undef EM_TRACE_CAT_
#undef EM_TRACE_SUFFIX
#undef EM_TRACE_PARAMS
#undef EM_TRACE_BOUNDS
#undef EM_TRACE_HEIGHT
