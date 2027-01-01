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
	float TerrainMipBias = 0.0f;  // MipBias as eased for the terrain pages (TerrainVT::BiasEase)
	uint PostWaterComposite;      // ViewAtmosphere::CompositeState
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
	uint SunlightOverridden;  // A feature replaced the weather's sunlight (LinearLighting::SetSunlightColor)
	float3 pad0;
};
STATIC_ASSERT_ALIGNAS_16(SharedDataCB);
static_assert(sizeof(SharedDataCB) == 704 && offsetof(SharedDataCB, SunlightOverridden) == 688, "Common/SharedData.hlsli's SharedData has this layout");

struct SharedLighting
{
	bool directionalOverridden = false;  // the directional colour is Sky Sync's working-space override: no conversion
	Util::ColorSpace::LightColor directional;
	Util::ColorSpace::LightColor sun;
	Util::ColorSpace::LightColor masser;
	Util::ColorSpace::LightColor secunda;
};
