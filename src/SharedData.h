#pragma once

#include "Utils/ColorSpace.h"

struct alignas(16) SharedDataCB
{
	float4 WaterData[25];
	float4 DirLightDirection;
	float4 DirLightColor;
	float4 SunDirection;
	float4 SunColor;
	float4 MasserDirection;
	float4 MasserColor;
	float4 SecundaDirection;
	float4 SecundaColor;
	float4 CameraData;
	float4 BufferDim;
	float Timer;
	uint FrameCount;
	uint FrameCountAlwaysActive;
	uint InInterior;
	uint HasDirectionalShadows;
	uint InMapMenu;
	uint HideSky;
	float MipBias;
	float WaterSystemHeight;  // TES::GetWaterHeight in camera-relative Z; -NI_INFINITY when no water body found
	uint PostWaterComposite;
	uint ResetHistory;
	uint TonemapOwner;
	float4 AmbientSHR;
	float4 AmbientSHG;
	float4 AmbientSHB;
	float4 HDRData;  // xyz + menu scene encoding in w — see HDRDisplay::GetSharedDataHDR
	float PreExposure = 1.0f;
	float RcpPreExposure = 1.0f;
	float PreviousPreExposure = 1.0f;
	float PreExposureHistoryRatio = 1.0f;
	float3 WorldEyePosition;  // Eye of the main world view
	uint FirstPersonView;     // The first-person pass is drawing
	float3 FogNearColor;      // The game's fog, in the form that its shaders use. See GameFog.hlsli
	float FogStart;
	float3 FogFarColor;
	float FogScale;
	float FogPower = 1.0f;
	float FogMost;
	float TerrainMipBias;        // MipBias as limited by TerrainVT::LimitMipBias
	uint DefersWaterReflection;  // Deferred::CompositeWater adds the reflections of water in the world
	float3 FlashAmbient;         // The part of the ambient light that is lightning. A normal gets it times 1 + z
	float pad1;
};
STATIC_ASSERT_ALIGNAS_16(SharedDataCB);

struct SharedLighting
{
	const RE::NiLight* directionalLight = nullptr;
	Util::ColorSpace::LightColor directional;
	Util::ColorSpace::LightColor sun;
	Util::ColorSpace::LightColor masser;
	Util::ColorSpace::LightColor secunda;
};
