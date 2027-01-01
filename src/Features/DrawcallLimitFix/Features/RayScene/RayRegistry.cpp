#include "Features/DrawcallLimitFix/Features/RayScene/RayRegistry.h"

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "SceneRenderer/Extensions/PayloadProducts.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "ShaderCache.h"
#include "Utils/Zones.h"

#include <ORGModuleServices/Buffers/RangeAllocator.h>
#include <Resources/RangePool.h>

#include <algorithm>
#include <optional>
#include <span>

namespace DCLF::Features::RayScene
{
	namespace RegistryState
	{
		/** @brief a_slot's partitions of the same vertex buffer share the positions. */
		Skin SkinOf(const SceneTables& a_tables, std::uint32_t a_slot)
		{
			Skin skin{ .slot = a_slot, .sways = Sways(a_tables, a_slot), .lowers = IsLodLand(a_tables, a_slot) };
			if (BlendsBones(a_tables, a_slot)) {
				skin.boneOffset = a_tables.boneOffset[a_slot];
				skin.boneRows = a_tables.boneRows[a_slot];
			}
			if (const std::uint32_t row = a_tables.streamRow[a_slot]; row != kNoStreamRow) {
				skin.streamFirst = a_tables.streamRows[row].first;
				skin.streamCount = a_tables.streamRows[row].count;
			}
			ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) {
				const auto& drawn = a_tables.geometries[a_geometry];
				if (drawn.indexCount < 3)
					return;
				const auto& import = a_tables.geometryImports[a_geometry];
				std::shared_ptr<const org::Range> range = GpuResources::RangeOf(import.vertexOwner);
				auto at = std::ranges::find(skin.vertices, range, &SkinVertices::range);
				if (at == skin.vertices.end()) {
					skin.vertices.push_back({ drawn.vertexRef, drawn.vertexDesc, drawn.vertexStride, VerticesOf(drawn), 0, range });
					at = skin.vertices.end() - 1;
				}
				at->count = std::max(at->count, VerticesOf(drawn));
				skin.parts.push_back({ static_cast<std::uint32_t>(at - skin.vertices.begin()), drawn.firstIndex, drawn.indexCount,
					drawn.indexRef + std::uint64_t(drawn.firstIndex) * 2, GpuResources::RangeOf(import.indexOwner) });
				skin.indexCount += drawn.indexCount;
			});
			for (auto& vertices : skin.vertices) {
				vertices.first = skin.vertexCount;
				skin.vertexCount += vertices.count;
			}
			return skin;
		}

		/** @brief a_geometry: any of the shape's geometry slots, which all name the same buffers. */
		MeshRow MeshRowOf(const GeometryBuffers& a_geometry, const Geometry& a_held)
		{
			if (a_held.deformed)
				return { .layout = kMeshDeformed, .ranges = a_held.rangeTable };
			MeshRow row{ .vertices = a_geometry.vertexRef, .indices = a_geometry.indexRef };
			if (!a_held.rangeTable)
				row.indices.byteOffset += a_held.key.firstIndex * 2;
			row.ranges = a_held.rangeTable;
			row.layout = VertexLayoutOf(a_geometry.vertexDesc, a_geometry.vertexStride);
			return row;
		}

		std::uint32_t MaterialOf(const SceneTables& a_tables, std::uint32_t a_slot)
		{
			using Technique = SIE::ShaderCache::LightingShaderTechniques;
			const auto& object = a_tables.objects[a_slot];
			const std::uint32_t mapHidden = (object.flags & kObjectMapHidden) ? kMaterialMapHidden : 0u;
			if (object.flags & kObjectNoBindings)
				return mapHidden;
			const auto& pipeline = a_tables.pipelines[object.pipelineIndex];
			// A blended surface without a threshold is hit wherever it is not invisible.
			const std::uint32_t threshold = SeeThrough(a_tables, a_slot) && !(object.flags & kObjectAlphaTest) ? 1u : (object.flags >> kObjectAlphaThresholdShift) & 0xFFu;
			std::uint32_t material = (object.materialIndex & kMaterialSlotMask) | mapHidden | (threshold << kMaterialThresholdShift);
			if ((pipeline.rasterFlags & kRasterEffect) && (pipeline.vertexDescriptor & Effects::EffectFlag::Vc))
				material |= kMaterialVertexAlpha;
			// As Lighting.hlsl's TestedAlpha: the vertices of the object LOD have no opacity, and a tree's say how far the wind moves them.
			const auto technique = static_cast<Technique>((pipeline.vertexDescriptor >> 24) & 0x3F);
			const bool lighting = !(pipeline.rasterFlags & (kRasterEffect | kRasterParticleShader));
			if (lighting && (pipeline.vertexDescriptor & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::VC)) && technique != Technique::LODObjects &&
				technique != Technique::LODObjectHD && technique != Technique::TreeAnim)
				material |= kMaterialVertexAlpha;
			return material;
		}

		/** @brief The places in RayScene::Ranges or RayScene::Parts, a run of them per geometry. */
		struct RangeTable
		{
			std::uint32_t size;
			org::buffers::FreeRuns free{};
			std::uint32_t top = 0;
		};

		/** @brief Only the snapshot builder touches it, one build at a time. */
		struct Registry
		{
			std::uint64_t world = 0;  // the world it was started in
			LogCursor changes, geometryChanges;
			std::vector<SlotRow> rows;  // Scene::rows
			std::vector<std::shared_ptr<const Geometry>> geometries{ kFirstGeometry };
			std::vector<MeshRow> meshes{ kFirstGeometry };  // by geometry index, like the next
			std::vector<std::shared_ptr<const Skin>> skins{ kFirstGeometry };
			std::vector<std::uint32_t> users = std::vector<std::uint32_t>(kFirstGeometry);
			std::vector<std::uint32_t> freeIndices;
			ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> indexOf;
			RangeTable rangeTable{ kMaxRanges }, partTable{ kMaxParts };
			ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> standIns;  // by object slot: a geometry's index, which counts it as a user
			std::vector<IndexRange> ranges;                                       // KeyOf's, reused
			bool changed = false;                                                 // since the last scene

			/** @brief None when there is no number or no place for its ranges. a_own: one that no other object shares. */
			std::optional<std::uint32_t> Acquire(const SceneTables& a_tables, std::uint32_t a_slot, bool a_own = false)
			{
				const auto key = a_own ? OwnKeyOf(a_tables, a_slot, ranges) : KeyOf(a_tables, a_slot, ranges);
				if (const auto at = indexOf.find(key); at != indexOf.end()) {
					++users[at->second];
					return at->second;
				}
				if (freeIndices.empty() && geometries.size() >= kMaxGeometries)
					return std::nullopt;
				auto geometry = std::make_shared<Geometry>();
				geometry->deformed = key.owner != 0;
				if (geometry->deformed || ranges.size() > 1) {
					auto& table = geometry->deformed ? partTable : rangeTable;
					if (ranges.size() > kMaxGeometryRanges)
						return std::nullopt;
					const std::uint32_t place = org::buffers::AllocateRange(table.free, table.top, static_cast<std::uint32_t>(ranges.size()), table.size);
					if (place == org::buffers::kNoRange)
						return std::nullopt;
					geometry->rangeTable = place + 1;
				}
				std::uint32_t index;
				if (freeIndices.empty()) {
					index = static_cast<std::uint32_t>(geometries.size());
					geometries.emplace_back();
					meshes.emplace_back();
					skins.emplace_back();
					users.push_back(0);
				} else {
					index = freeIndices.back();
					freeIndices.pop_back();
				}
				const auto& import = a_tables.geometryImports[a_tables.objects[a_slot].geometryIndex];
				geometry->key = key;
				geometry->ranges = ranges;
				if (!geometry->deformed)
					geometry->inputs.store(std::make_shared<const GeometryInputs>(GpuResources::RangeOf(import.vertexOwner), GpuResources::RangeOf(import.indexOwner)),
						std::memory_order_relaxed);
				geometries[index] = std::move(geometry);
				indexOf.emplace(key, index);
				users[index] = 1;
				return index;
			}

			void Release(std::uint32_t a_index)
			{
				if (--users[a_index])
					return;
				const auto& geometry = *geometries[a_index];
				if (geometry.rangeTable) {
					auto& table = geometry.deformed ? partTable : rangeTable;
					org::buffers::ReturnRange(table.free, table.top, geometry.rangeTable - 1, static_cast<std::uint32_t>(geometry.ranges.size()));
				}
				indexOf.erase(geometry.key);
				geometries[a_index].reset();
				meshes[a_index] = {};
				skins[a_index].reset();
				freeIndices.push_back(a_index);
			}

			void DropStandIn(std::uint32_t a_slot)
			{
				const auto at = standIns.find(a_slot);
				if (at == standIns.end())
					return;
				const std::uint32_t index = at->second;
				standIns.erase(at);
				Release(index);
				changed = true;
			}

			/** @brief Lets go of a slot's geometry, or keeps it in place of the next one while that has no structure. */
			void Replace(std::uint32_t a_slot, const SlotRow& a_before, const SlotRow& a_now)
			{
				const std::uint32_t before = a_before.geometry & kRowGeometryMask, now = a_now.geometry & kRowGeometryMask;
				const bool otherRanges = before && now && before != now && geometries[before - 1]->key.SameBuffers(geometries[now - 1]->key);
				if (otherRanges) {
					// One that never had a structure leaves the place to the one before it.
					if (geometries[before - 1]->available.load(std::memory_order_acquire)) {
						DropStandIn(a_slot);
						standIns.emplace(a_slot, before - 1);
						return;
					}
				}
				if (before != now && !otherRanges)
					DropStandIn(a_slot);
				if (const auto at = standIns.find(a_slot); at != standIns.end() && at->second + 1 == now)
					DropStandIn(a_slot);
				if (before)
					Release(before - 1);
			}

			/** @brief Lets go of the stand-ins whose successor has a structure. */
			void SweepStandIns()
			{
				std::vector<std::uint32_t> done;
				for (const auto& [slot, geometry] : standIns)
					if (const std::uint32_t held = rows[slot].geometry & kRowGeometryMask; !held || geometries[held - 1]->available.load(std::memory_order_acquire))
						done.push_back(slot);
				for (const std::uint32_t slot : done)
					DropStandIn(slot);
			}

			/** @brief The pool moves the skin's buffers, and its palette block and stream rows move too. */
			void FollowSkin(const SceneTables& a_tables, std::uint32_t a_slot, std::uint32_t a_index)
			{
				auto skin = SkinOf(a_tables, a_slot);
				if (skins[a_index] && *skins[a_index] == skin)
					return;
				skins[a_index] = std::make_shared<const Skin>(std::move(skin));
				changed = true;
			}

			void Evaluate(const SceneTables& a_tables, std::span<const std::uint32_t> a_objectRoots, std::uint32_t a_slot)
			{
				SlotRow row;
				if (IsLive(a_tables, a_slot)) {
					const auto index = Classify(a_tables, a_slot) == Refusal::None ? Acquire(a_tables, a_slot) : std::nullopt;
					if (index) {
						const auto& object = a_tables.objects[a_slot];
						row.geometry = (*index + 1) | static_cast<std::uint32_t>(SurfaceOf(a_tables, a_slot)) << kRowSurfaceShift;
						const auto flag = [&](bool a_on, std::uint32_t a_flag) { row.geometry |= a_on ? a_flag : 0u; };
						if (object.flags & kObjectNoBindings)
							flag(object.flags & kObjectTwoSided, kRowTwoSided);
						else {
							const auto& pipeline = a_tables.pipelines[object.pipelineIndex];
							const bool effect = pipeline.rasterFlags & kRasterEffect;
							flag(pipeline.rasterFlags & kRasterTwoSided, kRowTwoSided);
							flag(effect, kRowEffect);
							flag(SeeThrough(a_tables, a_slot), kRowSeeThrough);
							flag(effect && (pipeline.pixelDescriptor & Effects::EffectFlag::AddBlend), kRowAdds);
						}
						flag(object.flags & kObjectAlphaTest, kRowCutout);
						flag(a_tables.featureBits[a_slot] & kFeatureFading, kRowFading);
						flag(IsObjectLod(a_tables, a_slot), kRowObjectLod);
						flag(IsLodLand(a_tables, a_slot), kRowLodLand);
						flag(Sways(a_tables, a_slot), kRowSways);
						row.material = MaterialOf(a_tables, a_slot);
						row.fadeRoot = a_slot < a_objectRoots.size() ? a_objectRoots[a_slot] : ~0u;
						if ((object.flags & kObjectFadeTest) && a_tables.hasFadeNode[a_slot])
							row.fadeDistance = a_tables.fadeDistance[a_slot];
						const auto& buffers = a_tables.geometries[object.geometryIndex];
						const auto place = [&](std::uint32_t a_index) {
							const auto mesh = MeshRowOf(buffers, *geometries[a_index]);
							changed |= std::exchange(meshes[a_index], mesh) != mesh;
						};
						place(*index);
						if (geometries[*index]->deformed)
							FollowSkin(a_tables, a_slot, *index);
						else if (Sways(a_tables, a_slot))
							if (const auto own = Acquire(a_tables, a_slot, true)) {
								row.swaying = *own + 1;
								place(*own);
								FollowSkin(a_tables, a_slot, *own);
							}
						if (const auto at = standIns.find(a_slot); at != standIns.end() && geometries[at->second]->key.SameBuffers(geometries[*index]->key))
							place(at->second);
					}
				}
				Put(a_slot, row);
			}

			void Put(std::uint32_t a_slot, const SlotRow& a_row)
			{
				const SlotRow before = std::exchange(rows[a_slot], a_row);
				Replace(a_slot, before, a_row);
				if (before.swaying)
					Release(before.swaying - 1);
				changed |= before != a_row;
			}

			void Resize(std::size_t a_slots)
			{
				for (std::size_t slot = a_slots; slot < rows.size(); ++slot)
					Put(static_cast<std::uint32_t>(slot), {});
				changed |= rows.size() != a_slots;
				rows.resize(a_slots);
			}

			void Follow(const SceneTables& a_tables, std::uint32_t a_generation)
			{
				// Classify reads neither the room index nor the extras block. The shadow technique it reads changes with the object's flags.
				constexpr std::uint32_t kCauses = kChangeAll & ~(kChangeAncestorValue | kChangeExtras | kChangeShadow);
				const std::size_t slots = a_tables.objects.size();
				const bool every = !changes.Continues(a_tables.changeLog, a_generation) || !geometryChanges.Continues(a_tables.geometryLog, a_generation) || rows.size() > slots;
				Resize(slots);
				const auto* roots = a_tables.families.Find(Api::RootStatesFamily());
				const auto objectRoots = roots ? std::span<const std::uint32_t>(roots->objectRow) : std::span<const std::uint32_t>();
				if (every) {
					for (std::uint32_t slot = 0; slot < slots; ++slot)
						Evaluate(a_tables, objectRoots, slot);
					changes.Restart(a_generation);
					geometryChanges.Restart(a_generation);
				} else {
					for (const auto& change : changes.Unread(a_tables.changeLog))
						if ((change.causes & kCauses) && change.slot < slots)
							Evaluate(a_tables, objectRoots, change.slot);
					// A geometry slot written again under the same objects gives them another key.
					std::vector<std::uint8_t> written;
					for (const std::uint32_t geometry : geometryChanges.Unread(a_tables.geometryLog)) {
						if (geometry >= a_tables.geometries.size())
							continue;
						if (written.empty())
							written.resize(a_tables.geometries.size(), 0);
						written[geometry] = 1;
					}
					if (!written.empty())
						for (std::uint32_t slot = 0; slot < slots; ++slot)
							if (IsLive(a_tables, slot) && DrawsAnyOf(a_tables, slot, written))
								Evaluate(a_tables, objectRoots, slot);
				}
				// The places of a stream's rows are not in the logs.
				for (std::uint32_t index = 0; index < skins.size(); ++index)
					if (skins[index] && skins[index]->streamCount && a_tables.streamRow[skins[index]->slot] != kNoStreamRow)
						FollowSkin(a_tables, skins[index]->slot, index);
				SweepStandIns();
				changes.Advance(a_tables.changeLog);
				geometryChanges.Advance(a_tables.geometryLog);
			}
		};

		std::shared_ptr<const void> Build(const Api::PayloadProductBuild& a_build)
		{
			DCLF_ZONE("CS.DCLF.BuildMain.RayScene");
			auto previous = a_build.previous ? std::static_pointer_cast<const Scene>(*a_build.previous) : nullptr;
			auto registry = previous ? std::static_pointer_cast<Registry>(previous->registry) : nullptr;
			const std::uint64_t world = ::Snapshot::Holders::WorldStamp();
			if (!registry || registry->world != world) {
				registry = std::make_shared<Registry>();
				registry->world = world;
				registry->changed = true;
			}
			registry->Follow(a_build.tables, a_build.tablesGeneration);
			if (!std::exchange(registry->changed, false))
				return previous;
			auto scene = std::make_shared<Scene>();
			scene->rows = registry->rows;
			scene->meshes = registry->meshes;
			scene->geometries = registry->geometries;
			scene->skins = registry->skins;
			scene->geometryCount = static_cast<std::uint32_t>(registry->indexOf.size());
			scene->standIns.reserve(registry->standIns.size());
			for (const auto& [slot, geometry] : registry->standIns)
				scene->standIns.push_back({ slot, geometry });
			scene->registry = std::move(registry);
			return scene;
		}
	}

	std::uint32_t VertexLayoutOf(std::uint64_t a_vertexDesc, std::uint32_t a_stride)
	{
		// BSGraphics::VertexDesc: whether the vertex has attribute n is bit 44 + n, and its offset in words the four bits from 4n + 4.
		const auto offsetOf = [&](std::uint32_t a_attribute) {
			return (a_vertexDesc >> (44 + a_attribute)) & 1 ? static_cast<std::uint32_t>((a_vertexDesc >> (4 * a_attribute + 4)) & 0xF) * 4 : kNoAttribute;
		};
		constexpr std::uint32_t kTexcoord = 1, kNormal = 3, kColour = 5;
		const std::uint32_t normal = offsetOf(kNormal);
		return (a_stride & 0xFF) | (offsetOf(kTexcoord) << 8) | (offsetOf(kColour) << 16) | (normal != kNoAttribute ? normal / 4 << kLayoutNormalShift : 0u);
	}

	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene))
	{
		if (!Wanted())
			return;
		a_context.RegisterPayloadProduct({ .name = "ray-scene", .build = &RegistryState::Build, .install = a_install });
	}
}
