#pragma once

#include "Buffer.h"
#include "RE/N/NiTransform.h"
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <winrt/base.h>

namespace RE
{
	class BSTriShape;
}

/** @brief Enhances water rendering with realistic caustics and underwater lighting effects. */
struct WaterEffects : Feature
{
public:
	winrt::com_ptr<ID3D11ShaderResourceView> causticsView;
	winrt::com_ptr<ID3D11SamplerState> causticsSampler;
	virtual inline std::string GetName() override { return "Water Effects"; }
	virtual std::string GetDisplayName() override { return T("feature.water_effects.name", "Water Effects"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "WaterEffects"; }
	virtual inline std::string_view GetShaderDefineName() override { return "WATER_EFFECTS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.water_effects.description", "Water Effects enhances water rendering with realistic caustics and underwater lighting effects.\nThis feature adds dynamic light patterns and improved water visual quality."),
			{ T("feature.water_effects.key_feature_1", "Realistic water caustics"),
				T("feature.water_effects.key_feature_2", "Enhanced underwater lighting"),
				T("feature.water_effects.key_feature_3", "Dynamic light patterns on water surfaces"),
				T("feature.water_effects.key_feature_4", "Improved water visual fidelity"),
				T("feature.water_effects.key_feature_5", "Atmospheric underwater effects") } };
	};

	// Slot = cell coord mod MaskSlots: a pure function of world position.
	static constexpr int MaskSlots = 32;
	static constexpr int MaskTexelsPerCell = 64;
	static constexpr int MaskResolution = MaskSlots * MaskTexelsPerCell;
	static constexpr int MaskRadius = MaskSlots / 2;

	winrt::com_ptr<ID3D11Texture2D> waterMaskTex;
	winrt::com_ptr<ID3D11ShaderResourceView> waterMaskView;
	// Absolute world Z where water exists, else the no-water sentinel.
	std::array<float, static_cast<size_t>(MaskResolution) * MaskResolution> waterMaskData{};
	std::array<std::int64_t, MaskSlots * MaskSlots> waterMaskSlotCell{};
	int waterMaskSlotCursor = 0;
	bool waterMaskReady = false;
	RE::TESWorldSpace* maskWorldSpace = nullptr;

	struct WaterSurfaceSnapshot
	{
		struct Rect
		{
			float centerX;
			float centerY;
			float halfX;
			float halfY;
			float kind = 0.0f;
			// Local axes in world XY for oriented rects (kind 2): rot = {axisX.x, axisX.y, axisY.x, axisY.y}.
			// Half extents stay in the local frame. No world AABB conversion: it invents corner triangles.
			float rot[4] = { 1.0f, 0.0f, 0.0f, 1.0f };

			float WorldHalfX() const { return std::abs(rot[0]) * halfX + std::abs(rot[2]) * halfY; }
			float WorldHalfY() const { return std::abs(rot[1]) * halfX + std::abs(rot[3]) * halfY; }
			bool Contains(float a_x, float a_y) const
			{
				const float dx = a_x - centerX;
				const float dy = a_y - centerY;
				if (kind > 1.5f)
					return std::abs(dx * rot[0] + dy * rot[1]) <= halfX && std::abs(dx * rot[2] + dy * rot[3]) <= halfY;
				if (kind > 0.5f)
					return dx * dx + dy * dy <= halfX * halfX;
				return std::abs(dx) <= halfX && std::abs(dy) <= halfY;
			}
		};
		float surfaceZ;
		std::vector<Rect> rects;
		float sphereX = 0.0f;
		float sphereY = 0.0f;
		float sphereRadius = 0.0f;
		bool hasSphere = false;
		// Keeps the mesh alive while activator snapshots cache it across frames.
		RE::NiPointer<RE::BSTriShape> shape;
		// World-space velocity of the water plane's normal-layer scroll, units per second.
		float2 velocity{ 0.0f, 0.0f };
		// Vertex-UV water meshes animate in mesh UV space. The pattern velocity is converted to
		// world XY per triangle, because curved/ring meshes have no single plane orientation.
		bool usesMeshUV = false;
		float2 meshUVVelocity{ 0.0f, 0.0f };

		bool Contains(float a_x, float a_y) const
		{
			for (const auto& rect : rects) {
				if (rect.Contains(a_x, a_y))
					return true;
			}
			if (hasSphere) {
				const float dx = a_x - sphereX;
				const float dy = a_y - sphereY;
				return dx * dx + dy * dy <= sphereRadius * sphereRadius;
			}
			return false;
		}
	};
	struct WaterMeshTriangle
	{
		float a[3];
		float b[3];
		float c[3];
		float2 aUV;
		float2 bUV;
		float2 cUV;
	};
	struct WaterMeshCacheEntry
	{
		const RE::BSTriShape* shape = nullptr;
		const void* rendererData = nullptr;
		const void* rawVertexData = nullptr;
		const void* rawIndexData = nullptr;
		RE::NiTransform world;
		std::uint32_t vertexCount = 0;
		std::uint32_t triangleCount = 0;
		float minX = 0.0f;
		float maxX = 0.0f;
		float minY = 0.0f;
		float maxY = 0.0f;
		std::vector<WaterMeshTriangle> triangles;
	};
	std::vector<WaterMeshCacheEntry> waterMeshCache;
	const WaterMeshCacheEntry* GetWaterMeshEntry(const RE::BSTriShape* a_shape);
	std::vector<WaterSurfaceSnapshot> waterSurfaceSnapshot;
	// Water placed by an activator form with a water type (the CK's Water1024) has no entry in
	// waterObjects and no plane, so it is read from the record bounds. Cached: the reference scan
	// is too expensive to repeat every frame.
	std::vector<WaterSurfaceSnapshot> waterActivatorSurfaces;
	std::uint32_t waterActivatorScanFrame = 0;
	int waterActivatorCellX = std::numeric_limits<int>::max();
	int waterActivatorCellY = std::numeric_limits<int>::max();
	// Nodes that carry the water surfaces themselves: receivers, never occluders.
	std::vector<const RE::NiAVObject*> waterShapeSnapshot;
	// Root of the water system subtree. Water is a mirror, never an occluder.
	const RE::NiAVObject* waterRootSnapshot = nullptr;
	std::uint32_t frameCounter = 0;
	std::uint32_t snapshotFrame = 0xFFFFFFFFu;
	bool bindFailed = false;

	// .x = exterior water height, .y = tile build state: 0 = not built/unknown, 1 = built unknown
	// (legacy/fill placeholder), 2 = built dry (no exposed water texel), 3 = built with exposed water.
	winrt::com_ptr<ID3D11Texture2D> waterCellHeightTex;
	winrt::com_ptr<ID3D11ShaderResourceView> waterCellHeightView;
	std::array<float, static_cast<size_t>(MaskSlots) * MaskSlots * 2> waterCellHeightData{};
	std::array<std::int64_t, MaskSlots * MaskSlots> waterCellHeightSlotCell{};

	// Packed half2 world-space normal-scroll velocity per heightfield texel (same texel layout as the mask).
	winrt::com_ptr<ID3D11Texture2D> waterVelocityTex;
	winrt::com_ptr<ID3D11ShaderResourceView> waterVelocityView;
	std::vector<std::uint32_t> waterVelocityData;

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	struct alignas(16) FrameCB
	{
		// x = flowmap width, y = flowmap height, z = flowmap offsetX, w = flowmap offsetY
		float FlowMap[4];
		// x = sun shadow bound, y = world-locked data bound (both 0/1); z,w are layout padding
		float Frame[4];
		// x = BVH ready (0/1), y = triangle count, z = node count, w = padding
		float Bvh[4];
		// xyz = BVH quantization origin, w = padding
		float BvhOrigin[4];
		// xyz = per-axis BVH quantization step, w = padding
		float BvhStep[4];
	};
	STATIC_ASSERT_ALIGNAS_16(FrameCB);

	// Occluder BVH over static triangles near the water. Layouts match ReflectedCaustics.hlsli.
	// CPU input keeps the original vertices so node bounds use exact source positions.
	struct BvhTriInput
	{
		float a[3];
		float b[3];
		float c[3];
	};
	// GPU triangle: precomputed edges keep each 16-byte load aligned and skip the two
	// edge subtractions in the shader.
	struct alignas(16) BvhTriGpu
	{
		float a[4];   // xyz = vertex a, w = padding
		float e1[4];  // xyz = b - a, w = padding
		float e2[4];  // xyz = c - a, w = padding
	};
	STATIC_ASSERT_ALIGNAS_16(BvhTriGpu);
	// Compact stackless preorder node (16 bytes): data[0..2] pack quantized per-axis min/max
	// as qmn | (qmx << 16). Internal data[3] is the escape index (bit 31 clear); leaf data[3] is
	// 0x80000000 | (triStart << 3) | triCount. Leaf escape is implicit nodeIndex + 1.
	struct alignas(16) BvhNodeGpu
	{
		std::uint32_t data[4];
	};
	STATIC_ASSERT_ALIGNAS_16(BvhNodeGpu);
	static_assert(sizeof(BvhNodeGpu) == 16, "BvhNodeGpu must be 16 bytes");
	std::unique_ptr<StructuredBuffer> bvhTriBuffer;
	std::unique_ptr<StructuredBuffer> bvhNodeBuffer;
	std::uint32_t bvhTriCapacity = 0;
	std::uint32_t bvhNodeCapacity = 0;
	std::uint32_t bvhTriCount = 0;
	std::uint32_t bvhNodeCount = 0;
	bool bvhReady = false;

	static constexpr int PointLightSlots = 4;
	static constexpr int PointLightSurfaceSlots = 8;
	int activePointSurfaceCount = 0;

	// One active point light as the occluder set was collected for it.
	struct BvhLight
	{
		const RE::NiPointLight* light = nullptr;
		float x = 0.0f;
		float y = 0.0f;
		float z = 0.0f;
		float reach = 0.0f;
	};
	// Point lights selected for the point-light caustics this frame. Written by UpdatePointLightCB.
	std::array<BvhLight, PointLightSlots> activePointLights{};
	int activePointLightCount = 0;
	// Light set the bound BVH covers.
	std::array<BvhLight, PointLightSlots> bvhLights{};
	int bvhLightCount = 0;
	// Light set of the job in flight. Main thread only.
	std::array<BvhLight, PointLightSlots> bvhPendingLights{};
	int bvhPendingLightCount = 0;
	std::uint32_t bvhLastAttemptFrame = 0;
	std::uint32_t bvhBuiltFrame = 0;
	bool bvhJobInFlight = false;
	// Worker thread: main thread hands over world-space triangles, the worker hands back ordered GPU data.
	std::thread bvhWorker;
	std::mutex bvhMutex;
	std::condition_variable bvhCv;
	bool bvhWorkerRunning = false;
	bool bvhJobPending = false;
	std::vector<BvhTriInput> bvhJobTris;
	std::vector<BvhTriGpu> bvhResultTris;
	std::vector<BvhNodeGpu> bvhResultNodes;
	bool bvhResultReady = false;
	bool bvhResultFailed = false;
	std::uint32_t bvhSceneStamp = 1;
	std::uint32_t bvhJobSceneStamp = 1;
	std::uint32_t bvhResultSceneStamp = 0;
	const void* bvhSceneKey = nullptr;
	bool bvhSceneInterior = false;
	bool bvhHasCameraCoverage = false;
	float bvhCameraPos[3] = {};
	float bvhPendingCameraPos[3] = {};
	float bvhOrigin[3] = { 0.0f, 0.0f, 0.0f };
	float bvhStep[3] = { 1.0f, 1.0f, 1.0f };
	float bvhResultOrigin[3] = { 0.0f, 0.0f, 0.0f };
	float bvhResultStep[3] = { 1.0f, 1.0f, 1.0f };

	void RebuildBvhIfNeeded();
	void UpdateBvhSceneIdentity();
	void PumpBvhResult();
	void EnsureBvhWorker();
	void StopBvhWorker();
	void BvhWorkerLoop();
	static void BuildBvhCpu(std::vector<BvhTriInput>&& a_tris, std::vector<BvhTriGpu>& a_outTris, std::vector<BvhNodeGpu>& a_outNodes,
		float a_outOrigin[3], float a_outStep[3]);

	~WaterEffects();

	ConstantBuffer* frameCB = nullptr;

	// Per light-surface pair, precomputed on the CPU (flat surface plane + reachable light).
	struct PointLightSurfacePair
	{
		// x = centre X, y = centre Y, z = half extent X, w = half extent Y
		float Surface[4];
		// Local X axis (xy) and local Y axis (zw) in world XY for oriented rectangles.
		float Rotation[4];
		// x = surface Z, y = light height above surface, z = kind (0 rect, 1 disc, 2 oriented rect), w = 1 / lightAbove
		float Params[4];
		// xy = surface plane scroll velocity in world XY units per second; zw are padding
		float Velocity[4];
	};
	STATIC_ASSERT_ALIGNAS_16(PointLightSurfacePair);

	// b7. Positions are ABSOLUTE world space; the shader adds CameraPosAdjust.
	struct alignas(16) PointLightCB
	{
		// x = active light count, y = active surface count, z = total light-surface pair count, w = unused
		float Counts[4];
		// Per light: xyz = absolute position, w = reach (radius, capped)
		float Lights[PointLightSlots][4];
		// Per light: xyz = colour times fade (linear), w = luminance of xyz
		float LightColors[PointLightSlots][4];
		// Per surface: x = centre X, y = centre Y, z = half extent X, w = half extent Y
		float Surfaces[PointLightSurfaceSlots][4];
		// One absolute water surface Z per component. Second axis is cbuffer stride
		// padding: HLSL scalar arrays stride 16 bytes.
		float SurfaceHeights[PointLightSurfaceSlots][4];
		// Per surface kind: 0 = rectangle, 1 = disc (bounds half extents equal the radius),
		// 2 = oriented rectangle (bounds are LOCAL half extents, rotation in SurfaceRot).
		float SurfaceKinds[PointLightSurfaceSlots][4];
		// Per oriented surface: local X axis (xy) and local Y axis (zw) in world XY.
		float SurfaceRot[PointLightSurfaceSlots][4];
		// Per light: number of reachable surface pairs written to Pairs.
		float PairCounts[4];
		// Flat list per light: light i owns [i * PointLightSurfaceSlots, ... + PairCounts[i]).
		PointLightSurfacePair Pairs[PointLightSlots * PointLightSurfaceSlots];
	};
	STATIC_ASSERT_ALIGNAS_16(PointLightCB);

	ConstantBuffer* pointLightCB = nullptr;

	// Two-pass reflected caustics: classify and queue, then trace the compacted queue.
	ID3D11ComputeShader* causticsClassifyCS = nullptr;
	ID3D11ComputeShader* causticsTraceCS = nullptr;
	winrt::com_ptr<ID3D11Texture2D> causticsResultTex;
	winrt::com_ptr<ID3D11ShaderResourceView> causticsResultSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> causticsResultUAV;
	winrt::com_ptr<ID3D11Buffer> causticsQueueBuf;
	winrt::com_ptr<ID3D11ShaderResourceView> causticsQueueSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> causticsQueueUAV;
	winrt::com_ptr<ID3D11Buffer> causticsCountBuf;
	winrt::com_ptr<ID3D11ShaderResourceView> causticsCountSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> causticsCountUAV;
	std::uint32_t causticsResultWidth = 0;
	std::uint32_t causticsResultHeight = 0;
	std::uint32_t causticsQueueCapacity = 0;
	bool causticsPipelineFailed = false;
	std::atomic<bool> causticsPipelineResetPending{ false };
	void ReleaseCausticsPipeline();
	void ReleaseReflectedCausticsResources();
	bool EnsureCausticsPipeline(std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_maxItems);
	void RenderCaustics(std::uint32_t a_dispatchX, std::uint32_t a_dispatchY);
	void ClearShaderCache() override;

	bool SetupWaterMask();
	void UpdateWaterMask();
	// False = cell not usable yet (not loaded).
	bool BuildWaterMaskTile(int a_slotX, int a_slotY, int a_cellX, int a_cellY);
	void SnapshotWaterSurfaces();
	void SnapshotWaterActivators();
	void InvalidateWaterMaskAt(const WaterSurfaceSnapshot& a_surface);

	/** @brief Loads the water caustics DDS texture from disk. */
	virtual void SetupResources() override;

	/** @brief Binds the caustics texture SRV to the pixel shader for the current frame. */
	virtual void Prepass() override;

	void BindCompute();
	void UpdatePointLightCB();

	virtual bool IsCore() const override { return true; };
};
