// Copyright 2023 Sony Interactive Entertainment.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// If you have feedback, or found this code useful, we'd love to hear from you.
// https://www.bendstudio.com
// https://www.twitter.com/bendstudio
//
// We are *always* looking for talented graphics and technical programmers!
// https://www.bendstudio.com/careers

// Common screen space shadow projection code (GPU):
//--------------------------------------------------------------

// The main shadow generation function is WriteScreenSpaceShadow(), it will read a depth texture, and write to a shadow texture
// This code is setup to target DX12 DXC shader compiler, but has also been tested on PS5 with appropriate API remapping.
// It can compile to DX11, but requires some modifications (e.g., early-out's use of wave intrinsics is not supported in DX11).
// Note; you can customize the 'EarlyOutPixel' function to perform custom early-out logic to optimize this shader.

#define WAVE_SIZE 64  // Wavefront size of the compute shader running this code.                                                                                                                      \

//#if defined(__HLSL_VERSION) || defined(__hlsl_dx_compiler)

#define USE_HALF_PIXEL_OFFSET 1  // Apply a 0.5 texel offset when sampling a texture. Toggle this macro if the output shadow has odd, regular grid-like artefacts.

// HLSL enforces that a pixel offset in a Sample() call must be a compile time constant, which isn't always required - and in some cases can give a small perf boost if used.
#define USE_UV_PIXEL_BIAS 1  // Use Sample(uv + bias) instead of Sample(uv, bias)

//#endif

// This is the list of runtime properties to pass to the shader
// Wherever possible, it is highly recommended to have these values be compile-time constants
struct DispatchParameters
{
	// Visual configuration:
	// These values will require manual tuning.
	// All shadow computation is performed in non-linear depth space (not in world space), so tuned value choices will depend on scene depth distribution (as determined by the Projection Matrix setup).

	half SurfaceThickness;  // This is the assumed thickness of each pixel for shadow-casting, measured as a percentage of the difference in non-linear depth between the sample and FarDepthValue.
							// Recommended starting value: 0.005 (0.5%)

	half BilinearThreshold;  // Percentage threshold for determining if the difference between two depth values represents an edge, and should not perform interpolation.
							 // To tune this value, set 'DebugOutputEdgeMask' to true to visualize where edges are being detected.
							 // Recommended starting value: 0.02 (2%)

	half ShadowContrast;  // A contrast boost is applied to the transition in/out of shadow.
						  // Recommended starting value: 2 or 4. Values >= 1 are valid.

	float2 DynamicRes;

	bool IgnoreEdgePixels;  // If an edge is detected, the edge pixel will not contribute to the shadow.
							// If a very flat surface is being lit and rendered at an grazing angles, the edge detect may incorrectly detect multiple 'edge' pixels along that flat surface.
							// In these cases, the grazing angle of the light may subsequently produce aliasing artefacts in the shadow where these incorrect edges were detected.
							// Setting this value to true would mean that those pixels would not cast a shadow, however it can also thin out otherwise valid shadows, especially on foliage edges.
							// Recommended starting value: false, unless typical scenes have numerous large flat surfaces, in which case true.

	bool UsePrecisionOffset;  // A small offset is applied to account for an imprecise depth buffer (recommend off)

	bool BilinearSamplingOffsetMode;  // There are two modes to compute bilinear samples for shadow depth:
									  // true = sampling points for pixels are offset to the wavefront shared ray, shadow depths and starting depths are the same. Can project more jagged/aliased shadow lines in some cases.
									  // false = sampling points for pixels are not offset and start from pixel centers. Shadow depths are biased based on depth gradient across the current pixel bilinear sample. Has more issues in back-face / grazing areas.
									  // Both modes have subtle visual differences, which may / may not exaggerate depth buffer aliasing that gets projected in to the shadow.
									  // Evaluating the visual difference between each mode is recommended, then hard-coding the mode used to optimize the shader.
									  // Recommended starting value: false

	// Debug views
	bool DebugOutputEdgeMask;     // Use this to visualize edges, for tuning the 'BilinearThreshold' value.
	bool DebugOutputThreadIndex;  // Debug output to visualize layout of compute threads
	bool DebugOutputWaveIndex;    // Debug output to visualize layout of compute wavefronts, useful to sanity check the Light Coordinate is being computed correctly.

	// Culling / Early out:
	//half2 DepthBounds;					// Depth Bounds (min, max) for the on-screen volume of the light. Typically (0,1) for directional lights. Only used when 'UseEarlyOut' is true.

	//bool UseEarlyOut;					// Set to true to early-out when depth values are not within [DepthBounds] - otherwise DepthBounds is unused
	// [Optionally customize the 'EarlyOutPixel()' function to perform your own early-out logic, e.g. skipping pixels that a shadow map indicates are already fully occluded]
	// This can dramatically reduce cost when only a small portion of the pixels need a shadow term (e.g., cull out sky pixels), however it does have some overhead (~15%) in worst-case where nothing early-outs
	// Note; Early-out is most efficient when WAVE_SIZE matches the hardware wavefront size - otherwise cross wave communication is required.

	// Set sensible starting tuning values
	void SetDefaults()
	{
		SurfaceThickness = 0.005;
		BilinearThreshold = 0.02;
		ShadowContrast = 4;
		IgnoreEdgePixels = false;
		UsePrecisionOffset = false;
		BilinearSamplingOffsetMode = false;
		DebugOutputEdgeMask = false;
		DebugOutputThreadIndex = false;
		DebugOutputWaveIndex = false;
	}

	// Runtime data returned from BuildDispatchList():
	half4 LightCoordinate;  // Values stored in DispatchList::LightCoordinate_Shader by BuildDispatchList()
	int2 WaveOffset;        // Values stored in DispatchData::WaveOffset_Shader by BuildDispatchList()

	// Renderer Specific Values:
	half FarDepthValue;   // Set to the Depth Buffer Value for the far clip plane, as determined by renderer projection matrix setup (typically 0).
	half NearDepthValue;  // Set to the Depth Buffer Value for the near clip plane, as determined by renderer projection matrix setup (typically 1).

	// Sampling data:
	half2 InvDepthTextureSize;  // Inverse of the texture dimensions for 'DepthTexture' (used to convert from pixel coordinates to UVs)
								// If 'PointBorderSampler' is an Unnormalized sampler, then this value can be hard-coded to 1.
								// The 'USE_HALF_PIXEL_OFFSET' macro might need to be defined if sampling at exact pixel coordinates isn't precise (e.g., if odd patterns appear in the shadow).

	// TERRAIN_BLENDING ON  -> bound to TerrainBlending::blendedDepthTexture (R32_FLOAT) — must NOT be unorm.
	// TERRAIN_BLENDING OFF -> bound to game's kPOST_ZPREPASS_COPY (R24_UNORM_X8_TYPELESS) — unorm.
#if defined(TERRAIN_BLENDING)
	Texture2D<float> DepthTexture;  // Depth Buffer Texture (rasterized non-linear depth, R32_FLOAT)
#else
	Texture2D<unorm float> DepthTexture;  // Depth Buffer Texture (rasterized non-linear depth, R24_UNORM_X8_TYPELESS)
#endif
	RWTexture2D<unorm float2> OutputTexture;  // Front- and back-facing shadow visibility (typically R8G8_UNORM)

	SamplerState PointBorderSampler;  // A point sampler, with Wrap Mode set to Clamp-To-Border-Color (D3D12_TEXTURE_ADDRESS_MODE_BORDER), and Border Color set to "FarDepthValue" (typically zero), or some other far-depth value out of DepthBounds.
									  // If you have issues where invalid shadows are appearing from off-screen, it is likely that this sampler is not correctly setup
};

// Forward declare:
// Generate the shadow
//	Call this function from a compute shader with thread dimensions: numthreads[WAVE_SIZE, 1, 1]
//
//	(int3)	inGroupID:			Compute shader group id register (SV_GroupID)
//	(int)	inGroupThreadId:	Compute shader group thread id register (SV_GroupThreadID)
void WriteScreenSpaceShadow(struct DispatchParameters inParameters, int3 inGroupID, int inGroupThreadID);

// The diagonal ray ends its edge, so it also owns texels up to the diagonal
// xy is the ray's start relative to the light texel, with abs(xy.x) == abs(xy.y)
static bool FindDiagonalTexel(int2 xy, half2 light_xy_fraction, half thread_step, out int2 outOffset)
{
	half major_start = abs(xy.y) + (xy.y > 0 ? -light_xy_fraction.y : light_xy_fraction.y);
	int row = xy.y - sign(xy.y) * (int)thread_step;
	half convergence = thread_step / (major_start - thread_step);
	int nearest = xy.x + (int)floor((light_xy_fraction.x - xy.x) * thread_step / major_start + 0.5);

	outOffset = 0;
	bool owns = false;
	[unroll] for (int candidate = -1; candidate <= 1; candidate++)
	{
		int minor = nearest + candidate;
		int owner = minor + (int)floor((minor - light_xy_fraction.x) * convergence + 0.5);
		owner = xy.x > 0 ? min(owner, xy.x) : max(owner, xy.x);
		if (owner == xy.x && abs(minor) <= abs(row)) {
			outOffset = int2(minor, row);
			owns = true;
		}
	}
	return owns;
}

// Gets the start pixel coordinates for the pixels in the wavefront
// Also returns the delta to get to the next pixel after WAVE_COUNT pixels along the ray
// Each group reads depth along a line midway between two neighbouring texel rays, and shades the texels both of them own.
// Dispatch half of WaveCount[0] groups on X.
static void ComputeWavefrontExtents(DispatchParameters inParameters, int3 inGroupID, uint inGroupThreadID, out half2 outDeltaXY, out half2 outPixelXY, out half outPixelDistance, out bool outMajorAxisX, out int2 outOwnedTexel[2], out bool2 outOwnsTexel, out half outRaySide)
{
	int2 xy = inGroupID.yz * WAVE_SIZE + inParameters.WaveOffset.xy;

	//integer light position / fractional component
	half2 light_xy = floor(inParameters.LightCoordinate.xy) + 0.5;
	half2 light_xy_fraction = inParameters.LightCoordinate.xy - light_xy;
	bool reverse_direction = inParameters.LightCoordinate.w > 0.0f;

	int2 sign_xy = sign(xy);
	bool horizontal = abs(xy.x + sign_xy.y) < abs(xy.y - sign_xy.x);

	int2 axis;
	axis.x = horizontal ? (+sign_xy.y) : (0);
	axis.y = horizontal ? (0) : (-sign_xy.x);

	// Apply wave offset
	xy = axis * (int)inGroupID.x * 2 + xy;
	half2 xy_f = (half2)xy + 0.5 * axis;

	// For interpolation to the light center, we only really care about the larger of the two axis
	bool x_axis_major = abs(xy_f.x) > abs(xy_f.y);
	half major_axis = x_axis_major ? xy_f.x : xy_f.y;

	half major_axis_start = abs(major_axis);
	half major_axis_end = abs(major_axis) - (half)WAVE_SIZE;

	half ma_light_frac = x_axis_major ? light_xy_fraction.x : light_xy_fraction.y;
	ma_light_frac = major_axis > 0 ? -ma_light_frac : ma_light_frac;

	// back in to screen direction
	half2 start_xy = xy_f + light_xy;

	// For the very inner most ring, we need to interpolate to a pixel centered UV, so the UV->pixel rounding doesn't skip output pixels
	half2 end_xy = lerp(inParameters.LightCoordinate.xy, start_xy, (major_axis_end + ma_light_frac) / (major_axis_start + ma_light_frac));

	// The major axis should be a round number
	half2 xy_delta = (start_xy - end_xy);

	// Inverse the read order when reverse direction is true
	half thread_step = (half)(inGroupThreadID ^ (reverse_direction ? 0 : (WAVE_SIZE - 1)));

	half2 pixel_xy = lerp(start_xy, end_xy, thread_step / (half)WAVE_SIZE);
	half pixel_distance = major_axis_start - thread_step + ma_light_frac;

	// Each texel's nearest texel ray owns it; overlapping group writes are unordered
	// Texel rays are at most a texel apart, so only the texel nearest to a ray can belong to it
	int row = (int)major_axis - sign(major_axis) * (int)thread_step;
	half minor_light_frac = x_axis_major ? light_xy_fraction.y : light_xy_fraction.x;
	half2 ray_minor = x_axis_major ? half2(xy.y, xy.y + axis.y) : half2(xy.x, xy.x + axis.x);
	half2 nearest = ray_minor + floor((minor_light_frac - ray_minor) * (thread_step / (major_axis_start + ma_light_frac)) + 0.5);
	half2 owner = nearest + floor((nearest - minor_light_frac) * (thread_step / pixel_distance) + 0.5);
	// Texels past the diagonal belong to the other axis, as in x_axis_major
	half diagonal = abs((half)row);
	outOwnsTexel = and(owner == ray_minor, x_axis_major ? abs(nearest) < diagonal : abs(nearest) <= diagonal);

	int2 offset[2];
	offset[0] = x_axis_major ? int2(row, nearest.x) : int2(nearest.x, row);
	offset[1] = x_axis_major ? int2(row, nearest.y) : int2(nearest.y, row);
	// Only a group's first ray can start on the diagonal
	[branch] if (abs(xy.x) == abs(xy.y))
		outOwnsTexel.x = FindDiagonalTexel(xy, light_xy_fraction, thread_step, offset[0]);

	outOwnedTexel[0] = (int2)floor(inParameters.LightCoordinate.xy) + offset[0];
	outOwnedTexel[1] = (int2)floor(inParameters.LightCoordinate.xy) + offset[1];

	outPixelXY = pixel_xy;
	outPixelDistance = pixel_distance;
	outDeltaXY = xy_delta;
	outMajorAxisX = x_axis_major;
	outRaySide = x_axis_major ? axis.y : axis.x;
}

// Reads past the DRS render area are off-screen, like reads past the texture
static half SampleDepth(DispatchParameters inParameters, half2 inTexelXY)
{
#if USE_HALF_PIXEL_OFFSET
	inTexelXY += 0.5;
#endif
	half2 coord = inTexelXY * inParameters.InvDepthTextureSize * inParameters.DynamicRes;
	return all(coord < inParameters.DynamicRes) ? inParameters.DepthTexture.SampleLevel(inParameters.PointBorderSampler, coord, 0) : inParameters.FarDepthValue;
}

// Number of bilinear sample reads performed per-thread
// A thread reaches at most SAMPLE_COUNT past the end of its wavefront
#define READ_COUNT ((SAMPLE_COUNT + WAVE_SIZE - 1) / WAVE_SIZE + 1)

// Common shared data: a depth for each of the two texel rays. With one depth for both, thin casters flicker as the light moves.
groupshared half2 DepthData[READ_COUNT * WAVE_SIZE];

// Generate the shadow
//	Call this function from a compute shader with thread dimensions: numthreads[WAVE_SIZE, 1, 1]
//
//	(int3)	inGroupID:			Compute shader group id register (SV_GroupID)
//	(int)	inGroupThreadId:	Compute shader group thread id register (SV_GroupThreadID)
void WriteScreenSpaceShadow(DispatchParameters inParameters, int3 inGroupID, int inGroupThreadID)
{
	half2 xy_delta;
	half2 pixel_xy;
	half pixel_distance;
	bool x_axis_major;  // major axis is x axis? abs(xy_delta.x) > abs(xy_delta.y).
	int2 owned_texel[2];
	bool2 owns_texel;
	half ray_side;  // direction from the first texel ray to the second on the minor axis

	ComputeWavefrontExtents(inParameters, (int3)inGroupID, inGroupThreadID.x, xy_delta, pixel_xy, pixel_distance, x_axis_major, owned_texel, owns_texel, ray_side);

	// Read in the depth values
	half2 shadowing_depth[READ_COUNT];
	half sample_distance[READ_COUNT];

	const half direction = -inParameters.LightCoordinate.w;
	const half z_sign = inParameters.NearDepthValue > inParameters.FarDepthValue ? -1 : +1;

	int i;
	bool is_edge = false;
	half2 first_depths = 0;
	int2 first_texel = 0;
	int2 first_neighbour = 0;
	bool skip_pixel = false;

	static const half kDepthThicknessFloor = 1e-4h;  // Prevents division by zero in depth_scale when depth is at the far clip plane

	[unroll] for (i = 0; i < READ_COUNT; i++)
	{
		// We sample depth twice per pixel per sample, and interpolate with an edge detect filter
		// Interpolation should only occur on the minor axis of the ray - major axis coordinates should be at pixel centers
		half2 read_xy = floor(pixel_xy);

		half minor_axis = x_axis_major ? pixel_xy.y : pixel_xy.x;

		// If a pixel has been detected as an edge, then optionally (inParameters.IgnoreEdgePixels) don't include it in the shadow
		const half edge_skip = 1e20;  // if edge skipping is enabled, apply an extreme value/blend on edge samples to push the value out of range

		half2 depths;
		half bilinear = frac(minor_axis) - 0.5;

		half bias = bilinear > 0 ? 1 : -1;
		half2 offset_xy = half2(x_axis_major ? 0 : bias, x_axis_major ? bias : 0);

		// HLSL enforces that a pixel offset is a compile-time constant, which isn't strictly required (and can sometimes be a bit faster)
		// So this fallback will use a manual uv offset instead
		// Apply DynamicRes after offset_xy addition so the bilinear neighbour samples exactly 1 texel away.
		depths.x = SampleDepth(inParameters, read_xy);
		depths.y = SampleDepth(inParameters, read_xy + offset_xy);

		// Depth thresholds (bilinear/shadow thickness) are based on a fractional ratio of the difference between sampled depth and the far clip depth
		// Each texel ray gets the texel on its side, with the other one as its bilinear neighbour
		half2 ray_depths = bias * ray_side > 0 ? depths.xy : depths.yx;
		half2 depth_thickness_scale = max(abs(inParameters.FarDepthValue - ray_depths), kDepthThicknessFloor);

		// If depth variance is more than a specific threshold, then just use point filtering
		bool2 use_point_filter = abs(depths.x - depths.y) > depth_thickness_scale * inParameters.BilinearThreshold;

		// Store for debug output when inParameters.DebugOutputEdgeMask is true
		if (i == 0) {
			is_edge = any(use_point_filter);
			first_depths = depths;
			first_texel = (int2)read_xy;
			first_neighbour = (int2)(read_xy + offset_xy);
		}

		half2 edge_depth = inParameters.IgnoreEdgePixels ? edge_skip : ray_depths;
		// Any sample in this wavefront is possibly interpolated towards the bilinear sample
		// So use should use a shadowing depth that is further away, based on the difference between the two samples
		half2 shadow_depth = ray_depths + abs(depths.x - depths.y) * z_sign;

		// Shadows cast from this depth
		shadowing_depth[i] = select(use_point_filter, edge_depth, shadow_depth);

		// Store for later
		sample_distance[i] = pixel_distance + (WAVE_SIZE * i) * direction;

		// Iterate to the next pixel along the ray. This will be WAVE_SIZE pixels along the ray...
		pixel_xy += xy_delta * direction;
	}

	// Write the shadow depths to LDS
	[unroll] for (i = 0; i < READ_COUNT; i++)
	{
		// Perspective correct the shadowing depth, in this space, all light rays are parallel
		half2 stored_depth = (shadowing_depth[i] - inParameters.LightCoordinate.z) / sample_distance[i];

		if (i != 0) {
			// For pixels within sampling distance of the light, it is possible that sampling will
			// overshoot the light coordinate for extended reads. We want to ignore these samples
			stored_depth = sample_distance[i] > 0 ? stored_depth : 1e10;
		}

		// Store the depth values in groupshared
		int idx = (i * WAVE_SIZE) + inGroupThreadID.x;
		DepthData[idx] = stored_depth;
	}

	// Sync wavefronts now groupshared DepthData is written
	GroupMemoryBarrierWithGroupSync();

	// Duplicate rays own no texel; the owner shades its texel from that texel's depth
	if (!any(owns_texel))
		return;

	// Nearly always the two texels already read
	half2 start_depth;
	int ray;
	[unroll] for (ray = 0; ray < 2; ray++)
	{
		bool is_first = all(owned_texel[ray] == first_texel);
		start_depth[ray] = is_first ? first_depths.x : first_depths.y;
		[branch] if (owns_texel[ray] && !is_first && any(owned_texel[ray] != first_neighbour))
			start_depth[ray] = SampleDepth(inParameters, owned_texel[ray]);
	}

	owns_texel = and(owns_texel, and(start_depth != 0.0, start_depth != 1.0));
	if (!any(owns_texel))
		return;

	half2 depth_thickness_scale = max(abs(inParameters.FarDepthValue - start_depth), kDepthThicknessFloor);

	// lerp away from far depth by a tiny fraction?
	if (inParameters.UsePrecisionOffset)
		start_depth = lerp(start_depth, inParameters.FarDepthValue, -1.0 / 0xFFFF);

	// perspective correct the depth
	start_depth = (start_depth - inParameters.LightCoordinate.z) / sample_distance[0];

	// Start by reading the next value
	int sample_index = inGroupThreadID.x + 1;

	// This is the inverse of how large the shadowing window is for the projected sample data.
	// All values in the LDS sample list are scaled by 1.0 / sample_distance, such that all light directions become parallel.
	// The multiply by sample_distance[0] here is to compensate for the projection divide in the data.
	// The 1.0 / inParameters.SurfaceThickness is to adjust user selected thickness. So a 0.5% thickness will scale depth values from [0,1] to [0,200]. The shadow window is always 1 wide.
	// 1.0 / depth_thickness_scale is because SurfaceThickness is percentage of remaining depth between the sample and the far clip - not a percentage of the full depth range.
	// The min() function is to make sure the window is a minimum width when very close to the light. The +direction term will bias the result so the pixel at the very center of the light is either fully lit or shadowed
	half2 depth_scale = min(sample_distance[0] + direction, 1.0 / inParameters.SurfaceThickness) * sample_distance[0] / depth_thickness_scale;

	// March in stored units and scale once afterwards: one subtract and one min per comparison
	// The regular offset moves the receiver toward the light-facing side of its
	// depth window. Reversing it gives back-facing/transmissive receivers a ray
	// origin on the other side of that window, preventing their own continuous
	// surface from shadowing the whole back side.
	half2 window = z_sign / depth_scale;
	half2 front_start_depth = start_depth - window;
	half2 back_start_depth = start_depth + window;
	half4 front_x = 1e30, front_y = 1e30, back_x = 1e30, back_y = 1e30;

	// By using 4 values, the average shadow can be taken, which can help soften single-pixel shadows.
	// Always a loop: unrolled, this march is around twice as slow and fxc takes seconds at high sample counts
#if (SAMPLE_COUNT / 4) * 4 != SAMPLE_COUNT
#	error SAMPLE_COUNT must be a multiple of 4
#endif
	[loop] for (i = 0; i < SAMPLE_COUNT; i += 4)
	{
		[unroll] for (int j = 0; j < 4; j++)
		{
			half2 shadow_depth = DepthData[sample_index + i + j];
			front_x[j] = min(front_x[j], abs(shadow_depth.x - front_start_depth.x));
			front_y[j] = min(front_y[j], abs(shadow_depth.y - front_start_depth.y));
			back_x[j] = min(back_x[j], abs(shadow_depth.x - back_start_depth.x));
			back_y[j] = min(back_y[j], abs(shadow_depth.y - back_start_depth.y));
		}
	}

	half4 front_shadow_value[2] = { min(front_x * abs(depth_scale.x), 1), min(front_y * abs(depth_scale.y), 1) };
	half4 back_shadow_value[2] = { min(back_x * abs(depth_scale.x), 1), min(back_y * abs(depth_scale.y), 1) };

	// Apply the contrast value.
	// A value of 0 indicates a sample was exactly matched to the reference depth (and the result is fully shadowed)
	// We want some boost to this range, so samples don't have to exactly match to produce a full shadow.
	[unroll] for (ray = 0; ray < 2; ray++)
	{
		half4 front = saturate(front_shadow_value[ray] * inParameters.ShadowContrast + (1 - inParameters.ShadowContrast));
		half4 back = saturate(back_shadow_value[ray] * inParameters.ShadowContrast + (1 - inParameters.ShadowContrast));
		// Take the average of 4 samples, this is useful to reduces aliasing noise in the source depth, especially with long shadows.
		if (owns_texel[ray])
			inParameters.OutputTexture[owned_texel[ray]] = half2(dot(front, 0.25), dot(back, 0.25));
	}
}
