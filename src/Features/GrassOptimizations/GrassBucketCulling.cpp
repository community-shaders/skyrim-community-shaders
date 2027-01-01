#include "Features/CloudShadows.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/GrassCollision.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations.h"
#include "Features/PhysicalSky.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Profiler.h"
#include "State.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "VanillaBinding.h"

void GrassOptimizations::CullGrass(const RE::NiCamera* camera, const CullView& view)
{
	auto* ctx = globals::d3d::context;

	// Place the frustum at the view's eye position so the CPU frustum matches the GPU view-projection.
	const RE::NiPoint3& eyePosition = view.eyePosition;
	RE::NiTransform cullTransform = camera->world;
	cullTransform.translate = eyePosition;

	RE::NiFrustumPlanes frustum{};
	constexpr float frustumEdgePadding = 128.0f;
	Util::ComputeFrustumPlanes(frustum, camera->GetRuntimeData2().viewFrustum, cullTransform, frustumEdgePadding);

	const __m128 cameraPosition = _mm_setr_ps(eyePosition.x, eyePosition.y, eyePosition.z, 0.0f);

	FrustumSoA frustumSoA;
	BuildFrustumSoA(frustumSoA, frustum);

	globals::features::grassCollision.UpdateWindConstants(eyePosition);
	if (globals::features::grassCollision.loaded)
		globals::features::grassCollision.UpdateCollisionData();

	CullParamsCB params{};

	for (int i = 0; i < 6; ++i) {
		params.frustumPlanes[i][0] = frustum.cullingPlanes[i].normal.x;
		params.frustumPlanes[i][1] = frustum.cullingPlanes[i].normal.y;
		params.frustumPlanes[i][2] = frustum.cullingPlanes[i].normal.z;
		params.frustumPlanes[i][3] = frustum.cullingPlanes[i].constant;
	}

	std::memcpy(params.cameraViewProj, &view.viewProj, sizeof(params.cameraViewProj));
	params.cameraPos[0] = eyePosition.x;
	params.cameraPos[1] = eyePosition.y;
	params.cameraPos[2] = eyePosition.z;

	params.fullDetailPixelSize = settings.FullDetailPixelSize;
	params.lodMinKeep = std::clamp(settings.MinDensity, 0.0f, 1.0f);
	params.lodFadeBand = 0.15f;

	const auto& viewFrustum = camera->GetRuntimeData2().viewFrustum;
	const auto screenHeight = globals::game::renderer->GetScreenSize().height;
	params.meshCostBias = settings.MeshCostBias;
	params.projScale = screenHeight / (2.0f * std::abs(viewFrustum.fTop));
	params.maxDistSq = maxDistSq;
	params.edgeFadeEnabled = settings.EnableEdgeFade ? 1u : 0u;
	params.edgeFadeFraction = std::clamp(settings.EdgeFadeFraction, 0.0f, 1.0f);

	params.alphaParam1 = grassStartFadeDistance;
	params.alphaParam2 = maxGrassDistance;
	params.fadeNow = timeAccum;
	params.fadeInTimeRcp = fadeInTimeRcp;

	const float collisionDistance = std::max(0.0f, settings.CollisionDistance);
	params.invisibleFadeCull = settings.InvisibleFadeCull;
	params.simpleShadingPixelSize = std::max(0.0f, settings.SimpleShadingPixelSize);
	params.collisionDistSq = collisionDistance * collisionDistance;
	params.midLODPixelSize = settings.MidLODPixelSize;
	params.farLODPixelSize = settings.EnableMidLOD ? std::min(settings.FarLODPixelSize, settings.MidLODPixelSize) : settings.FarLODPixelSize;

	params.meshLODBandPx = std::max(0.0f, settings.MeshLODBandPixels);
	const auto* rowW = params.cameraViewProj[3];
	params.projectionWLength = std::sqrt(rowW[0] * rowW[0] + rowW[1] * rowW[1] + rowW[2] * rowW[2]);
	params.occlusionDepthBias = std::max(0.0f, settings.OcclusionDepthBias);
	// Perspective depth has the form NDC = k + c / w.
	const auto* rowZ = params.cameraViewProj[2];
	const float rowWLengthSq = params.projectionWLength * params.projectionWLength;
	params.ndcDepthAtInfinity = rowWLengthSq > 1e-12f ? (rowZ[0] * rowW[0] + rowZ[1] * rowW[1] + rowZ[2] * rowW[2]) / rowWLengthSq : 0.0f;
	params.ndcDepthNumerator = rowWLengthSq > 1e-12f ? rowZ[3] - params.ndcDepthAtInfinity * rowW[3] : 0.0f;
	params.occlusionTightness = std::clamp(settings.OcclusionTightness, 0.0f, 1.0f);
	params.costBiasStartDist = std::max(0.0f, settings.CostBiasStartDistance);

	visibleBuckets.clear();
	sliceTableCPU.clear();

	rebuildBudget = 1;
	globals::profiler->BeginPass("GrassOptimizations::SliceCull");
	for (auto& bucket : bucketStore.buckets | std::views::values) {
		bucket.ResetCullState();
		const auto* texture = bucket.drawResources.diffuseTexture.get();

		if (!bucket.totalInstances || !bucket.uploadedSlices || !texture || !texture->rendererTexture)
			continue;

		bucketStore.PrepareBucket(bucket);
		CullBucketSlices(bucket, frustumSoA, cameraPosition);

		if (bucket.sliceTableCount && IsBucketEmpty(bucket, params)) {
			sliceTableCPU.resize(bucket.sliceTableOffset);
			bucket.ResetCullState();
		}

		if (bucket.sliceTableCount)
			visibleBuckets.push_back(&bucket);
	}

	std::erase_if(visibleBuckets, [&](GrassBucket* bucket) {
		bucketStore.ResolveTierTextures(*bucket, ctx);
		bucketStore.UploadCullGroups(*bucket, ctx);

		if (bucket->residentGroups < bucket->cullGroups.size())
			ClipVisibleGroups(*bucket, bucket->residentGroups);

		if (bucket->groupCount)
			return false;

		bucket->ResetCullState();
		return true;
	});

	globals::profiler->EndPass();

	UploadCullState(ctx, params);
}

ID3D11ComputeShader* GrassOptimizations::GetCullCS()
{
	if (!cullCS && !cullCSFailed) {
		std::vector<std::pair<const char*, const char*>> defines;

		// Match the defines of the grass vertex shader.
		Feature* features[] = {
			&globals::features::grassCollision,
			&globals::features::grassLighting,
			&globals::features::skylighting,
			&globals::features::physicalSky,
			&globals::features::exponentialHeightFog,
			&globals::features::cloudShadows,
			&globals::features::terrainShadows,
		};

		for (auto* feature : features) {
			if (feature->loaded)
				defines.emplace_back(feature->GetShaderDefineName().data(), "");
		}

		// Bump the entry point's version with any binding or record layout change, so a mismatched DLL and shader fail to compile.
		cullCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GrassOptimizations\\GrassCullingCS.hlsl", defines, "cs_5_0", "CullGrassV3")));
		if (!cullCS) {
			cullCSFailed = true;
			logger::error("[GRASS OPTIMIZATIONS] cull CS load failed; optimized drawing disabled");
		}
	}

	return cullCS.get();
}

bool GrassOptimizations::DispatchCull(ID3D11DeviceContext* ctx)
{
	static_assert((size_t)GrassMeshLibrary::LODTier::kMiddle == 0 && (size_t)GrassMeshLibrary::LODTier::kFar == 1 && kTierCount == 3,
		"GrassCullingCS tiers must match LODTier");

	try {
		if (!cullDispatchCB)
			cullDispatchCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CullDispatchCB>(false), "GrassOptimizations::CullDispatchCB");

		if (cullEntries.size() > cullBucketBufferCapacity) {
			const uint32_t capacity = std::max<uint32_t>(64, std::bit_ceil((uint32_t)cullEntries.size()));
			cullBucketBuffer = GrassBucketStore::CreateStructuredBuffer(capacity, sizeof(CullBucketEntry), "GrassOptimizations::CullBuckets");
			cullBucketBufferCapacity = capacity;
		}
	} catch (...) {
		logger::error("[GRASS OPTIMIZATIONS] cull inputs create failed buckets={}", cullEntries.size());
		return false;
	}

	// Contiguous dispatch ranges let the shader find each bucket by binary search.
	CullDispatchCB params{ (uint32_t)cullEntries.size(), 0, 0, 0 };
	for (auto& entry : cullEntries) {
		entry.dispatchStart = params.groupCount;
		params.groupCount += entry.cull.groupCount;
	}

	if (!params.groupCount)
		return true;
	params.dispatchWidth = DispatchWidth(params.groupCount);

	const D3D11_BOX box{ 0, 0, 0, (UINT)(cullEntries.size() * sizeof(CullBucketEntry)), 1, 1 };
	ctx->UpdateSubresource(cullBucketBuffer->resource.get(), 0, &box, cullEntries.data(), 0, 0);
	cullDispatchCB->Update(params);

	ID3D11ShaderResourceView* pools[2] = { bucketStore.InstancePoolSRV(), bucketStore.GroupPoolSRV() };
	ctx->CSSetShaderResources(0, 2, pools);
	ID3D11ShaderResourceView* buckets = cullBucketBuffer->srv.get();
	ctx->CSSetShaderResources(4, 1, &buckets);
	ID3D11Buffer* paramsCB = cullDispatchCB->CB();
	ctx->CSSetConstantBuffers(1, 1, &paramsCB);
	ID3D11UnorderedAccessView* outputs[1 + kTierCount * 2] = { bucketStore.arguments->uav.get() };

	for (uint32_t tier = 0; tier < kTierCount; ++tier) {
		if (const auto& buffer = bucketStore.cullOutput.tiers[tier])
			outputs[1 + tier] = buffer->uav.get();
		if (const auto& lightingBuffer = bucketStore.cullOutput.lightingTiers[tier])
			outputs[1 + kTierCount + tier] = lightingBuffer->uav.get();
	}

	ctx->CSSetUnorderedAccessViews(0, (UINT)std::size(outputs), outputs, nullptr);
	ctx->Dispatch(params.dispatchWidth, (params.groupCount + params.dispatchWidth - 1) / params.dispatchWidth, 1);

	return true;
}

bool GrassOptimizations::IsMainCameraPerFrame(const RE::NiPoint3& eyePosition)
{
	const auto& posAdjust = globals::game::frameBufferCached.GetCameraPosAdjust();
	const RE::NiPoint3 eyeOffset{ posAdjust.x - eyePosition.x, posAdjust.y - eyePosition.y, posAdjust.z - eyePosition.z };

	return eyeOffset.SqrLength() < 64.0f * 64.0f;
}

bool GrassOptimizations::HasCurrentCull() const
{
	return lastFrame == globals::state->frameCount;
}

void GrassOptimizations::BuildFrustumSoA(FrustumSoA& out, const RE::NiFrustumPlanes& frustum)
{
	constexpr RE::NiFrustumPlanes::ActivePlane planeBits[RE::NiFrustumPlanes::Planes::kTotal] = {
		RE::NiFrustumPlanes::ActivePlane::kNear, RE::NiFrustumPlanes::ActivePlane::kFar,
		RE::NiFrustumPlanes::ActivePlane::kLeft, RE::NiFrustumPlanes::ActivePlane::kRight,
		RE::NiFrustumPlanes::ActivePlane::kTop, RE::NiFrustumPlanes::ActivePlane::kBottom
	};

	// Inactive planes must pass every box test.
	alignas(16) float nx[8], ny[8], nz[8], d[8];
	for (uint32_t i = 0; i < 8; ++i) {
		nx[i] = ny[i] = nz[i] = 0.0f;
		d[i] = -1.0f;
	}

	for (uint32_t i = 0; i < 6; ++i) {
		if (!frustum.activePlanes.any(planeBits[i]))
			continue;
		const auto& plane = frustum.cullingPlanes[i];
		nx[i] = plane.normal.x;
		ny[i] = plane.normal.y;
		nz[i] = plane.normal.z;
		d[i] = plane.constant;
	}

	for (uint32_t planeBatch = 0; planeBatch < 2; ++planeBatch) {
		out.nx[planeBatch] = _mm_load_ps(nx + planeBatch * 4);
		out.ny[planeBatch] = _mm_load_ps(ny + planeBatch * 4);
		out.nz[planeBatch] = _mm_load_ps(nz + planeBatch * 4);
		out.d[planeBatch] = _mm_load_ps(d + planeBatch * 4);
	}

	for (uint32_t i = 0; i < 6; ++i) {
		out.planes[i] = { _mm_set1_ps(nx[i]), _mm_set1_ps(ny[i]), _mm_set1_ps(nz[i]), _mm_set1_ps(d[i]) };
	}
}

bool GrassOptimizations::ClassifyAabb(const FrustumSoA& frustum, __m128 minimum, __m128 maximum, uint32_t& intersectingPlanes)
{
	intersectingPlanes = 0;
	const __m128 minX = _mm_shuffle_ps(minimum, minimum, _MM_SHUFFLE(0, 0, 0, 0));
	const __m128 minY = _mm_shuffle_ps(minimum, minimum, _MM_SHUFFLE(1, 1, 1, 1));
	const __m128 minZ = _mm_shuffle_ps(minimum, minimum, _MM_SHUFFLE(2, 2, 2, 2));
	const __m128 maxX = _mm_shuffle_ps(maximum, maximum, _MM_SHUFFLE(0, 0, 0, 0));
	const __m128 maxY = _mm_shuffle_ps(maximum, maximum, _MM_SHUFFLE(1, 1, 1, 1));
	const __m128 maxZ = _mm_shuffle_ps(maximum, maximum, _MM_SHUFFLE(2, 2, 2, 2));

	for (uint32_t planeBatch = 0; planeBatch < 2; ++planeBatch) {
		// Choose the farthest corner using the plane normal's sign bits.
		const __m128 positiveX = _mm_blendv_ps(maxX, minX, frustum.nx[planeBatch]);
		const __m128 positiveY = _mm_blendv_ps(maxY, minY, frustum.ny[planeBatch]);
		const __m128 positiveZ = _mm_blendv_ps(maxZ, minZ, frustum.nz[planeBatch]);

		const __m128 maxProjection = _mm_add_ps(
			_mm_add_ps(_mm_mul_ps(frustum.nx[planeBatch], positiveX), _mm_mul_ps(frustum.ny[planeBatch], positiveY)),
			_mm_mul_ps(frustum.nz[planeBatch], positiveZ));

		if (_mm_movemask_ps(_mm_cmplt_ps(_mm_sub_ps(maxProjection, frustum.d[planeBatch]), _mm_setzero_ps())))
			return false;

		// Skip child tests for planes that contain the whole box.
		const __m128 negativeX = _mm_blendv_ps(minX, maxX, frustum.nx[planeBatch]);
		const __m128 negativeY = _mm_blendv_ps(minY, maxY, frustum.ny[planeBatch]);
		const __m128 negativeZ = _mm_blendv_ps(minZ, maxZ, frustum.nz[planeBatch]);
		const __m128 minProjection = _mm_add_ps(_mm_add_ps(_mm_mul_ps(frustum.nx[planeBatch], negativeX), _mm_mul_ps(frustum.ny[planeBatch], negativeY)), _mm_mul_ps(frustum.nz[planeBatch], negativeZ));
		const uint32_t insideMask = _mm_movemask_ps(_mm_cmpge_ps(_mm_sub_ps(minProjection, frustum.d[planeBatch]), _mm_setzero_ps()));
		intersectingPlanes |= ((~insideMask) & 0xFu) << (planeBatch * 4);
	}

	intersectingPlanes &= 0x3Fu;

	return true;
}

uint32_t GrassOptimizations::LaneMask(uint32_t remaining)
{
	return (1u << std::min(4u, remaining)) - 1u;
}

void GrassOptimizations::CullBucketSlices(GrassBucket& bucket, const FrustumSoA& frustumSoA, __m128 cameraPosition)
{
	bucket.sliceTableOffset = (uint32_t)sliceTableCPU.size();

	const float maxDistanceSq = BucketMaxDistanceSq(bucket);

	// Merge new slices before computing bounds from cached runs.
	if (bucket.rebuildPending && rebuildBudget) {
		--rebuildBudget;
		bucket.clustersValid = false;
	}

	if (!bucket.clustersValid || bucket.clusteredSlices != bucket.uploadedSlices)
		bucketStore.MergeSlicesIntoRuns(bucket);

	if (bucket.coarseDirty)
		GrassBucketStore::RecomputeCoarseBounds(bucket);

	// Cached bounds exclude the grass mesh extent and screen-edge padding.
	const float padding = bucket.boundsPadding;
	const auto& coarse = bucket.coarseBounds;
	const RE::NiPoint3 coarseMin{ coarse.lo[0] - padding, coarse.lo[1] - padding, coarse.lo[2] - padding };
	const RE::NiPoint3 coarseMax{ coarse.hi[0] + padding, coarse.hi[1] + padding, coarse.hi[2] + padding };
	const __m128 bucketMin = _mm_setr_ps(coarseMin.x, coarseMin.y, coarseMin.z, 0.0f);
	const __m128 bucketMax = _mm_setr_ps(coarseMax.x, coarseMax.y, coarseMax.z, 0.0f);

	const __m128 nearest = _mm_max_ps(_mm_max_ps(_mm_sub_ps(bucketMin, cameraPosition), _mm_sub_ps(cameraPosition, bucketMax)), _mm_setzero_ps());
	if (_mm_cvtss_f32(_mm_dp_ps(nearest, nearest, 0x71)) > maxDistanceSq)
		return;

	uint32_t planeMask;
	if (!ClassifyAabb(frustumSoA, bucketMin, bucketMax, planeMask))
		return;

	const __m128 signBit = _mm_set1_ps(-0.0f);
	const __m128 farthest = _mm_max_ps(_mm_andnot_ps(signBit, _mm_sub_ps(bucketMin, cameraPosition)), _mm_andnot_ps(signBit, _mm_sub_ps(bucketMax, cameraPosition)));
	const bool allWithinDistance = _mm_cvtss_f32(_mm_dp_ps(farthest, farthest, 0x71)) <= maxDistanceSq;

	if (!planeMask && allWithinDistance) {
		// Runs preserve group order, so a fully visible bucket needs one range.
		if (!bucket.cullGroups.empty())
			AppendVisibleGroups(bucket, 0, (uint32_t)bucket.cullGroups.size());

	} else if (planeMask && bucket.sliceBlocksUseful) {
		CullBucketSliceBlocks(bucket, frustumSoA, cameraPosition, planeMask, allWithinDistance, maxDistanceSq);
	} else {
		CullSliceRuns(bucket, frustumSoA, cameraPosition, 0, bucket.sliceRunCount, planeMask, allWithinDistance, maxDistanceSq);
	}
}

bool GrassOptimizations::IsBucketEmpty(const GrassBucket& bucket, const CullParamsCB& params) const
{
	// Leave large buckets and LOD selection to the GPU.
	constexpr uint32_t kMaxGroupsToCheck = 32;
	if (bucket.groupCount > kMaxGroupsToCheck || bucket.lodMeshes[0] || bucket.lodMeshes[1] ||
		!(bucket.boundExtent >= 0.0f && std::isfinite(bucket.boundExtent)))
		return false;

	const auto outside = [&](const GrassGroupBounds& bounds) {
		if (!bounds.valid)
			return false;

		// Expand bounds to cover rounding in the shader's camera-relative float arithmetic.
		constexpr double kRoundoff = 1e-5;
		const double radius = (double)bucket.boundExtent * bounds.maxScale + 128.0;
		for (const auto& plane : params.frustumPlanes) {
			double maxDistance = -plane[3];
			double magnitude = std::abs(plane[3]);

			for (int axis = 0; axis < 3; ++axis) {
				const double term = (double)plane[axis] * (plane[axis] >= 0.0f ? bounds.hi[axis] : bounds.lo[axis]);
				maxDistance += term;
				magnitude += std::abs(term);
			}

			if (maxDistance + radius + 1.0 + (magnitude + radius) * kRoundoff < 0.0)
				return true;
		}

		return false;
	};

	const uint32_t end = bucket.sliceTableOffset + bucket.sliceTableCount;
	for (uint32_t entry = bucket.sliceTableOffset; entry < end; ++entry) {
		const auto [sourceStart, visibleStart] = sliceTableCPU[entry];
		const uint32_t nextVisible = entry + 1 < end ? sliceTableCPU[entry + 1].second : bucket.groupCount;

		for (uint32_t group = sourceStart; group < sourceStart + nextVisible - visibleStart; ++group) {
			if (bucket.cullGroups[group].count && !outside(bucket.cullGroupBounds[group]))
				return false;
		}
	}

	return true;
}

float GrassOptimizations::BucketMaxDistanceSq(const GrassBucket& bucket) const
{
	constexpr float kCameraOffsetMargin = 64.0f;
	float maxDistance = maxGrassDistance + kCameraOffsetMargin;

	const float bias = settings.MeshCostBias;
	const float costRampEnd = 2.0f * std::max(0.0f, settings.CostBiasStartDistance);
	const bool biasInRange = bias >= 0.0f && bias <= 1.0f;

	float maxTierDistScale = bucket.distScale;
	for (const auto* lod : bucket.lodMeshes) {
		if (!lod)
			continue;
		const float cost = lod->GetMeshCost();
		maxTierDistScale = std::max(maxTierDistScale, 1.0f / cost);
	}

	// Beyond the cost ramp, the least restrictive tier bounds the bucket.
	if (biasInRange) {
		const float costCutoff = maxGrassDistance * (1.0f + (maxTierDistScale - 1.0f) * bias);
		if (costCutoff >= costRampEnd)
			maxDistance = std::min(maxDistance, costCutoff + kCameraOffsetMargin);
	}

	return maxDistance * maxDistance;
}

void GrassOptimizations::CullBucketSliceBlocks(GrassBucket& bucket, const FrustumSoA& frustumSoA, __m128 cameraPosition, uint32_t planeMask, bool allWithinDistance, float maxDistanceSq)
{
	const __m128 zero = _mm_setzero_ps();
	const __m128 cameraX = _mm_shuffle_ps(cameraPosition, cameraPosition, _MM_SHUFFLE(0, 0, 0, 0));
	const __m128 cameraY = _mm_shuffle_ps(cameraPosition, cameraPosition, _MM_SHUFFLE(1, 1, 1, 1));
	const __m128 cameraZ = _mm_shuffle_ps(cameraPosition, cameraPosition, _MM_SHUFFLE(2, 2, 2, 2));
	const __m128 maxDistanceSqV = _mm_set1_ps(maxDistanceSq);
	const __m128 padding = _mm_set1_ps(bucket.boundsPadding);

	const uint32_t blockCount = (bucket.sliceRunCount + GrassBucket::kRunsPerCullBlock - 1) / GrassBucket::kRunsPerCullBlock;
	for (uint32_t firstBlock = 0; firstBlock < blockCount; firstBlock += 4) {
		const auto& batch = bucket.sliceBlockBatches[firstBlock / 4];
		const BoxBatch blocks(batch, padding);
		uint32_t visibleMask = LaneMask(blockCount - firstBlock);
		uint32_t withinDistanceMask = visibleMask;

		if (!allWithinDistance) {
			visibleMask &= _mm_movemask_ps(_mm_cmple_ps(blocks.NearestDistanceSq(cameraX, cameraY, cameraZ), maxDistanceSqV));
			if (!visibleMask)
				continue;
			// Skip per-run limits only when the entire block passes.
			withinDistanceMask = _mm_movemask_ps(_mm_cmple_ps(blocks.FarthestDistanceSq(cameraX, cameraY, cameraZ), maxDistanceSqV));
		}

		// Planes containing a block need no tests on its runs.
		__m128i childPlaneMasksSIMD = _mm_set1_epi32(planeMask);
		for (uint32_t remainingPlanes = planeMask; visibleMask && remainingPlanes; remainingPlanes &= remainingPlanes - 1) {
			const uint32_t planeIndex = std::countr_zero(remainingPlanes);

			const auto& plane = frustumSoA.planes[planeIndex];
			visibleMask &= ~_mm_movemask_ps(_mm_cmplt_ps(blocks.MaxPlaneDistance(plane), zero));
			const __m128i insideMask = _mm_castps_si128(_mm_cmpge_ps(blocks.MinPlaneDistance(plane), zero));
			childPlaneMasksSIMD = _mm_andnot_si128(_mm_and_si128(insideMask, _mm_set1_epi32(1 << planeIndex)), childPlaneMasksSIMD);
		}

		alignas(16) uint32_t childPlaneMasks[4];
		_mm_store_si128((__m128i*)childPlaneMasks, childPlaneMasksSIMD);

		for (; visibleMask; visibleMask &= visibleMask - 1) {
			const uint32_t lane = std::countr_zero(visibleMask);
			const bool withinDistance = (withinDistanceMask >> lane) & 1u;

			if (!childPlaneMasks[lane] && withinDistance) {
				AppendVisibleGroups(bucket, batch.firstGroup[lane], batch.groupCount[lane]);
				continue;
			}

			const uint32_t firstRun = (firstBlock + lane) * GrassBucket::kRunsPerCullBlock;
			const uint32_t endRun = std::min(firstRun + GrassBucket::kRunsPerCullBlock, bucket.sliceRunCount);
			CullSliceRuns(bucket, frustumSoA, cameraPosition, firstRun, endRun, childPlaneMasks[lane], withinDistance, maxDistanceSq);
		}
	}
}

void GrassOptimizations::CullSliceRuns(GrassBucket& bucket, const FrustumSoA& frustumSoA, __m128 cameraPosition, uint32_t firstRun, uint32_t endRun, uint32_t planeMask, bool withinDistance, float maxDistanceSq)
{
	const __m128 zero = _mm_setzero_ps();
	const __m128 cameraX = _mm_shuffle_ps(cameraPosition, cameraPosition, _MM_SHUFFLE(0, 0, 0, 0));
	const __m128 cameraY = _mm_shuffle_ps(cameraPosition, cameraPosition, _MM_SHUFFLE(1, 1, 1, 1));
	const __m128 cameraZ = _mm_shuffle_ps(cameraPosition, cameraPosition, _MM_SHUFFLE(2, 2, 2, 2));
	const __m128 maxDistanceSqV = _mm_set1_ps(maxDistanceSq);
	const __m128 padding = _mm_set1_ps(bucket.boundsPadding);

	for (; firstRun < endRun; firstRun += 4) {
		const auto& batch = bucket.sliceRunBatches[firstRun / 4];
		const BoxBatch runs(batch, padding);
		uint32_t visibleMask = LaneMask(endRun - firstRun);
		if (!withinDistance) {
			visibleMask &= _mm_movemask_ps(_mm_cmple_ps(runs.NearestDistanceSq(cameraX, cameraY, cameraZ), maxDistanceSqV));
		}

		for (uint32_t remainingPlanes = planeMask; visibleMask && remainingPlanes; remainingPlanes &= remainingPlanes - 1)
			visibleMask &= ~_mm_movemask_ps(_mm_cmplt_ps(runs.MaxPlaneDistance(frustumSoA.planes[std::countr_zero(remainingPlanes)]), zero));

		// Visit lanes in order to coalesce adjacent group ranges.
		for (; visibleMask; visibleMask &= visibleMask - 1) {
			const uint32_t lane = std::countr_zero(visibleMask);
			AppendVisibleGroups(bucket, batch.firstGroup[lane], batch.groupCount[lane]);
		}
	}
}

void GrassOptimizations::ClipVisibleGroups(GrassBucket& bucket, uint32_t groupLimit)
{
	// In-place compaction never overwrites an unread entry.
	const uint32_t begin = bucket.sliceTableOffset;
	const uint32_t end = begin + bucket.sliceTableCount;
	uint32_t kept = begin;
	uint32_t visible = 0;

	for (uint32_t entry = begin; entry < end; ++entry) {
		const auto [firstGroup, visibleStart] = sliceTableCPU[entry];
		const uint32_t count = (entry + 1 < end ? sliceTableCPU[entry + 1].second : bucket.groupCount) - visibleStart;
		const uint32_t clipped = firstGroup < groupLimit ? std::min(count, groupLimit - firstGroup) : 0;
		if (!clipped)
			continue;
		sliceTableCPU[kept++] = { firstGroup, visible };
		visible += clipped;
	}

	bucket.sliceTableCount = kept - begin;
	bucket.groupCount = visible;
}

void GrassOptimizations::AppendVisibleGroups(GrassBucket& bucket, uint32_t firstGroup, uint32_t groupCount)
{
	if (!groupCount)
		return;

	bool extendsLast = false;
	if (bucket.sliceTableCount) {
		const auto& [sourceStart, visibleStart] = sliceTableCPU.back();
		const uint32_t previousCount = bucket.groupCount - visibleStart;
		extendsLast = sourceStart + previousCount == firstGroup;
	}

	if (!extendsLast) {
		sliceTableCPU.emplace_back(firstGroup, bucket.groupCount);
		++bucket.sliceTableCount;
	}

	bucket.groupCount += groupCount;
}

void GrassOptimizations::DisableOptimizedDraws()
{
	for (auto& [key, bucket] : bucketStore.buckets)
		bucket.ResetCullState();

	visibleBuckets.clear();
}

void GrassOptimizations::UploadCullState(ID3D11DeviceContext* ctx, CullParamsCB& params)
{
	if (visibleBuckets.empty()) {
		activeDrawGroupMask = 0;
		return;
	}

	uint32_t drawGroupMask = 1u;
	for (const GrassBucket* bucket : visibleBuckets) {
		if (bucket->lodMeshes[0])
			drawGroupMask |= 1u << 1;
		if (bucket->lodMeshes[1])
			drawGroupMask |= 1u << 2;
	}

	if (settings.SimpleShadingPixelSize > 0.0f)
		drawGroupMask |= drawGroupMask << kTierCount;

	// End setup before Hi-Z opens its own profiler passes.
	globals::profiler->BeginPass("GrassOptimizations::CullSetup");

	ID3D11ShaderResourceView* nullInstanceView = nullptr;
	ctx->VSSetShaderResources(2, 1, &nullInstanceView);
	ctx->VSSetShaderResources(6, 1, &nullInstanceView);

	const bool outputsReady = bucketStore.PrepareCullOutputs(visibleBuckets, drawGroupMask);
	if (!outputsReady) {
		// Covered shapes draw nothing, so return grass to the engine.
		logger::error("[GRASS OPTIMIZATIONS] cull output unavailable; optimized drawing disabled");
		releaseGrassAtPresent = true;
	}

	const bool prepared = outputsReady && UploadCullBucketConstants(ctx) && UploadSliceTable(ctx);
	globals::profiler->EndPass();

	if (!prepared) {
		activeDrawGroupMask = 0;
		DisableOptimizedDraws();
		return;
	}

	activeDrawGroupMask = drawGroupMask;

	// Hi-Z changes compute bindings, so build it before binding the culling shader.
	const bool useHiZ = settings.EnableOcclusionCulling && globals::hiZPyramid->Build(globals::d3d::device, ctx);
	globals::profiler->BeginPass("GrassOptimizations::InstanceCull");
	params.hiZEnabled = useHiZ ? 1.0f : 0.0f;

	const auto hiZUVScale = globals::hiZPyramid->GetUVScale();
	params.hiZSizeX = hiZUVScale.x;
	params.hiZSizeY = hiZUVScale.y;
	params.hiZMipCount = (float)globals::hiZPyramid->GetMipCount();
	cullParamsCB->Update(params);

	ID3D11Buffer* paramsCB = cullParamsCB->CB();
	ctx->CSSetConstantBuffers(0, 1, &paramsCB);

	globals::features::grassCollision.BindWindConstants(ctx);
	globals::features::grassCollision.BindCullCollisionResources(ctx);
	VanillaBinding::BindGrassLighting(true);

	// Later compute passes inherit b5 and b6.
	ID3D11Buffer* sharedCBs[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	ctx->CSSetConstantBuffers(5, 2, sharedCBs);
	cullSkylightingCB->Update(globals::features::skylighting.BuildBufferData({ params.cameraPos[0], params.cameraPos[1], params.cameraPos[2] }));
	ID3D11Buffer* skylightingCB = cullSkylightingCB->CB();
	ctx->CSSetConstantBuffers(7, 1, &skylightingCB);
	ID3D11Buffer* perFrameCB = *globals::game::perFrame;
	ctx->CSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->CSSetShader(cullCS.get(), nullptr, 0);

	constexpr uint32_t kArgsDwords = kArgsStride / sizeof(uint32_t);
	const uint32_t argumentCount = (uint32_t)visibleBuckets.size() * kDrawGroupCount * kArgsDwords;
	cullArguments.assign(argumentCount, 0);

	for (const GrassBucket* bucket : visibleBuckets) {
		auto* arguments = cullArguments.data() + bucket->cullSlot * kDrawGroupCount * kArgsDwords;
		const uint32_t fullIndexCount = 3u * bucket->drawResources.key.triCount;

		arguments[0] = fullIndexCount;
		arguments[kTierCount * kArgsDwords] = fullIndexCount;

		for (uint32_t tier = 1; tier < kTierCount; ++tier) {
			if (const auto* lod = bucket->lodMeshes[tier - 1]) {
				arguments[tier * kArgsDwords] = lod->indexCount;
				arguments[(tier + kTierCount) * kArgsDwords] = lod->indexCount;
			}
		}
	}

	const D3D11_BOX argumentBox{ 0, 0, 0, argumentCount * (UINT)sizeof(uint32_t), 1, 1 };
	ctx->UpdateSubresource(bucketStore.arguments->resource.get(), 0, &argumentBox, cullArguments.data(), 0, 0);

	ID3D11ShaderResourceView* sharedSRVs[2] = { useHiZ ? globals::hiZPyramid->GetSRV() : nullptr, sliceTable->srv.get() };
	ctx->CSSetShaderResources(2, 2, sharedSRVs);

	const bool dispatched = DispatchCull(ctx);

	ID3D11UnorderedAccessView* nullUAVs[1 + kTierCount * 2] = {};
	ctx->CSSetUnorderedAccessViews(0, (UINT)std::size(nullUAVs), nullUAVs, nullptr);
	ID3D11ShaderResourceView* nullSRVs[6] = {};
	ctx->CSSetShaderResources(0, (UINT)std::size(nullSRVs), nullSRVs);
	ID3D11Buffer* nullCB = nullptr;
	ctx->CSSetConstantBuffers(3, 1, &nullCB);
	ctx->CSSetConstantBuffers(7, 1, &nullCB);
	// Leave the cloud and terrain shadows at t25 and t60 bound for later compute passes.
	ctx->CSSetShaderResources(50, 5, nullSRVs);
	ctx->CSSetShaderResources(69, 1, nullSRVs);
	ctx->CSSetShaderResources(112, 1, nullSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);
	globals::profiler->EndPass();

	if (!dispatched) {
		DisableOptimizedDraws();
		return;
	}

	// Present can destroy buckets, so do not retain their pointers across frames.
	visibleBuckets.clear();
}

uint32_t GrassOptimizations::DispatchWidth(uint32_t groupCount)
{
	return std::min(groupCount, (uint32_t)D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION);
}

void GrassBucketStore::PrepareBucket(GrassBucket& bucket)
{
	const uint32_t lodState = (meshLibrary.GetLODGeneration() << 4) | (frameParams.enableMeshLOD ? 1u : 0u) | (frameParams.enableMidLOD ? 2u : 0u) |
	                          (frameParams.enableFarLOD ? 4u : 0u) | (frameParams.generateLODs ? 8u : 0u);

	if (bucket.preparedLODState != lodState) {
		bucket.preparedLODState = lodState;
		bucket.lodMeshes = {};

		const auto& draw = bucket.drawResources.key.draw;
		const auto center = DirectX::XMVectorSet(draw.boundCenter[0], draw.boundCenter[1], draw.boundCenter[2], 0.0f);
		bucket.boundExtent = DirectX::XMVectorGetX(DirectX::XMVector3Length(center)) + draw.modelRadius;

		if (frameParams.enableMeshLOD) {
			const auto& mesh = *bucket.drawResources.key.mesh;
			meshLibrary.EnsureLODMeshes(bucket.drawResources, frameParams.generateLODs);
			if (frameParams.enableMidLOD)
				bucket.lodMeshes[0] = meshLibrary.GetLODMesh(mesh, GrassMeshLibrary::LODTier::kMiddle, frameParams.generateLODs);
			if (frameParams.enableFarLOD)
				bucket.lodMeshes[1] = meshLibrary.GetLODMesh(mesh, GrassMeshLibrary::LODTier::kFar, frameParams.generateLODs);
			for (const auto* lod : bucket.lodMeshes) {
				if (lod)
					bucket.boundExtent = std::max(bucket.boundExtent, lod->boundExtent);
			}
		}
	}

	bucket.boundsPadding = bucket.boundExtent * bucket.maxScale + 128.0f;
}

void GrassBucketStore::ResolveTierTextures(GrassBucket& bucket, ID3D11DeviceContext* ctx)
{
	const auto& source = bucket.drawResources;
	const auto* sourcePBR = source.key.draw.pbrMaterial ? static_cast<const BSLightingShaderMaterialPBR*>(source.material.get()) : nullptr;

	for (uint32_t tier = 0; tier < kTierCount; ++tier) {
		auto& textures = bucket.tierTextures[tier];
		textures.diffuse = source.diffuseTexture.get();
		textures.pbrMaterial = sourcePBR;

		const auto* lod = tier ? bucket.lodMeshes[tier - 1] : nullptr;
		if (const auto* material = lod ? lod->material : nullptr) {
			auto* diffuse = material->diffuseTexture.get();
			if (diffuse && diffuse != textures.diffuse && diffuse->rendererTexture && diffuse->rendererTexture->resourceView) {
				textures.diffuse = diffuse;
				textures.pbrMaterial = sourcePBR ? TruePBR::GetGrassLODMaterial(material, source.key.material.constants.flags) : nullptr;
			}
		}

		auto* view = REX::W32::AsReal(textures.diffuse->rendererTexture->resourceView);
		if (textures.resolvedView != view || !view) {
			textures.complexSRV = sourcePBR ? nullptr : meshLibrary.GetTextureClassification(textures.diffuse, ctx);
			textures.resolvedView = sourcePBR || textures.complexSRV ? view : nullptr;
		}
	}
}

void GrassBucketStore::MergeSlicesIntoRuns(GrassBucket& bucket)
{
	// Shape origins can span several cells, so cluster slices by their bounds.
	const auto cellOf = [](const SliceBounds& bounds) {
		constexpr float kCellSize = 4096.0f;
		const auto cellX = (int32_t)std::floor((bounds.lo[0] + bounds.hi[0]) * 0.5f / kCellSize);
		const auto cellY = (int32_t)std::floor((bounds.lo[1] + bounds.hi[1]) * 0.5f / kCellSize);
		return ((uint64_t)(uint32_t)cellX << 32) | (uint32_t)cellY;
	};

	// Reuse existing groups when rebuilding runs after removals.
	const bool rebuild = !bucket.clustersValid;
	const uint32_t reusedSlices = rebuild ? bucket.clusteredSlices : 0;
	std::vector<CullGroup> previousGroups;
	std::vector<GrassGroupBounds> previousBounds;

	if (rebuild) {
		previousGroups.swap(bucket.cullGroups);
		previousBounds.swap(bucket.cullGroupBounds);
		bucket.cullGroups.reserve(previousGroups.size());
		bucket.cullGroupBounds.reserve(previousBounds.size());
		bucket.sliceRunBatches.clear();
		bucket.sliceRunCount = 0;
		bucket.runLiveGroups.clear();
		bucket.sliceBlockBatches.clear();
		bucket.sliceBlocksUseful = false;
		bucket.clusteredSlices = 0;
		bucket.residentGroups = 0;
		bucket.deadGroups = 0;
		bucket.dirtyGroupRanges.clear();
		bucket.coarseBounds = SliceBounds::Empty();
		bucket.coarseDirty = false;
	}

	const uint32_t uploadedSliceCount = bucket.uploadedSlices;
	for (uint32_t sliceIndex = bucket.clusteredSlices; sliceIndex < uploadedSliceCount; ++sliceIndex) {
		auto& slice = *bucket.slices[sliceIndex];
		const auto& bounds = slice.bounds;
		bucket.coarseBounds.Include(bounds);

		// A run's slices share a cell, but their source records need not be contiguous.
		// Empty runs must stay closed because newer groups may follow them.
		const auto cell = cellOf(bounds);
		const bool sameCellAsPrevious = bucket.sliceRunCount && cell == bucket.lastRunCell && bucket.runLiveGroups.back();
		bucket.lastRunCell = cell;

		if (!sameCellAsPrevious) {
			if (bucket.sliceRunCount % 4 == 0)
				bucket.sliceRunBatches.emplace_back();
			++bucket.sliceRunCount;
			bucket.runLiveGroups.push_back(0);
		}

		auto& runBatch = bucket.sliceRunBatches.back();
		const uint32_t runLane = (bucket.sliceRunCount - 1) % 4;

		const uint32_t blockIndex = (bucket.sliceRunCount - 1) / GrassBucket::kRunsPerCullBlock;
		const uint32_t blockLane = blockIndex % 4;

		const bool startsBlock = !sameCellAsPrevious && (bucket.sliceRunCount - 1) % GrassBucket::kRunsPerCullBlock == 0;
		if (startsBlock && blockLane == 0)
			bucket.sliceBlockBatches.emplace_back();

		auto& block = bucket.sliceBlockBatches.back();
		block.IncludeBounds(blockLane, bounds, startsBlock);
		runBatch.IncludeBounds(runLane, bounds, !sameCellAsPrevious);

		if (startsBlock)
			block.firstGroup[blockLane] = (uint32_t)bucket.cullGroups.size();
		if (!sameCellAsPrevious)
			runBatch.firstGroup[runLane] = (uint32_t)bucket.cullGroups.size();

		// A group's instances must share the slice origin used by the shader.
		const uint32_t groupCount = (slice.count + kCullGroupSize - 1) / kCullGroupSize;
		const uint32_t firstGroup = (uint32_t)bucket.cullGroups.size();

		if (sliceIndex < reusedSlices) {
			bucket.cullGroups.insert(bucket.cullGroups.end(), previousGroups.begin() + slice.firstCullGroup, previousGroups.begin() + slice.firstCullGroup + groupCount);
			bucket.cullGroupBounds.insert(bucket.cullGroupBounds.end(), previousBounds.begin() + slice.firstCullGroup, previousBounds.begin() + slice.firstCullGroup + groupCount);
		} else {
			for (uint32_t firstInstance = 0; firstInstance < slice.count; firstInstance += kCullGroupSize) {
				bucket.cullGroups.push_back({ { slice.origin.x, slice.origin.y, slice.origin.z }, slice.fadeStart,
					slice.bufferOffset + firstInstance, std::min(kCullGroupSize, slice.count - firstInstance) });
				bucket.cullGroupBounds.push_back(slice.groupBounds[firstInstance / kCullGroupSize]);
			}
		}

		slice.firstCullGroup = firstGroup;
		runBatch.groupCount[runLane] += groupCount;
		block.groupCount[blockLane] += groupCount;
		bucket.runLiveGroups.back() += groupCount;
	}

	// Skip block culling when scattered runs make parent bounds ineffective.
	bucket.sliceBlocksUseful = false;
	if (bucket.sliceRunCount >= GrassBucket::kRunsPerCullBlock * 2) {
		float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
		float totalBlockArea = 0.0f;
		const uint32_t blockCount = (bucket.sliceRunCount + GrassBucket::kRunsPerCullBlock - 1) / GrassBucket::kRunsPerCullBlock;
		const float padding = 2.0f * bucket.boundsPadding;

		for (uint32_t blockIndex = 0; blockIndex < blockCount; ++blockIndex) {
			const auto& block = bucket.sliceBlockBatches[blockIndex / 4];
			const uint32_t blockLane = blockIndex % 4;
			minX = std::min(minX, block.loX[blockLane]);
			minY = std::min(minY, block.loY[blockLane]);
			maxX = std::max(maxX, block.hiX[blockLane]);
			maxY = std::max(maxY, block.hiY[blockLane]);
			totalBlockArea += (block.hiX[blockLane] - block.loX[blockLane] + padding) * (block.hiY[blockLane] - block.loY[blockLane] + padding);
		}

		bucket.sliceBlocksUseful = totalBlockArea < (maxX - minX + padding) * (maxY - minY + padding) * (0.5f * blockCount);
	}

	bucket.clusteredSlices = uploadedSliceCount;
	bucket.clustersValid = true;
	bucket.rebuildPending = bucket.rebuildPending && !rebuild;
}

void GrassBucketStore::RetireRunGroups(GrassBucket& bucket, uint32_t firstGroup, uint32_t groupCount)
{
	if (!bucket.sliceRunCount)
		return;

	// The runs are ordered by first group, and each slice belongs to one run.
	const auto runFirstGroup = [&](uint32_t run) { return bucket.sliceRunBatches[run / 4].firstGroup[run % 4]; };
	uint32_t run = 0;
	for (uint32_t end = bucket.sliceRunCount; end - run > 1;) {
		const uint32_t middle = (run + end) / 2;
		(runFirstGroup(middle) <= firstGroup ? run : end) = middle;
	}

	auto& live = bucket.runLiveGroups[run];
	live -= std::min(live, groupCount);
	if (live)
		return;

	// Inverted bounds exclude empty runs when recomputing the coarse box.
	auto& batch = bucket.sliceRunBatches[run / 4];
	const uint32_t lane = run % 4;
	batch.loX[lane] = batch.loY[lane] = batch.loZ[lane] = FLT_MAX;
	batch.hiX[lane] = batch.hiY[lane] = batch.hiZ[lane] = -FLT_MAX;
	batch.groupCount[lane] = 0;
	bucket.coarseDirty = true;
}

void GrassBucketStore::RecomputeCoarseBounds(GrassBucket& bucket)
{
	bucket.coarseBounds = SliceBounds::Empty();
	auto& coarse = bucket.coarseBounds;

	for (uint32_t run = 0; run < bucket.sliceRunCount; ++run) {
		const auto& batch = bucket.sliceRunBatches[run / 4];
		const uint32_t lane = run % 4;

		coarse.lo[0] = std::min(coarse.lo[0], batch.loX[lane]);
		coarse.lo[1] = std::min(coarse.lo[1], batch.loY[lane]);
		coarse.lo[2] = std::min(coarse.lo[2], batch.loZ[lane]);
		coarse.hi[0] = std::max(coarse.hi[0], batch.hiX[lane]);
		coarse.hi[1] = std::max(coarse.hi[1], batch.hiY[lane]);
		coarse.hi[2] = std::max(coarse.hi[2], batch.hiZ[lane]);
	}

	bucket.coarseDirty = false;
}
