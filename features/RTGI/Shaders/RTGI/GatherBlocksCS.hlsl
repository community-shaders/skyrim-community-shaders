#define GATHER_DIRECTIONS 4
#include "RTGI/Screen.hlsli"

StructuredBuffer<uint> BlockPixels : register(t0);
RWStructuredBuffer<RTGI::BlockSample> BlockSamplesRW : register(u0);

namespace RTGI
{
	// Gathers the light for the normal and for three directions tilted from it, and fits a linear function through the four.
	// Leaves need the light on both sides, so there the four directions are those of a tetrahedron
	BlockSample GatherBlock(uint2 pixel)
	{
		bool leaf = LightFromBehind(pixel) > 0.0;
		float along = leaf ? -1.0 / 3.0 : 0.5, aside = leaf ? 0.9428090 : 0.8660254;  // Cosine and sine of the tilt
		static const float2 around[3] = { float2(1.0, 0.0), float2(-0.5, 0.8660254), float2(-0.5, -0.8660254) };
		float3 position, normal;
		LoadSurface(pixel, position, normal);
		float3 tangent, bitangent;
		Basis(normal, tangent, bitangent);

		uint i;
		float3 directions[GATHER_DIRECTIONS];
		directions[0] = normal;
		[unroll] for (i = 0; i < 3; i++)
		{
			directions[i + 1] = along * normal + aside * (around[i].x * tangent + around[i].y * bitangent);
		}
		Gathered gathered = GatherDirections(position + FrameBuffer::CameraPosAdjust.xyz, normal, -normalize(position), directions, true, SurfaceAmbient);

		float3 straight = sqrt(AddAmbient(gathered.light[0], normal, SurfaceAmbient)), mean = 0.0, alongTangent = 0.0, alongBitangent = 0.0;
		[unroll] for (i = 0; i < 3; i++)
		{
			float3 tilted = sqrt(AddAmbient(gathered.light[i + 1], directions[i + 1], SurfaceAmbient));
			mean += tilted / 3.0;
			alongTangent += tilted * (around[i].x * 2.0 / (3.0 * aside));
			alongBitangent += tilted * (around[i].y * 2.0 / (3.0 * aside));
		}
		float3 alongNormal = (straight - mean) / (1.0 - along);

		BlockSample result;
		result.root = straight - alongNormal;
		result.normal = PackDirection(normal);
		result.position = position;
		[unroll] for (i = 0; i < 3; i++)
		{
			result.slope[i] = alongNormal * normal[i] + alongTangent * tangent[i] + alongBitangent * bitangent[i];
		}
		return result;
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 dimensions = RTGI::Dimensions;
	if (index >= RTGI::BlocksX * ((dimensions.y + RTGI::BLOCK - 1) / RTGI::BLOCK) * 2)
		return;
	uint picked = BlockPixels[index];
	RTGI::BlockSample result = (RTGI::BlockSample)0;
	if (picked != 0)
		result = RTGI::GatherBlock(uint2((picked - 1) % dimensions.x, (picked - 1) / dimensions.x));
	BlockSamplesRW[index] = result;
}
