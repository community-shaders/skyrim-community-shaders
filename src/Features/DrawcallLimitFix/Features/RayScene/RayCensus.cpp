// The census: what the scene would put in the acceleration structures, and what they would take. It reads tables and asks the driver
// for sizes on the CPU. It makes no resource and records nothing.

#include "Features/DrawcallLimitFix/Features/RayScene/RayVerify.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Gpu/GpuResources.h"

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
			std::vector<rhi::RayTracingGeometryDesc> geometries;
			std::vector<IndexRange> ranges;
			(void)KeyOf(a_tables, a_slot, ranges);
			AppendTriangles(geometries, a_key, ranges, { GpuResources::RangeOf(import.vertexOwner), GpuResources::RangeOf(import.indexOwner) });
			return rhi::IsOk(a_device.GetAccelerationStructurePrebuildInfo(BottomInputs({ geometries.data(), static_cast<std::uint32_t>(geometries.size()) }), a_out)) &&
			       a_out.resultDataMaxSizeInBytes;
		}

		void Log(rhi::Device a_device, const SceneTables& a_tables)
		{
			std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> counts{}, lodCounts{};
			ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> keys;  // and an object that has it
			ankerl::unordered_dense::set<GeometryKey, GeometryKeyHash> cutouts, lods;        // those a cutout has, and those an object LOD has
			std::uint32_t live = 0, objectLods = 0, includedLods = 0;
			std::uint64_t instanceTriangles = 0, deformedTriangles = 0, deformedVertices = 0, deformedParts = 0;
			std::uint32_t deformed = 0;
			std::vector<IndexRange> ranges;
			/** @brief What one kind of surface has: rigid meshes, and the structures of deformed objects. */
			struct Share
			{
				std::uint32_t objects = 0, deformed = 0;
				std::uint64_t deformedTriangles = 0;
				ankerl::unordered_dense::set<GeometryKey, GeometryKeyHash> keys;
			};
			std::array<Share, static_cast<std::size_t>(Surface::Count)> shares;
			for (std::uint32_t slot = 0; slot < a_tables.objects.size(); ++slot) {
				if (!IsLive(a_tables, slot))
					continue;
				++live;
				const auto refusal = Classify(a_tables, slot);
				++counts[static_cast<std::size_t>(refusal)];
				const std::uint32_t objectLod = IsObjectLod(a_tables, slot) ? 1u : 0u;
				lodCounts[static_cast<std::size_t>(refusal)] += objectLod;
				objectLods += objectLod;
				if (refusal != Refusal::None)
					continue;
				const auto key = KeyOf(a_tables, slot, ranges);
				auto& share = shares[static_cast<std::size_t>(SurfaceOf(a_tables, slot))];
				++share.objects;
				if (key.owner) {
					++share.deformed;
					share.deformedTriangles += key.indexCount / 3;
					++deformed;
					deformedParts += ranges.size();
					deformedTriangles += key.indexCount / 3;
					deformedVertices += key.vertexCount;
					continue;
				}
				keys.try_emplace(key, slot);
				share.keys.insert(key);
				if (a_tables.objects[slot].flags & kObjectAlphaTest)
					cutouts.insert(key);
				if (objectLod)
					lods.insert(key);
				instanceTriangles += key.indexCount / 3;
				includedLods += objectLod;
			}
			std::uint64_t triangles = 0, result = 0, scratchMax = 0, largest = 0, cutoutTriangles = 0, cutoutResult = 0, lodTriangles = 0, lodResult = 0;
			std::uint32_t refused = 0, floatless = 0;
			std::array<std::uint64_t, static_cast<std::size_t>(Surface::Count)> shareTriangles{}, shareResult{};
			for (const auto& [key, slot] : keys) {
				triangles += key.indexCount / 3;
				floatless += key.vertexStride < 12 || key.vertexStride % 4 ? 1u : 0u;
				rhi::AccelerationStructurePrebuildInfo sizes{};
				if (!SizesOf(a_device, a_tables, slot, key, sizes)) {
					++refused;
					continue;
				}
				result += sizes.resultDataMaxSizeInBytes;
				for (std::size_t i = 0; i < shares.size(); ++i)
					if (shares[i].keys.contains(key)) {
						shareTriangles[i] += key.indexCount / 3;
						shareResult[i] += sizes.resultDataMaxSizeInBytes;
					}
				if (cutouts.contains(key)) {
					cutoutTriangles += key.indexCount / 3;
					cutoutResult += sizes.resultDataMaxSizeInBytes;
				}
				if (lods.contains(key)) {
					lodTriangles += key.indexCount / 3;
					lodResult += sizes.resultDataMaxSizeInBytes;
				}
				largest = std::max(largest, sizes.resultDataMaxSizeInBytes);
				scratchMax = std::max(scratchMax, sizes.scratchDataSizeInBytes);
			}
			constexpr double kMB = 1024.0 * 1024.0;
			logger::info("[RayScene] census: {} live objects, {} slots, {} included ({} of the {} object LODs)", live, a_tables.objects.size(), counts[0], includedLods, objectLods);
			for (std::size_t i = 1; i < counts.size(); ++i)
				logger::info("[RayScene] census: refused, {}: {} ({} object LODs)", NameOf(static_cast<Refusal>(i)), counts[i], lodCounts[i]);
			logger::info("[RayScene] census: {} deformed objects of {} partitions, {} triangles and {} vertices", deformed, deformedParts, deformedTriangles, deformedVertices);
			for (std::size_t i = 0; i < static_cast<std::size_t>(Surface::Grass); ++i)
				logger::info("[RayScene] census: {}: {} objects, {} meshes of {} triangles and {:.1f} MB before compaction, {} deformed objects of {} triangles", NameOf(static_cast<Surface>(i)),
					shares[i].objects, shares[i].keys.size(), shareTriangles[i], shareResult[i] / kMB, shares[i].deformed, shares[i].deformedTriangles);
			logger::info("[RayScene] census: {} bottom level structures of {} triangles ({} over the instances); {} refused by the driver, {} with an unusable stride", keys.size(),
				triangles, instanceTriangles, refused, floatless);
			logger::info("[RayScene] census: cutouts have {} of them, of {} triangles and {:.1f} MB before compaction", cutouts.size(), cutoutTriangles, cutoutResult / kMB);
			logger::info("[RayScene] census: object LODs have {} of them, of {} triangles and {:.1f} MB before compaction", lods.size(), lodTriangles, lodResult / kMB);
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
