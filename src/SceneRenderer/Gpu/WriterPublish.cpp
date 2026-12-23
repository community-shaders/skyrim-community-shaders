// The actor and object families of the simulation publication. See WriterPublish.h.

#include "SceneRenderer/Gpu/WriterPublish.h"
#include "PoseWatch.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Observe/PoseEvents.h"

#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/Walkers.h"

#include "Compat/Compat.h"

#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "RenderGraph/Fatal.h"

#include "RenderGraph/FrameAnchors.h"
#include "Scheduling/EngineJobs.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Publication.h"
#include "Simulation/PublicationTimes.h"
#include "Simulation/Step.h"
#include "StallProbe.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <swf/swf.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <intrin.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace SceneRenderer::WriterPublish
{
	namespace
	{
		namespace Times = Simulation::Publication::Times;

		// Lock shards for the tables many writer threads touch at once.
		constexpr std::size_t kShards = 64;

		// The index: move key -> the movers it names. The chain writes it, the writers read it.
		std::shared_mutex indexLock;
		ankerl::unordered_dense::map<const void*, std::vector<Target>> index;
		// Per geometry, the targets index holds for it under all keys. A geometry leaves the families only when none is left.
		struct Keyed
		{
			std::uint32_t targets = 0;
			std::uint64_t serial = 0;  // Target::serial
		};
		ankerl::unordered_dense::map<const RE::BSGeometry*, Keyed> keyedTargets;
		std::uint64_t indexSerials = 0;     // under indexLock
		std::uint64_t indexGeneration = 1;  // steps at every Clear, under indexLock
		// Unindex calls whose geometry another source (a mover, a written item, a skin slot) still keys: no removal is pushed.
		std::atomic<std::uint64_t> g_unindexKept{ 0 };

		const RE::TESObjectREFR* OwnerOf(const RE::NiAVObject* a_object)
		{
			for (const RE::NiAVObject* at = a_object; at; at = at->parent)
				if (const auto* owner = at->GetUserData())
					return owner;
			return nullptr;
		}

		/** @brief Whether a mover is indexed under a_key. */
		bool Indexed(const void* a_key)
		{
			std::shared_lock guard(indexLock);
			return a_key && index.contains(a_key);
		}

		// ---- the actor family of the simulation publication ----
		namespace Actors
		{
			using Publication = Simulation::Publication::Family;
			constexpr std::size_t kSources = static_cast<std::size_t>(ActorSource::kCount);
			constexpr std::array<const char*, kSources> kSourceNames{ "actor-job", "player-3d", "republish", "foreign" };

			TransformFn g_transform = nullptr;
			std::atomic<BodiesFn> g_bodies{ nullptr };
			std::atomic<SurfaceFn> g_surface{ nullptr };
			std::atomic<std::uint64_t> g_seq{ 0 };
			constexpr std::uint32_t kRowsPerBone = 3;  // float4 palette rows a bone

			// Records published since the last take: the lane's (sealed at the sync point) and the main thread's (taken at every take).
			// Geometries FrameValues stopped drawing, with the publish order at their removal.
			struct Pending
			{
				std::mutex lock;
				std::vector<std::shared_ptr<const ActorRecord>> lane, main;
				std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
				bool cleared = false;
			};
			Pending g_pending;

			// The table the last take made. Main thread.
			std::shared_ptr<const ActorTable> g_table;
			// The actors whose merged record lists a geometry a removal took out of the table's index, with the removal's order. Their
			// next newer record is indexed whatever it lists. Main thread.
			ankerl::unordered_dense::map<const void*, std::uint64_t> g_unindexed;

			// Actors to republish at the sync point, by form id: true when another writer updated the root.
			std::mutex dirtyLock;
			ankerl::unordered_dense::map<RE::FormID, bool> dirty;

			// Each actor's newest record, as published (sealed or not): the surface sampler's previous values.
			// An actor leaves when a seal drops it from the table.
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

			// The readers outside FrameValues: their reads.
			constexpr std::size_t kReaders = static_cast<std::size_t>(ActorReader::kCount);
			constexpr std::size_t kChecks = static_cast<std::size_t>(ReaderCheck::kCount);
			constexpr std::array<const char*, kReaders> kReaderNames{ "grass-bodies", "wetness", "skin-surfaces", "skin-owners" };
			constexpr std::array<const char*, kChecks> kCheckNames{ "no record", "from records" };
			std::array<std::array<std::atomic<std::uint64_t>, kChecks>, kReaders> readerCounts{};

			struct SourceCounts
			{
				std::atomic<std::uint64_t> records{ 0 }, geometries{ 0 }, paletteRows{ 0 }, nullBones{ 0 };
			};
			std::array<SourceCounts, kSources> sourceCounts;
			std::atomic<std::uint64_t> g_dirtyMarks{ 0 }, g_dirtyForeign{ 0 }, g_republished{ 0 }, g_takes{ 0 }, g_merged{ 0 }, g_indexRebuilds{ 0 };
			// Listed actor geometries whose row and palette came from records, and those read live.
			std::atomic<std::uint64_t> g_readRows{ 0 }, g_readPalettes{ 0 }, g_livePalettes{ 0 };

			// Inside one of the actor family's own writers on this thread: their root updates publish at the writer's end.
			thread_local std::uint32_t t_inWriter = 0;

			void MarkDirty(RE::FormID a_form, bool a_foreign)
			{
				if (a_foreign && t_inWriter)
					return;
				g_dirtyMarks.fetch_add(1, std::memory_order_relaxed);
				if (a_foreign)
					g_dirtyForeign.fetch_add(1, std::memory_order_relaxed);
				std::scoped_lock guard(dirtyLock);
				auto [it, added] = dirty.try_emplace(a_form, a_foreign);
				it->second = it->second || a_foreign;
			}

			// HDT-SMP writes its physics bones' world transforms from Main::Update's temp effects call (AE +0x8E6), after the actor's
			// world pass published it and with no SWF report. The capture finds those actors and publishes them again (PublishPhysicsActors).
			std::atomic<std::uint64_t> g_physicsPublished{ 0 };

			/** @brief Whether HDT-SMP is loaded. Asked first in game, after every plugin loaded. */
			bool SmpLoaded()
			{
				static const bool loaded = Compat::IsLoaded(Compat::Mod::HdtSmp);
				return loaded;
			}

			/** @brief a_geometry left the index at record order a_seq: the next seal drops it unless a newer record names it. */
			void Removed(const RE::BSGeometry* a_geometry, std::uint64_t a_seq)
			{
				std::scoped_lock guard(g_pending.lock);
				g_pending.removed.emplace_back(a_geometry, a_seq);
			}

			void Cleared()
			{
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

			/** @brief The values Advanced Skin's wetness reads. On the writer's thread, after the write. */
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
			* @brief One bone's palette rows: a_world * a_skinToBone summed as the engine's NiTransform multiply (AE 0x1402ff370) does, then
			* stored as UpdateSkinInstance (AE 0x140e4ff90) stores them: rotation times scale, translation in w. Precise, so the bits match.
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

			/**
			* @brief a_geometry's palette from its bones' world transforms now, into a_record. False without a skin. A skin with an unbound
			* bone publishes no palette: zero rows would draw its vertices at the origin. It is marked bonesStale and the null bone counted.
			*/
			bool Palette(const RE::BSGeometry& a_geometry, ActorRecord& a_record, ActorGeometry& a_out, const ActorGeometry* a_before, SourceCounts& a_counts)
			{
				const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
				const auto* data = skin ? skin->skinData.get() : nullptr;
				if (!data || !skin->boneWorldTransforms || !data->GetBoneCount())  // lifetime-ok: Publish checked SkinBonesReadable on the writer's thread
					return false;
				const std::uint32_t bones = data->GetBoneCount();
				for (std::uint32_t i = 0; i < bones; ++i) {
					if (!skin->boneWorldTransforms[i]) {  // lifetime-ok: as above
						a_counts.nullBones.fetch_add(1, std::memory_order_relaxed);
						a_out.bonesStale = true;
						return false;
					}
				}
				a_out.skinPartition = skin->skinPartition.get();
				a_out.paletteAt = static_cast<std::uint32_t>(a_record.palette.size());
				a_out.paletteRows = bones * kRowsPerBone;
				a_record.palette.resize(a_record.palette.size() + a_out.paletteRows, std::array<float, 4>{});
				auto* rows = a_record.palette.data() + a_out.paletteAt;
				for (std::uint32_t i = 0; i < bones; ++i)
					BoneRows(*skin->boneWorldTransforms[i], data->GetBoneDataSkinToBone(i), rows + std::size_t(i) * kRowsPerBone);  // lifetime-ok: as above
				a_out.pivots = PivotsOf(*data, a_before ? a_before->pivots : nullptr);
				return true;
			}

			// The pose watch's mixed-record count (NoteMixed), per source.
			struct MixedCounts
			{
				std::atomic<std::uint64_t> moving{ 0 }, mixed{ 0 }, staleBones{ 0 };
			};
			std::array<MixedCounts, kSources> g_mixed;
			std::mutex g_mixedLock;
			std::string g_mixedExample;

			/**
			* @brief The pose watch: a record of an actor that moved since its previous record should hold no bone at the previous
			* record's value, since every bone's world moves with the actor. A record with some bones moved and some not mixes two poses.
			*/
			void NoteMixed(const ActorRecord& a_record, const ActorRecord& a_previous)
			{
				if (a_record.vitals.position.GetDistance(a_previous.vitals.position) < 1.0f)
					return;
				auto& counts = g_mixed[static_cast<std::size_t>(a_record.source)];
				counts.moving.fetch_add(1, std::memory_order_relaxed);
				std::uint32_t stale = 0, moved = 0;
				const RE::BSGeometry* staleGeometry = nullptr;
				std::uint32_t staleBone = 0;
				for (const auto& geometry : a_record.geometries) {
					const auto* before = a_previous.Find(geometry.geometry);
					if (!geometry.paletteRows || !before || before->paletteRows != geometry.paletteRows || before->bonesStale || geometry.bonesStale)
						continue;
					for (std::uint32_t b = 0; b < geometry.paletteRows; b += kRowsPerBone) {
						const bool same = std::memcmp(&a_record.palette[geometry.paletteAt + b], &a_previous.palette[before->paletteAt + b],
											  kRowsPerBone * sizeof(std::array<float, 4>)) == 0;
						if (same && !staleGeometry) {
							staleGeometry = geometry.geometry;
							staleBone = b / kRowsPerBone;
						}
						(same ? stale : moved) += 1;
					}
				}
				if (!stale || !moved)
					return;
				counts.mixed.fetch_add(1, std::memory_order_relaxed);
				counts.staleBones.fetch_add(stale, std::memory_order_relaxed);
				std::scoped_lock guard(g_mixedLock);
				const auto* skin = staleGeometry->GetGeometryRuntimeData().skinInstance.get();
				const auto* bone = skin && skin->bones ? skin->bones[staleBone] : nullptr;
				g_mixedExample = fmt::format("{:08X} {}: {} of {} bones unmoved, first '{}' of '{}'", a_record.formID, kSourceNames[static_cast<std::size_t>(a_record.source)],
					stale, stale + moved, bone ? bone->name.c_str() : "?", staleGeometry->name.c_str());
			}

			// The mount the player's body runs (its per-actor job on the main thread): it steps with the player. Null when none.
			std::atomic<const void*> g_mainMount{ nullptr };

			/** @brief The clock a_actor's record steps at (ActorRecord::clock). */
			Simulation::Publication::Clock ClockOf(const RE::TESObjectREFR* a_actor, ActorSource a_source)
			{
				using Clock = Simulation::Publication::Clock;
				if (a_source == ActorSource::Player3D || a_actor == RE::PlayerCharacter::GetSingleton())
					return Clock::Main;
				if (a_source == ActorSource::ActorJob) {
					// Only the player's body runs a ridden mount's job on the main thread; a job thread runs every other actor's.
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

			std::atomic<std::uint64_t> g_skinsReplaced{ 0 };

			/**
			* @brief Captures a_target again when the skin read now differs from the one last known: the previous record's, else the
			* plan's. RaceMenu's overlays take the body's skin instance by a plain store after the body attaches (skee's InstallOverlay),
			* and its morphs store a new partition (NIOVTaskUpdateSkinPartition), with no engine writer. This publish reads the skin on
			* the actor's writer thread, so it is where those stores are seen for a moving actor. Once per change: the next record knows it.
			*/
			void SkinReplaced(const RE::BSGeometry& a_target, ActorGeometry& a_now, const ActorGeometry* a_before, const void* a_plannedPartition,
				std::uint32_t a_plannedRows, const void* a_otherPartition, std::uint32_t a_otherRows)
			{
				// Unplanned while no source's plan holds the skin read now. A mover and a written item of one geometry can carry plans of
				// two captures.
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
				g_skinsReplaced.fetch_add(1, std::memory_order_relaxed);
			}

			/**
			* @brief Captures a_target's hair or skin tint material again when its colour differs from the one the previous record read.
			* RaceMenu stores the colour straight into the material (its tint of worn hair, its skin and hair overrides) after the
			* material was captured, with no engine writer and no report, and the race menu's sliders store it the same way. The
			* first record has nothing to compare with, so it always asks.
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
			* @brief Main thread: a_record holds a lane actor's pose of a step that is not sealed. A take before the seal would show it at the time of
			* the step before, so it waits for the seal as the step's own records do. Not when the actor's drawn geometries changed: those
			* have no earlier values to show meanwhile.
			*/
			bool OfUnsealedStep(const ActorRecord& a_record)
			{
				if (a_record.clock != Simulation::Publication::Clock::Lane || !Simulation::Lane::StepUnsealed())
					return false;
				const auto* shown = g_table ? g_table->Record(a_record.actor) : nullptr;
				return shown && SameGeometries(*shown, a_record);
			}

			/**
			* @brief a_actor's record: every geometry FrameValues draws of it (the move key index under the actor), sampled now. On the
			* thread that just wrote it, after the write.
			*/
			void Publish(const RE::TESObjectREFR* a_actor, ActorSource a_source)
			{
				if (!a_actor || !g_transform)
					return;
				// A write hook: its reads are on the writer's thread.
				const Engine::LiveReads::HookScope hook;
				if (const auto fault = Policy::poseFaults.beforeRecord)
					fault(*a_actor);
				static_assert(static_cast<std::size_t>(Times::Hook::Foreign) == static_cast<std::size_t>(ActorSource::Foreign));
				Times::HookTime time(static_cast<Times::Hook>(a_source));
				auto& c = sourceCounts[static_cast<std::size_t>(a_source)];
				auto record = std::make_shared<ActorRecord>();
				record->actor = a_actor;
				record->formID = a_actor->GetFormID();
				record->source = a_source;
				record->clock = ClockOf(a_actor, a_source);
				// The actor's last record: a surface nothing changed in is shared with it.
				auto previous = Newest(a_actor);
				if (previous && previous->formID != record->formID)
					previous.reset();
				const auto surface = g_surface.load(std::memory_order_acquire);
				// The scene family's watched nodes under the actor (its root, fade and ordered nodes): their bounds, now.
				time.Enter(Times::HookPart::Lane);
				ScenePublish::PublishBounds(a_actor);
				time.Enter(Times::HookPart::Rest);
				{
					// Held while sampling: the movers keep their geometries alive until they leave the index.
					const auto guard = Times::Locked(Times::Lock::IndexShared, [] { return std::shared_lock(indexLock); });
					time.Enter(Times::HookPart::Read);
					const auto it = index.find(a_actor);
					if (it == index.end() || it->second.empty())
						return;
					// Before the values are read, so that of two publishes the later one has seen both writes. Under the lock, so that a
					// geometry that leaves the index after this look-up gets an order that isn't older than the record.
					record->seq = g_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
					// A geometry several sources keyed is sampled once, with rows if any source needs them. A source with no plan of the skin (a
					// skin material slot) gives way to one with a plan, and a second differing plan is kept beside the first.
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
							BindlessPlacement row;
							geometry.turn = g_transform(*target, row, geometry.moving, geometry.drawnIsWorld);
							std::memcpy(geometry.transform, &row, sizeof(geometry.transform));
							// A geometry kept from the actor's earlier 3D names bones in that 3D's freed skeleton: no palette for it.
							geometry.bonesStale = target->GetGeometryRuntimeData().skinInstance && !Engine::Lifetime::SkinBonesReadable(*target, *a_actor);
							if (!geometry.bonesStale) {
								// An unbound bone marks it stale too: its skin is read again by the next publish.
								Palette(*target, *record, geometry, before, c);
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
					// The bones just sampled, while the index lock keeps the geometries alive.
					if (::DCLF::Diagnostics::Armed<::DCLF::Diagnostics::ActorPoseSampled>()) {
						record->vitals.position = a_actor->GetPosition();
						::DCLF::Diagnostics::Notify(::DCLF::Diagnostics::ActorPoseSampled{ *a_actor, *record });
					}
				}
				Vitals(*a_actor, record->vitals);
				if (const auto bodies = g_bodies.load(std::memory_order_acquire); bodies)
					if (auto* actor = const_cast<RE::TESObjectREFR*>(a_actor)->As<RE::Actor>())
						record->hasBodies = bodies(*actor, record->bodies);
				time.Enter(Times::HookPart::Rest);
				c.records.fetch_add(1, std::memory_order_relaxed);
				c.geometries.fetch_add(record->geometries.size(), std::memory_order_relaxed);
				c.paletteRows.fetch_add(record->palette.size(), std::memory_order_relaxed);
				if (PoseWatch::On() && previous)
					NoteMixed(*record, *previous);
				std::shared_ptr<const ActorRecord> published = std::move(record);
				const bool main = FrameAnchors::IsMainThread() && !OfUnsealedStep(*published);
				{
					auto& shard = NewestOf(a_actor);
					std::scoped_lock guard(shard.lock);
					auto& slot = shard.actors[a_actor];
					if (!slot || slot->seq < published->seq)
						slot = published;
				}
				{
					const auto guard = Times::Locked(Times::Lock::ActorsPending, [] { return std::unique_lock(g_pending.lock); });
					(main ? g_pending.main : g_pending.lane).push_back(std::move(published));
				}
			}

			/**
			* @brief The family's take (Simulation::Publication::Hooks): merges the pending records into a new table. A take between seals
			* copies only the small main-thread map; a seal folds everything into the sealed map and applies the removals. Main thread.
			*/
			std::shared_ptr<const void> Take(bool a_seal, std::uint64_t)
			{
				const Times::SealTime time(Times::SealPart::Actors, a_seal);
				g_takes.fetch_add(1, std::memory_order_relaxed);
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
				// A seal folds the main map into the sealed one.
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
				const auto newest = [&](const void* a_actor) -> const ActorRecord* {
					const ActorRecord* best = nullptr;
					const std::array<const ActorTable::Actors*, 2> maps{ sealed ? sealed.get() : old->actors.get(), main.get() };
					for (const auto* map : maps)
						if (const auto it = map->find(a_actor); it != map->end() && (!best || best->seq < it->second->seq))
							best = it->second.get();
					return best;
				};
				std::shared_ptr<ActorTable::Geometries> geometries;
				const auto editGeometries = [&]() -> ActorTable::Geometries& {
					if (!geometries) {
						geometries = std::make_shared<ActorTable::Geometries>(*old->geometries);
						g_indexRebuilds.fetch_add(1, std::memory_order_relaxed);
					}
					return *geometries;
				};
				for (auto& record : merge) {
					const auto* before = newest(record->actor);
					if (before && before->seq > record->seq)
						continue;
					g_merged.fetch_add(1, std::memory_order_relaxed);
					// A removal took one of its geometries out of the index and left the record that lists it, so equal lists say nothing.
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
				// At a seal: a geometry FrameValues no longer draws leaves the index, unless a record published after its removal names it
				// again, and an actor goes once none of its geometries is drawn.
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

			/** @brief At the sync point, before the seal: the actors other writers updated, and new ones, publish on the main thread. */
			void BeforeSeal()
			{
				const Times::SealTime time(Times::SealPart::Republish);
				ankerl::unordered_dense::map<RE::FormID, bool> marked;
				{
					std::scoped_lock guard(dirtyLock);
					marked.swap(dirty);
				}
				for (const auto& [form, foreign] : marked) {
					auto* actor = RE::TESForm::LookupByID<RE::Actor>(form);
					if (!actor || !actor->Is3DLoaded())
						continue;
					Publish(actor, ActorSource::Republish);
					g_republished.fetch_add(1, std::memory_order_relaxed);
				}
			}

			/**
			* @brief Whether a bone of a_actor's published skins has moved since a_record read it. a_targets are the actor's indexed geometries,
			* which the index lock keeps alive. Each skin instance is compared once: RaceMenu's overlays share the body's.
			*/
			template <class Targets>
			bool BonesMoved(const ActorRecord& a_record, const RE::Actor& a_actor, const Targets& a_targets, const RE::BSGeometry** a_moved = nullptr)
			{
				thread_local std::vector<const RE::NiSkinInstance*> t_skins;
				t_skins.clear();
				std::uint32_t movedRows = 0;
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
						if (std::memcmp(rows, published + std::size_t(i) * kRowsPerBone, sizeof(rows)) != 0) {
							if (!a_moved)
								return true;
							// The measurement's watch: the moved skin with the fewest bones (hair or cloth rather than the body).
							if (!movedRows || geometry.paletteRows < movedRows) {
								*a_moved = geometry.geometry;
								movedRows = geometry.paletteRows;
							}
							break;
						}
					}
				}
				return movedRows != 0;
			}

			/**
			* @brief Main thread, at the capture before HDT-SMP's read window closes (Simulation::Publication::SetBeforeCapture): the actors whose bones it
			* wrote publish again, so the records hold its bones and not the world pass's. Their records are the main thread's, merged
			* at this capture's take.
			*
			* The bones themselves say which actors those are. Nothing in the actor's 3D does: the meshes' "HDT Skinned Mesh Physics Object"
			* string is on a root that armor and hair lose when they attach, and a physics body drives bones the skeleton already has.
			*/
			void PublishPhysicsActors()
			{
				if (!SmpLoaded())
					return;
				thread_local std::vector<RE::Actor*> t_moved;
				t_moved.clear();
				// The presentation measurement's watched actors name a moved skin each.
				const bool probe = StallProbe::On();
				const std::uint32_t watchedNpc = probe ? StallProbe::WatchedNpc() : 0u;
				{
					std::shared_lock guard(indexLock);
					for (const auto& [key, targets] : index) {
						const auto record = Newest(key);
						if (!record)
							continue;
						auto* actor = RE::TESForm::LookupByID<RE::Actor>(record->formID);
						const RE::BSGeometry* moved = nullptr;
						if (actor && static_cast<const RE::TESObjectREFR*>(actor) == key && actor->Is3DLoaded() && BonesMoved(*record, *actor, targets, probe && (record->formID == 0x14 || record->formID == watchedNpc) ? &moved : nullptr)) {
							t_moved.push_back(actor);
							if (moved)
								StallProbe::OnPhysicsSkin(record->formID, moved);
						}
					}
				}
				for (auto* actor : t_moved)
					Publish(actor, ActorSource::Republish);
				g_physicsPublished.fetch_add(t_moved.size(), std::memory_order_relaxed);
			}

			std::string Stats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				std::string out = fmt::format("{} takes, {} records merged, {} index rebuilds; dirty marks {} (other writers {}), republished {}; skins replaced outside the engine's writers {}; "
											  "removals skipped while another source keys the geometry {}",
					get(g_takes), get(g_merged), get(g_indexRebuilds), get(g_dirtyMarks), get(g_dirtyForeign), get(g_republished), get(g_skinsReplaced), get(g_unindexKept));
				if (SmpLoaded())
					out += fmt::format("; HDT-SMP: {} actors republished at the capture for its bones", get(g_physicsPublished));
				for (std::size_t s = 0; s < kSources; ++s) {
					const auto& c = sourceCounts[s];
					const auto records = get(c.records);
					out += fmt::format("; {}: {} records, {} geometries, {} palette rows, {} null bones", kSourceNames[s], records,
						get(c.geometries), get(c.paletteRows), get(c.nullBones));
				}
				for (std::size_t r = 0; r < kReaders; ++r) {
					std::string checks;
					for (std::size_t k = 0; k < kChecks; ++k)
						if (const auto n = get(readerCounts[r][k]))
							checks += fmt::format("{}{} {}", checks.empty() ? "" : ", ", kCheckNames[k], n);
					if (checks.empty())
						continue;
					out += fmt::format("; reader {}: {}", kReaderNames[r], checks);
				}
				out += fmt::format("; read: rows from records {}, palettes from records {} read live (a size change) {}", get(g_readRows), get(g_readPalettes),
					get(g_livePalettes));
				return out;
			}

			// Actors whose body ran inside the tail writer's span on this thread: they publish at the span's end (Lane::SetAfterWriter),
			// so the main thread's read window does not wait for the publish.
			thread_local std::vector<RE::NiPointer<RE::TESObjectREFR>> t_afterWriter;

			void PublishAfterWriter()
			{
				for (auto& actor : t_afterWriter)
					Publish(actor.get(), ActorSource::ActorJob);
				t_afterWriter.clear();
			}

			/** @brief The per-actor world pass job's body (SE 40367 / AE 41381): one actor, or a ridden mount when a_forced. */
			struct ActorBody
			{
				static void thunk(std::uint32_t* a_handle, bool a_forced)
				{
					RE::NiPointer<RE::TESObjectREFR> reference;
					if (a_handle)
						RE::LookupReferenceByHandle(*a_handle, reference);
					auto* actor = reference ? reference->As<RE::Actor>() : nullptr;
					// The body skips a mount with a rider unless its rider's body runs it (a_forced).
					const bool runs = actor && (a_forced || !(actor->IsAMount() && actor->extraList.HasType(RE::ExtraDataType::kInteraction)));
					++t_inWriter;
					func(a_handle, a_forced);
					--t_inWriter;
					if (!runs)
						return;
					if (Simulation::Lane::InWriter())
						t_afterWriter.push_back(std::move(reference));
					else
						Publish(actor, ActorSource::ActorJob);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief The player's 3D update (SE 39446 / AE 40522): third person, first person and the mount's body. */
			struct PlayerUpdate3D
			{
				static void thunk(RE::PlayerCharacter* a_player)
				{
					++t_inWriter;
					func(a_player);
					--t_inWriter;
					Publish(a_player, ActorSource::Player3D);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
		}

		// ---- the object family of the simulation publication ----
		namespace Objects
		{
			using Publication = Simulation::Publication::Family;
			constexpr std::size_t kSources = static_cast<std::size_t>(ObjectSource::kCount);
			constexpr std::array<const char*, kSources> kSourceNames{ "graph-animation", "world-pass", "reference-3d", "projectile", "havok-job", "havok-other", "feature-move", "graph-place", "dynamic-pass",
				"cell-node", "foreign" };

			ObjectRecords g_records;

			struct SourceCounts
			{
				std::atomic<std::uint64_t> publishes{ 0 }, records{ 0 };
			};
			std::array<SourceCounts, kSources> sourceCounts;
			// Animated cell object update: jobs, Havok node writes inside them and outside, and the keys published at the jobs' ends.
			std::atomic<std::uint64_t> g_havokJobs{ 0 }, g_havokInJob{ 0 }, g_havokOutside{ 0 }, g_havokKeys{ 0 };
			std::atomic<std::uint64_t> g_readRows{ 0 }, g_markedChanged{ 0 }, g_markedAll{ 0 };

			thread_local std::vector<ObjectRecords::Sent> t_batch;

			/** @brief The movers a_key names that no actor owns, sampled now. On the thread that just wrote them, after the write. */
			void PublishKey(const void* a_key, ObjectSource a_source)
			{
				if (!a_key || !Actors::g_transform)
					return;
				// A write hook: its reads are on the writer's thread.
				const Engine::LiveReads::HookScope hook;
				constexpr auto kFirst = static_cast<std::size_t>(Times::Hook::GraphAnimation);
				static_assert(static_cast<std::size_t>(Times::Hook::ForeignObject) == kFirst + static_cast<std::size_t>(ObjectSource::Foreign));
				Times::HookTime time(static_cast<Times::Hook>(kFirst + static_cast<std::size_t>(a_source)));
				auto& c = sourceCounts[static_cast<std::size_t>(a_source)];
				c.publishes.fetch_add(1, std::memory_order_relaxed);
				auto& batch = t_batch;
				batch.clear();
				const bool main = FrameAnchors::IsMainThread();
				const auto clock = main && Simulation::Lane::MainOnlyPass() ? Simulation::Publication::Clock::Main : Simulation::Publication::Clock::Lane;
				std::size_t read = 0;
				// The scene family's watched nodes a_key moves (listed roots, fade and ordered nodes): their bounds, now.
				time.Enter(Times::HookPart::Lane);
				ScenePublish::PublishBounds(a_key);
				time.Enter(Times::HookPart::Rest);
				{
					// Held while sampling: the movers keep their geometries alive until they leave the index.
					const auto guard = Times::Locked(Times::Lock::IndexShared, [] { return std::shared_lock(indexLock); });
					time.Enter(Times::HookPart::Read);
					const auto it = index.find(a_key);
					if (it == index.end())
						return;
					const auto seq = g_records.NextPublish();
					for (const auto& target : it->second) {
						if (!target.geometry || target.actorID)
							continue;
						++read;
						ObjectRecord record;
						record.seq = seq;
						record.clock = clock;
						// The order is taken before the row is read: a write that ends before this read is in this record, and a writer still
						// writing publishes after it with a later order. Taken after the read, a slow read of a row another writer was changing
						// could come out newest.
						record.order = g_records.NextRead(target.geometry);
						BindlessPlacement row;
						record.turn = Actors::g_transform(*target.geometry, row, record.moving, record.drawnIsWorld);
						std::memcpy(record.transform, &row, sizeof(record.transform));
						g_records.Found(target.geometry, record, target.serial, main, batch);
					}
				}
				time.Enter(Times::HookPart::Rest);
				g_records.Send(batch, main);
				c.records.fetch_add(read, std::memory_order_relaxed);
			}

			/** @brief What is keyed under a_owner, after a write by a caller no other source names. */
			void PublishForeign(const RE::TESObjectREFR* a_owner)
			{
				if (Indexed(a_owner))
					PublishKey(a_owner, ObjectSource::Foreign);
				else
					ScenePublish::PublishBounds(a_owner);
			}

			/** @brief A SceneWriterFramework moved event: the writer's movers publish. */
			void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind)
			{
				switch (a_swfWriter) {
				case SWF_MOVE_ANIMATION_GRAPH_PLACE:
					PublishKey(a_key, ObjectSource::GraphPlace);
					return;
				case SWF_MOVE_GRAPH_ANIMATION:
					PublishKey(a_key, ObjectSource::GraphAnimation);
					return;
				case SWF_MOVE_REFERENCE_3D_POSITION:
					PublishKey(a_key, ObjectSource::Reference3D);
					return;
				case SWF_MOVE_PROJECTILE_3D:
					PublishKey(a_key, ObjectSource::Projectile);
					return;
				case SWF_MOVE_SELECTIVE_UPDATE:
					PublishKey(a_key, ObjectSource::WorldPass);
					// The Dynamic node's pass: each child is a reference's 3D root (or an unowned node), and the pass just updated it.
					if (a_keyKind == SWF_MOVED_KEY_NODE)
						if (auto* node = const_cast<RE::NiAVObject*>(static_cast<const RE::NiAVObject*>(a_key))->AsNode())
							for (const auto& child : Engine::Children(*node))
								if (const auto* object = child.get()) {
									const void* owner = object->GetUserData();
									PublishKey(owner ? owner : object, ObjectSource::DynamicPass);
								}
					return;
				default:
					return;
				}
			}

			// Animated cell object update: the nodes Havok wrote while it ran, published at its end.
			std::atomic<std::uint32_t> g_inHavokJob{ 0 };
			std::mutex havokLock;
			std::vector<const void*> havokKeys;

			void OnHavokNode(const RE::NiAVObject* a_node)
			{
				const auto* owner = OwnerOf(a_node);
				if (g_inHavokJob.load(std::memory_order_acquire)) {
					g_havokInJob.fetch_add(1, std::memory_order_relaxed);
					std::scoped_lock guard(havokLock);
					havokKeys.push_back(a_node);
					if (owner)
						havokKeys.push_back(owner);
					return;
				}
				g_havokOutside.fetch_add(1, std::memory_order_relaxed);
				PublishKey(a_node, ObjectSource::HavokOther);
				if (owner)
					PublishKey(owner, ObjectSource::HavokOther);
			}

			/**
			* @brief Animated cell object update (SWF_HOOK_ANIMATED_CELL_OBJECTS, SE 38143 / AE 39100): Havok-driven nodes and their children,
			* list 6. PRE counts the job in; POST publishes every node Havok wrote during it.
			*/
			void OnAnimatedCellObjects(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
			{
				if (SceneWriter::IsPre(a_event)) {
					g_inHavokJob.fetch_add(1, std::memory_order_acq_rel);
					return;
				}
				g_inHavokJob.fetch_sub(1, std::memory_order_acq_rel);
				g_havokJobs.fetch_add(1, std::memory_order_relaxed);
				std::vector<const void*> keys;
				{
					std::scoped_lock guard(havokLock);
					keys.swap(havokKeys);
				}
				std::ranges::sort(keys);
				keys.erase(std::ranges::unique(keys).begin(), keys.end());
				g_havokKeys.fetch_add(keys.size(), std::memory_order_relaxed);
				for (const void* key : keys)
					PublishKey(key, ObjectSource::HavokJob);
			}

			/**
			* @brief One animated reference root's world update (SWF_HOOK_UPDATE_CELL_NODE), a job Animated cell object update queues: it
			* writes the root's subtree (the windmill's wheel, snow drifts, skinned fish and banners' bounds) after the cells' world pass.
			* Publishes the root and its reference. The job lets go of its reference at its end, so PRE holds one for POST.
			*/
			void OnUpdateCellNode(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
			{
				auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0);
				if (SceneWriter::IsPre(a_event)) {
					a_scratch[0] = node && (Indexed(node) || Indexed(node->GetUserData())) ? reinterpret_cast<std::uintptr_t>(new RE::NiPointer<RE::NiAVObject>(node)) : 0;
					return;
				}
				auto* held = reinterpret_cast<RE::NiPointer<RE::NiAVObject>*>(a_scratch[0]);
				if (!held)
					return;
				PublishKey(held->get(), ObjectSource::CellNode);
				if (const void* owner = (*held)->GetUserData())
					PublishKey(owner, ObjectSource::CellNode);
				EngineReleases::Release(RE::NiPointer<RE::NiRefObject>(std::move(*held)));
				delete held;
			}

			// ---- Texcoord records: the two TexcoordOffset buffers of each material DCLF holds. ----
			//
			// The Lighting float controller's types above 0x13 and the effect float controller's types from 6 write one texcoord
			// component into buffer (index ^ flip mode), the one readers do not read until the next flip. Each publish keeps both buffers and
			// the flip count it ran under. A reader that captured the index with a flip count takes the newest record stamped at or
			// before that count: that record's buffer at the index holds the value the index named then, even while the next step's
			// controllers write. Two records a material are kept, so a reader one flip behind the controllers still finds its record.
			//
			// A history lives from the first reference DCLF takes on the material to the last it gives back. Nothing can free the material in
			// between, so its address names no other one, and the last record of a controller that stopped stays right.
			struct TexcoordRecord
			{
				std::uint64_t flips = 0;  // Simulation::TextureFlips() at the publish; 0 for none
				float values[2][4]{};     // per buffer: offset x, y, scale x, y
			};
			struct TexcoordHistory
			{
				TexcoordRecord newest, older;
				std::uint32_t references = 0;  // DCLF's, on the material
			};
			struct TexcoordShard
			{
				std::mutex lock;
				ankerl::unordered_dense::map<const RE::BSShaderMaterial*, TexcoordHistory> materials;
			};
			std::array<TexcoordShard, kShards> g_texcoords;
			TexcoordShard& TexcoordShardOf(const void* a_material)
			{
				return g_texcoords[(reinterpret_cast<std::uintptr_t>(a_material) >> 6) % kShards];
			}
			std::atomic<std::uint64_t> g_texcoordPublishes{ 0 }, g_texcoordUnchanged{ 0 }, g_texcoordReads{ 0 }, g_texcoordOlder{ 0 }, g_texcoordTooNew{ 0 },
				g_texcoordMissing{ 0 };

			/** @brief a_material's two buffers into its history. Under the shard's lock, so a later read never ends up under an earlier one. */
			void RecordTexcoords(TexcoordHistory& a_history, const RE::BSShaderMaterial& a_material)
			{
				TexcoordRecord record;
				record.flips = Simulation::TextureFlips();
				for (std::size_t b = 0; b < 2; ++b) {
					record.values[b][0] = a_material.texCoordOffset[b].x;
					record.values[b][1] = a_material.texCoordOffset[b].y;
					record.values[b][2] = a_material.texCoordScale[b].x;
					record.values[b][3] = a_material.texCoordScale[b].y;
				}
				auto& [newest, older, references] = a_history;
				if (newest.flips == record.flips) {
					// Another component's controller in the same step: the newest record grows.
					newest = record;
				} else if (newest.flips && std::memcmp(newest.values, record.values, sizeof(record.values)) == 0 &&
						   std::memcmp(record.values[0], record.values[1], sizeof(record.values[0])) == 0) {
					// At rest: both buffers hold the newest record's value.
					g_texcoordUnchanged.fetch_add(1, std::memory_order_relaxed);
					return;
				} else {
					older = newest;
					newest = record;
				}
				g_texcoordPublishes.fetch_add(1, std::memory_order_relaxed);
			}

			/** @brief A float controller's texcoord write published: on the controller's thread, after the write. */
			void PublishTexcoords(const RE::BSShaderProperty* a_property)
			{
				const auto* material = a_property->material;
				if (!material)
					return;
				const Times::HookTime time(Times::Hook::Texcoords);
				auto& shard = TexcoordShardOf(material);
				std::scoped_lock guard(shard.lock);
				// A material DCLF does not hold has no reader. The reference that starts its history reads what this write left.
				if (const auto it = shard.materials.find(material); it != shard.materials.end())
					RecordTexcoords(it->second, *material);
			}

			/** @brief The record a reader at a_flips takes. Under the shard's lock. */
			const TexcoordRecord& TexcoordRecordAt(const TexcoordHistory& a_history, std::uint64_t a_flips)
			{
				if (a_history.newest.flips <= a_flips)
					return a_history.newest;
				if (a_history.older.flips && a_history.older.flips <= a_flips) {
					g_texcoordOlder.fetch_add(1, std::memory_order_relaxed);
					return a_history.older;
				}
				// The reader is behind every record kept: the oldest is the nearest.
				g_texcoordTooNew.fetch_add(1, std::memory_order_relaxed);
				return a_history.older.flips ? a_history.older : a_history.newest;
			}

			std::string TexcoordStats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				std::size_t materials = 0;
				for (auto& shard : g_texcoords) {
					std::scoped_lock guard(shard.lock);
					materials += shard.materials.size();
				}
				return fmt::format("; texcoords: {} publishes, {} unchanged, {} materials; read {} (older record {}, behind both {}, not held {})",
					get(g_texcoordPublishes), get(g_texcoordUnchanged), materials, get(g_texcoordReads), get(g_texcoordOlder), get(g_texcoordTooNew),
					get(g_texcoordMissing));
			}

			// NiTimeController's target and the property float controllers' type.
			constexpr std::size_t kControllerTarget = 0x38, kControllerType = 0x50;

			/**
			* @brief A property float controller's update (NiTimeController slot 0x27), at its SWF call event's POST. Its types from FirstTransform on
			* write one TexcoordOffset buffer of its target's material.
			*/
			template <std::uint32_t FirstTransform>
			void OnFloatController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
			{
				const auto* controller = SceneWriter::Arg<const std::byte*>(a_event, 0);
				if (!controller || *reinterpret_cast<const std::uint32_t*>(controller + kControllerType) < FirstTransform)
					return;
				if (const auto* target = *reinterpret_cast<const RE::BSShaderProperty* const*>(controller + kControllerTarget))
					PublishTexcoords(target);
			}

			/** @brief The objects family's SceneWriterFramework call events: the float controllers and Animated cell object update. */
			void SubscribeWriters()
			{
				struct Call
				{
					std::uint32_t hook;
					SWF_EventFn handler;
					std::uint32_t phases;
				};
				const Call calls[] = {
					{ SWF_HOOK_FLOAT_CONTROLLER_UPDATE, &OnFloatController<0x14>, SWF_PHASE_POST },
					{ SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE, &OnFloatController<6>, SWF_PHASE_POST },
					// SWF's detour of the job is installed after the lane's, so its POST runs outside the lane's writer span: the publish
					// does not hold the read window.
					{ SWF_HOOK_ANIMATED_CELL_OBJECTS, &OnAnimatedCellObjects, SWF_PHASE_PRE | SWF_PHASE_POST },
					{ SWF_HOOK_UPDATE_CELL_NODE, &OnUpdateCellNode, SWF_PHASE_PRE | SWF_PHASE_POST },
				};
				const auto* api = SceneWriter::Api();
				if (!api || api->abiMinor < 7)
					::RenderGraph::Fatal("simulation snapshot", "the objects family needs SceneWriterFramework ABI minor 7 (SWF_HOOK_ANIMATED_CELL_OBJECTS)");
				for (const auto& call : calls)
					if (!SceneWriter::SubscribeCall(call.hook, call.handler, call.phases))
						::RenderGraph::Fatal("simulation snapshot", fmt::format("SceneWriterFramework refused the objects family's call hook {}", call.hook));
			}

			void Cleared() { g_records.Clear(); }

			std::shared_ptr<const void> Take(bool a_seal, std::uint64_t) { return g_records.Take(a_seal); }

			std::string Stats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				const auto& all = g_records.counts;
				const auto copies = get(all.copies);
				std::string out = fmt::format(
					"{} takes, {} records sent and {} left out that repeat the one before, {} merged ({} equal to the one replaced), {} sealed copies ({:.0f} records each), {} removals applied; "
					"Animated cell object update: {} jobs, {} Havok node writes inside, {} outside, {} keys published at the end",
					get(all.takes), get(all.sent), get(all.leftOut), get(all.merged), get(all.mergedSame), copies, copies ? double(get(all.copiedRecords)) / copies : 0.0, get(all.removalsApplied), get(g_havokJobs), get(g_havokInJob),
					get(g_havokOutside), get(g_havokKeys));
				if (const auto& table = g_records.Table())
					out += fmt::format("; {} sealed records, {} main", table->sealed->size(), table->main->size());
				for (std::size_t s = 0; s < kSources; ++s) {
					const auto& c = sourceCounts[s];
					const auto publishes = get(c.publishes);
					if (!publishes)
						continue;
					out += fmt::format("; {}: {} publishes, {} records", kSourceNames[s], publishes, get(c.records));
				}
				out += fmt::format("; read: rows from records {}, due on a changed record {}, full marks {}", get(g_readRows), get(g_markedChanged), get(g_markedAll));
				out += TexcoordStats();
				return out;
			}
		}

		/**
		* NiAVObject::Update (SE 68900 / AE 70251) through SWF_HOOK_OBJECT_UPDATE's POST, on the writer's thread after its write: an actor's 3D
		* root updated by any caller outside the actor's own publishing writers publishes the actor (the main thread's records reach the next
		* frame's take, and the sync point publishes it again, which also sees geometries FrameValues lists later). Any other node publishes
		* what is under it, the movers its reference keys included: the task pool's 3D tasks and a flickering light's update move the
		* geometries, the root's bound and the lights under it.
		*/
		void OnObjectUpdate(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (Actors::t_inWriter)
				return;
			auto* object = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0);
			auto* owner = object ? object->GetUserData() : nullptr;
			if (owner && owner->GetFormType() == RE::FormType::ActorCharacter && owner->Get3D() == object) {
				Actors::MarkDirty(owner->GetFormID(), true);
				Actors::Publish(owner, ActorSource::Foreign);
			} else if (owner)
				// All that is under the object answers to its reference.
				Objects::PublishForeign(owner);
			else if (object) {
				ScenePublish::PublishPlacementsUnder(object);
				OnSubtreeUpdated(object);
			}
		}
	}

	std::uint64_t Index(std::span<const void* const> a_keys, const Target& a_target)
	{
		std::uint64_t generation;
		{
			const auto guard = Times::Locked(Times::Lock::IndexChanged, [] { return std::unique_lock(indexLock); });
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
		// An actor's geometry FrameValues starts drawing: the actor publishes it at the next sync point.
		if (a_target.actorID)
			Actors::MarkDirty(a_target.actorID, false);
		return generation;
	}

	void Unindex(std::span<const void* const> a_keys, const RE::BSGeometry* a_geometry, bool a_rows)
	{
		bool keyed = false;
		std::uint64_t actorSeq = 0, objectSeq = 0;
		{
			const auto guard = Times::Locked(Times::Lock::IndexChanged, [] { return std::unique_lock(indexLock); });
			std::uint32_t erased = 0;
			for (const void* key : a_keys)
				if (const auto it = index.find(key); it != index.end()) {
					// One target, the leaving source's: a geometry the index holds for several sources (a mover, a written item, a skin
					// slot) keeps the others. The rows flag tells a skin slot's surface-only target from a mover's.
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
			// Read after the erase, under the lock. A writer has its order before it lets go of the index's lock, so a record that saw
			// the geometry is not newer than this removal.
			actorSeq = Actors::g_seq.load(std::memory_order_acquire);
			objectSeq = Objects::g_records.LastPublish();
		}
		// Another source still keys the geometry: its records stay. A removal now would drop it from the actor table's geometry index
		// until the actor publishes again, which an actor at rest does not.
		if (keyed) {
			g_unindexKept.fetch_add(1, std::memory_order_relaxed);
			return;
		}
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
		{
			std::unique_lock guard(indexLock);
			index.clear();
			keyedTargets.clear();
			++indexGeneration;
		}
		// After the index: a hook that still finds a geometry there may stand on the records that go here.
		Actors::Cleared();
		Objects::Cleared();
	}

	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind)
	{
		if (!a_key)
			return;
		Objects::OnMoved(a_key, a_swfWriter, a_keyKind);
	}

	void OnReservedMove(const void* a_key)
	{
		if (a_key)
			Objects::PublishKey(a_key, ObjectSource::FeatureMove);
	}

	void OnSubtreeUpdated(const RE::NiAVObject* a_object)
	{
		const auto* owner = OwnerOf(a_object);
		if (owner && owner->GetFormType() != RE::FormType::ActorCharacter)
			Objects::PublishForeign(owner);
	}

	void OnHavokNode(const RE::NiAVObject* a_node)
	{
		if (!a_node)
			return;
		Objects::OnHavokNode(a_node);
	}

	void SetTransformSampler(TransformFn a_sample)
	{
		Actors::g_transform = a_sample;
	}

	const ActorGeometry* ActorRecord::Find(const RE::BSGeometry* a_geometry) const
	{
		const auto it = std::ranges::lower_bound(geometries, a_geometry, std::less{}, &ActorGeometry::geometry);
		return it != geometries.end() && it->geometry == a_geometry ? &*it : nullptr;
	}

	const ActorRecord* ActorTable::Record(const void* a_actor) const
	{
		const ActorRecord* best = nullptr;
		for (const auto* map : { actors.get(), main.get() })
			if (map)
				if (const auto it = map->find(a_actor); it != map->end() && (!best || best->seq < it->second->seq))
					best = it->second.get();
		return best;
	}

	const ActorGeometry* ActorTable::Find(const RE::BSGeometry* a_geometry, const ActorRecord** a_record) const
	{
		if (!geometries)
			return nullptr;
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
		using Simulation::Publication::Family;
		Simulation::Publication::RegisterFamily(Family::Actors, { .take = &Actors::Take, .beforeSeal = &Actors::BeforeSeal, .stats = &Actors::Stats });
		stl::detour_thunk<Actors::ActorBody>(REL::RelocationID(40367, 41381));
		Simulation::Lane::SetAfterWriter(&Actors::PublishAfterWriter);
		Simulation::Publication::SetBeforeCapture(&Actors::PublishPhysicsActors);
		stl::detour_thunk<Actors::PlayerUpdate3D>(REL::RelocationID(39446, 40522));
		// Root updates by other callers publish through SWF_HOOK_OBJECT_UPDATE (SubscribeObjectWriters).
		if (!Actors::ActorBody::func.address() || !Actors::PlayerUpdate3D::func.address())
			SKSE::stl::report_and_fail("simulation snapshot: the actor family's writers could not be detoured");
		logger::info("[SimPub] actors: publishing at the per-actor world pass job (SE 40367 / AE 41381), the player's 3D update (SE 39446 / AE 40522), "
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
		const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
		const auto* data = skin ? skin->skinData.get() : nullptr;
		if (!data || !skin->boneWorldTransforms || !data->GetBoneCount())  // lifetime-ok: a write hook on a geometry in the world, bound to its attached skeleton
			return false;
		const std::uint32_t bones = data->GetBoneCount();
		// A skin with an unbound bone has no palette: zero rows would draw its vertices at the origin.
		for (std::uint32_t i = 0; i < bones; ++i) {
			if (!skin->boneWorldTransforms[i]) {  // lifetime-ok: as above
				a_out.clear();
				return false;
			}
		}
		a_out.assign(std::size_t(bones) * Actors::kRowsPerBone, std::array<float, 4>{});
		for (std::uint32_t i = 0; i < bones; ++i)
			Actors::BoneRows(*skin->boneWorldTransforms[i], data->GetBoneDataSkinToBone(i), a_out.data() + std::size_t(i) * Actors::kRowsPerBone);  // lifetime-ok: as above
		return true;
	}

	RecordLag AuditRecordLag(const RE::TESObjectREFR& a_actor)
	{
		RecordLag out;
		const auto record = Actors::Newest(&a_actor);
		if (!record)
			return out;
		out.seq = record->seq;
		thread_local std::vector<std::array<float, 4>> t_rows;
		for (const auto& geometry : record->geometries) {
			if (!geometry.paletteRows || geometry.bonesStale || !geometry.geometry)
				continue;
			if (!SamplePaletteRows(*geometry.geometry, t_rows) || t_rows.size() != geometry.paletteRows ||
				std::size_t(geometry.paletteAt) + geometry.paletteRows > record->palette.size())
				continue;
			const auto* skin = geometry.geometry->GetGeometryRuntimeData().skinInstance.get();
			++out.geometries;
			const std::uint32_t bones = geometry.paletteRows / Actors::kRowsPerBone;
			out.bones += bones;
			for (std::uint32_t b = 0; b < bones; ++b) {
				float delta = 0.0f;
				for (std::uint32_t r = 0; r < Actors::kRowsPerBone; ++r) {
					const auto& was = record->palette[geometry.paletteAt + b * Actors::kRowsPerBone + r];
					const auto& now = t_rows[b * Actors::kRowsPerBone + r];
					delta = (std::max)(delta, std::abs(was[3] - now[3]));
				}
				if (delta <= 1e-4f)
					continue;
				++out.differing;
				if (delta > out.maxDelta) {
					out.maxDelta = delta;
					const auto* bone = skin && skin->bones ? skin->bones[b] : nullptr;
					out.worstBone = bone ? bone->name.c_str() : "?";
				}
			}
		}
		return out;
	}

	void VisitReadableSkins(const RE::TESObjectREFR& a_actor, const std::function<void(std::span<const RE::BSGeometry* const>)>& a_visit)
	{
		const Engine::LiveReads::HookScope hook;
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

	std::string TakeMixedRecordLine()
	{
		std::string line = "mixed records (moved actors, some bones unmoved):";
		for (std::size_t k = 0; k < Actors::kSources; ++k) {
			auto& counts = Actors::g_mixed[k];
			line += fmt::format(" {} {} of {} ({} bones)", Actors::kSourceNames[k], counts.mixed.exchange(0, std::memory_order_relaxed),
				counts.moving.exchange(0, std::memory_order_relaxed), counts.staleBones.exchange(0, std::memory_order_relaxed));
		}
		std::scoped_lock guard(Actors::g_mixedLock);
		line += "; last: " + std::exchange(Actors::g_mixedExample, std::string{});
		return line;
	}

	void SetBodiesSampler(BodiesFn a_sample)
	{
		Actors::g_bodies.store(a_sample, std::memory_order_release);
	}

	void SetSurfaceSampler(SurfaceFn a_sample)
	{
		Actors::g_surface.store(a_sample, std::memory_order_release);
	}

	void NoteReader(ActorReader a_reader, ReaderCheck a_check, std::uint64_t a_count)
	{
		if (a_count)
			Actors::readerCounts[static_cast<std::size_t>(a_reader)][static_cast<std::size_t>(a_check)].fetch_add(a_count, std::memory_order_relaxed);
	}

	void NoteActorRead(bool a_skinned, bool a_paletteFromRecord)
	{
		Actors::g_readRows.fetch_add(1, std::memory_order_relaxed);
		if (a_skinned)
			(a_paletteFromRecord ? Actors::g_readPalettes : Actors::g_livePalettes).fetch_add(1, std::memory_order_relaxed);
	}

	void InstallObjects()
	{
		using Simulation::Publication::Family;
		Simulation::Publication::RegisterFamily(Family::Objects, { .take = &Objects::Take, .stats = &Objects::Stats });
		logger::info(
			"[SimPub] objects: publishing at graph animation, the cells' world pass, reference moves and projectiles (SWF moved events), at "
			"Animated cell object update's end; the float controllers publish their texture transforms (SWF call events)");
	}

	void SubscribeObjectWriters()
	{
		Objects::SubscribeWriters();
		const auto* api = SceneWriter::Api();
		if (!api || api->abiMinor < 8 || !SceneWriter::SubscribeCall(SWF_HOOK_OBJECT_UPDATE, &OnObjectUpdate, SWF_PHASE_POST))
			::RenderGraph::Fatal("simulation snapshot", "the actor and scene families need SceneWriterFramework's object update (SWF_HOOK_OBJECT_UPDATE, ABI minor 8)");
	}

	const ObjectTable* ReadObjects(const Simulation::Publication::Step* a_step)
	{
		return a_step ? a_step->Table<ObjectTable>() : nullptr;
	}

	void HoldTexcoords(const RE::BSShaderMaterial* a_material)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		auto& history = shard.materials[a_material];
		if (++history.references == 1)
			Objects::RecordTexcoords(history, *a_material);
	}

	void NoteTexcoords(const RE::BSShaderMaterial* a_material)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		if (const auto it = shard.materials.find(a_material); it != shard.materials.end())
			Objects::RecordTexcoords(it->second, *a_material);
	}

	void ReleaseTexcoords(const RE::BSShaderMaterial* a_material)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		if (const auto it = shard.materials.find(a_material); it != shard.materials.end() && --it->second.references == 0)
			shard.materials.erase(it);
	}

	namespace
	{
		/** @brief Under a_shard's lock. */
		bool ReadTexcoords(const Objects::TexcoordShard& a_shard, const RE::BSShaderMaterial* a_material, std::uint32_t a_buffer, std::uint64_t a_flips,
			std::array<float, 4>& a_out)
		{
			const auto it = a_shard.materials.find(a_material);
			if (it == a_shard.materials.end()) {
				Objects::g_texcoordMissing.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			std::memcpy(a_out.data(), Objects::TexcoordRecordAt(it->second, a_flips).values[a_buffer & 1], sizeof(float) * 4);
			Objects::g_texcoordReads.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
	}

	bool TexcoordsAt(const RE::BSShaderMaterial* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, std::array<float, 4>& a_out)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		return ReadTexcoords(shard, a_material, a_buffer, a_flips, a_out);
	}

	TexcoordRead TryTexcoordsAt(const RE::BSShaderMaterial* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, std::array<float, 4>& a_out)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::unique_lock guard(shard.lock, std::try_to_lock);
		if (!guard)
			return TexcoordRead::Busy;
		return ReadTexcoords(shard, a_material, a_buffer, a_flips, a_out) ? TexcoordRead::Read : TexcoordRead::NotHeld;
	}

	bool TexcoordBuffersDiffer(const RE::BSShaderMaterial* a_material)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		const auto it = shard.materials.find(a_material);
		return it != shard.materials.end() && std::memcmp(it->second.newest.values[0], it->second.newest.values[1], sizeof(it->second.newest.values[0])) != 0;
	}

	void NoteObjectRead()
	{
		Objects::g_readRows.fetch_add(1, std::memory_order_relaxed);
	}

	void NoteObjectMarks(std::uint64_t a_changed, bool a_all)
	{
		Objects::g_markedChanged.fetch_add(a_changed, std::memory_order_relaxed);
		if (a_all)
			Objects::g_markedAll.fetch_add(1, std::memory_order_relaxed);
	}
}
