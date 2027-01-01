#ifndef SCENERENDERER_FADEROOTS_HLSLI
#define SCENERENDERER_FADEROOTS_HLSLI

#include "SceneRenderer/FadeRows.hlsli"

// Must match Records.h.
struct FadeFrame
{
	float3 Eye;
	float LodAdjust;
	int Counter;
	float DeltaTime;
	uint FadesOn;
	uint LodUpdates;
	float FadeInTime;
	float FadeOutTime;
	float FadeInAbove;
	float FadeOutBelow;
	float BlendTime;
	float DistanceMult;
	float StepMax;
	float AmountTime;
	float MetricScale;
	float DefaultScale;
	float MetricOverride;
	uint Overridden;
	float LodFar;
	float LodNear;
	float TreeLodFar;
	float TreeLodNear;
	float LodMinimum;
	float One;
	float AmountSnapAbove;
	float AmountSnapOffset;
	float SnapRadiusLimit;
	float TreeHeightBase;
	float TreeHeightLimit;
	uint Updates;  // the game updates this render stands for, 1 at least
	float4 Divisors[4];
	// The pass is prepared before the commit that writes this row.
	uint RootCount;
	uint SceneFrame;
	uint OutSlot;     // the published states this render writes
	uint CarryIndex;  // StructuredBuffer<FadeNodeState>, the states last published while States is a version not stepped yet, or 0
	// The animation job's update inputs.
	float3 AnimEye;
	float AnimLodAdjust;
	int AnimCounter;
	float AnimDeltaTime;
	float AnimStepMax;
	uint MapHides;  // 1 while the world map hides the world
};

static const uint kFadeFlagLodInUpdate = 1u << 27;  // Mirrors kFadeFlagLodInUpdate
// The node's byte +0x153 (FadeNodeState::Levels bits 8-15). Records.h says what each means.
static const uint kFadeLodTypeMask = 0xFu;           // Mirrors kFadeLodTypeMask
static const uint kFadeTransitionMask = 0x70u;       // Mirrors kFadeTransitionMask
static const uint kFadeTransitionDownNext = 0x00u;   // Mirrors kFadeTransitionDownNext
static const uint kFadeTransitionDown = 0x10u;       // Mirrors kFadeTransitionDown
static const uint kFadeTransitionSettled = 0x20u;    // Mirrors kFadeTransitionSettled
static const uint kFadeTransitionUp = 0x30u;         // Mirrors kFadeTransitionUp
static const uint kFadeTransitionUpNext = 0x40u;     // Mirrors kFadeTransitionUpNext
static const uint kFadeTransitionMoved = 0x80u;      // Mirrors kFadeTransitionMoved
static const uint kFadeVerdictInView = 1u << 0;      // Mirrors kFadeVerdictInView
static const uint kFadeVerdictAboveLimit = 1u << 1;  // Mirrors kFadeVerdictAboveLimit
static const uint kFadeVerdictServiced = 1u << 2;    // Mirrors kFadeVerdictServiced
static const uint kFadeVerdictDrawn = 1u << 3;       // Mirrors kFadeVerdictDrawn
static const uint kFadeVerdictAnimated = 1u << 4;    // Mirrors kFadeVerdictAnimated

#endif
