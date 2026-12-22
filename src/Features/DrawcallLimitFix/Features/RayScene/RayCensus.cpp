// The census: what the scene would put in the acceleration structures, and what they would take. It reads tables and asks the driver
// for sizes on the CPU. It makes no resource and records nothing.

#include "Features/DrawcallLimitFix/Features/RayScene/RayVerify.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "ShaderCache.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/RangePool.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <string>

namespace DCLF::Features::RayScene
{
	namespace
	{
		std::uint32_t asked = 0, answered = 0;  // render thread

		/** @brief The driver's sizes for a_key's structure, or false when it refuses the geometry. a_slot is any object with the key. */
		bool SizesOf(rhi::Device a_device, const SceneTables& a_tables, std::uint32_t a_slot, const GeometryKey& a_key, rhi::AccelerationStructurePrebuildInfo& a_out)
		{
			const auto& import = a_tables.geometryImports[a_tables.objects[a_slot].geometryIndex];
			const auto vertices = GpuResources::RangeOf(import.vertexOwner), indices = GpuResources::RangeOf(import.indexOwner);
			rhi::RayTracingGeometryDesc geometry{};
			geometry.type = rhi::RayTracingGeometryType::Triangles;
			geometry.flags = rhi::RTGeometry_Opaque;
			auto& triangles = geometry.triangles;
			triangles.vertexBuffer = { vertices->Resource()->GetAPIResource().GetHandle(), vertices->Offset(), std::uint64_t(a_key.vertexCount) * a_key.vertexStride };
			triangles.vertexStride = a_key.vertexStride;
			triangles.vertexFormat = rhi::Format::R32G32B32_Float;
			triangles.vertexCount = a_key.vertexCount;
			triangles.indexBuffer = { indices->Resource()->GetAPIResource().GetHandle(), indices->Offset() + std::uint64_t(a_key.firstIndex) * 2, std::uint64_t(a_key.indexCount) * 2 };
			triangles.indexFormat = rhi::Format::R16_UInt;
			triangles.indexCount = a_key.indexCount;
			rhi::AccelerationStructureBuildInputs inputs{};
			inputs.type = rhi::RayTracingAccelerationStructureType::BottomLevel;
			inputs.flags = static_cast<rhi::RayTracingAccelerationStructureBuildFlags>(rhi::RTASBuild_AllowCompaction | rhi::RTASBuild_PreferFastTrace);
			inputs.geometries = { &geometry, 1 };
			return rhi::IsOk(a_device.GetAccelerationStructurePrebuildInfo(inputs, a_out)) && a_out.resultDataMaxSizeInBytes;
		}

		void Log(rhi::Device a_device, const SceneTables& a_tables)
		{
			using Technique = SIE::ShaderCache::LightingShaderTechniques;
			std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> counts{};
			ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> keys;  // and an object that has it
			ankerl::unordered_dense::set<GeometryKey, GeometryKeyHash> cutouts, lods;        // those a cutout has, and those an object LOD has
			std::uint32_t live = 0, objectLods = 0, includedLods = 0;
			std::uint64_t instanceTriangles = 0;
			for (std::uint32_t slot = 0; slot < a_tables.objects.size(); ++slot) {
				if (!IsLive(a_tables, slot))
					continue;
				++live;
				const auto refusal = Classify(a_tables, slot);
				++counts[static_cast<std::size_t>(refusal)];
				const auto pipeline = a_tables.objects[slot].pipelineIndex;
				const auto technique = pipeline < a_tables.pipelines.size() ? static_cast<Technique>((a_tables.pipelines[pipeline].pixelDescriptor >> 24) & 0x3F) : Technique::None;
				const std::uint32_t objectLod = technique == Technique::LODObjects || technique == Technique::LODObjectHD ? 1u : 0u;
				objectLods += objectLod;
				if (refusal != Refusal::None)
					continue;
				const auto key = KeyOf(a_tables, slot);
				keys.try_emplace(key, slot);
				if (a_tables.objects[slot].flags & kObjectAlphaTest)
					cutouts.insert(key);
				if (objectLod)
					lods.insert(key);
				instanceTriangles += key.indexCount / 3;
				includedLods += objectLod;
			}
			std::uint64_t triangles = 0, result = 0, scratchMax = 0, largest = 0, cutoutTriangles = 0, cutoutResult = 0, lodCutoutResult = 0;
			std::uint32_t refused = 0, floatless = 0;
			for (const auto& [key, slot] : keys) {
				triangles += key.indexCount / 3;
				floatless += key.vertexStride < 12 || key.vertexStride % 4 ? 1u : 0u;
				rhi::AccelerationStructurePrebuildInfo sizes{};
				if (!SizesOf(a_device, a_tables, slot, key, sizes)) {
					++refused;
					continue;
				}
				result += sizes.resultDataMaxSizeInBytes;
				if (cutouts.contains(key)) {
					cutoutTriangles += key.indexCount / 3;
					cutoutResult += sizes.resultDataMaxSizeInBytes;
					lodCutoutResult += lods.contains(key) ? sizes.resultDataMaxSizeInBytes : 0;
				}
				largest = std::max(largest, sizes.resultDataMaxSizeInBytes);
				scratchMax = std::max(scratchMax, sizes.scratchDataSizeInBytes);
			}
			constexpr double kMB = 1024.0 * 1024.0;
			logger::info("[RayScene] census: {} live objects, {} slots, {} included ({} of the {} object LODs)", live, a_tables.objects.size(), counts[0], includedLods, objectLods);
			for (std::size_t i = 1; i < counts.size(); ++i)
				logger::info("[RayScene] census: refused, {}: {}", NameOf(static_cast<Refusal>(i)), counts[i]);
			logger::info("[RayScene] census: {} bottom level structures of {} triangles ({} over the instances); {} refused by the driver, {} with an unusable stride", keys.size(),
				triangles, instanceTriangles, refused, floatless);
			logger::info("[RayScene] census: cutouts have {} of them, of {} triangles and {:.1f} MB before compaction ({:.1f} MB of them object LODs)", cutouts.size(), cutoutTriangles, cutoutResult / kMB, lodCutoutResult / kMB);
			logger::info("[RayScene] census: {:.1f} MB before compaction (largest {:.2f} MB, largest scratch {:.2f} MB), {} the budget of {} MB", result / kMB, largest / kMB,
				scratchMax / kMB, result <= BudgetBytes() ? "within" : "over", BudgetBytes() >> 20);
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Depth || answered == asked)
				return;
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			if (const auto device = org::host::Device(*host); Available(device))
				Log(device, a_commit.tables);
			else
				logger::info("[RayScene] census: none, the ray scene is unavailable");
			answered = asked;
		}
	}

	void RegisterCensus(Api::InstallContext& a_context)
	{
		a_context.RegisterCommitHook({ .name = "ray scene census", .commit = &Commit });
	}

	void AskCensus() { ++asked; }
	bool CensusAnswered() { return answered == asked; }
}
