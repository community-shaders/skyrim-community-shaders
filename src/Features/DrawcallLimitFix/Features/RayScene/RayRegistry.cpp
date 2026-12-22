#include "Features/DrawcallLimitFix/Features/RayScene/RayRegistry.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "SceneRenderer/Extensions/PayloadProducts.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Settings/Switches.h"
#include "ShaderCache.h"
#include "Utils/Zones.h"

#include <Resources/RangePool.h>

#include <algorithm>
#include <optional>
#include <span>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace RegistryState
	{
		constexpr std::uint8_t kFreeSlot = 0xFF;

		Api::SwitchId keepRangesSwitch;  // install

		/** @brief a_geometry: any of the shape's geometry slots, which all name the same buffers. */
		MeshRow MeshRowOf(const GeometryBuffers& a_geometry, const Geometry& a_held)
		{
			// BSGraphics::VertexDesc: whether the vertex has attribute n is bit 44 + n, and its offset in words the four bits from 4n + 4.
			const auto offsetOf = [&](std::uint32_t a_attribute) {
				return (a_geometry.vertexDesc >> (44 + a_attribute)) & 1 ? static_cast<std::uint32_t>((a_geometry.vertexDesc >> (4 * a_attribute + 4)) & 0xF) * 4 : kNoAttribute;
			};
			constexpr std::uint32_t kTexcoord = 1, kColour = 5;
			MeshRow row{ .vertices = a_geometry.vertexRef, .indices = a_geometry.indexRef };
			if (!a_held.rangeTable)
				row.indices.byteOffset += a_held.key.firstIndex * 2;
			row.ranges = a_held.rangeTable;
			row.layout = (a_geometry.vertexStride & 0xFF) | (offsetOf(kTexcoord) << 8) | (offsetOf(kColour) << 16);
			return row;
		}

		/** @brief What the instances need of a_slot's material: its slot, and how the surface's alpha is tested. */
		std::uint32_t MaterialOf(const SceneTables& a_tables, std::uint32_t a_slot)
		{
			using Technique = SIE::ShaderCache::LightingShaderTechniques;
			const auto& object = a_tables.objects[a_slot];
			const auto& pipeline = a_tables.pipelines[object.pipelineIndex];
			std::uint32_t material = (object.materialIndex & kMaterialSlotMask) | (((object.flags >> kObjectAlphaThresholdShift) & 0xFFu) << kMaterialThresholdShift);
			// As Lighting.hlsl's TestedAlpha: the object LOD's colour is no opacity.
			const auto technique = static_cast<Technique>((pipeline.vertexDescriptor >> 24) & 0x3F);
			const bool lighting = !(pipeline.rasterFlags & (kRasterEffect | kRasterParticleShader));
			if (lighting && (pipeline.vertexDescriptor & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::VC)) && technique != Technique::LODObjects &&
				technique != Technique::LODObjectHD)
				material |= kMaterialVertexAlpha;
			return material;
		}

		/** @brief Places in RayScene::Ranges. */
		class RangeTable
		{
		public:
			std::optional<std::uint32_t> Take(std::uint32_t a_count)
			{
				const auto at = std::find_if(free.begin(), free.end(), [&](const IndexRange& a_run) { return a_run.count >= a_count; });
				if (at == free.end())
					return std::nullopt;
				const std::uint32_t first = at->first;
				at->first += a_count;
				at->count -= a_count;
				if (!at->count)
					free.erase(at);
				return first;
			}

			void Give(std::uint32_t a_first, std::uint32_t a_count)
			{
				auto at = std::lower_bound(free.begin(), free.end(), a_first, [](const IndexRange& a_run, std::uint32_t a_place) { return a_run.first < a_place; });
				at = free.insert(at, { a_first, a_count });
				if (const auto next = at + 1; next != free.end() && at->first + at->count == next->first) {
					at->count += next->count;
					free.erase(next);
				}
				if (at != free.begin())
					if (const auto before = at - 1; before->first + before->count == at->first) {
						before->count += at->count;
						free.erase(at);
					}
			}

		private:
			std::vector<IndexRange> free{ { 0, kMaxRanges } };  // in order, none beside another
		};

		/** @brief The builder's state. Only the snapshot builder touches it, one build at a time. */
		struct Registry
		{
			std::uint64_t world = 0;  // the world it was started in
			LogCursor changes, geometryChanges;
			std::vector<SlotRow> rows;           // Scene::rows
			std::vector<std::uint8_t> verdicts;  // by object slot, or kFreeSlot
			std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> counts{};
			std::vector<std::shared_ptr<const Geometry>> geometries;
			std::vector<MeshRow> meshes;  // by geometry index, like the next
			std::vector<std::uint32_t> users;
			std::vector<std::uint32_t> freeIndices;
			ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> indexOf;
			RangeTable rangeTable;
			ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> standIns;  // by object slot: a geometry's index, which counts it as a user
			std::uint32_t rangeChanges = 0;
			std::vector<IndexRange> ranges;  // KeyOf's, reused
			bool changed = false;            // since the last scene

			/** @brief The index of a_slot's geometry, with a_slot as a user. None when there is no number or no place for its ranges. */
			std::optional<std::uint32_t> Acquire(const SceneTables& a_tables, std::uint32_t a_slot)
			{
				const auto key = KeyOf(a_tables, a_slot, ranges);
				if (SwitchEnabled(keepRangesSwitch))
					if (const std::uint32_t held = rows[a_slot].geometry & kRowGeometryMask; held && geometries[held - 1]->key.SameBuffers(key)) {
						rangeChanges += geometries[held - 1]->key != key ? 1 : 0;
						++users[held - 1];
						return held - 1;
					}
				if (const auto at = indexOf.find(key); at != indexOf.end()) {
					++users[at->second];
					return at->second;
				}
				if (freeIndices.empty() && geometries.size() >= kMaxGeometries)
					return std::nullopt;
				auto geometry = std::make_shared<Geometry>();
				if (ranges.size() > 1) {
					const auto place = ranges.size() <= kMaxGeometryRanges ? rangeTable.Take(static_cast<std::uint32_t>(ranges.size())) : std::nullopt;
					if (!place)
						return std::nullopt;
					geometry->rangeTable = *place + 1;
				}
				std::uint32_t index;
				if (freeIndices.empty()) {
					index = static_cast<std::uint32_t>(geometries.size());
					geometries.emplace_back();
					meshes.emplace_back();
					users.push_back(0);
				} else {
					index = freeIndices.back();
					freeIndices.pop_back();
				}
				const auto& import = a_tables.geometryImports[a_tables.objects[a_slot].geometryIndex];
				geometry->key = key;
				geometry->ranges = ranges;
				geometry->objectLod = IsObjectLod(a_tables, a_slot);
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
				if (geometry.rangeTable)
					rangeTable.Give(geometry.rangeTable - 1, static_cast<std::uint32_t>(geometry.ranges.size()));
				indexOf.erase(geometry.key);
				geometries[a_index].reset();
				meshes[a_index] = {};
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
					++rangeChanges;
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

			void SetVerdict(std::uint32_t a_slot, std::uint8_t a_verdict)
			{
				auto& held = verdicts[a_slot];
				if (held == a_verdict)
					return;
				if (held != kFreeSlot)
					--counts[held];
				if (a_verdict != kFreeSlot)
					++counts[a_verdict];
				held = a_verdict;
				changed = true;
			}

			void Evaluate(const SceneTables& a_tables, std::span<const std::uint32_t> a_objectRoots, std::uint32_t a_slot)
			{
				SlotRow row;
				std::uint8_t verdict = kFreeSlot;
				if (IsLive(a_tables, a_slot)) {
					auto refusal = Classify(a_tables, a_slot);
					const auto index = refusal == Refusal::None ? Acquire(a_tables, a_slot) : std::nullopt;
					if (refusal == Refusal::None && !index)
						refusal = Refusal::TooManyGeometries;
					verdict = static_cast<std::uint8_t>(refusal);
					if (index) {
						const auto& object = a_tables.objects[a_slot];
						row.geometry = *index + 1;
						if (a_tables.pipelines[object.pipelineIndex].rasterFlags & kRasterTwoSided)
							row.geometry |= kRowTwoSided;
						if (object.flags & kObjectAlphaTest)
							row.geometry |= kRowCutout;
						row.material = MaterialOf(a_tables, a_slot);
						if (a_tables.featureBits[a_slot] & kFeatureFading)
							row.geometry |= kRowFading;
						if (IsObjectLod(a_tables, a_slot))
							row.geometry |= kRowObjectLod;
						row.fadeRoot = a_slot < a_objectRoots.size() ? a_objectRoots[a_slot] : ~0u;
						if ((object.flags & kObjectFadeTest) && a_tables.hasFadeNode[a_slot])
							row.fadeDistance = a_tables.fadeDistance[a_slot];
						const auto& buffers = a_tables.geometries[object.geometryIndex];
						const auto place = [&](std::uint32_t a_index) {
							const auto mesh = MeshRowOf(buffers, *geometries[a_index]);
							changed |= std::exchange(meshes[a_index], mesh) != mesh;
						};
						place(*index);
						// The pool moves a stand-in's buffers with the object's: they are the same.
						if (const auto at = standIns.find(a_slot); at != standIns.end() && geometries[at->second]->key.SameBuffers(geometries[*index]->key))
							place(at->second);
					}
				}
				SetVerdict(a_slot, verdict);
				const SlotRow before = std::exchange(rows[a_slot], row);
				Replace(a_slot, before, row);
				changed |= before != row;
			}

			void Resize(std::size_t a_slots)
			{
				for (std::size_t slot = a_slots; slot < rows.size(); ++slot) {
					SetVerdict(static_cast<std::uint32_t>(slot), kFreeSlot);
					Replace(static_cast<std::uint32_t>(slot), std::exchange(rows[slot], {}), {});
				}
				changed |= rows.size() != a_slots;
				rows.resize(a_slots);
				verdicts.resize(a_slots, kFreeSlot);
			}

			/** @brief Evaluates every slot whose tables changed since the last build. */
			void Follow(const SceneTables& a_tables, std::uint32_t a_generation)
			{
				// The room index, the extras block and the shadow keys are not in Classify's rules.
				constexpr std::uint32_t kCauses = kChangeAll & ~(kChangeAncestorValue | kChangeExtras | kChangeShadow);
				const std::size_t slots = a_tables.objects.size();
				const bool every = !changes.Continues(a_tables.changeLog, a_generation) || !geometryChanges.Continues(a_tables.geometryLog, a_generation) || rows.size() > slots;
				Resize(slots);
				const auto* roots = a_tables.families.Find(Extensions::RootStatesFamily());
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
			// The geometries of an ended world have given their inputs away.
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
			scene->verdicts = registry->counts;
			scene->geometryCount = static_cast<std::uint32_t>(registry->indexOf.size());
			scene->standIns.reserve(registry->standIns.size());
			for (const auto& [slot, geometry] : registry->standIns)
				scene->standIns.push_back({ slot, geometry });
			scene->rangeChanges = registry->rangeChanges;
			scene->registry = std::move(registry);
			return scene;
		}
	}

	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene))
	{
		RegistryState::keepRangesSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_KEEP_RANGES", .kind = Api::SwitchKind::Test, .description = "1: the ray scene keeps the parts of an object LOD shape it had first, so its walk check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_SKIP_FADES" });
		if (!Wanted())
			return;
		a_context.RegisterPayloadProduct({ .name = "ray-scene", .build = &RegistryState::Build, .install = a_install });
	}
}
