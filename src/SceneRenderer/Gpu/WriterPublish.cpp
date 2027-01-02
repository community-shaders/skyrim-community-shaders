#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Observe/PoseEvents.h"

#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/SkinPalettes.h"
#include "SceneRenderer/EngineAccess/Walkers.h"

#include "Compat/Compat.h"

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/HiddenSweep.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Gpu/TexcoordWrites.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

#include "RenderGraph/FrameAnchors.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Snapshot/Retire.h"
#include "Utils/Switches.h"
#include "Utils/WhileHeld.h"

#include <swf/swf.h>

#include <intrin.h>

namespace SceneRenderer::WriterPublish
{
	namespace
	{
		constexpr std::size_t kShards = 64;

		// Move key -> the movers it names. The chain writes it, the writers read it.
		std::shared_mutex indexLock;
		ankerl::unordered_dense::map<const void*, std::vector<Target>> index;
		// What index holds of a geometry under all keys. It leaves the families only when nothing is left.
		struct Keyed
		{
			std::uint32_t targets = 0;
			std::uint64_t serial = 0;  // Target::serial
		};
		ankerl::unordered_dense::map<const RE::BSGeometry*, Keyed> keyedTargets;
		std::uint64_t indexSerials = 0;     // under indexLock
		std::uint64_t indexGeneration = 1;  // steps at every Clear, under indexLock

		const RE::TESObjectREFR* OwnerOf(const RE::NiAVObject* a_object)
		{
			for (const RE::NiAVObject* at = a_object; at; at = at->parent)
				if (const auto* owner = at->GetUserData())
					return owner;
			return nullptr;
		}

		namespace Actors
		{
			TransformFn g_transform = nullptr;
			std::atomic<BodiesFn> g_bodies{ nullptr };
			std::atomic<SurfaceFn> g_surface{ nullptr };
			std::atomic<std::uint64_t> g_seq{ 0 };
			std::atomic<std::uint64_t> g_clearedAt{ 0 };  // records up to this number name geometries that left
			constexpr std::uint32_t kRowsPerBone = 3;     // float4 palette rows a bone

			// Since the last take. The lane's are sealed at the sync point, the main thread's taken at every take. removed: geometries FrameValues
			// stopped drawing, with the publish order then.
			struct Pending
			{
				std::mutex lock;
				std::vector<std::shared_ptr<const ActorRecord>> lane, main;
				std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
				bool cleared = false;
			};
			Pending g_pending;

			// The last take's. Main thread.
			std::shared_ptr<const ActorTable> g_table;
			// Actors whose merged record lists a geometry that a removal took out of the table's index, with the removal's order: their next newer
			// record is indexed whatever it lists. Main thread.
			ankerl::unordered_dense::map<const void*, std::uint64_t> g_unindexed;

			std::mutex dirtyLock;
			ankerl::unordered_dense::set<RE::FormID> dirty;

			// Each actor's newest record, sealed or not, until a seal drops the actor from the table.
			struct ActorShard
			{
				std::mutex lock;
				ankerl::unordered_dense::map<const void*, std::shared_ptr<const ActorRecord>> actors;
			};
			std::array<ActorShard, kShards> newestActors;
			ActorShard& NewestOf(const void* a_actor) { return newestActors[(reinterpret_cast<std::uintptr_t>(a_actor) >> 8) % kShards]; }

			std::shared_ptr<const ActorRecord> Newest(const void* a_actor)
			{
				auto& shard = NewestOf(a_actor);
				std::scoped_lock guard(shard.lock);
				const auto it = shard.actors.find(a_actor);
				return it != shard.actors.end() ? it->second : nullptr;
			}

			// Inside one of the actor family's own writers, whose root updates publish at the writer's end.
			thread_local std::uint32_t t_inWriter = 0;
			/** @brief Runs the engine's writer inside t_inWriter. A plugin may catch a fault of the engine's above it. */
			template <class Write>
			void InWriter(Write&& a_write)
			{
				++t_inWriter;
				Util::RunToEnd(a_write, [](bool) { --t_inWriter; });
			}

			void MarkDirty(RE::FormID a_form)
			{
				const std::scoped_lock guard(dirtyLock);
				dirty.insert(a_form);
			}

			// HDT-SMP writes its physics bones' world transforms from Main::Update's temp effects call (AE +0x8E6), after the actor's world pass
			// published it and with no SWF report. The capture publishes those actors again (PublishPhysicsActors).

			/** @brief Asked first in game, after every plugin loaded. */
			bool SmpLoaded()
			{
				static const bool loaded = Compat::IsLoaded(Compat::Mod::HdtSmp);
				return loaded;
			}

			/** @brief The next seal drops a_geometry unless a record newer than a_seq names it. */
			void Removed(const RE::BSGeometry* a_geometry, std::uint64_t a_seq)
			{
				std::scoped_lock guard(g_pending.lock);
				g_pending.removed.emplace_back(a_geometry, a_seq);
			}

			/** @brief The index was cleared when a_seq was the newest number. A publish that sampled before finds it under both locks and stores nothing. */
			void Cleared(std::uint64_t a_seq)
			{
				g_clearedAt.store(a_seq, std::memory_order_release);
				{
					std::scoped_lock guard(g_pending.lock);
					g_pending.lane.clear();
					g_pending.main.clear();
					g_pending.removed.clear();
					g_pending.cleared = true;
				}
				for (auto& shard : newestActors) {
					std::scoped_lock guard(shard.lock);
					shard.actors.clear();
				}
			}

			void Vitals(const RE::TESObjectREFR& a_reference, ActorVitals& a_out)
			{
				a_out.position = a_reference.GetPosition();
				auto* actor = const_cast<RE::TESObjectREFR&>(a_reference).As<RE::Actor>();
				if (!actor)
					return;
				auto* values = actor->AsActorValueOwner();
				a_out.stamina = values->GetActorValue(RE::ActorValue::kStamina);
				a_out.staminaPermanent = values->GetPermanentActorValue(RE::ActorValue::kStamina);
				a_out.staminaTemporary = actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, RE::ActorValue::kStamina);
				a_out.dead = actor->IsDead();
				a_out.inWater = actor->IsInWater();
				if (a_out.inWater)
					a_out.waterHeight = actor->GetWaterHeight();
			}

#pragma float_control(precise, on, push)
#pragma STDC FP_CONTRACT OFF
			/**
			 * @brief a_world * a_skinToBone summed as the engine's NiTransform multiply (AE 20324) does, stored as UpdateSkinInstance (AE 77461) stores
			 * it: rotation times scale, translation in w. Precise, so the bits match.
			 */
			void BoneRows(const RE::NiTransform& a_world, const RE::NiTransform& a_skinToBone, std::array<float, 4>* a_out)
			{
				const auto& a = a_world.rotate.entry;
				const auto& b = a_skinToBone.rotate.entry;
				const float scale = a_skinToBone.scale * a_world.scale;
				const float tb[3]{ a_skinToBone.translate.x, a_skinToBone.translate.y, a_skinToBone.translate.z };
				const float ta[3]{ a_world.translate.x, a_world.translate.y, a_world.translate.z };
				for (int r = 0; r < 3; ++r) {
					float m[3];
					for (int c = 0; c < 3; ++c)
						m[c] = (a[r][0] * b[0][c] + a[r][1] * b[1][c]) + a[r][2] * b[2][c];
					const float t = ((a[r][0] * tb[0] + a[r][1] * tb[1]) + a[r][2] * tb[2]) * a_world.scale + ta[r];
					a_out[r] = { m[0] * scale, m[1] * scale, m[2] * scale, t };
				}
			}
#pragma float_control(pop)

			/** @brief The rows it added: 0 without a skin, or with an unbound bone (a_unbound), whose zero rows would draw vertices at the origin. */
			std::uint32_t AppendPalette(const RE::BSGeometry& a_geometry, std::vector<std::array<float, 4>>& a_out, bool& a_unbound)
			{
				auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
				const auto* data = skin ? skin->skinData.get() : nullptr;
				if (!data || !skin->boneWorldTransforms || !data->GetBoneCount())  // lifetime-ok: the caller, a write hook, checked SkinBonesReadable
					return 0;
				const std::uint32_t bones = data->GetBoneCount();
				for (std::uint32_t i = 0; i < bones; ++i) {
					if (!skin->boneWorldTransforms[i]) {  // lifetime-ok: as above
						a_unbound = true;
						return 0;
					}
				}
				const auto at = a_out.size();
				a_out.resize(at + std::size_t(bones) * kRowsPerBone);
				for (std::uint32_t i = 0; i < bones; ++i)
					BoneRows(*skin->boneWorldTransforms[i], data->GetBoneDataSkinToBone(i), &a_out[at + std::size_t(i) * kRowsPerBone]);  // lifetime-ok: as above
				SkinPalettes::EnsureMade(a_geometry, *skin);
				return bones * kRowsPerBone;
			}

			/** @brief a_read: the rows this publish read already, or none. */
			void Palette(const RE::BSGeometry& a_geometry, std::span<const std::array<float, 4>> a_read, ActorRecord& a_record, ActorGeometry& a_out, const ActorGeometry* a_before)
			{
				const auto at = static_cast<std::uint32_t>(a_record.palette.size());
				const auto& skin = *a_geometry.GetGeometryRuntimeData().skinInstance;
				// A skin replaced since that read has its own bones.
				if (skin.skinData && !a_read.empty() && a_read.size() == std::size_t(skin.skinData->GetBoneCount()) * kRowsPerBone) {
					a_record.palette.insert(a_record.palette.end(), a_read.begin(), a_read.end());
					a_out.paletteRows = static_cast<std::uint32_t>(a_read.size());
				} else
					a_out.paletteRows = AppendPalette(a_geometry, a_record.palette, a_out.bonesStale);
				if (!a_out.paletteRows)
					return;
				a_out.paletteAt = at;
				a_out.skinPartition = skin.skinPartition.get();
				a_out.pivots = PivotsOf(*skin.skinData, a_before ? a_before->pivots : nullptr);
			}

			// The mount the player's body runs on the main thread, which steps with the player.
			std::atomic<const void*> g_mainMount{ nullptr };

			Simulation::Publication::Clock ClockOf(const RE::TESObjectREFR* a_actor, ActorSource a_source)
			{
				using Clock = Simulation::Publication::Clock;
				if (a_source == ActorSource::Player3D || a_actor == RE::PlayerCharacter::GetSingleton())
					return Clock::Main;
				if (a_source == ActorSource::ActorJob) {
					// Only the player's body runs a ridden mount's job on the main thread.
					if (FrameAnchors::IsMainThread()) {
						g_mainMount.store(a_actor, std::memory_order_relaxed);
						return Clock::Main;
					}
					const void* mount = a_actor;
					g_mainMount.compare_exchange_strong(mount, nullptr, std::memory_order_relaxed);
					return Clock::Lane;
				}
				return a_actor == g_mainMount.load(std::memory_order_relaxed) ? Clock::Main : Clock::Lane;
			}

			/**
			 * @brief Captures a_target again when its skin differs from the previous record's, else the plan's. RaceMenu's overlays take the body's skin
			 * instance by a plain store after the body attaches (skee's InstallOverlay), and its morphs store a new partition
			 * (NIOVTaskUpdateSkinPartition). This publish on the actor's writer thread is where those stores are seen for a moving actor.
			 */
			void SkinReplaced(const RE::BSGeometry& a_target, ActorGeometry& a_now, const ActorGeometry* a_before, const void* a_plannedPartition,
				std::uint32_t a_plannedRows, const void* a_otherPartition, std::uint32_t a_otherRows)
			{
				// A mover and a written item of one geometry can carry plans of two captures.
				const bool planned = (a_now.skinPartition == a_plannedPartition && a_now.paletteRows == a_plannedRows) ||
				                     (a_otherPartition && a_now.skinPartition == a_otherPartition && a_now.paletteRows == a_otherRows);
				a_now.skinUnplanned = planned ? 0 : a_before ? a_before->skinUnplanned + 1 :
				                                               1;
				const void* knownPartition = a_before ? a_before->skinPartition : a_plannedPartition;
				const std::uint32_t knownRows = a_before ? a_before->paletteRows : a_plannedRows;
				if (a_now.skinPartition == knownPartition && a_now.paletteRows == knownRows)
					return;
				using G = SceneCapture::GeometryRecord;
				Scene::PushGeometryUpdate(&a_target, G::kSkin | G::kRenderer);
			}

			/**
			 * @brief Captures a_target's hair or skin tint material again when its colour changed since the previous record. RaceMenu (its overrides,
			 * the race menu's sliders) stores it straight into the material, with no report. The first record always asks.
			 */
			void TintWritten(const RE::BSGeometry& a_target, ActorGeometry& a_now, const ActorGeometry* a_before)
			{
				static const std::uintptr_t hair = RE::VTABLE_BSLightingShaderMaterialHairTint[0].address();
				static const std::uintptr_t skin = RE::VTABLE_BSLightingShaderMaterialFacegenTint[0].address();
				const auto* property = a_target.GetGeometryRuntimeData().shaderProperty.get();
				const auto* material = property ? property->material : nullptr;
				const auto vtable = material ? *reinterpret_cast<const std::uintptr_t*>(material) : 0;
				if (!vtable || (vtable != hair && vtable != skin))
					return;
				constexpr std::size_t kTint = 0xa0;  // both classes' tintColor
				a_now.tintMaterial = material;
				std::memcpy(a_now.tint.data(), reinterpret_cast<const std::byte*>(material) + kTint, sizeof(a_now.tint));
				if (!a_before || a_before->tintMaterial != a_now.tintMaterial || a_before->tint != a_now.tint)
					MaterialWrites::NoteWritten(material);
			}

			bool SameGeometries(const ActorRecord& a_a, const ActorRecord& a_b)
			{
				return std::ranges::equal(a_a.geometries, a_b.geometries, std::equal_to{}, &ActorGeometry::geometry, &ActorGeometry::geometry);
			}

			/**
			 * @brief Main thread: a_record holds a lane actor's pose of a step that is not sealed. A take before the seal would show it at the time of the
			 * step before, so it waits, unless the actor's drawn geometries changed: those have no earlier values to show.
			 *
			 * An overlapped lane pass always has a step unsealed, but its world pass starts after the capture, so HDT-SMP's bones correct the sealed
			 * step's pose and are shown now. A main-only pass runs beside that world pass, which may have written an actor and not published it
			 * yet, so there every record waits.
			 */
			bool OfUnsealedStep(const ActorRecord& a_record)
			{
				if (a_record.clock != Simulation::Publication::Clock::Lane || !Simulation::Lane::StepUnsealed())
					return false;
				if (!Simulation::Lane::MainOnlyPass() && a_record.laneStep <= Simulation::Publication::SealedStep())
					return false;
				const auto* shown = g_table ? g_table->Record(a_record.actor) : nullptr;
				return shown && SameGeometries(*shown, a_record);
			}

			/** @brief On the thread that just wrote a_actor: a record of every geometry FrameValues draws of it, sampled now. */
			void Publish(const RE::TESObjectREFR* a_actor, ActorSource a_source)
			{
				if (!a_actor || !g_transform)
					return;
				auto record = std::make_shared<ActorRecord>();
				record->actor = a_actor;
				record->formID = a_actor->GetFormID();
				record->source = a_source;
				record->clock = ClockOf(a_actor, a_source);
				// A surface nothing changed in is shared with the last record.
				auto previous = Newest(a_actor);
				if (previous && previous->formID != record->formID)
					previous.reset();
				const bool reread = FrameAnchors::IsMainThread() && (a_source == ActorSource::Republish || a_source == ActorSource::Foreign);
				record->laneStep = !reread ? Simulation::Publication::SealedStep() + 1 : previous ? previous->laneStep :
				                                                                                    0;
				const auto surface = g_surface.load(std::memory_order_acquire);
				// Before the values are read, so that of two publishes the later one has seen both writes. Also before the look-up in the index, so that a
				// geometry that leaves the index after it gets an order that isn't older than the record. One that comes back marks the actor dirty.
				record->seq = g_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
				// The scene family's nodes and placements under the actor. The record takes the placements, which are its geometries' too.
				static thread_local ScenePublish::PlacesRead t_read;
				t_read.Clear();
				ScenePublish::PublishBounds(a_actor, &t_read);
				{
					const std::shared_lock guard(indexLock);
					if (!index.contains(a_actor))
						return;
				}
				// These call into the engine, so they stay outside the lock.
				Vitals(*a_actor, record->vitals);
				if (const auto bodies = g_bodies.load(std::memory_order_acquire); bodies)
					if (auto* actor = const_cast<RE::TESObjectREFR*>(a_actor)->As<RE::Actor>())
						bodies(*actor, record->bodies);
				{
					// Held while sampling: the movers keep their geometries alive until they leave the index. Held until the record is in the list, too: a
					// geometry's removal comes after the lock, so the seal that applies it has every record from before it.
					const std::shared_lock guard(indexLock);
					const auto it = index.find(a_actor);
					if (it == index.end() || it->second.empty())
						return;
					// A geometry several sources keyed is sampled once, with rows if any source needs them. A source without a plan of the skin (a skin
					// material slot) gives way to one with a plan, and a second differing plan is kept beside the first.
					struct Sampled
					{
						const RE::BSGeometry* geometry;
						bool rows;
						const void* skinPartition;
						std::uint32_t boneRows;
						const void* otherPartition = nullptr;
						std::uint32_t otherRows = 0;
					};
					thread_local std::vector<Sampled> t_targets;
					t_targets.clear();
					for (const auto& target : it->second)
						if (target.geometry)
							t_targets.push_back({ target.geometry, target.rows, target.skinPartition, target.boneRows });
					std::ranges::sort(t_targets, {}, &Sampled::geometry);
					std::size_t unique = 0;
					for (std::size_t i = 0; i < t_targets.size(); ++i) {
						if (unique && t_targets[unique - 1].geometry == t_targets[i].geometry) {
							auto& merged = t_targets[unique - 1];
							const auto& next = t_targets[i];
							merged.rows = merged.rows || next.rows;
							if (!next.skinPartition || (next.skinPartition == merged.skinPartition && next.boneRows == merged.boneRows))
								continue;
							if (!merged.skinPartition) {
								merged.skinPartition = next.skinPartition;
								merged.boneRows = next.boneRows;
							} else {
								merged.otherPartition = next.skinPartition;
								merged.otherRows = next.boneRows;
							}
						} else
							t_targets[unique++] = t_targets[i];
					}
					t_targets.resize(unique);
					record->geometries.reserve(unique);
					for (const auto& [target, rows, plannedPartition, plannedRows, otherPartition, otherRows] : t_targets) {
						auto& geometry = record->geometries.emplace_back();
						geometry.geometry = target;
						geometry.rows = rows;
						const auto* before = previous ? previous->Find(target) : nullptr;
						if (rows) {
							std::span<const std::array<float, 4>> palette;
							// The lane's tree may not have the geometry yet.
							if (const auto read = t_read.places.find(target); read != t_read.places.end()) {
								const auto& place = read->second;
								std::ranges::copy(place.transform, geometry.transform);
								geometry.turn = place.turn;
								geometry.drawnIsWorld = place.drawnIsWorld;
								palette = std::span(t_read.palettes).subspan(place.paletteAt, place.paletteRows);
							} else {
								BindlessPlacement row;
								geometry.turn = g_transform(*target, row, geometry.drawnIsWorld);
								std::memcpy(geometry.transform, &row, sizeof(geometry.transform));
							}
							const bool skinned = target->GetGeometryRuntimeData().skinInstance != nullptr;
							// A geometry kept from the actor's earlier 3D names bones in that 3D's freed skeleton.
							geometry.bonesStale = skinned && !Engine::Lifetime::SkinBonesReadable(*target, *a_actor);
							if (!geometry.bonesStale) {
								// An unbound bone marks it stale too: its skin is read again by the next publish.
								if (skinned)
									Palette(*target, palette, *record, geometry, before);
								if (!geometry.bonesStale)
									SkinReplaced(*target, geometry, before, plannedPartition, plannedRows, otherPartition, otherRows);
							}
						}
						TintWritten(*target, geometry, before);
						if (surface) {
							static const std::shared_ptr<const void> none;
							geometry.surface = surface(*const_cast<RE::BSGeometry*>(target), before ? before->surface : none);
						}
					}
					// While the index lock keeps the geometries alive.
					if (::DCLF::Diagnostics::Armed<::DCLF::Diagnostics::ActorPoseSampled>())
						::DCLF::Diagnostics::Notify(::DCLF::Diagnostics::ActorPoseSampled{ *a_actor, *record });
					std::shared_ptr<const ActorRecord> published = std::move(record);
					const bool main = FrameAnchors::IsMainThread() && !OfUnsealedStep(*published);
					{
						auto& shard = NewestOf(a_actor);
						std::scoped_lock shardGuard(shard.lock);
						if (published->seq <= g_clearedAt.load(std::memory_order_acquire))
							return;
						auto& slot = shard.actors[a_actor];
						if (!slot || slot->seq < published->seq)
							slot = published;
					}
					{
						const std::scoped_lock pendingGuard(g_pending.lock);
						if (published->seq <= g_clearedAt.load(std::memory_order_acquire))
							return;
						(main ? g_pending.main : g_pending.lane).push_back(std::move(published));
					}
				}
			}

			/** @brief The newer of a_actor's records in a_sealed and a_main, or null. */
			const ActorRecord* NewestIn(const ActorTable::Actors& a_sealed, const ActorTable::Actors& a_main, const void* a_actor)
			{
				const ActorRecord* best = nullptr;
				for (const auto* map : { &a_sealed, &a_main })
					if (const auto it = map->find(a_actor); it != map->end() && (!best || best->seq < it->second->seq))
						best = it->second.get();
				return best;
			}

			/** @brief On the main thread. Between seals it copies only the small main map. A seal folds in everything and applies removals. */
			std::shared_ptr<const void> Take(bool a_seal, std::uint64_t)
			{
				std::vector<std::shared_ptr<const ActorRecord>> merge;
				std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
				bool cleared = false;
				{
					std::scoped_lock guard(g_pending.lock);
					if (a_seal) {
						merge.swap(g_pending.lane);
						removed.swap(g_pending.removed);
					}
					merge.insert(merge.end(), std::make_move_iterator(g_pending.main.begin()), std::make_move_iterator(g_pending.main.end()));
					g_pending.main.clear();
					cleared = std::exchange(g_pending.cleared, false);
				}
				if (!g_table || cleared) {
					auto empty = std::make_shared<ActorTable>();
					empty->actors = std::make_shared<const ActorTable::Actors>();
					empty->main = std::make_shared<const ActorTable::Actors>();
					empty->geometries = std::make_shared<const ActorTable::Geometries>();
					g_table = std::move(empty);
					g_unindexed.clear();
				}
				if (merge.empty() && removed.empty() && !(a_seal && !g_table->main->empty()))
					return g_table;
				const auto old = g_table;
				std::shared_ptr<ActorTable::Actors> sealed, main;
				if (a_seal) {
					sealed = std::make_shared<ActorTable::Actors>(*old->actors);
					for (const auto& [actor, record] : *old->main)
						if (auto& slot = (*sealed)[actor]; !slot || slot->seq < record->seq)
							slot = record;
					main = std::make_shared<ActorTable::Actors>();
				} else
					main = std::make_shared<ActorTable::Actors>(*old->main);
				auto& target = a_seal ? *sealed : *main;
				std::shared_ptr<ActorTable::Geometries> geometries;
				const auto editGeometries = [&]() -> ActorTable::Geometries& {
					if (!geometries)
						geometries = std::make_shared<ActorTable::Geometries>(*old->geometries);
					return *geometries;
				};
				for (auto& record : merge) {
					const auto* before = NewestIn(sealed ? *sealed : *old->actors, *main, record->actor);
					if (before && before->seq > record->seq)
						continue;
					// A removal left the record that lists the geometry, so equal lists say nothing.
					bool unindexed = false;
					if (const auto it = g_unindexed.find(record->actor); it != g_unindexed.end() && record->seq > it->second) {
						g_unindexed.erase(it);
						unindexed = true;
					}
					if (!before || unindexed || !SameGeometries(*before, *record)) {
						auto& geometryIndex = editGeometries();
						if (before)
							for (const auto& geometry : before->geometries)
								if (const auto it = geometryIndex.find(geometry.geometry); it != geometryIndex.end() && it->second == record->actor)
									geometryIndex.erase(it);
						for (const auto& geometry : record->geometries)
							geometryIndex[geometry.geometry] = record->actor;
					}
					target[record->actor] = std::move(record);
				}
				// A geometry FrameValues no longer draws leaves the index, unless a record published after its removal names it again. An actor goes once
				// none of its geometries is drawn.
				for (const auto& [geometry, seq] : removed) {
					const auto& current = geometries ? *geometries : *old->geometries;
					const auto it = current.find(geometry);
					if (it == current.end())
						continue;
					const void* owner = it->second;
					const auto actor = sealed->find(owner);
					if (actor != sealed->end() && actor->second->seq > seq)
						continue;
					auto& geometryIndex = editGeometries();
					geometryIndex.erase(geometry);
					if (actor != sealed->end() && std::ranges::none_of(actor->second->geometries, [&](const ActorGeometry& a_geometry) {
							const auto at = geometryIndex.find(a_geometry.geometry);
							return at != geometryIndex.end() && at->second == owner;
						})) {
						sealed->erase(actor);
						g_unindexed.erase(owner);
						auto& shard = NewestOf(owner);
						std::scoped_lock guard(shard.lock);
						if (const auto kept = shard.actors.find(owner); kept != shard.actors.end() && kept->second->seq <= seq)
							shard.actors.erase(kept);
					} else if (actor != sealed->end()) {
						auto& order = g_unindexed[owner];
						order = (std::max)(order, seq);
					}
				}
				auto table = std::make_shared<ActorTable>();
				table->actors = sealed ? std::shared_ptr<const ActorTable::Actors>(std::move(sealed)) : old->actors;
				table->main = std::move(main);
				table->geometries = geometries ? std::shared_ptr<const ActorTable::Geometries>(std::move(geometries)) : old->geometries;
				g_table = std::move(table);
				return g_table;
			}

			/** @brief At the sync point: new actors, and those other writers updated, publish on the main thread. */
			void BeforeSeal()
			{
				ankerl::unordered_dense::set<RE::FormID> marked;
				{
					std::scoped_lock guard(dirtyLock);
					marked.swap(dirty);
				}
				for (const auto form : marked)
					if (const auto* actor = RE::TESForm::LookupByID<RE::Actor>(form); actor && actor->Is3DLoaded())
						Publish(actor, ActorSource::Republish);
			}

			/**
			 * @brief Whether a bone of a_actor's published skins moved since a_record. The index lock keeps a_targets alive. Each skin instance is
			 * compared once: RaceMenu's overlays share the body's.
			 */
			template <class Targets>
			bool BonesMoved(const ActorRecord& a_record, const RE::Actor& a_actor, const Targets& a_targets)
			{
				thread_local std::vector<const RE::NiSkinInstance*> t_skins;
				t_skins.clear();
				for (const auto& geometry : a_record.geometries) {
					if (!geometry.paletteRows || geometry.bonesStale || std::ranges::find(a_targets, geometry.geometry, &Target::geometry) == a_targets.end())
						continue;
					if (!Engine::Lifetime::SkinBonesReadable(*geometry.geometry, a_actor))
						continue;
					const auto* skin = geometry.geometry->GetGeometryRuntimeData().skinInstance.get();  // lifetime-ok: indexed, its bones checked above
					// A skin replaced since the record is the next publish's to read (SkinReplaced).
					const auto* data = skin->skinData.get();
					if (!data || !skin->boneWorldTransforms || skin->skinPartition.get() != geometry.skinPartition || data->GetBoneCount() * kRowsPerBone != geometry.paletteRows)
						continue;
					if (std::ranges::find(t_skins, skin) != t_skins.end())
						continue;
					t_skins.push_back(skin);
					const auto* published = a_record.palette.data() + geometry.paletteAt;
					for (std::uint32_t i = 0; i < data->GetBoneCount(); ++i) {
						const auto* world = skin->boneWorldTransforms[i];
						if (!world)
							continue;
						std::array<float, 4> rows[kRowsPerBone];
						BoneRows(*world, data->GetBoneDataSkinToBone(i), rows);
						if (std::memcmp(rows, published + std::size_t(i) * kRowsPerBone, sizeof(rows)) != 0)
							return true;
					}
				}
				return false;
			}

			/**
			 * @brief Main thread, at the capture before HDT-SMP's read window closes: the actors whose bones it wrote publish again.
			 *
			 * Only the bones tell which actors those are: the meshes' "HDT Skinned Mesh Physics Object" string is on a root that armor and hair lose
			 * when they attach, and a physics body drives bones the skeleton already has.
			 */
			void PublishPhysicsActors()
			{
				if (!SmpLoaded())
					return;
				thread_local std::vector<RE::Actor*> t_moved;
				t_moved.clear();
				// Not from the index: it has a key for every node and reference that moves something, thousands in a large cell.
				thread_local std::vector<std::shared_ptr<const ActorRecord>> t_records;
				for (auto& shard : newestActors) {
					const std::scoped_lock guard(shard.lock);
					for (const auto& [actor, record] : shard.actors)
						t_records.push_back(record);
				}
				{
					std::shared_lock guard(indexLock);
					for (const auto& record : t_records) {
						const auto it = index.find(record->actor);
						if (it == index.end())
							continue;
						auto* actor = RE::TESForm::LookupByID<RE::Actor>(record->formID);
						if (actor && static_cast<const RE::TESObjectREFR*>(actor) == record->actor && actor->Is3DLoaded() && BonesMoved(*record, *actor, it->second))
							t_moved.push_back(actor);
					}
				}
				t_records.clear();
				for (auto* actor : t_moved)
					Publish(actor, ActorSource::Republish);
				// It moves placed objects too, where a plugin asks it to: banners, curtains.
				ScenePublish::ValueLane::PublishPhysicsSkins();
			}

			// Actors whose body ran inside the tail writer's span on this thread. They publish at its end (Lane::SetAfterWriter), so the main thread's
			// read window does not wait for them.
			thread_local std::vector<RE::NiPointer<RE::TESObjectREFR>> t_afterWriter;

			void PublishAfterWriter()
			{
				for (auto& actor : t_afterWriter)
					Publish(actor.get(), ActorSource::ActorJob);
				t_afterWriter.clear();
			}

			/** @brief The per-actor world pass job's body. a_forced: a ridden mount. */
			struct ActorBody
			{
				static void thunk(std::uint32_t* a_handle, bool a_forced)
				{
					RE::NiPointer<RE::TESObjectREFR> reference;
					if (a_handle)
						RE::LookupReferenceByHandle(*a_handle, reference);
					auto* actor = reference ? reference->As<RE::Actor>() : nullptr;
					// The body skips a mount with a rider unless its rider's body runs it.
					const bool runs = actor && (a_forced || !(actor->IsAMount() && actor->extraList.HasType(RE::ExtraDataType::kInteraction)));
					InWriter([&] { func(a_handle, a_forced); });
					if (!runs)
						return;
					if (Simulation::Lane::InWriter())
						t_afterWriter.push_back(std::move(reference));
					else
						Publish(actor, ActorSource::ActorJob);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Third person, first person and the mount's body. */
			struct PlayerUpdate3D
			{
				static void thunk(RE::PlayerCharacter* a_player)
				{
					InWriter([&] { func(a_player); });
					Publish(a_player, ActorSource::Player3D);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
		}

		namespace Objects
		{
			ObjectRecords g_records;

			thread_local std::vector<ObjectRecords::Sent> t_batch;

			/** @brief The movers a_key names that no actor owns. On the thread that just wrote them. */
			void PublishRecords(const void* a_key)
			{
				if (!a_key || !Actors::g_transform)
					return;
				auto& batch = t_batch;
				batch.clear();
				const bool main = FrameAnchors::IsMainThread();
				const auto clock = main && Simulation::Lane::MainOnlyPass() ? Simulation::Publication::Clock::Main : Simulation::Publication::Clock::Lane;
				{
					// Held while sampling, as in Actors::Publish, and until the records are in the list: a geometry's removal comes after the lock, so the
					// seal that applies it has every record from before it.
					const std::shared_lock guard(indexLock);
					const auto it = index.find(a_key);
					if (it == index.end())
						return;
					const auto seq = g_records.NextPublish();
					for (const auto& target : it->second) {
						if (!target.geometry || target.actorID)
							continue;
						ObjectRecord record;
						record.seq = seq;
						record.clock = clock;
						// Before the row is read: a write that ends before this read is in this record, and a writer still writing publishes after it with a later
						// order. Taken after, a slow read of a row another writer was changing could come out newest.
						record.order = g_records.NextRead(target.geometry);
						BindlessPlacement row;
						record.turn = Actors::g_transform(*target.geometry, row, record.drawnIsWorld);
						std::memcpy(record.transform, &row, sizeof(record.transform));
						g_records.Found(target.geometry, record, target.serial, main, batch);
					}
					g_records.Send(batch, main);
				}
			}

			/** @brief With the bounds of the scene family's watched nodes a_key moves (listed roots, fade and ordered nodes). */
			void PublishKey(const void* a_key)
			{
				ScenePublish::PublishBounds(a_key);
				PublishRecords(a_key);
			}

			/**
			 * @brief A plugin called a node's UpdateDownwardPass itself, which writes every world under it, bones included. No later update of a still
			 * reference would publish them. On the plugin's thread, after the call.
			 */
			void OnDirectUpdate(const void* a_key, std::uint32_t a_keyKind)
			{
				if (a_keyKind == SWF_MOVED_KEY_NODE) {
					// A node inside a model has no reference of its own: all under it answers to the one above.
					const auto* node = static_cast<const RE::NiAVObject*>(a_key);  // lifetime-ok: the plugin's call that just returned was on it
					if (const auto* owner = OwnerOf(node); owner && owner->GetFormType() != RE::FormType::ActorCharacter)
						PublishKey(owner);
					else
						// Under no reference, or a part of an actor, whose own writers publish the rest of it.
						ScenePublish::PublishPlacementsUnder(node);
					return;
				}
				const auto* reference = static_cast<const RE::TESObjectREFR*>(a_key);  // lifetime-ok: its 3D was just updated
				if (reference->GetFormType() != RE::FormType::ActorCharacter)
					PublishKey(reference);
				else if (!Actors::t_inWriter) {
					Actors::MarkDirty(reference->GetFormID());
					Actors::Publish(reference, ActorSource::Foreign);
				}
			}

			void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind)
			{
				switch (a_swfWriter) {
				case SWF_MOVE_ANIMATION_GRAPH_PLACE:
				case SWF_MOVE_GRAPH_ANIMATION:
				case SWF_MOVE_REFERENCE_3D_POSITION:
				// It writes the worlds of a model a plugin attached to the reference, as no later update of a still reference does.
				case SWF_MOVE_ANIMATION_START:
				case SWF_MOVE_PROJECTILE_3D:
					PublishKey(a_key);
					return;
				case SWF_MOVE_SELECTIVE_UPDATE:
					PublishKey(a_key);
					// The Dynamic node's pass just updated each child: a reference's 3D root, or an unowned node.
					if (a_keyKind == SWF_MOVED_KEY_NODE)
						if (auto* node = const_cast<RE::NiAVObject*>(static_cast<const RE::NiAVObject*>(a_key))->AsNode())
							for (const auto& child : Engine::Children(*node))
								if (const auto* object = child.get()) {
									const void* owner = object->GetUserData();
									PublishKey(owner ? owner : object);
								}
					return;
				case SWF_MOVE_DIRECT_UPDATE:
					OnDirectUpdate(a_key, a_keyKind);
					return;
				default:
					return;
				}
			}

			// The nodes Havok wrote while an Animated cell object update ran, published at its end.
			std::mutex havokLock;
			std::uint32_t havokJobs = 0;  // under havokLock, as the list is
			std::vector<const void*> havokKeys;

			void OnHavokNode(const RE::NiAVObject* a_node)
			{
				const auto* owner = OwnerOf(a_node);
				{
					std::scoped_lock guard(havokLock);
					if (havokJobs) {
						havokKeys.push_back(a_node);
						if (owner)
							havokKeys.push_back(owner);
						return;
					}
				}
				PublishKey(a_node);
				if (owner)
					PublishKey(owner);
			}

			/** @brief SWF_HOOK_ANIMATED_CELL_OBJECTS (SE 38143 / AE 39100): Havok-driven nodes and their children. PRE counts the job in, POST publishes. */
			void OnAnimatedCellObjects(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
			{
				if (SceneWriter::IsPre(a_event)) {
					std::scoped_lock guard(havokLock);
					++havokJobs;
					return;
				}
				std::vector<const void*> keys;
				{
					std::scoped_lock guard(havokLock);
					--havokJobs;
					keys.swap(havokKeys);
				}
				std::ranges::sort(keys);
				keys.erase(std::ranges::unique(keys).begin(), keys.end());
				for (const void* key : keys)
					PublishKey(key);
			}

			/**
			 * @brief SWF_HOOK_UPDATE_CELL_NODE, a job Animated cell object update queues: it writes one animated reference's subtree (the windmill's
			 * wheel, snow drifts, skinned fish, banners' bounds) after the cells' world pass. The job lets go of its reference at its end, so PRE
			 * holds one for POST. Whether anything asks for the root is a question for then: its attach may still be on the way.
			 */
			void OnUpdateCellNode(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
			{
				auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0);
				if (SceneWriter::IsPre(a_event)) {
					a_scratch[0] = node ? reinterpret_cast<std::uintptr_t>(new RE::NiPointer<RE::NiAVObject>(node)) : 0;
					return;
				}
				auto* held = reinterpret_cast<RE::NiPointer<RE::NiAVObject>*>(a_scratch[0]);
				if (!held)
					return;
				if (const void* owner = (*held)->GetUserData())
					PublishKey(owner);
				else
					ScenePublish::PublishPlacementsUnder(held->get());
				PublishRecords(held->get());
				Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(*held)));
				delete held;
			}

			void SubscribeWriters()
			{
				// SWF's detour of the job is installed after the lane's, so its POST runs outside the lane's writer span and doesn't hold the read window.
				SceneWriter::FollowCall(SWF_HOOK_ANIMATED_CELL_OBJECTS, &OnAnimatedCellObjects, SWF_PHASE_PRE | SWF_PHASE_POST);
				SceneWriter::FollowCall(SWF_HOOK_UPDATE_CELL_NODE, &OnUpdateCellNode, SWF_PHASE_PRE | SWF_PHASE_POST);
			}

			std::shared_ptr<const void> Take(bool a_seal, std::uint64_t) { return g_records.Take(a_seal); }
		}

		/**
		 * SWF_HOOK_OBJECT_UPDATE's POST (NiAVObject::Update, SE 68900 / AE 70251), on the writer's thread. An actor's root updated outside the
		 * actor's own writers publishes the actor, now and at the sync point, which also sees geometries FrameValues lists later. Any other node
		 * publishes what is under it: the task pool's 3D tasks and a flickering light's update move geometries, bounds and lights. So do a plugin's
		 * own models, which it may update from a hook inside an actor's writer. That writer's end publishes only what is under actors.
		 */
		void OnObjectUpdate(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* object = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0);
			auto* owner = object ? object->GetUserData() : nullptr;
			const bool actor = owner && owner->GetFormType() == RE::FormType::ActorCharacter;
			if (Actors::t_inWriter && actor)
				return;
			if (actor && owner->Get3D() == object) {
				Actors::MarkDirty(owner->GetFormID());
				Actors::Publish(owner, ActorSource::Foreign);
			} else if (owner)
				Objects::PublishKey(owner);
			else if (object) {
				ScenePublish::PublishPlacementsUnder(object);
				OnSubtreeUpdated(object);
				// A plugin's model, which it shows or hides with a store of its own before the update that places it.
				HiddenSweep::Ask(*object);
			}
		}
	}

	std::uint64_t Index(std::span<const void* const> a_keys, const Target& a_target)
	{
		std::uint64_t generation;
		{
			const std::unique_lock guard(indexLock);
			Target target = a_target;
			if (a_target.geometry && !a_keys.empty()) {
				auto [it, added] = keyedTargets.try_emplace(a_target.geometry);
				if (added)
					it->second.serial = ++indexSerials;
				it->second.targets += static_cast<std::uint32_t>(a_keys.size());
				target.serial = it->second.serial;
			}
			for (const void* key : a_keys)
				index[key].push_back(target);
			generation = indexGeneration;
		}
		if (a_target.actorID)
			Actors::MarkDirty(a_target.actorID);
		return generation;
	}

	void Unindex(std::span<const void* const> a_keys, const RE::BSGeometry* a_geometry, bool a_rows)
	{
		bool keyed = false;
		std::uint64_t actorSeq = 0, objectSeq = 0;
		{
			const std::unique_lock guard(indexLock);
			std::uint32_t erased = 0;
			for (const void* key : a_keys)
				if (const auto it = index.find(key); it != index.end()) {
					// Only the leaving source's: a geometry the index holds for several sources (a mover, a written item, a skin slot) keeps the others. The
					// rows flag tells a skin slot's surface-only target from a mover's.
					auto& targets = it->second;
					auto at = std::ranges::find_if(targets, [&](const Target& a_target) { return a_target.geometry == a_geometry && a_target.rows == a_rows; });
					if (at == targets.end())
						at = std::ranges::find(targets, a_geometry, &Target::geometry);
					if (at != targets.end()) {
						targets.erase(at);
						++erased;
					}
					if (targets.empty())
						index.erase(it);
				}
			if (const auto it = keyedTargets.find(a_geometry); it != keyedTargets.end()) {
				it->second.targets -= std::min(it->second.targets, erased);
				keyed = it->second.targets != 0;
				if (!keyed)
					keyedTargets.erase(it);
			}
			// Read after the erase, under the lock. A writer has its order before it lets go of the index's lock, so a record that saw the geometry is
			// not newer than this removal.
			actorSeq = Actors::g_seq.load(std::memory_order_acquire);
			objectSeq = Objects::g_records.LastPublish();
		}
		// Another source still keys the geometry. A removal now would drop it from the actor table's index until the actor publishes again, which
		// an actor at rest does not.
		if (keyed)
			return;
		Actors::Removed(a_geometry, actorSeq);
		Objects::g_records.Remove(a_geometry, objectSeq);
	}

	std::uint64_t IndexGeneration()
	{
		std::shared_lock guard(indexLock);
		return indexGeneration;
	}

	void Clear()
	{
		std::uint64_t actorSeq = 0, objectSeq = 0;
		{
			std::unique_lock guard(indexLock);
			index.clear();
			keyedTargets.clear();
			++indexGeneration;
			// Under the lock, as Unindex reads them.
			actorSeq = Actors::g_seq.load(std::memory_order_acquire);
			objectSeq = Objects::g_records.LastPublish();
		}
		// After the index: a hook that still finds a geometry there may stand on the records that go here.
		Actors::Cleared(actorSeq);
		Objects::g_records.Clear(objectSeq);
	}

	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind)
	{
		if (a_key)
			Objects::OnMoved(a_key, a_swfWriter, a_keyKind);
	}

	void OnReservedMove(const void* a_key)
	{
		if (a_key)
			Objects::PublishKey(a_key);
	}

	void OnSubtreeUpdated(const RE::NiAVObject* a_object)
	{
		const auto* owner = OwnerOf(a_object);
		if (owner && owner->GetFormType() != RE::FormType::ActorCharacter)
			Objects::PublishKey(owner);
	}

	void OnWritten(const RE::NiAVObject& a_object)
	{
		auto* owner = Engine::Lifetime::ReferenceOf(a_object);
		if (!owner)
			ScenePublish::PublishPlacementsUnder(&a_object);
		else if (owner->GetFormType() != RE::FormType::ActorCharacter)
			Objects::PublishKey(owner);
		else if (!Actors::t_inWriter) {
			Actors::MarkDirty(owner->GetFormID());
			Actors::Publish(owner, ActorSource::Foreign);
		}
	}

	void OnHavokNode(const RE::NiAVObject* a_node)
	{
		if (a_node)
			Objects::OnHavokNode(a_node);
	}

	void SetTransformSampler(TransformFn a_sample) { Actors::g_transform = a_sample; }

	const ActorGeometry* ActorRecord::Find(const RE::BSGeometry* a_geometry) const
	{
		const auto it = std::ranges::lower_bound(geometries, a_geometry, std::less{}, &ActorGeometry::geometry);
		return it != geometries.end() && it->geometry == a_geometry ? &*it : nullptr;
	}

	const ActorRecord* ActorTable::Record(const void* a_actor) const
	{
		return WriterPublish::Actors::NewestIn(*actors, *main, a_actor);
	}

	const ActorGeometry* ActorTable::Find(const RE::BSGeometry* a_geometry, const ActorRecord** a_record) const
	{
		const auto owner = geometries->find(a_geometry);
		if (owner == geometries->end())
			return nullptr;
		const auto* record = Record(owner->second);
		if (!record)
			return nullptr;
		if (a_record)
			*a_record = record;
		return record->Find(a_geometry);
	}

	void InstallActors()
	{
		Simulation::Publication::RegisterFamily(ActorTable::kFamily, { .take = &Actors::Take, .beforeSeal = &Actors::BeforeSeal });
		stl::detour_thunk<Actors::ActorBody>(REL::RelocationID(40367, 41381));
		Simulation::Lane::SetAfterWriter(&Actors::PublishAfterWriter);
		Simulation::Publication::SetBeforeCapture(&Actors::PublishPhysicsActors);
		stl::detour_thunk<Actors::PlayerUpdate3D>(REL::RelocationID(39446, 40522));
		if (!Actors::ActorBody::func.address() || !Actors::PlayerUpdate3D::func.address())
			::RenderGraph::Fatal("simulation snapshot", "the actor family's writers could not be detoured");
		logger::info(
			"[SimPub] actors: publishing at the per-actor world pass job (SE 40367 / AE 41381), the player's 3D update (SE 39446 / AE 40522), "
			"the sync point's republish, and with HDT-SMP the capture's republish of the actors whose bones it moved");
	}

	const ActorTable* ReadActors(const Simulation::Publication::Step* a_step)
	{
		return a_step ? a_step->Table<ActorTable>() : nullptr;
	}

	std::shared_ptr<const BonePivots> PivotsOf(const RE::NiSkinData& a_data, const std::shared_ptr<const BonePivots>& a_reuse)
	{
		thread_local BonePivots t_pivots;
		const std::uint32_t bones = a_data.GetBoneCount();
		t_pivots.resize(bones);
		for (std::uint32_t i = 0; i < bones; ++i) {
			// Skin-to-bone is scale * rotate * x + translate, so zero comes from -rotate^T * translate / scale.
			const auto& s = a_data.GetBoneDataSkinToBone(i);
			const auto& r = s.rotate.entry;
			const float inverse = s.scale != 0.0f ? -1.0f / s.scale : 0.0f;
			for (int c = 0; c < 3; ++c)
				t_pivots[i][c] = (r[0][c] * s.translate.x + r[1][c] * s.translate.y + r[2][c] * s.translate.z) * inverse;
		}
		if (a_reuse && *a_reuse == t_pivots)
			return a_reuse;
		return std::make_shared<const BonePivots>(t_pivots);
	}

	bool SamplePaletteRows(const RE::BSGeometry& a_geometry, std::vector<std::array<float, 4>>& a_out)
	{
		a_out.clear();
		bool unbound = false;
		return Actors::AppendPalette(a_geometry, a_out, unbound) != 0;
	}

	void VisitReadableSkins(const RE::TESObjectREFR& a_actor, const std::function<void(std::span<const RE::BSGeometry* const>)>& a_visit)
	{
		thread_local std::vector<const RE::BSGeometry*> t_skins;
		t_skins.clear();
		std::shared_lock guard(indexLock);
		const auto it = index.find(&a_actor);
		if (it == index.end())
			return;
		for (const auto& target : it->second) {
			const auto* geometry = target.geometry;
			if (!geometry || !target.rows || !geometry->GetGeometryRuntimeData().skinInstance || std::ranges::contains(t_skins, geometry))
				continue;
			if (Engine::Lifetime::SkinBonesReadable(*geometry, a_actor))
				t_skins.push_back(geometry);
		}
		a_visit(t_skins);
	}

	void SetBodiesSampler(BodiesFn a_sample) { Actors::g_bodies.store(a_sample, std::memory_order_release); }

	void SetSurfaceSampler(SurfaceFn a_sample) { Actors::g_surface.store(a_sample, std::memory_order_release); }

	void InstallObjects()
	{
		Simulation::Publication::RegisterFamily(ObjectTable::kFamily, { .take = &Objects::Take, .stats = &TexcoordWrites::Stats });
		logger::info(
			"[SimPub] objects: publishing at graph animation, the cells' world pass, reference moves and projectiles (SWF moved events), and at "
			"Animated cell object update's end");
	}

	void SubscribeObjectWriters()
	{
		Objects::SubscribeWriters();
		SceneWriter::FollowCall(SWF_HOOK_OBJECT_UPDATE, &OnObjectUpdate, SWF_PHASE_POST);
	}

	const ObjectTable* ReadObjects(const Simulation::Publication::Step* a_step)
	{
		return a_step ? a_step->Table<ObjectTable>() : nullptr;
	}
}
