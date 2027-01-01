#ifndef SCENERENDERER_LIGHTINGPIXELSTAGES_HLSLI
#define SCENERENDERER_LIGHTINGPIXELSTAGES_HLSLI

#if !defined(DCLF_BOUND_ROWS)
void DCLFSetRows(uint4 a_rows)
{
	DCLFPipelineRowAddress = a_rows.xy;
	DCLFMaterialRowAddress = a_rows.zw;
}
#endif
// Before anything reads the rows' blocks (PulledSource.cpp).
void DCLFRowStatics()
{
	DCLFPerMaterialStatics();
	DCLFPermutationStatics();
	// A reflection face's draws share the main view's pipeline row.
	if (DCLFViewBits.x & kDCLFViewReflection)
		Permutation::ExtraShaderDescriptor |= Permutation::ExtraFlags::InReflection;
}

#if defined(DCLF_DEPTH_ALPHA)
// The colour stage's alpha and tests (TestedAlpha), from what the vertex stage passed and the object's row. A parallax surface's alpha is the
// texture's at the unshifted coordinates (DCLFShadePS).
#	if defined(DCLF_FOLIAGE_ID)
uint2 main(DCLF_DEPTH_ALPHA_VS_OUTPUT a_input) : SV_Target0
{
	// Read by corner, all of them: DXC marks every flat input of a stage that reads one so.
	const uint3 corners = uint3(GetAttributeAtVertex(a_input.DCLFFoliageId, 0), GetAttributeAtVertex(a_input.DCLFFoliageId, 1), GetAttributeAtVertex(a_input.DCLFFoliageId, 2));
	DCLF_DEPTH_ALPHA_VS_OUTPUT input = a_input;
	input.DCLFDraw = GetAttributeAtVertex(a_input.DCLFDraw, 0);
#	else
void main(DCLF_DEPTH_ALPHA_VS_OUTPUT input)
{
#	endif
	DCLFDepthTexIndices = input.DCLFDraw.xy & kDCLFDepthIndexMask;
	DCLFObjectWord = input.DCLFDraw.z;
	Permutation::PixelShaderDescriptor = (input.DCLFDraw.y & kDCLFDepthAlphaMask) ? Permutation::LightingFlags::AdditionalAlphaMask : 0u;
	const DCLFPixelObjectRow row = DCLF_PIXEL_ROW;
	MaterialData = DCLFPixelMaterialData(row);
	AlphaTestRefRS = row.AlphaTestRef;

	const float2 uv = input.Surface.xy;
	const float alpha = TexColorSampler.SampleBias(SampColorSampler, uv, SharedData::MipBias).w;
	TestedAlpha(alpha, input.Position.xy, input.Surface.z);
#	if defined(DCLF_FOLIAGE_ID)
	return corners.x != 0 ? uint2(corners.x, (corners.y << 16) | (corners.z & 0xFFFFu)) : uint2(0, 0);
#	endif
}
#else
// A wave can hold quads of several draws, so each lane reads the rows of its own instance and the descriptor indices are non-uniform
// (DCLF_ROW_INDEX). A quad's four lanes are one draw's, so their derivatives hold.
// DCLF_KEYED_DRAWS shades one draw of the wave at a time, with uniform rows and indices: AMD's drivers and Intel's Vulkan driver wrap every
// non-uniform read in a loop over the wave's distinct indices, hundreds of them in a terrain stage. Each pass takes at least one lane, so
// 64 passes are enough for any wave, and the bound keeps a miscompiled exit from losing the device.
#	if defined(DCLF_TERRAIN_BAKE)
#		define DCLF_PULLED_OUTPUT uint4
#		define DCLF_PULLED_SEMANTIC : SV_Target0
#	else
#		define DCLF_PULLED_OUTPUT PS_OUTPUT
#		define DCLF_PULLED_SEMANTIC
#	endif
DCLF_PULLED_OUTPUT DCLFPulledPixel(PS_INPUT input, bool frontFace, uint a_instance)
{
#	if defined(DCLF_DEPTH_TEX)
	DCLFDepthTexIndices = input.DCLFDepthTex;
#	endif
	const DeviceRef sequence = DCLFDrawSequence(a_instance);
	DCLFObjectWord = DCLFSequenceObjectWord(sequence);
#	if !defined(DCLF_BOUND_ROWS)
	DCLFSetRows(DCLFSequenceRows(sequence));
#	endif
	DCLFRowStatics();
	DCLFPixelObjectStatics();
#	if defined(DCLF_TERRAIN_BAKE)
	return DCLFTerrainBakePS(input);
#	else
	return DCLFShadePS(input, frontFace);
#	endif
}

#	if defined(DCLF_FOLIAGE_LIGHT)
float3 FoliageUnpackAxis(uint a_packed)
{
	const float2 folded = clamp(float2(int2(a_packed << 16, a_packed) >> 16) / 32767.0, -1.0, 1.0);
	float3 n = float3(folded, 1.0 - abs(folded.x) - abs(folded.y));
	const float t = max(-n.z, 0.0);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}

// Homogeneous edge functions: over their sum they are the vertices' perspective-correct weights, and a triangle that crosses the near plane
// needs no clipping.
float3 FoliageEdges(float4 a_clip[3], float2 a_pixel, float2 a_size)
{
	const float2 ndc = float2(a_pixel.x / a_size.x * 2.0 - 1.0, 1.0 - a_pixel.y / a_size.y * 2.0);
	// Relative to the pixel, so that a small triangle's cross products keep their precision.
	const float2 v0 = a_clip[0].xy - ndc * a_clip[0].w, v1 = a_clip[1].xy - ndc * a_clip[1].w, v2 = a_clip[2].xy - ndc * a_clip[2].w;
	return float3(v1.x * v2.y - v1.y * v2.x, v2.x * v0.y - v2.y * v0.x, v0.x * v1.y - v0.y * v1.x);
}
float3 FoliageWeights(float3 a_edges)
{
	const float sum = a_edges.x + a_edges.y + a_edges.z;
	return a_edges / (sum == 0.0 ? 1.0 : sum);
}

// One pixel a thread. A group's pixels are one list's, so the rows, textures and samplers are uniform in it. Every channel is written, as
// the alpha-tested pipelines' write masks have it.
[numthreads(64, 1, 1)] void main(uint3 a_group : SV_GroupID, uint a_lane : SV_GroupIndex) {
	ByteAddressBuffer tables = ResourceDescriptorHeap[FoliageTablesIndex];
	const uint2 groups = tables.Load2(FoliageBucket * kFoliageBucketStride + kFoliageBucketLightArgs + kFoliageDispatchFirst);
	const uint order = LinearThread(a_group.xy, 1);
	if (order >= groups.y)
		return;
	const uint2 span = tables.Load2(kFoliageLights + (groups.x + order) * 8);
	if (a_lane >= (span.y >> 16))
		return;
	ByteAddressBuffer pixels = ResourceDescriptorHeap[FoliagePixelsIndex];
	const uint packedPixel = pixels.Load((span.x + a_lane) * 4);
	const uint2 pixel = uint2(packedPixel & 0xFFFFu, packedPixel >> 16);
	Texture2D<uint2> ids = ResourceDescriptorHeap[FoliageIdsIndex];
	const uint2 id = ids.Load(int3(pixel, 0));
	const uint number = FoliageNumberOf(id.x);
	const uint3 vertices = uint3(id.x & 0xFFFFu, id.y >> 16, id.y & 0xFFFFu);

	ByteAddressBuffer posed = ResourceDescriptorHeap[FoliagePosedIndex];
	const uint first = DeviceLoad(uint, DeviceRefAdd(DCLFSequencesAddress, number * kFoliageRecordStride + kFoliageRecordPose), 4) * kFoliagePoseGroup;
	const uint3 bases = (first + vertices) * kFoliagePosedStride;
	float3 world[3];
	float4 clip[3];
	[unroll] for (uint c = 0; c < 3; ++c)
	{
		world[c] = asfloat(posed.Load3(bases[c]));
		clip[c] = mul(FrameBuffer::CameraViewProj, float4(world[c], 1.0));
	}
	const float2 size = float2(FoliageViewport & 0xFFFFu, FoliageViewport >> 16);
	const float2 position = float2(pixel) + 0.5;
	const float3 edges = FoliageEdges(clip, position, size);
	const float3 weights = FoliageWeights(edges);
	// The derivatives a 2x2 quad of the triangle's own draw would have: the differences from the quad's top left pixel.
	const float2 quad = float2(pixel & ~1u) + 0.5;
	const float3 weights00 = FoliageWeights(FoliageEdges(clip, quad, size));
	const float3 weights10 = FoliageWeights(FoliageEdges(clip, quad + float2(1, 0), size));
	const float3 weights01 = FoliageWeights(FoliageEdges(clip, quad + float2(0, 1), size));

	// Something drawn after the IDs can own the pixel's depth. The rasterizer snaps vertices to 1/256 of a pixel, which moves the depth by that
	// much of its slope, so the test allows 1/16 of a pixel and a few steps of the depth format. What it lets through is drawn over by the
	// pixel's owner. A triangle nearer than the depth has no owner over it.
	Texture2D<float> depthTexture = ResourceDescriptorHeap[FoliageDepthIndex];
	const float depth = depthTexture.Load(int3(pixel, 0));
	const float3 clipZ = float3(clip[0].z, clip[1].z, clip[2].z), clipW = float3(clip[0].w, clip[1].w, clip[2].w);
	const float depth00 = dot(weights00, clipZ) / dot(weights00, clipW);
	const float slope = abs(dot(weights10, clipZ) / dot(weights10, clipW) - depth00) + abs(dot(weights01, clipZ) / dot(weights01, clipW) - depth00);
	const float ownDepth = lerp(FoliageDepthRange.x, FoliageDepthRange.y, dot(weights, clipZ) / dot(weights, clipW));
	const float depthRoom = slope / 16.0 + 1e-6;
	if (ownDepth > depth + depthRoom)
		return;

	uint2 uvs[3];
	float3 previous[3], axis0[3], axis1[3], axis2[3], model[3];
	float4 colour[3];
	// The model position is not posed: it is the vertex buffer's.
	const DeviceRef sequence = DCLFDrawSequence(number);
	DCLFSetRows(DCLFSequenceRows(sequence));
	DCLFDrawVertexLayout = DCLFPipelineVertexLayout();
	const DCLFStream vertexBuffer = DCLFSequenceStream(sequence, 0), streamBuffer = DCLFSequenceStream(sequence, 1);
	[unroll] for (uint v = 0; v < 3; ++v)
	{
		previous[v] = asfloat(posed.Load3(bases[v] + 12));
		const uint3 axes = posed.Load3(bases[v] + 24);
		axis0[v] = FoliageUnpackAxis(axes.x);
		axis1[v] = FoliageUnpackAxis(axes.y);
		axis2[v] = FoliageUnpackAxis(axes.z);
		const uint3 surface = posed.Load3(bases[v] + 36);
		uvs[v] = surface.xy;
		colour[v] = float4(surface.z & 0xFFu, (surface.z >> 8) & 0xFFu, (surface.z >> 16) & 0xFFu, surface.z >> 24) / 255.0;
		DCLFStream stream = vertexBuffer, second = streamBuffer;
		DCLFStreamsAt(vertices[v], stream, second);
		model[v] = DCLFPullPosition(stream, second).xyz;
	}
#		define FOLIAGE_INTERPOLATE(a_values, a_weights) (a_values[0] + (a_weights).y * (a_values[1] - a_values[0]) + (a_weights).z * (a_values[2] - a_values[0]))
#		define FOLIAGE_DIFFERENCE(a_values, a_weights) ((a_weights).y * (a_values[1] - a_values[0]) + (a_weights).z * (a_values[2] - a_values[0]))
	const float2 uv[3] = { asfloat(uvs[0]), asfloat(uvs[1]), asfloat(uvs[2]) };
	const float3 weightsDdx = weights10 - weights00, weightsDdy = weights01 - weights00;
	FoliageUvDdx = FOLIAGE_DIFFERENCE(uv, weightsDdx);
	FoliageUvDdy = FOLIAGE_DIFFERENCE(uv, weightsDdy);
	FoliagePositionDdx = FOLIAGE_DIFFERENCE(world, weightsDdx);
	FoliagePositionDdy = FOLIAGE_DIFFERENCE(world, weightsDdy);

	PS_INPUT input = (PS_INPUT)0;
	input.Position = float4(position, depth, dot(weights, clipW));
	input.TexCoord0 = FOLIAGE_INTERPOLATE(uv, weights);
	input.WorldPosition = float4(FOLIAGE_INTERPOLATE(world, weights), 1.0);
	input.PreviousWorldPosition = float4(FOLIAGE_INTERPOLATE(previous, weights), 1.0);
#		if defined(SKINNED) || !defined(MODELSPACENORMALS)
	const float3 t0 = FOLIAGE_INTERPOLATE(axis0, weights), t1 = FOLIAGE_INTERPOLATE(axis1, weights), t2 = FOLIAGE_INTERPOLATE(axis2, weights);
	input.TBN0 = float3(t0.x, t1.x, t2.x);
	input.TBN1 = float3(t0.y, t1.y, t2.y);
	input.TBN2 = float3(t0.z, t1.z, t2.z);
#		endif
	input.Color = FOLIAGE_INTERPOLATE(colour, weights);
	input.ModelPosition = FOLIAGE_INTERPOLATE(model, weights);
	input.DCLFDrawInstance = number;
	const PS_OUTPUT output = DCLFPulledPixel(input, (dot(edges, clipW) > 0.0) == (FoliageFrontCCW != 0), number);
	const float4 values[8] = { output.Diffuse, output.MotionVectors, output.NormalGlossiness, output.Albedo, output.Specular, output.Reflectance, output.Masks, output.Masks2 };
	[unroll] for (uint t = 0; t < 8; ++t)
	{
		RWTexture2D<float4> target = ResourceDescriptorHeap[FoliageTargetIndices[t >> 2][t & 3]];
		target[pixel] = values[t];
	}
}
#	else
#		if DCLF_EARLY_DEPTH
[earlydepthstencil]
#		endif
	DCLF_PULLED_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace) DCLF_PULLED_SEMANTIC {
#		if defined(DCLF_KEYED_DRAWS)
		DCLF_PULLED_OUTPUT psout = (DCLF_PULLED_OUTPUT)0;
		// Not DCLF_FOR_EACH_DRAW: on its last pass each lane takes its own draw, so a compiler may treat the draw as non-uniform, and this build
		// exists to have the rows and textures read once a wave. So drawInstance is the first lane's on every pass, and a lane that no pass
		// served would write zero.
		[loop] for (uint pass = 0; pass < DCLF_MAX_WAVE_LANES; ++pass)
		{
			const uint drawInstance = WaveReadLaneFirst(input.DCLFDrawInstance);
			[branch] if (drawInstance == input.DCLFDrawInstance)
			{
				psout = DCLFPulledPixel(input, frontFace, drawInstance);
				break;
			}
		}
		return psout;
#		else
	return DCLFPulledPixel(input, frontFace, input.DCLFDrawInstance);
#		endif
	}
#	endif  // DCLF_FOLIAGE_LIGHT
#endif      // DCLF_DEPTH_ALPHA

#endif
