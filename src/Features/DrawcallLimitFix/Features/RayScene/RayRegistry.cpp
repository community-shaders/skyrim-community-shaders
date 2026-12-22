#include "Features/DrawcallLimitFix/Features/RayScene/RayRegistry.h"

#include "SceneRenderer/Extensions/PayloadProducts.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Utils/Zones.h"

#include <Resources/RangePool.h>

#include <algorithm>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace RegistryState
	{
		constexpr std::uint8_t kFreeSlot = 0xFF;

		/** @brief The builder's state. Only the snapshot builder touches it, one build at a time. */
		struct Registry
		{
			std::uint64_t world = 0;  // the world it was started in
			LogCursor changes, geometryChanges;
			std::vector<std::uint32_t> rows;     // Scene::rows
			std::vector<std::uint8_t> verdicts;  // by object slot, or kFreeSlot
			std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> counts{};
			std::vector<std::shared_ptr<const Geometry>> geometries;
			std::vector<std::uint32_t> users;  // by geometry index
			std::vector<std::uint32_t> freeIndices;
			ankerl::unordered_dense::map<GeometryKey, std::uint32_t, GeometryKeyHash> indexOf;
			bool changed = false;  // since the last scene

			std::uint32_t Acquire(const SceneTables& a_tables, std::uint32_t a_slot)
			{
				const auto key = KeyOf(a_tables, a_slot);
				const auto [at, added] = indexOf.try_emplace(key, 0u);
				if (added) {
					if (freeIndices.empty()) {
						at->second = static_cast<std::uint32_t>(geometries.size());
						geometries.emplace_back();
						users.push_back(0);
					} else {
						at->second = freeIndices.back();
						freeIndices.pop_back();
					}
					const auto& import = a_tables.geometryImports[a_tables.objects[a_slot].geometryIndex];
					auto geometry = std::make_shared<Geometry>();
					geometry->key = key;
					geometry->inputs.store(std::make_shared<const GeometryInputs>(GpuResources::RangeOf(import.vertexOwner), GpuResources::RangeOf(import.indexOwner)),
						std::memory_order_relaxed);
					geometries[at->second] = std::move(geometry);
				}
				++users[at->second];
				return at->second;
			}

			void Release(std::uint32_t a_row)
			{
				const std::uint32_t held = a_row & kRowGeometryMask;
				if (!held || --users[held - 1])
					return;
				indexOf.erase(geometries[held - 1]->key);
				geometries[held - 1].reset();
				freeIndices.push_back(held - 1);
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

			void Evaluate(const SceneTables& a_tables, std::uint32_t a_slot)
			{
				std::uint32_t row = 0;
				std::uint8_t verdict = kFreeSlot;
				if (IsLive(a_tables, a_slot)) {
					auto refusal = Classify(a_tables, a_slot);
					if (refusal == Refusal::None && freeIndices.empty() && geometries.size() >= kMaxGeometries && !indexOf.contains(KeyOf(a_tables, a_slot)))
						refusal = Refusal::TooManyGeometries;
					verdict = static_cast<std::uint8_t>(refusal);
					if (refusal == Refusal::None) {
						row = Acquire(a_tables, a_slot) + 1;
						if (a_tables.pipelines[a_tables.objects[a_slot].pipelineIndex].rasterFlags & kRasterTwoSided)
							row |= kRowTwoSided;
					}
				}
				SetVerdict(a_slot, verdict);
				const std::uint32_t before = std::exchange(rows[a_slot], row);
				Release(before);
				changed |= before != row;
			}

			void Resize(std::size_t a_slots)
			{
				for (std::size_t slot = a_slots; slot < rows.size(); ++slot) {
					SetVerdict(static_cast<std::uint32_t>(slot), kFreeSlot);
					Release(std::exchange(rows[slot], 0u));
				}
				changed |= rows.size() != a_slots;
				rows.resize(a_slots, 0u);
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
				if (every) {
					for (std::uint32_t slot = 0; slot < slots; ++slot)
						Evaluate(a_tables, slot);
					changes.Restart(a_generation);
					geometryChanges.Restart(a_generation);
				} else {
					for (const auto& change : changes.Unread(a_tables.changeLog))
						if ((change.causes & kCauses) && change.slot < slots)
							Evaluate(a_tables, change.slot);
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
							if (const std::uint32_t geometry = a_tables.objects[slot].geometryIndex; geometry < written.size() && written[geometry])
								Evaluate(a_tables, slot);
				}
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
			scene->geometries = registry->geometries;
			scene->verdicts = registry->counts;
			scene->geometryCount = static_cast<std::uint32_t>(registry->indexOf.size());
			scene->registry = std::move(registry);
			return scene;
		}
	}

	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene))
	{
		a_context.RegisterPayloadProduct({ .name = "ray-scene", .build = &RegistryState::Build, .install = a_install });
	}
}
