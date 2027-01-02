// trace.cs.hlsl's push block takes these lists after its own.
#include "Common/OrgResources.hlsli"
#define PHYSICAL_LENS_WAVE_PUPIL_RESOURCES(X) X(EXTERN_LATCH, DiffractionConstants, Diffraction, 2) X(UAV, RWTexture2DArray<float4>, WavePupil, 2)
#define PHYSICAL_LENS_WAVE_TRANSFORM_RESOURCES(X) X(SRV, Texture2DArray<float4>, WaveInput, 1) X(UAV, RWTexture2DArray<float4>, WaveTransform, 3) X(UAV, RWTexture2DArray<float4>, DiffractionPSF, 4)
#define PHYSICAL_LENS_WAVE_KERNEL_RESOURCES(X) X(UAV, RWStructuredBuffer<float4>, WaveKernel, 5)
#define PHYSICAL_LENS_WAVE_MAX_RESOURCES(X) X(UAV, RWTexture2DArray<float>, WaveMaxOutput, 3)
#define PHYSICAL_LENS_TRACE_EXTRA_HANDLES PHYSICAL_LENS_WAVE_PUPIL_RESOURCES(ORG_HANDLE) PHYSICAL_LENS_WAVE_TRANSFORM_RESOURCES(ORG_HANDLE) PHYSICAL_LENS_WAVE_KERNEL_RESOURCES(ORG_HANDLE) PHYSICAL_LENS_WAVE_MAX_RESOURCES(ORG_HANDLE)
#define PHYSICAL_LENS_TRACE_EXTRA_RESOURCES
#include "PostProcessing/PhysicalLensImaging/trace.cs.hlsl"

#include "PostProcessing/PhysicalLensImaging/diffraction_parameters.hlsli"
PHYSICAL_LENS_WAVE_PUPIL_RESOURCES(ORG_RESOURCE)
#include "PostProcessing/PhysicalLensImaging/diffraction_domain.hlsli"
#include "PostProcessing/PhysicalLensImaging/microstructure.hlsli"

PHYSICAL_LENS_WAVE_TRANSFORM_RESOURCES(ORG_RESOURCE)
PHYSICAL_LENS_WAVE_KERNEL_RESOURCES(ORG_RESOURCE)
groupshared float4 FourierValues[512];

// Exact box integrals of the weak PSF tail support extended emitters with four
// lookups per pixel, rather than replacing their area with a point star.
[numthreads(512, 1, 1)] void PrefixTail(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
	// Sum from each outer edge toward the optical axis. A single global prefix
	// loses the faint wings when subtracting nearly equal core-sized totals.
	uint coordinate = lane < 256 ? lane : 767 - lane;
	float4 value = WaveInput.Load(int4(coordinate, group.x, group.y, 0));
	FourierValues[lane] = value;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint offset = 1; offset < 256; offset <<= 1)
	{
		float add = lane % 256 >= offset ? FourierValues[lane - offset].y : 0;
		GroupMemoryBarrierWithGroupSync();
		FourierValues[lane].y += add;
		GroupMemoryBarrierWithGroupSync();
	}
	WaveTransform[uint3(group.x, coordinate, group.y)] = FourierValues[lane];
}

groupshared float3 CoreSums[1536];
groupshared float TailBounds[512];
[numthreads(512, 1, 1)] void BuildCoreKernel(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
	uint band = group.x;
	float2 step = WaveSampling[band].xy * (WaveStarburst.w > 1 ? .5 : 1);
	float x = (float(lane) - 256) * step.x;
	float bound = 0;
	[loop] for (uint iy = 0; iy < 512; ++iy)
	{
		float2 position = WaveDomain(float2(lane, iy) - 256);
		float r2 = dot(position, position);
		if (r2 >= 1024)
			bound = max(bound, WaveInput.Load(int4(lane, iy, band, 0)).z * r2);
	}
	TailBounds[lane] = bound;
	float3 columns = max(min(x + .5 * step.x, float3(-.5, .5, 1.5)) - max(x - .5 * step.x, float3(-1.5, -.5, .5)), 0) / step.x;
	float3 rows[3] = { float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0) };
	if (any(columns > 0)) {
		for (uint iy = 0; iy < 512; ++iy) {
			float y = (float(iy) - 256) * step.y;
			float3 coverage = max(min(y + .5 * step.y, float3(-.5, .5, 1.5)) - max(y - .5 * step.y, float3(-1.5, -.5, .5)), 0) / step.y;
			float value = WaveInput.Load(int4(lane, iy, band, 0)).x;
			[unroll] for (uint row = 0; row < 3; ++row) rows[row] += value * coverage[row] * columns;
		}
	}
	[unroll] for (uint row = 0; row < 3; ++row) CoreSums[row * 512 + lane] = rows[row];
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride = 256; stride > 0; stride >>= 1)
	{
		if (lane < stride) {
			TailBounds[lane] = max(TailBounds[lane], TailBounds[lane + stride]);
			[unroll] for (uint row = 0; row < 3; ++row) CoreSums[row * 512 + lane] += CoreSums[row * 512 + lane + stride];
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (lane == 0) {
		float mass = dot(CoreSums[0] + CoreSums[512] + CoreSums[1024], 1);
		float tailMass = WaveInput.Load(int4(255, 255, band, 0)).y + WaveInput.Load(int4(256, 255, band, 0)).y +
		                 WaveInput.Load(int4(255, 256, band, 0)).y + WaveInput.Load(int4(256, 256, band, 0)).y;
		[unroll] for (uint row = 0; row < 3; ++row) WaveKernel[band * 4 + row] = float4(CoreSums[row * 512] / max(mass, 1e-20), 0);
		WaveKernel[band * 4 + 3] = float4(tailMass, 1 - tailMass, max(1 - mass - tailMass, 0), 2 * TailBounds[0]);
		if (WaveStarburst.w > 0)
			WaveKernel[band * 4 + 3] = float4(tailMass, mass, rcp(max(mass + tailMass, 1e-20)), 2 * TailBounds[0]);
	}
}

// Conservative maximum-density hierarchy for screen-tile culling. It keeps
// narrow physical spikes even when the other pixels of a distant tile are dark.
PHYSICAL_LENS_WAVE_MAX_RESOURCES(ORG_RESOURCE)
	groupshared float WaveMaxValues[64];
[numthreads(8, 8, 1)] void BuildWaveMax(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint lane : SV_GroupIndex) {
	WaveMaxValues[lane] = WaveInput.Load(int4(group.xy * 8 + thread.xy, group.z, 0)).z;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint step = 32; step > 0; step >>= 1)
	{
		if (lane < step)
			WaveMaxValues[lane] = max(WaveMaxValues[lane], WaveMaxValues[lane + step]);
		GroupMemoryBarrierWithGroupSync();
	}
	if (lane == 0)
		WaveMaxOutput[group] = WaveMaxValues[0];
}
	[numthreads(8, 8, 1)] void ReduceWaveMax(uint3 id : SV_DispatchThreadID)
{
	uint w, h, layers;
	WaveMaxOutput.GetDimensions(w, h, layers);
	if (any(id.xy >= uint2(w, h)))
		return;
	float peak = 0;
	[unroll] for (uint y = 0; y < 2; ++y)[unroll] for (uint x = 0; x < 2; ++x)
		peak = max(peak, WaveInput.Load(int4(id.xy * 2 + uint2(x, y), id.z, 0)).x);
	WaveMaxOutput[id] = peak;
}
