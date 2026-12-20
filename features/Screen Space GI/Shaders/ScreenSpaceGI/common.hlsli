///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Copyright (C) 2016-2021, Intel Corporation
//
// SPDX-License-Identifier: MIT
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// XeGTAO is based on GTAO/GTSO "Jimenez et al. / Practical Real-Time Strategies for Accurate Indirect Occlusion",
// https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf
//
// Implementation:  Filip Strugar (filip.strugar@intel.com), Steve Mccalla <stephen.mccalla@intel.com>         (\_/)
// Version:         (see XeGTAO.h)                                                                            (='.'=)
// Details:         https://github.com/GameTechDev/XeGTAO                                                     (")_(")
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// with additional edits by FiveLimbedCat/ProfJack

#ifndef SSGI_COMMON
#define SSGI_COMMON

///////////////////////////////////////////////////////////////////////////////

#include "Common/Math.hlsli"
#include "Common/OrgResources.hlsli"
#include "Common/SharedData.hlsli"

// SSGI's per-frame constants, read as SsgiFrame.<name> on both paths. D3D11: the cbuffer at b1.
// ORG: the frame's latch region; each shader lists X(EXTERN_LATCH, SSGIConstants, SsgiFrame, 1)
// for its handle and offset. The matrix is the four rows C++ writes, so no load depends on matrix
// packing: read it through SsgiPrevInvViewMat().
struct SSGIConstants
{
	float4 PrevInvViewMat[4];  // the rows C++ writes, which the cbuffer reads as columns
	float4 NDCToViewMul;
	float4 NDCToViewAdd;

	float2 TexDim;
	float2 RcpTexDim;
	float2 FrameDim;
	float2 RcpFrameDim;

	float pad0;

	uint NumSlices;
	uint NumSteps;

	float MinScreenRadius;
	float AORadius;
	float GIRadius;
	float EffectRadius;
	float Thickness;
	float2 DepthFadeRange;
	float DepthFadeScaleConst;

	float GISaturation;
	float GIDistanceCompensation;
	float GICompensationMaxDist;
	float pad1;

	float AOPower;
	float GIStrength;

	float DepthDisocclusion;
	float NormalDisocclusion;
	uint MaxAccumFrames;

	float BlurRadius;
	float DistanceNormalisation;
	float2 pad;
};

ORG_RESOURCE(LATCH, SSGIConstants, SsgiFrame, 1)

/** The previous frame's inverse view matrix. The rows C++ writes, read as columns as a float4x4 cbuffer member would be. */
float4x4 SsgiPrevInvViewMat()
{
	return transpose(float4x4(SsgiFrame.PrevInvViewMat[0], SsgiFrame.PrevInvViewMat[1], SsgiFrame.PrevInvViewMat[2], SsgiFrame.PrevInvViewMat[3]));
}

float ResolveAO(float x)
{
	return 1 - pow(max(1 - x, 1e-6), SsgiFrame.AOPower);
}

ORG_RESOURCE(SAMPLER, SamplerState, samplerPointClamp, 0)
ORG_RESOURCE(SAMPLER, SamplerState, samplerLinearClamp, 1)

///////////////////////////////////////////////////////////////////////////////

// first person z
#define FP_Z (18.0)

#define ISNAN(x) (!(x < 0.f || x > 0.f || x == 0.f))
float filterNaN(float v)
{
	return ISNAN(v) ? 0 : v;
}
float2 filterNaN(float2 v) { return float2(filterNaN(v.x), filterNaN(v.y)); }
float3 filterNaN(float3 v) { return float3(filterNaN(v.x), filterNaN(v.y), filterNaN(v.z)); }
float4 filterNaN(float4 v) { return float4(filterNaN(v.x), filterNaN(v.y), filterNaN(v.z), filterNaN(v.w)); }

float filterInf(float v) { return isinf(v) ? 0 : v; }
float2 filterInf(float2 v) { return float2(filterInf(v.x), filterInf(v.y)); }
float3 filterInf(float3 v) { return float3(filterInf(v.x), filterInf(v.y), filterInf(v.z)); }
float4 filterInf(float4 v) { return float4(filterInf(v.x), filterInf(v.y), filterInf(v.z), filterInf(v.w)); }

// screenPos - normalised position in FrameDim
// uv - normalised position in FrameDim
// texCoord - texture coordinate

#ifdef HALF_RES
#	define RES_MIP 1
#	define READ_DEPTH(tex, px) tex.Load(int3(px, RES_MIP))
#	define FULLRES_LOAD(tex, px, texCoord, samp) tex.SampleLevel(samp, texCoord, 0)
#	define OUT_FRAME_DIM (SsgiFrame.FrameDim * 0.5)
#	define RCP_OUT_FRAME_DIM (SsgiFrame.RcpFrameDim * 2)
#	define OUT_FRAME_SCALE (frameScale * 0.5)
#elif defined(QUARTER_RES)
#	define RES_MIP 2
#	define READ_DEPTH(tex, px) tex.Load(int3(px, RES_MIP))
#	define FULLRES_LOAD(tex, px, texCoord, samp) tex.SampleLevel(samp, texCoord, 0)
#	define OUT_FRAME_DIM (SsgiFrame.FrameDim * 0.25)
#	define RCP_OUT_FRAME_DIM (SsgiFrame.RcpFrameDim * 4)
#	define OUT_FRAME_SCALE (frameScale * 0.25)
#else
#	define RES_MIP 0
#	define READ_DEPTH(tex, px) tex[px]
#	define FULLRES_LOAD(tex, px, texCoord, samp) tex[px]
#	define OUT_FRAME_DIM SsgiFrame.FrameDim
#	define RCP_OUT_FRAME_DIM SsgiFrame.RcpFrameDim
#	define OUT_FRAME_SCALE frameScale
#endif

/**
* The last texel every internal-size pass writes. OUT_FRAME_DIM ends mid-texel when the render size is odd, and the blur
* writes only the texels below it. Past this texel a texture holds an earlier frame's values, or on the render graph
* another pass's data where the memory is shared, so reads clamp to it. A UV of 1.0, or one that rounds to it, lands
* on the texel past the frame.
*/
uint2 OutFrameLastTexel()
{
	return max(uint2(OUT_FRAME_DIM), 1) - 1;
}

/*
* The size of the textures that hold the chain's internal-size content: the radiance and normal mip chains, the radiance and
* accumulation scratch, the history and the blur's inputs, and at full resolution the outputs and the scratch too. With
* SSGI_INTERNAL_SIZE it is the render size (FrameDim, which C++ sets to the exact render size) shifted down by RES_MIP, as
* ORGScreenSpaceGI's InternalSize makes them. Otherwise it is the display size (the D3D11 path, whose texture pairs also hold
* the upsampled output). INTERNAL_FRAME_SCALE maps a UV over the internal frame to a UV of these textures, as
* OUT_FRAME_SCALE does for display-size ones. The inputs and the working depth stay display size and are read through
* frameScale.
*/
#if defined(SSGI_INTERNAL_SIZE)
#	define INTERNAL_SIZED 1
#	define INTERNAL_TEX_DIM float2(max(uint2(SsgiFrame.FrameDim) >> RES_MIP, 1))
#	define RCP_INTERNAL_TEX_DIM (1.0 / INTERNAL_TEX_DIM)
#	define INTERNAL_FRAME_SCALE (OUT_FRAME_DIM * RCP_INTERNAL_TEX_DIM)
#else
#	define INTERNAL_SIZED 0
#	define INTERNAL_TEX_DIM SsgiFrame.TexDim
#	define RCP_INTERNAL_TEX_DIM SsgiFrame.RcpTexDim
#	define INTERNAL_FRAME_SCALE OUT_FRAME_SCALE
#endif

/**
* Whether a texel lies inside a mip of an internal-size texture. The passes' groups pass the frame's edge, and an image
* write past a texture is undefined on Vulkan without image robustness.
*/
bool InsideInternalMip(uint2 texel, uint mip)
{
	return all(texel < max(uint2(INTERNAL_TEX_DIM) >> mip, 1));
}

/**
* The UV of a point sample of an internal-size mip chain, with mip rounded to the level the sampler picks. It reads the texel a
* display-size chain read at the same UV. A mip of either size rounds down where the size is not a multiple of the mip's
* scale, and not by the same amount (1080 lines: 135 at display mip 3, 67 at half-size mip 3, not 67.5), so the UV is
* scaled by that mip's display size over its internal size. The level is capped at the chains' last mip (kMips - 1).
*/
float2 InternalMipUV(float2 uv, inout float mip, float2 frameScale)
{
#if INTERNAL_SIZED
	const float level = min(floor(mip + 0.5), 4);
	mip = level;
	const float2 mipScale = exp2(-level);
	const float2 displayMip = max(floor(SsgiFrame.TexDim * mipScale), 1);
	const float2 internalMip = max(floor(INTERNAL_TEX_DIM * mipScale), 1);
	return uv * OUT_FRAME_SCALE * (displayMip / internalMip);
#else
	return uv * OUT_FRAME_SCALE;
#endif
}

///////////////////////////////////////////////////////////////////////////////

// Inputs are screen XY and viewspace depth, output is viewspace position
float3 ScreenToViewPosition(const float2 screenPos, const float viewspaceDepth)
{
	float3 ret;
	ret.xy = (SsgiFrame.NDCToViewMul.xy * screenPos.xy + SsgiFrame.NDCToViewAdd.xy) * viewspaceDepth;
	ret.z = viewspaceDepth;
	return ret;
}

float ScreenToViewDepth(const float screenDepth)
{
	return (SharedData::CameraData.w / (-screenDepth * SharedData::CameraData.z + SharedData::CameraData.x));
}

float3 ViewToWorldPosition(const float3 pos, const float4x4 invView)
{
	float4 worldpos = mul(invView, float4(pos, 1));
	return worldpos.xyz / worldpos.w;
}

float3 ViewToWorldVector(const float3 vec, const float4x4 invView)
{
	return mul((float3x3)invView, vec);
}

///////////////////////////////////////////////////////////////////////////////

// "Efficiently building a matrix to rotate one vector to another"
// http://cs.brown.edu/research/pubs/pdfs/1999/Moller-1999-EBA.pdf / https://dl.acm.org/doi/10.1080/10867651.1999.10487509
// (using https://github.com/assimp/assimp/blob/master/include/assimp/matrix3x3.inl#L275 as a code reference as it seems to be best)
float3x3 RotFromToMatrix(float3 from, float3 to)
{
	const float e = dot(from, to);
	const float f = abs(e);  //(e < 0)? -e:e;

	// WARNING: This has not been tested/worked through, especially not for 16bit floats; seems to work in our special use case (from is always {0, 0, -1}) but wouldn't use it in general
	if (f > float(1.0 - 0.0003))
		return float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);

	const float3 v = cross(from, to);
	/* ... use this hand optimized version (9 mults less) */
	const float h = (1.0) / (1.0 + e); /* optimization by Gottfried Chen */
	const float hvx = h * v.x;
	const float hvz = h * v.z;
	const float hvxy = hvx * v.y;
	const float hvxz = hvx * v.z;
	const float hvyz = hvz * v.y;

	float3x3 mtx;
	mtx[0][0] = e + hvx * v.x;
	mtx[0][1] = hvxy - v.z;
	mtx[0][2] = hvxz + v.y;

	mtx[1][0] = hvxy + v.z;
	mtx[1][1] = e + h * v.y * v.y;
	mtx[1][2] = hvyz - v.x;

	mtx[2][0] = hvxz - v.y;
	mtx[2][1] = hvyz + v.x;
	mtx[2][2] = e + hvz * v.z;

	return mtx;
}

///////////////////////////////////////////////////////////////////////////////

// credit: Olivier Therrien
float specularLobeHalfAngle(float roughness)
{
	float roughness2 = roughness * roughness;
	return clamp(4.1679 * roughness2 * roughness2 - 9.0127 * roughness2 * roughness + 4.6161 * roughness2 + 1.7048 * roughness + 0.1, 0, Math::HALF_PI);
}

// https://www.gdcvault.com/play/1026701/Fast-Denoising-With-Self-Stabilizing
float3 getSpecularDominantDirection(float3 N, float3 V, float roughness)
{
	float f = (1 - roughness) * (sqrt(1 - roughness) + roughness);
	float3 R = reflect(-V, N);
	float3 D = lerp(N, R, f);

	return normalize(D);
}

#endif