#ifndef __SCENE_RENDERER_FOLIAGE_VISIBILITY_DEPENDENCY_HLSL__
#define __SCENE_RENDERER_FOLIAGE_VISIBILITY_DEPENDENCY_HLSL__

#include "SceneRenderer/BuildDrawsLayout.hlsli"

// DCLF's foliage visibility path: the main view's trees are drawn as IDs in the Z-prepass, and compute passes light the pixels from them.
// Must match SceneRenderer/Render/Resources/FoliageLayout.h.

// A pixel's ID. x: this bit, the draw's number and the triangle's first vertex; y: its second vertex, then its third. Grass writes the
// same target and never sets the bit.
static const uint kFoliageIdBit = 0x80000000u;
static const uint kFoliageNumbers = 32768;  // Mirrors FoliageLayout::kNumbers. Fifteen bits
uint FoliageIdWord(uint a_number, uint a_vertex) { return kFoliageIdBit | (a_number << 16) | (a_vertex & 0xFFFFu); }
uint FoliageNumberOf(uint a_id) { return (a_id >> 16) & (kFoliageNumbers - 1); }

// A DrawSequence, so that the stages read it as any plain draw's. These replace its draw arguments.
static const uint kFoliageRecordStride = 112;    // Mirrors sizeof(DrawSequence)
static const uint kFoliageRecordObject = 92;     // Mirrors offsetof(DrawSequence, indexCount). The object's index, by which the colour segment knows the record as this frame's
static const uint kFoliageRecordPose = 96;       // Mirrors offsetof(DrawSequence, instanceCount). The first group of its posed vertices
static const uint kFoliageRecordVertices = 100;  // Mirrors offsetof(DrawSequence, firstIndex). The vertices of its buffer
static const uint kFoliageRecordPoser = 104;     // Mirrors offsetof(DrawSequence, vertexOffset). The number of the draw that poses them. An object's draws of one buffer share them
static const uint kFoliageRecordBucket = 108;    // Mirrors offsetof(DrawSequence, firstInstance). Its main bucket plus one, 0 until the colour segment has filled the record in
static const uint kFoliageNoObject = 0xFFFFFFFFu;

static const uint kFoliagePoseGroup = 64;      // Mirrors FoliageLayout::kPoseGroupVertices
static const uint kFoliagePoseGroups = 32768;  // Mirrors FoliageLayout::kPoseGroups
static const uint kFoliagePosedStride = 48;    // Mirrors FoliageLayout::kPosedBytes. World position, previous one, three axes, texture coordinates, colour
// An object with more draws than this is drawn as triangles.
static const uint kFoliageMaxLinks = 16;

// The lists' tables, in bytes.
static const uint kFoliageBuckets = 4096;        // Mirrors FoliageLayout::kBuckets
static const uint kFoliageBucketStride = 48;     // Mirrors FoliageLayout::kBucketBytes
static const uint kFoliageBucketPoseArgs = 0;    // Mirrors FoliageLayout::kBucketPoseArgs. The poses' dispatch, then the first group's index and the groups' count
static const uint kFoliageBucketLightArgs = 20;  // Mirrors FoliageLayout::kBucketLightArgs. The lighting's, the same way
static const uint kFoliageBucketPoseCursor = 40;
static const uint kFoliageBucketLightCursor = 44;
static const uint kFoliageDispatchFirst = 12;
static const uint kFoliageDispatchCount = 16;
static const uint kFoliageTotals = kFoliageBuckets * kFoliageBucketStride;  // pixels, pose groups, light groups
static const uint kFoliageHash = kFoliageTotals + 16;                       // Mirrors FoliageLayout::kHashBytes. A draw's number plus one a slot
static const uint kFoliageHashSlots = 65536;
static const uint kFoliageLists = kFoliageHash + kFoliageHashSlots * 4;  // Mirrors FoliageLayout::kLists
static const uint kFoliageListStride = 24;
static const uint kFoliageListOf = 0;       // a draw's list: the number of the first draw found with its rows and bucket
static const uint kFoliageListSeen = 4;     // whether a pixel shows a vertex buffer this draw poses
static const uint kFoliageListPixels = 8;   // a list's
static const uint kFoliageListFirst = 12;   // its first pixel in the pixel list
static const uint kFoliageListGroup = 16;   // its first lighting group
static const uint kFoliageListCursor = 20;  // the pixels placed so far
// A word per pose group: the draw's number, then its group's index from bit 16.
static const uint kFoliagePoses = kFoliageLists + kFoliageNumbers * kFoliageListStride;  // Mirrors FoliageLayout::kPoses
// Two words per lighting group: its first pixel in the pixel list, then its list with its pixels' count from bit 16.
static const uint kFoliageLights = kFoliagePoses + kFoliagePoseGroups * 4;  // Mirrors FoliageLayout::kLights

#endif  // __SCENE_RENDERER_FOLIAGE_VISIBILITY_DEPENDENCY_HLSL__
