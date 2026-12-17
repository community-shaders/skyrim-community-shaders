#pragma once

#include "Buffer.h"
#include <array>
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
		};
		float surfaceZ;
		std::vector<Rect> rects;
		float sphereX = 0.0f;
		float sphereY = 0.0f;
		float sphereRadius = 0.0f;
		bool hasSphere = false;
		const RE::BSTriShape* shape = nullptr;
	};
	struct WaterMeshTriangle
	{
		float a[3];
		float b[3];
		float c[3];
	};
	struct WaterMeshCacheEntry
	{
		const RE::BSTriShape* shape = nullptr;
		const void* rendererData = nullptr;
		const void* rawVertexData = nullptr;
		const void* rawIndexData = nullptr;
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

	// .x = exterior water height, .y = tile terrain-resolved (1) or flowmap fallback (0).
	winrt::com_ptr<ID3D11Texture2D> waterCellHeightTex;
	winrt::com_ptr<ID3D11ShaderResourceView> waterCellHeightView;
	std::array<float, static_cast<size_t>(MaskSlots) * MaskSlots * 2> waterCellHeightData{};
	std::array<std::int64_t, MaskSlots * MaskSlots> waterCellHeightSlotCell{};

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	struct alignas(16) FrameCB
	{
		// x = flowmap width, y = flowmap height, z = flowmap offsetX, w = flowmap offsetY
		float FlowMap[4];
		// x = sun shadow bound, y = world-locked data bound (both 0/1); z,w are layout padding
		float Frame[4];
		// x = BVH ready (0/1), y = triangle count, z = node count, w = visibility map ready (0/1)
		float Bvh[4];
		// Per celestial body (sun, masser, secunda): xyz = flat reflected direction from water to receiver.
		float CausticDir[3][4];
	};
	STATIC_ASSERT_ALIGNAS_16(FrameCB);

	// Occluder BVH over static triangles near the water. Layouts match ShoreCaustics.hlsli.
	struct BvhTriGpu
	{
		float a[3];
		float b[3];
		float c[3];
	};
	// Stackless preorder node: order gives left = index + 1, escape gives the next sibling or
	// the end of the subtree, and info packs the leaf flag, triangle start and triangle count.
	struct alignas(16) BvhNodeGpu
	{
		float mn[3];
		std::uint32_t info;
		float mx[3];
		std::uint32_t escape;
	};
	STATIC_ASSERT_ALIGNAS_16(BvhNodeGpu);
	std::unique_ptr<StructuredBuffer> bvhTriBuffer;
	std::unique_ptr<StructuredBuffer> bvhNodeBuffer;
	std::uint32_t bvhTriCapacity = 0;
	std::uint32_t bvhNodeCapacity = 0;
	std::uint32_t bvhTriCount = 0;
	std::uint32_t bvhNodeCount = 0;
	bool bvhReady = false;

	static constexpr int PointLightSlots = 4;
	static constexpr int PointLightSurfaceSlots = 8;

	static constexpr int DirectionalLightSlots = 3;
	// Baked point-light and directional (sun, masser, secunda) visibility layers.
	static constexpr int CausticVisibilityResolution = 128;
	static constexpr int CausticVisibilityLayers = PointLightSlots * PointLightSurfaceSlots + DirectionalLightSlots * PointLightSurfaceSlots;
	winrt::com_ptr<ID3D11Texture2D> causticVisibilityTex;
	winrt::com_ptr<ID3D11ShaderResourceView> causticVisibilitySRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> causticVisibilityUAV;
	winrt::com_ptr<ID3D11ComputeShader> causticVisibilityCS;
	winrt::com_ptr<ID3D11SamplerState> causticVisibilitySampler;
	bool causticVisibilityDirty = true;
	bool causticVisibilityReady = false;
	std::uint64_t causticInputHash = 0;
	int activePointSurfaceCount = 0;
	bool hasBakeDir[DirectionalLightSlots] = {};
	float lastBakeDir[DirectionalLightSlots][3] = {};
	void SetupCausticVisibility();
	void BakeCausticVisibility();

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
	std::vector<BvhTriGpu> bvhJobTris;
	std::vector<BvhTriGpu> bvhResultTris;
	std::vector<BvhNodeGpu> bvhResultNodes;
	bool bvhResultReady = false;
	bool bvhHasCameraCoverage = false;
	float bvhCameraPos[3] = {};
	float bvhPendingCameraPos[3] = {};

	void RebuildBvhIfNeeded();
	void PumpBvhResult();
	void EnsureBvhWorker();
	void StopBvhWorker();
	void BvhWorkerLoop();
	static void BuildBvhCpu(std::vector<BvhTriGpu>&& a_tris, std::vector<BvhTriGpu>& a_outTris, std::vector<BvhNodeGpu>& a_outNodes);

	~WaterEffects();

	ConstantBuffer* frameCB = nullptr;

	// b7. Positions are ABSOLUTE world space; the shader adds CameraPosAdjust.
	struct alignas(16) PointLightCB
	{
		// x = active light count, y = active surface count
		float Counts[4];
		// Per light: xyz = absolute position, w = reach (radius, capped)
		float Lights[PointLightSlots][4];
		// Per light: xyz = colour times fade (linear), w = padding
		float LightColors[PointLightSlots][4];
		// Per surface: x = centre X, y = centre Y, z = half extent X, w = half extent Y
		float Surfaces[PointLightSurfaceSlots][4];
		// One absolute water surface Z per component. Second axis is cbuffer stride padding: HLSL scalar arrays stride 16 bytes.
		float SurfaceHeights[PointLightSurfaceSlots][4];
		// Per surface kind: 0 = rectangle, 1 = disc (bounds half extents equal the radius),
		// 2 = oriented rectangle (bounds are LOCAL half extents, rotation in SurfaceRot). Stride padding as above.
		float SurfaceKinds[PointLightSurfaceSlots][4];
		// Per oriented surface: local X axis (xy) and local Y axis (zw) in world XY.
		float SurfaceRot[PointLightSurfaceSlots][4];
		// Per light: bit j set when that light can reach surface j.
		std::uint32_t SurfaceMask[PointLightSlots];
	};
	STATIC_ASSERT_ALIGNAS_16(PointLightCB);

	ConstantBuffer* pointLightCB = nullptr;

	void SetupWaterMask();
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
