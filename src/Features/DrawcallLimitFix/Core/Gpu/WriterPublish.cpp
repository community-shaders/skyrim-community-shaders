// The actor and object families of the simulation publication, and the writers' diagnostic (CS_WRITER_OBSERVE). See WriterPublish.h.

#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"

#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"

#include "Compat/Compat.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneEvents.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "RenderGraph/Fatal.h"

#include "RenderGraph/FrameAnchors.h"
#include "Scheduling/EngineJobs.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Publication.h"
#include "Simulation/PublicationTimes.h"
#include "Simulation/Step.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <swf/swf.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <intrin.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace DCLF::WriterPublish
{
	// The counters, cumulative, as log lines (empty when not observing). Any thread.
	std::string StatsLines();

	namespace
	{
		namespace Times = Simulation::Publication::Times;

		constexpr std::array<const char*, kWriters> kNames{ "graph-place", "reference-3d", "graph-animation", "world-pass", "projectile", "havok-node",
			"player-3d", "actor-update" };
		// The row's transform part: world, previousWorld and bound. sunEntry, lodFadeNode and forwardSort follow.
		constexpr std::size_t kTransformBytes = offsetof(BindlessPlacement, sunEntry);
		static_assert(kTransformBytes == 112);

		bool Observe()
		{
			static const bool observe = Switches::On("CS_WRITER_OBSERVE");
			return observe;
		}

		SampleFn g_sample = nullptr;

		// The index: move key -> the movers it names. The chain writes it, the writers read it.
		std::shared_mutex indexLock;
		ankerl::unordered_dense::map<const void*, std::vector<Target>> index;
		// Per geometry, the targets index holds for it under all keys. A geometry leaves the families only when none is left.
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint32_t> keyedTargets;
		std::uint64_t indexGeneration = 1;  // steps at every Clear, under indexLock
		// Unindex calls whose geometry another source (a mover, a written item, a skin slot) still keys: no removal is pushed.
		std::atomic<std::uint64_t> g_unindexKept{ 0 };

		struct Record
		{
			Target target;
			Writer writer = Writer::WorldPass;
			bool reread = false;  // a between-publishes check's copy, not a writer's publish
			std::uint64_t seq = 0;
			Sample sample;
			std::vector<RE::NiTransform> bones;
			bool hasBones = false;
			std::uint64_t countedSeq = 0;  // the record whose mismatch was counted last
			std::uint64_t dueJob = 0;      // the sampling job that compared it as due
		};

		struct Shard
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const RE::BSGeometry*, Record> records;
		};
		constexpr std::size_t kShards = 64;
		std::array<Shard, kShards> shards;

		Shard& ShardOf(const RE::BSGeometry* a_geometry)
		{
			return shards[(reinterpret_cast<std::uintptr_t>(a_geometry) >> 6) % kShards];
		}

		std::atomic<std::uint64_t> g_seq{ 0 };
		// The sampling job's window: records with lowSeq < seq <= highSeq were written since the last job. The chain writes it before
		// the items' loop reads it.
		std::uint64_t lowSeq = 0, highSeq = 0, jobs = 0;
		std::size_t idleCursor = 0;
		constexpr std::size_t kIdleShardsPerJob = 4;
		constexpr std::uint64_t kLineJobs = 600;

		struct Counts
		{
			std::atomic<std::uint64_t> publishes{ 0 }, changes{ 0 }, probes{ 0 }, probeMismatch{ 0 }, dueMatch{ 0 }, dueTransform{ 0 }, dueOther{ 0 },
				dueBones{ 0 }, windowTransform{ 0 }, windowBones{ 0 }, idleChecked{ 0 }, idleTransform{ 0 }, idleOther{ 0 };
		};
		std::array<Counts, kWriters> counts;
		std::atomic<std::uint64_t> dueChecked{ 0 }, dueUnpublished{ 0 }, dueRepeat{ 0 }, sampleJobs{ 0 };

		enum Class : std::size_t
		{
			kClassTransform,
			kClassOther,
			kClassBones,
			kClassIdle,
			kClassProbe,
			kClassUnpublished,
			kClasses
		};
		constexpr std::array<const char*, kClasses> kClassNames{ "due transform", "due other fields", "due bones", "not due (no key)", "between publishes",
			"due, never published" };
		std::mutex namesLock;
		std::array<ankerl::unordered_dense::map<std::string, std::uint64_t>, kClasses> names;
		std::array<std::array<std::uint32_t, kWriters>, kClasses> examples{};
		constexpr std::size_t kNamesPerClass = 512;
		constexpr std::uint32_t kExamplesPerWriter = 3;

		const RE::TESObjectREFR* OwnerOf(const RE::NiAVObject* a_object)
		{
			for (const RE::NiAVObject* at = a_object; at; at = at->parent)
				if (const auto* owner = at->GetUserData())
					return owner;
			return nullptr;
		}

		std::string OwnerName(const RE::NiAVObject* a_object)
		{
			const auto* owner = OwnerOf(a_object);
			if (!owner)
				return "(no reference)";
			const auto* base = owner->GetBaseObject();
			const char* name = base ? base->GetName() : nullptr;
			return fmt::format("{} {}", base ? RE::FormTypeToString(base->GetFormType()) : std::string_view("?"), name && *name ? name : "(unnamed)");
		}

		const char* NodeName(const RE::NiAVObject* a_object)
		{
			const char* name = a_object ? a_object->name.c_str() : nullptr;
			return name && *name ? name : "(unnamed)";
		}

		void Note(Class a_class, Writer a_writer, const std::string& a_name, const std::string& a_detail)
		{
			std::scoped_lock guard(namesLock);
			auto& tally = names[a_class];
			if (auto it = tally.find(a_name); it != tally.end())
				++it->second;
			else if (tally.size() < kNamesPerClass)
				tally.emplace(a_name, 1);
			else
				++tally["(more)"];
			const auto w = (std::min)(static_cast<std::size_t>(a_writer), kWriters - 1);
			auto& shown = examples[a_class][w];
			if (shown < kExamplesPerWriter) {
				++shown;
				logger::info("[DCLF] writer publish: {} after {}: {}{}", kClassNames[a_class], a_writer < Writer::kCount ? kNames[w] : "no publish", a_name, a_detail);
			}
		}

		bool CaptureBones(const RE::BSGeometry& a_geometry, std::vector<RE::NiTransform>& a_out)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			if (!skin || !skin->boneWorldTransforms || !skin->numMatrices) {
				a_out.clear();
				return false;
			}
			a_out.resize(skin->numMatrices);
			for (std::uint32_t i = 0; i < skin->numMatrices; ++i)
				a_out[i] = skin->boneWorldTransforms[i] ? *skin->boneWorldTransforms[i] : RE::NiTransform{};
			return true;
		}

		bool SameTransform(const Sample& a_a, const Sample& a_b, bool a_layer)
		{
			return std::memcmp(&a_a.row, &a_b.row, kTransformBytes) == 0 && (!a_layer || std::memcmp(&a_a.layer, &a_b.layer, kTransformBytes) == 0) &&
			       a_a.previousTransform == a_b.previousTransform && a_a.moving == a_b.moving && a_a.drawnIsWorld == a_b.drawnIsWorld;
		}

		bool SameOther(const Sample& a_a, const Sample& a_b, bool a_layer)
		{
			constexpr std::size_t kOther = sizeof(BindlessPlacement) - kTransformBytes;
			const auto* a = reinterpret_cast<const std::byte*>(&a_a.row) + kTransformBytes;
			const auto* b = reinterpret_cast<const std::byte*>(&a_b.row) + kTransformBytes;
			const auto* al = reinterpret_cast<const std::byte*>(&a_a.layer) + kTransformBytes;
			const auto* bl = reinterpret_cast<const std::byte*>(&a_b.layer) + kTransformBytes;
			return std::memcmp(a, b, kOther) == 0 && (!a_layer || std::memcmp(al, bl, kOther) == 0);
		}

		// The first bone that differs, or -1. A count change is bone 0.
		int FirstBoneDiff(const std::vector<RE::NiTransform>& a_live, const std::vector<RE::NiTransform>& a_published)
		{
			if (a_live.size() != a_published.size())
				return 0;
			for (std::size_t i = 0; i < a_live.size(); ++i)
				if (std::memcmp(&a_live[i], &a_published[i], sizeof(RE::NiTransform)) != 0)
					return static_cast<int>(i);
			return -1;
		}

		float Distance(const float (&a_a)[12], const float (&a_b)[12])
		{
			const float x = a_a[3] - a_b[3], y = a_a[7] - a_b[7], z = a_a[11] - a_b[11];
			return std::sqrt(x * x + y * y + z * z);
		}

		std::string BoneDetail(const RE::BSGeometry& a_geometry, int a_bone, const std::vector<RE::NiTransform>& a_live,
			const std::vector<RE::NiTransform>& a_published)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			const auto* bone = skin && skin->bones && a_bone >= 0 && static_cast<std::uint32_t>(a_bone) < skin->numMatrices ? skin->bones[a_bone] : nullptr;
			float moved = 0.0f;
			if (a_bone >= 0 && static_cast<std::size_t>(a_bone) < a_live.size() && static_cast<std::size_t>(a_bone) < a_published.size()) {
				const auto d = a_live[a_bone].translate - a_published[a_bone].translate;
				moved = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
			}
			return fmt::format(" (geometry {}, bone {} {}, moved {:.3f})", NodeName(&a_geometry), a_bone, NodeName(bone), moved);
		}

		thread_local Sample t_sample;
		thread_local std::vector<RE::NiTransform> t_bones;

		void PublishTarget(const Target& a_target, Writer a_writer, bool a_bones)
		{
			if (!a_target.geometry || !g_sample)
				return;
			// A write hook: its reads are on the writer's thread.
			const Engine::LiveReads::HookScope hook;
			g_sample(a_target, t_sample);
			const bool hasBones = a_bones && CaptureBones(*a_target.geometry, t_bones);
			const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
			auto& c = counts[static_cast<std::size_t>(a_writer)];
			c.publishes.fetch_add(1, std::memory_order_relaxed);
			auto& shard = ShardOf(a_target.geometry);
			std::scoped_lock guard(shard.lock);
			auto [it, inserted] = shard.records.try_emplace(a_target.geometry);
			auto& record = it->second;
			const bool changed = inserted || !SameTransform(record.sample, t_sample, a_target.layer) || (hasBones && FirstBoneDiff(t_bones, record.bones) >= 0);
			if (changed)
				c.changes.fetch_add(1, std::memory_order_relaxed);
			record.target = a_target;
			record.writer = a_writer;
			record.reread = false;
			record.seq = seq;
			record.sample = t_sample;
			record.hasBones = hasBones;
			if (hasBones)
				record.bones.swap(t_bones);
		}

		// CS_WRITER_OBSERVE: has anything changed since the last publish? A change there came from a writer CS does not hook.
		void ProbeTarget(const Target& a_target, Writer a_writer)
		{
			if (!a_target.geometry || !g_sample)
				return;
			g_sample(a_target, t_sample);
			const bool hasBones = CaptureBones(*a_target.geometry, t_bones);
			auto& shard = ShardOf(a_target.geometry);
			std::scoped_lock guard(shard.lock);
			const auto it = shard.records.find(a_target.geometry);
			if (it == shard.records.end())
				return;
			auto& record = it->second;
			auto& c = counts[static_cast<std::size_t>(record.writer)];
			c.probes.fetch_add(1, std::memory_order_relaxed);
			const bool transform = !SameTransform(record.sample, t_sample, a_target.layer);
			const int bone = record.hasBones && hasBones ? FirstBoneDiff(t_bones, record.bones) : -1;
			if (!transform && bone < 0)
				return;
			c.probeMismatch.fetch_add(1, std::memory_order_relaxed);
			const auto* geometry = a_target.geometry;
			if (bone >= 0) {
				const auto* skin = geometry->GetGeometryRuntimeData().skinInstance.get();
				const auto* node = skin && skin->bones && static_cast<std::uint32_t>(bone) < skin->numMatrices ? skin->bones[bone] : nullptr;
				Note(kClassProbe, record.writer, fmt::format("bone {}", NodeName(node)), BoneDetail(*geometry, bone, t_bones, record.bones) + " " + OwnerName(geometry));
			} else
				Note(kClassProbe, record.writer, fmt::format("{} / {}", OwnerName(geometry), NodeName(geometry)),
					fmt::format(" (moved {:.3f})", Distance(t_sample.row.world, record.sample.row.world)));
			// From here the record holds the value as of this check, so later counts measure only writes after it.
			record.writer = a_writer;
			record.reread = true;
			record.seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
			record.sample = t_sample;
			record.hasBones = hasBones;
			if (hasBones)
				record.bones.swap(t_bones);
		}

		template <class F>
		void ForTargets(const void* a_key, F&& a_visit)
		{
			if (!a_key)
				return;
			std::shared_lock guard(indexLock);
			if (const auto it = index.find(a_key); it != index.end())
				for (const auto& target : it->second)
					a_visit(target);
		}

		/** @brief Whether a mover is indexed under a_key. */
		bool Indexed(const void* a_key)
		{
			std::shared_lock guard(indexLock);
			return a_key && index.contains(a_key);
		}

		void PublishKey(const void* a_key, Writer a_writer)
		{
			ForTargets(a_key, [&](const Target& a_target) { PublishTarget(a_target, a_writer, true); });
		}

		void ProbeKey(const void* a_key, Writer a_writer)
		{
			ForTargets(a_key, [&](const Target& a_target) { ProbeTarget(a_target, a_writer); });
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
				std::atomic<std::uint64_t> records{ 0 }, geometries{ 0 }, paletteRows{ 0 }, nullBones{ 0 }, ns{ 0 };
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
			// world pass published it and with no SWF report. Actors with a skin under its marker publish again at the capture, after those
			// writes (PublishPhysicsActors). Filled by Publish, by form id.
			std::mutex physicsLock;
			ankerl::unordered_dense::set<RE::FormID> physicsActors;
			std::atomic<std::uint64_t> g_physicsPublished{ 0 };

			/** @brief Whether HDT-SMP is loaded. Asked first in game, after every plugin loaded. */
			bool SmpLoaded()
			{
				static const bool loaded = Compat::IsLoaded(Compat::Mod::HdtSmp);
				return loaded;
			}

			/**
			* @brief Whether HDT-SMP drives a_geometry's bones: a node from the geometry up to the actor's root carries its marker (the
			* "HDT Skinned Mesh Physics Object" string its armor, hair and cloth models hold). On the writer's thread.
			*/
			bool PhysicsDriven(const RE::BSGeometry& a_geometry, const RE::TESObjectREFR& a_actor)
			{
				static const RE::BSFixedString kMarker("HDT Skinned Mesh Physics Object");
				for (const RE::NiAVObject* node = &a_geometry; node; node = node->parent) {  // lifetime-ok: Publish's writer, after SkinBonesReadable put the geometry under a_actor's current 3D
					if (node->GetExtraData(kMarker))
						return true;
					if (Engine::Lifetime::ReferenceOf(*node) == &a_actor)
						break;
				}
				return false;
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
#pragma fp_contract(off)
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
			bool Palette(const RE::BSGeometry& a_geometry, ActorRecord& a_record, ActorGeometry& a_out, SourceCounts& a_counts)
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
				return true;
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
			* @brief a_actor's record: every geometry FrameValues draws of it (the move key index under the actor), sampled now. On the
			* thread that just wrote it, after the write.
			*/
			void Publish(const RE::TESObjectREFR* a_actor, ActorSource a_source)
			{
				if (!a_actor || !g_transform)
					return;
				// A write hook: its reads are on the writer's thread.
				const Engine::LiveReads::HookScope hook;
				static_assert(static_cast<std::size_t>(Times::Hook::Foreign) == static_cast<std::size_t>(ActorSource::Foreign));
				Times::HookTime time(static_cast<Times::Hook>(a_source));
				const auto start = std::chrono::steady_clock::now();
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
				const bool smp = SmpLoaded();
				bool physics = false;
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
							geometry.previousTransform = g_transform(*target, row, geometry.moving, geometry.drawnIsWorld);
							std::memcpy(geometry.transform, &row, sizeof(geometry.transform));
							// A geometry kept from the actor's earlier 3D names bones in that 3D's freed skeleton: no palette for it.
							geometry.bonesStale = target->GetGeometryRuntimeData().skinInstance && !Engine::Lifetime::SkinBonesReadable(*target, *a_actor);
							if (!geometry.bonesStale) {
								// An unbound bone marks it stale too: its skin is read again by the next publish.
								Palette(*target, *record, geometry, c);
								if (!geometry.bonesStale)
									SkinReplaced(*target, geometry, before, plannedPartition, plannedRows, otherPartition, otherRows);
								physics = physics || (smp && target->GetGeometryRuntimeData().skinInstance && PhysicsDriven(*target, *a_actor));
							}
						}
						if (surface) {
							static const std::shared_ptr<const void> none;
							geometry.surface = surface(*const_cast<RE::BSGeometry*>(target), before ? before->surface : none);
						}
					}
				}
				time.Enter(Times::HookPart::Rest);
				if (smp) {
					std::scoped_lock guard(physicsLock);
					if (physics)
						physicsActors.insert(record->formID);
					else
						physicsActors.erase(record->formID);
				}
				time.Enter(Times::HookPart::Read);
				Vitals(*a_actor, record->vitals);
				if (const auto bodies = g_bodies.load(std::memory_order_acquire); bodies)
					if (auto* actor = const_cast<RE::TESObjectREFR*>(a_actor)->As<RE::Actor>())
						record->hasBodies = bodies(*actor, record->bodies);
				time.Enter(Times::HookPart::Rest);
				c.records.fetch_add(1, std::memory_order_relaxed);
				c.geometries.fetch_add(record->geometries.size(), std::memory_order_relaxed);
				c.paletteRows.fetch_add(record->palette.size(), std::memory_order_relaxed);
				std::shared_ptr<const ActorRecord> published = std::move(record);
				{
					auto& shard = NewestOf(a_actor);
					std::scoped_lock guard(shard.lock);
					auto& slot = shard.actors[a_actor];
					if (!slot || slot->seq < published->seq)
						slot = published;
				}
				{
					const auto guard = Times::Locked(Times::Lock::ActorsPending, [] { return std::unique_lock(g_pending.lock); });
					(FrameAnchors::IsMainThread() ? g_pending.main : g_pending.lane).push_back(std::move(published));
				}
				c.ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
					std::memory_order_relaxed);
			}

			bool SameGeometries(const ActorRecord& a_a, const ActorRecord& a_b)
			{
				return std::ranges::equal(a_a.geometries, a_b.geometries, std::equal_to{}, &ActorGeometry::geometry, &ActorGeometry::geometry);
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
					if (!before || !SameGeometries(*before, *record)) {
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
						auto& shard = NewestOf(owner);
						std::scoped_lock guard(shard.lock);
						if (const auto kept = shard.actors.find(owner); kept != shard.actors.end() && kept->second->seq <= seq)
							shard.actors.erase(kept);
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
			* @brief Main thread, at the capture before HDT-SMP's read window closes (Simulation::Publication::SetBeforeCapture): the actors whose skins it
			* drives publish again, so the records hold its bones and not the world pass's. Their records are the main thread's, merged
			* at this capture's take.
			*/
			void PublishPhysicsActors()
			{
				if (!SmpLoaded())
					return;
				thread_local std::vector<RE::FormID> t_forms;
				{
					std::scoped_lock guard(physicsLock);
					t_forms.assign(physicsActors.begin(), physicsActors.end());
				}
				for (const RE::FormID form : t_forms) {
					auto* actor = RE::TESForm::LookupByID<RE::Actor>(form);
					if (!actor || !actor->Is3DLoaded()) {
						std::scoped_lock guard(physicsLock);
						physicsActors.erase(form);
						continue;
					}
					Publish(actor, ActorSource::Republish);
					g_physicsPublished.fetch_add(1, std::memory_order_relaxed);
				}
			}

			std::string Stats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				std::string out = fmt::format("{} takes, {} records merged, {} index rebuilds; dirty marks {} (other writers {}), republished {}; skins replaced outside the engine's writers {}; "
											  "removals skipped while another source keys the geometry {}",
					get(g_takes), get(g_merged), get(g_indexRebuilds), get(g_dirtyMarks), get(g_dirtyForeign), get(g_republished), get(g_skinsReplaced), get(g_unindexKept));
				if (SmpLoaded()) {
					std::size_t actors = 0;
					{
						std::scoped_lock guard(physicsLock);
						actors = physicsActors.size();
					}
					out += fmt::format("; HDT-SMP: {} actors with driven skins, republished at the capture {}", actors, get(g_physicsPublished));
				}
				for (std::size_t s = 0; s < kSources; ++s) {
					const auto& c = sourceCounts[s];
					const auto records = get(c.records);
					out += fmt::format("; {}: {} records, {} geometries, {} palette rows, {} null bones, publish {:.2f} us a record", kSourceNames[s], records,
						get(c.geometries), get(c.paletteRows), get(c.nullBones), records ? get(c.ns) / 1000.0 / records : 0.0);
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
				"cell-node" };

			std::atomic<std::uint64_t> g_seq{ 0 };

			// Records published since the last take: the lane's (sealed at the sync point) and the main thread's (taken at every take).
			// Geometries FrameValues stopped drawing, with the publish order at their removal.
			struct Pending
			{
				std::mutex lock;
				std::vector<std::pair<const RE::BSGeometry*, ObjectRecord>> lane, main;
				std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
				bool cleared = false;
			};
			Pending g_pending;

			// The table the last take made, and the version counter. Main thread.
			std::shared_ptr<const ObjectTable> g_table;
			std::uint64_t g_version = 0;

			struct SourceCounts
			{
				std::atomic<std::uint64_t> publishes{ 0 }, records{ 0 }, ns{ 0 };
			};
			std::array<SourceCounts, kSources> sourceCounts;
			std::atomic<std::uint64_t> g_takes{ 0 }, g_merged{ 0 }, g_mergedSame{ 0 }, g_copies{ 0 }, g_copiedRecords{ 0 }, g_removedApplied{ 0 };
			// Animated cell object update: jobs, Havok node writes inside them and outside, and the keys published at the jobs' ends.
			std::atomic<std::uint64_t> g_havokJobs{ 0 }, g_havokInJob{ 0 }, g_havokOutside{ 0 }, g_havokKeys{ 0 };
			std::atomic<std::uint64_t> g_readRows{ 0 }, g_markedChanged{ 0 }, g_markedAll{ 0 };

			thread_local std::vector<std::pair<const RE::BSGeometry*, ObjectRecord>> t_batch;

			/** @brief The movers a_key names that no actor owns, sampled now. On the thread that just wrote them, after the write. */
			void PublishKey(const void* a_key, ObjectSource a_source)
			{
				if (!a_key || !Actors::g_transform)
					return;
				// A write hook: its reads are on the writer's thread.
				const Engine::LiveReads::HookScope hook;
				constexpr auto kFirst = static_cast<std::size_t>(Times::Hook::GraphAnimation);
				static_assert(static_cast<std::size_t>(Times::Hook::CellNode) == kFirst + static_cast<std::size_t>(ObjectSource::CellNode));
				Times::HookTime time(static_cast<Times::Hook>(kFirst + static_cast<std::size_t>(a_source)));
				const auto start = std::chrono::steady_clock::now();
				auto& c = sourceCounts[static_cast<std::size_t>(a_source)];
				c.publishes.fetch_add(1, std::memory_order_relaxed);
				auto& batch = t_batch;
				batch.clear();
				// The order is taken before the rows are read: a write that ends before this read is in these records, and a writer still
				// writing publishes after it with a later order. Taken after the read, a slow read of a row another writer was changing could
				// come out newest.
				const auto seq = g_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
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
					for (const auto& target : it->second) {
						if (!target.geometry || target.actorID)
							continue;
						auto& [geometry, record] = batch.emplace_back();
						geometry = target.geometry;
						record.source = a_source;
						BindlessPlacement row;
						record.previousTransform = Actors::g_transform(*target.geometry, row, record.moving, record.drawnIsWorld);
						std::memcpy(record.transform, &row, sizeof(record.transform));
					}
				}
				time.Enter(Times::HookPart::Rest);
				if (batch.empty())
					return;
				const auto clock = FrameAnchors::IsMainThread() && Simulation::Lane::MainOnlyPass() ? Simulation::Publication::Clock::Main : Simulation::Publication::Clock::Lane;
				for (auto& entry : batch) {
					entry.second.seq = seq;
					entry.second.clock = clock;
				}
				{
					const auto guard = Times::Locked(Times::Lock::ObjectsPending, [] { return std::unique_lock(g_pending.lock); });
					auto& to = FrameAnchors::IsMainThread() ? g_pending.main : g_pending.lane;
					to.insert(to.end(), batch.begin(), batch.end());
				}
				c.records.fetch_add(batch.size(), std::memory_order_relaxed);
				c.ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
					std::memory_order_relaxed);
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

			std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Controller::kCount)> g_propertyPublishes{}, g_propertyNs{};
			std::atomic<std::uint64_t> g_propertiesRead{ 0 };
			constexpr std::array<const char*, static_cast<std::size_t>(Controller::kCount)> kControllerKindNames{ "lighting float", "lighting colour",
				"effect float", "effect colour" };

			// The values each property published last, the readers' source (latest wins). Most controller updates leave the shading
			// inputs as they were (a UV scroll, a colour at rest), and those publish nothing.
			struct LastShard
			{
				std::mutex lock;
				ankerl::unordered_dense::map<const RE::BSShaderProperty*, ControlledShading> values;
			};
			std::array<LastShard, kShards> g_lastProperties;
			std::atomic<std::uint64_t> g_propertiesUnchanged{ 0 };

			/** @brief A material controller's target published: on the controller's thread, after its update wrote. */
			void PublishProperty(const RE::BSShaderProperty* a_property, Controller a_controller)
			{
				Times::HookTime time(Times::Hook::Property);
				const auto start = std::chrono::steady_clock::now();
				const ControlledShading values = ReadControlledShading(*a_property, a_controller == Controller::EffectFloat || a_controller == Controller::EffectColour);
				{
					auto& shard = g_lastProperties[(reinterpret_cast<std::uintptr_t>(a_property) >> 6) % kShards];
					std::scoped_lock guard(shard.lock);
					auto [it, added] = shard.values.try_emplace(a_property, values);
					if (!added) {
						if (it->second == values) {
							g_propertiesUnchanged.fetch_add(1, std::memory_order_relaxed);
							return;
						}
						it->second = values;
					}
				}
				// The scene family's forward sort reads a Lighting property's material alpha.
				if (!values.effect) {
					time.Enter(Times::HookPart::Lane);
					ScenePublish::NoteMaterialAlpha(*a_property);
					time.Enter(Times::HookPart::Rest);
				}
				const auto k = static_cast<std::size_t>(a_controller);
				g_propertyPublishes[k].fetch_add(1, std::memory_order_relaxed);
				g_propertyNs[k].fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
					std::memory_order_relaxed);
			}

			// ---- Texcoord records: a material's two TexcoordOffset buffers after a controller wrote one. ----
			//
			// The Lighting float controller's types above 0x13 and the effect float controller's types from 6 write one texcoord
			// component into buffer (index ^ flip mode), the one readers do not read until the next flip. Each publish keeps both buffers and
			// the flip count it ran under. A reader that captured the index with a flip count takes the newest record stamped at or
			// before that count: that record's buffer at the index holds the value the index named then, even while the next step's
			// controllers write. Two records a material are kept, so a reader one flip behind the controllers still finds its record.
			struct TexcoordRecord
			{
				std::uint64_t flips = 0;  // Simulation::TextureFlips() at the publish; 0 for none
				float values[2][4]{};     // per buffer: offset x, y, scale x, y
			};
			struct TexcoordHistory
			{
				TexcoordRecord newest, older;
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
			// A record more flips older than this is not used: its controller stopped (the material reads the same in both buffers
			// then), or the material was freed and its address may hold another one.
			constexpr std::uint64_t kTexcoordStaleFlips = 4;
			std::atomic<std::uint64_t> g_texcoordPublishes{ 0 }, g_texcoordUnchanged{ 0 }, g_texcoordReads{ 0 }, g_texcoordOlder{ 0 }, g_texcoordTooNew{ 0 },
				g_texcoordStale{ 0 }, g_texcoordNs{ 0 };

			/** @brief A float controller's texcoord write published: on the controller's thread, after the write. */
			void PublishTexcoords(const RE::BSShaderProperty* a_property)
			{
				const auto* material = a_property->material;
				if (!material)
					return;
				const Times::HookTime time(Times::Hook::Texcoords);
				const auto start = std::chrono::steady_clock::now();
				struct Timed
				{
					std::chrono::steady_clock::time_point start;
					~Timed()
					{
						g_texcoordNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
							std::memory_order_relaxed);
					}
				} timed{ start };
				TexcoordRecord record;
				record.flips = Simulation::TextureFlips();
				for (std::size_t b = 0; b < 2; ++b) {
					record.values[b][0] = material->texCoordOffset[b].x;
					record.values[b][1] = material->texCoordOffset[b].y;
					record.values[b][2] = material->texCoordScale[b].x;
					record.values[b][3] = material->texCoordScale[b].y;
				}
				auto& shard = TexcoordShardOf(material);
				std::scoped_lock guard(shard.lock);
				auto& history = shard.materials[material];
				if (history.newest.flips == record.flips) {
					// Another component's controller in the same step: the newest record grows.
					history.newest = record;
				} else if (history.newest.flips && std::memcmp(history.newest.values, record.values, sizeof(record.values)) == 0 &&
						   std::memcmp(record.values[0], record.values[1], sizeof(record.values[0])) == 0) {
					// A controller at rest: both buffers hold its value. The record goes stale, and readers read the material, which no
					// controller changes.
					g_texcoordUnchanged.fetch_add(1, std::memory_order_relaxed);
					return;
				} else {
					history.older = history.newest;
					history.newest = record;
				}
				g_texcoordPublishes.fetch_add(1, std::memory_order_relaxed);
			}

			/** @brief The record a reader at a_flips takes, or null. Under the shard's lock. */
			const TexcoordRecord* TexcoordRecordAt(const TexcoordHistory& a_history, std::uint64_t a_flips)
			{
				const TexcoordRecord* record = nullptr;
				if (a_history.newest.flips && a_history.newest.flips <= a_flips)
					record = &a_history.newest;
				else if (a_history.older.flips && a_history.older.flips <= a_flips) {
					record = &a_history.older;
					g_texcoordOlder.fetch_add(1, std::memory_order_relaxed);
				} else if (a_history.older.flips || a_history.newest.flips) {
					// The reader is more than one record behind the controllers: the oldest kept is the nearest.
					record = a_history.older.flips ? &a_history.older : &a_history.newest;
					g_texcoordTooNew.fetch_add(1, std::memory_order_relaxed);
				}
				if (record && a_flips > record->flips && a_flips - record->flips > kTexcoordStaleFlips) {
					g_texcoordStale.fetch_add(1, std::memory_order_relaxed);
					return nullptr;
				}
				return record;
			}

			std::string TexcoordStats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				std::size_t materials = 0;
				for (auto& shard : g_texcoords) {
					std::scoped_lock guard(shard.lock);
					materials += shard.materials.size();
				}
				const auto calls = get(g_texcoordPublishes) + get(g_texcoordUnchanged);
				return fmt::format("; texcoords: {} publishes, {} unchanged, {:.2f} us a call, {} materials; read {} (older record {}, behind both {}, stale {})",
					get(g_texcoordPublishes), get(g_texcoordUnchanged), calls ? get(g_texcoordNs) / 1000.0 / calls : 0.0, materials, get(g_texcoordReads), get(g_texcoordOlder), get(g_texcoordTooNew),
					get(g_texcoordStale));
			}

			/**
			* @brief A material controller's update (NiTimeController slot 0x27), at its SWF call event's POST: its target (+0x38) is the
			* property it writes. Publishes the property.
			*/
			template <std::size_t N>
			void OnControllerUpdate(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
			{
				const auto* controller = SceneWriter::Arg<const std::byte*>(a_event, 0);
				if (!controller)
					return;
				const auto* target = *reinterpret_cast<const RE::BSShaderProperty* const*>(controller + 0x38);
				if (!target)
					return;
				PublishProperty(target, static_cast<Controller>(N));
				// The float controllers' texture transform types write one TexcoordOffset buffer (types above 0x13, effect types from 6).
				if constexpr (N == static_cast<std::size_t>(Controller::LightingFloat) || N == static_cast<std::size_t>(Controller::EffectFloat)) {
					const auto type = *reinterpret_cast<const std::uint32_t*>(controller + 0x50);
					if (N == static_cast<std::size_t>(Controller::LightingFloat) ? type > 0x13 : type >= 6)
						PublishTexcoords(target);
				}
			}

			std::string PropertyStats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				std::string out = fmt::format("; properties: {} unchanged, {} slots read from records", get(g_propertiesUnchanged), get(g_propertiesRead));
				for (std::size_t k = 0; k < g_propertyPublishes.size(); ++k) {
					const auto publishes = get(g_propertyPublishes[k]);
					if (!publishes)
						continue;
					out += fmt::format("; {}: {} publishes, {:.2f} us each", kControllerKindNames[k], publishes, get(g_propertyNs[k]) / 1000.0 / publishes);
				}
				return out;
			}

			/** @brief The objects family's SceneWriterFramework call events: the material controllers and Animated cell object update. */
			void SubscribeWriters()
			{
				struct Call
				{
					std::uint32_t hook;
					SWF_EventFn handler;
					std::uint32_t phases;
				};
				const Call calls[] = {
					{ SWF_HOOK_FLOAT_CONTROLLER_UPDATE, &OnControllerUpdate<0>, SWF_PHASE_POST },
					{ SWF_HOOK_COLOR_CONTROLLER_UPDATE, &OnControllerUpdate<1>, SWF_PHASE_POST },
					{ SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE, &OnControllerUpdate<2>, SWF_PHASE_POST },
					{ SWF_HOOK_EFFECT_COLOR_CONTROLLER_UPDATE, &OnControllerUpdate<3>, SWF_PHASE_POST },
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

			/** @brief a_geometry left the index at record order a_seq: the next seal drops records not newer than that. */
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
				for (auto& shard : g_lastProperties) {
					std::scoped_lock guard(shard.lock);
					shard.values.clear();
				}
				for (auto& shard : g_texcoords) {
					std::scoped_lock guard(shard.lock);
					shard.materials.clear();
				}
			}

			/**
			* @brief The family's take (Simulation::Publication::Hooks). A take between seals copies only the main-thread map and the
			* removals; a seal folds the lane's records, the main map and the removals into the sealed map. Main thread.
			*/
			std::shared_ptr<const void> Take(bool a_seal, std::uint64_t)
			{
				Times::SealTime time(Times::SealPart::ObjectsTaken, a_seal);
				g_takes.fetch_add(1, std::memory_order_relaxed);
				std::vector<std::pair<const RE::BSGeometry*, ObjectRecord>> merge;
				std::vector<std::pair<const RE::BSGeometry*, std::uint64_t>> removed;
				bool cleared = false;
				{
					std::scoped_lock guard(g_pending.lock);
					if (a_seal)
						merge.swap(g_pending.lane);
					removed.swap(g_pending.removed);
					merge.insert(merge.end(), g_pending.main.begin(), g_pending.main.end());
					g_pending.main.clear();
					cleared = std::exchange(g_pending.cleared, false);
				}
				if (!g_table || cleared) {
					auto empty = std::make_shared<ObjectTable>();
					empty->sealed = std::make_shared<const ObjectTable::Records>();
					empty->main = std::make_shared<const ObjectTable::Records>();
					empty->removed = std::make_shared<const ObjectTable::Removed>();
					empty->changed = std::make_shared<const std::vector<const RE::BSGeometry*>>();
					empty->after = g_table ? g_table->version : 0;
					empty->version = ++g_version;
					g_table = std::move(empty);
				}
				time.Enter(Times::SealPart::ObjectsCopied);
				const auto old = g_table;
				const bool fold = a_seal && (!old->main->empty() || !old->removed->empty());
				if (merge.empty() && removed.empty() && !fold)
					return g_table;
				auto changed = std::make_shared<std::vector<const RE::BSGeometry*>>();
				std::shared_ptr<ObjectTable::Records> sealed, main;
				std::shared_ptr<ObjectTable::Removed> gone;
				if (a_seal) {
					// Lane records go straight into the sealed map; the main map and the removals since the last seal fold in.
					sealed = std::make_shared<ObjectTable::Records>(*old->sealed);
					g_copies.fetch_add(1, std::memory_order_relaxed);
					g_copiedRecords.fetch_add(sealed->size(), std::memory_order_relaxed);
					for (const auto& [geometry, record] : *old->main)
						if (auto& slot = (*sealed)[geometry]; slot.seq < record.seq)
							slot = record;
					main = std::make_shared<ObjectTable::Records>();
					gone = std::make_shared<ObjectTable::Removed>(*old->removed);
				} else {
					main = std::make_shared<ObjectTable::Records>(*old->main);
					gone = std::make_shared<ObjectTable::Removed>(*old->removed);
				}
				time.Enter(Times::SealPart::ObjectsMerged);
				for (const auto& [geometry, seq] : removed)
					if (auto& at = (*gone)[geometry]; at < seq)
						at = seq;
				auto& target = a_seal ? *sealed : *main;
				for (auto& [geometry, record] : merge) {
					auto& slot = target[geometry];
					if (slot.seq > record.seq)
						continue;
					// A record equal to the one it replaces (a banner republished at rest) changes no row: its mover does not come due.
					const bool same = slot.seq && std::memcmp(slot.transform, record.transform, sizeof(record.transform)) == 0 &&
					                  slot.previousTransform == record.previousTransform && slot.moving == record.moving && slot.drawnIsWorld == record.drawnIsWorld;
					slot = record;
					g_merged.fetch_add(1, std::memory_order_relaxed);
					if (same)
						g_mergedSame.fetch_add(1, std::memory_order_relaxed);
					else
						changed->push_back(geometry);
				}
				time.Enter(Times::SealPart::ObjectsFinished);
				if (a_seal) {
					// A geometry FrameValues no longer draws leaves the map, unless a record published after its removal names it again.
					for (const auto& [geometry, seq] : *gone)
						if (const auto it = sealed->find(geometry); it != sealed->end() && it->second.seq <= seq) {
							sealed->erase(it);
							g_removedApplied.fetch_add(1, std::memory_order_relaxed);
						}
					gone->clear();
				}
				std::ranges::sort(*changed);
				changed->erase(std::ranges::unique(*changed).begin(), changed->end());
				auto table = std::make_shared<ObjectTable>();
				table->sealed = sealed ? std::shared_ptr<const ObjectTable::Records>(std::move(sealed)) : old->sealed;
				table->main = std::move(main);
				table->removed = std::move(gone);
				table->changed = std::move(changed);
				table->after = old->version;
				table->version = ++g_version;
				g_table = std::move(table);
				return g_table;
			}

			std::string Stats()
			{
				const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
				const auto takes = get(g_takes), copies = get(g_copies);
				std::string out = fmt::format("{} takes, {} records merged ({} equal to the one replaced), {} sealed copies ({:.0f} records each), {} removals applied; "
											  "Animated cell object update: {} jobs, {} Havok node writes inside, {} outside, {} keys published at the end",
					takes, get(g_merged), get(g_mergedSame), copies, copies ? double(get(g_copiedRecords)) / copies : 0.0, get(g_removedApplied), get(g_havokJobs), get(g_havokInJob),
					get(g_havokOutside), get(g_havokKeys));
				if (g_table)
					out += fmt::format("; {} sealed records, {} main", g_table->sealed->size(), g_table->main->size());
				for (std::size_t s = 0; s < kSources; ++s) {
					const auto& c = sourceCounts[s];
					const auto publishes = get(c.publishes);
					if (!publishes)
						continue;
					out += fmt::format("; {}: {} publishes, {} records, {:.2f} us a publish", kSourceNames[s], publishes, get(c.records), get(c.ns) / 1000.0 / publishes);
				}
				out += fmt::format("; read: rows from records {}, due on a changed record {}, full marks {}", get(g_readRows), get(g_markedChanged), get(g_markedAll));
				out += PropertyStats();
				out += TexcoordStats();
				return out;
			}
		}

		/** The player's third-person 3D update in Non render-safe AI (SE 39446 / AE 40522 +0x94: NiAVObject::Update on the root). */
		struct PlayerThirdPersonUpdate
		{
			static void thunk(RE::NiAVObject* a_root, RE::NiUpdateData* a_data)
			{
				func(a_root, a_data);
				if (auto* player = RE::PlayerCharacter::GetSingleton(); player)
					PublishKey(player, Writer::PlayerThird);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// NiAVObject::Update's callers on NPC 3D roots, by return address (image offset). A small open table, never cleared.
		constexpr std::size_t kCallers = 64;
		std::array<std::atomic<std::uintptr_t>, kCallers> callerSites{};
		std::array<std::atomic<std::uint64_t>, kCallers> callerCounts{};

		// The hook a caller came through, in the key's top bits.
		constexpr std::array<const char*, 6> kCallerHooks{ "Update", "NiNode down", "NiNode selected", "fade down", "fade selected", "its caller" };
		constexpr unsigned kHookShift = 56;

		// NPC root passes before this update's render-safe barrier (list 3 and list 4's head) and after it.
		std::atomic<std::uint64_t> passesBeforeBarrier{ 0 }, passesAfterBarrier{ 0 };

		void NoteCaller(std::uintptr_t a_return, std::uintptr_t a_hook = 0, bool a_pass = true)
		{
			if (a_pass) {
				const bool before = Scheduling::EngineJobs::RenderSafeRounds() < Scheduling::EngineJobs::FrameRounds();
				(before ? passesBeforeBarrier : passesAfterBarrier).fetch_add(1, std::memory_order_relaxed);
			}
			const auto offset = (a_return - REL::Module::get().base()) | (a_hook << kHookShift);
			for (std::size_t i = (offset >> 2) % kCallers, n = 0; n < kCallers; ++n, i = (i + 1) % kCallers) {
				auto seen = callerSites[i].load(std::memory_order_relaxed);
				if (seen == 0 && callerSites[i].compare_exchange_strong(seen, offset, std::memory_order_relaxed))
					seen = offset;
				if (seen == offset) {
					callerCounts[i].fetch_add(1, std::memory_order_relaxed);
					return;
				}
			}
		}

		/**
		* NiAVObject::Update (SE 68900 / AE 70251) through SWF_HOOK_OBJECT_UPDATE's POST, on the writer's thread after its write: an actor's 3D
		* root updated by any caller outside the actor's own publishing writers publishes the actor (the main thread's records reach the next
		* frame's take, and the sync point publishes it again, which also sees geometries FrameValues lists later). Any other node publishes
		* what is under it: the task pool's 3D tasks and a flickering light's update move the root's bound and the lights under it.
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
				ScenePublish::PublishBounds(owner);
			else if (object)
				ScenePublish::PublishPlacementsUnder(object);
		}

		/** NiAVObject::Update (SE 68900 / AE 70251) in CS_WRITER_OBSERVE: the census of who updates NPC roots, by return address. */
		struct ObjectUpdate
		{
			static void thunk(RE::NiAVObject* a_object, RE::NiUpdateData* a_data)
			{
				func(a_object, a_data);
				auto* owner = a_object ? a_object->GetUserData() : nullptr;
				const bool actorRoot = owner && owner->GetFormType() == RE::FormType::ActorCharacter && owner->Get3D() == a_object;
				const bool npcRoot = actorRoot && !owner->IsPlayerRef();
				Simulation::Lane::NoteSceneWrite(npcRoot, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				if (!npcRoot)
					return;
				NoteCaller(reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				PublishKey(owner, Writer::ActorUpdate);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* A node pass's body (UpdateDownwardPass, slot 0x2C, or UpdateSelectedDownwardPass, slot 0x2D, of NiNode or BSFadeNode) on an
		* NPC's 3D root: the census of who updates NPC world transforms, and an actor-update publish after it.
		*/
		template <std::uintptr_t Hook>
		struct NodePass
		{
			using Fn = void (*)(RE::NiAVObject*, RE::NiUpdateData*, std::uint32_t);
			static void thunk(RE::NiAVObject* a_object, RE::NiUpdateData* a_data, std::uint32_t a_arg)
			{
				reinterpret_cast<Fn>(func)(a_object, a_data, a_arg);
				auto* owner = a_object->GetUserData();
				// Every node of an actor's skeleton names the actor, so only its 3D root counts.
				const bool npcRoot = owner && owner->GetFormType() == RE::FormType::ActorCharacter && !owner->IsPlayerRef() && owner->Get3D() == a_object;
				Simulation::Lane::NoteSceneWrite(npcRoot, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				if (!npcRoot)
					return;
				NoteCaller(reinterpret_cast<std::uintptr_t>(_ReturnAddress()), Hook);
				// The caller's caller names the engine job that updates the NPC (a stack walk).
				void* frames[2]{};
				if (::RtlCaptureStackBackTrace(1, 2, frames, nullptr) == 2)
					NoteCaller(reinterpret_cast<std::uintptr_t>(frames[1]), 5, false);
				PublishKey(owner, Writer::ActorUpdate);
			}
			static inline std::uintptr_t func = 0;
			static void Attach(std::uintptr_t a_body)
			{
				func = a_body;
				if (stl::detour_attach(reinterpret_cast<PVOID*>(&func), reinterpret_cast<PVOID>(&thunk)) != NO_ERROR)
					SKSE::stl::report_and_fail("writer publish: a node pass detour failed");
			}
		};

		void AttachNodePasses()
		{
			const auto* node = reinterpret_cast<const std::uintptr_t*>(RE::VTABLE_NiNode[0].address());
			const auto* fade = reinterpret_cast<const std::uintptr_t*>(RE::VTABLE_BSFadeNode[0].address());
			NodePass<1>::Attach(node[0x2C]);
			NodePass<2>::Attach(node[0x2D]);
			if (fade[0x2C] != node[0x2C])
				NodePass<3>::Attach(fade[0x2C]);
			if (fade[0x2D] != node[0x2D])
				NodePass<4>::Attach(fade[0x2D]);
		}
	}

	bool Observing()
	{
		return Observe();
	}

	void Install()
	{
		if (!Observing() || REL::Module::IsVR())
			return;
		const auto call = REL::RelocationID(39446, 40522).address() + 0x94;
		if (*reinterpret_cast<const std::uint8_t*>(call) != 0xE8)
			SKSE::stl::report_and_fail("writer publish: the player's 3D update (SE 39446 / AE 40522) has no call at +0x94");
		stl::write_thunk_call<PlayerThirdPersonUpdate>(call);
		stl::detour_thunk<ObjectUpdate>(REL::RelocationID(68900, 70251));
		AttachNodePasses();
		// The run's totals: the periodic lines miss the jobs after the last one.
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLines()); });
		const bool cbpc = Compat::IsLoaded(Compat::Mod::Cbpc), smp = Compat::IsLoaded(Compat::Mod::HdtSmp);
		logger::info("[DCLF] writer publish: observing; the player's and NPCs' 3D updates are hooked; physics plugins loaded: CBPC {}, HDT-SMP {}", cbpc, smp);
	}

	void SetSampler(SampleFn a_sample)
	{
		g_sample = a_sample;
	}

	std::uint64_t Index(std::span<const void* const> a_keys, const Target& a_target)
	{
		std::uint64_t generation;
		{
			const auto guard = Times::Locked(Times::Lock::IndexChanged, [] { return std::unique_lock(indexLock); });
			for (const void* key : a_keys)
				index[key].push_back(a_target);
			if (a_target.geometry && !a_keys.empty())
				keyedTargets[a_target.geometry] += static_cast<std::uint32_t>(a_keys.size());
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
				it->second -= std::min(it->second, erased);
				keyed = it->second != 0;
				if (!keyed)
					keyedTargets.erase(it);
			}
			// Read after the erase, under the lock. A writer has its order before it lets go of the index's lock, so a record that saw
			// the geometry is not newer than this removal.
			actorSeq = Actors::g_seq.load(std::memory_order_acquire);
			objectSeq = Objects::g_seq.load(std::memory_order_acquire);
		}
		// Another source still keys the geometry: its records stay. A removal now would drop it from the actor table's geometry index
		// for good, because the actor's next records list the same geometries and the merge rebuilds the index only on a change.
		if (keyed) {
			g_unindexKept.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		Actors::Removed(a_geometry, actorSeq);
		Objects::Removed(a_geometry, objectSeq);
		auto& shard = ShardOf(a_geometry);
		std::scoped_lock guard(shard.lock);
		shard.records.erase(a_geometry);
	}

	std::uint64_t IndexGeneration()
	{
		std::shared_lock guard(indexLock);
		return indexGeneration;
	}

	void Clear()
	{
		Actors::Cleared();
		Objects::Cleared();
		{
			std::unique_lock guard(indexLock);
			index.clear();
			keyedTargets.clear();
			++indexGeneration;
		}
		for (auto& shard : shards) {
			std::scoped_lock guard(shard.lock);
			shard.records.clear();
		}
	}

	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind)
	{
		if (!a_key)
			return;
		Objects::OnMoved(a_key, a_swfWriter, a_keyKind);
		if (!Observing())
			return;
		switch (a_swfWriter) {
		case SWF_MOVE_ANIMATION_GRAPH_PLACE:
			ProbeKey(a_key, Writer::GraphPlace);
			return;
		case SWF_MOVE_GRAPH_ANIMATION:
			// A non-actor reference's animation (banners, mill wheels, effects): it moves the world transforms of its 3D. The check first
			// finds what changed since the last publish, this call included; the publish then holds what the call left.
			ProbeKey(a_key, Writer::GraphAnimation);
			PublishKey(a_key, Writer::GraphAnimation);
			return;
		case SWF_MOVE_REFERENCE_3D_POSITION:
			PublishKey(a_key, Writer::Reference3D);
			return;
		case SWF_MOVE_PROJECTILE_3D:
			PublishKey(a_key, Writer::Projectile);
			return;
		case SWF_MOVE_SELECTIVE_UPDATE:
			PublishKey(a_key, Writer::WorldPass);
			// The Dynamic node's pass: each child is a reference's 3D root (or an unowned node), and the pass just updated it.
			if (a_keyKind == SWF_MOVED_KEY_NODE)
				if (auto* node = const_cast<RE::NiAVObject*>(static_cast<const RE::NiAVObject*>(a_key))->AsNode())
					for (const auto& child : Engine::Children(*node))
						if (const auto* object = child.get()) {
							const void* owner = object->GetUserData();
							PublishKey(owner ? owner : object, Writer::WorldPass);
						}
			return;
		default:
			return;
		}
	}

	void OnReservedMove(const void* a_key)
	{
		if (a_key)
			Objects::PublishKey(a_key, ObjectSource::FeatureMove);
	}

	void OnHavokNode(const RE::NiAVObject* a_node)
	{
		if (!a_node)
			return;
		Objects::OnHavokNode(a_node);
		if (!Observing())
			return;
		PublishKey(a_node, Writer::HavokNode);
		if (const auto* owner = OwnerOf(a_node))
			PublishKey(owner, Writer::HavokNode);
	}

	void BeginSample()
	{
		if (!Observing())
			return;
		lowSeq = highSeq;
		highSeq = g_seq.load(std::memory_order_acquire);
		++jobs;
		sampleJobs.fetch_add(1, std::memory_order_relaxed);
		// Cumulative, so a run's last lines are its totals.
		if (jobs % kLineJobs == 0)
			logger::info("{}", StatsLines());
	}

	void ObserveDue(const Target& a_target, bool a_mover)
	{
		if (!Observing() || !a_target.geometry || !g_sample)
			return;
		dueChecked.fetch_add(1, std::memory_order_relaxed);
		Sample live;
		g_sample(a_target, live);
		std::vector<RE::NiTransform> bones;
		const bool hasBones = CaptureBones(*a_target.geometry, bones);
		auto& shard = ShardOf(a_target.geometry);
		std::unique_lock guard(shard.lock);
		const auto it = shard.records.find(a_target.geometry);
		if (it == shard.records.end()) {
			guard.unlock();
			// A new or settling item that no writer moved has no record, which is expected. A mover is due because a key named it.
			if (a_mover) {
				dueUnpublished.fetch_add(1, std::memory_order_relaxed);
				Note(kClassUnpublished, Writer::kCount, fmt::format("{} / {}", OwnerName(a_target.geometry), NodeName(a_target.geometry)), "");
			}
			return;
		}
		auto& record = it->second;
		record.dueJob = jobs;
		const auto w = static_cast<std::size_t>(record.writer);
		auto& c = counts[w];
		const bool transform = !SameTransform(record.sample, live, a_target.layer);
		const bool other = !SameOther(record.sample, live, a_target.layer);
		const int bone = record.hasBones && hasBones ? FirstBoneDiff(bones, record.bones) : -1;
		if (!transform && !other && bone < 0) {
			c.dueMatch.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (record.countedSeq == record.seq) {
			dueRepeat.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		record.countedSeq = record.seq;
		// A record written since the last sampling job could stand in for this job's read; an older one could not.
		const bool inWindow = !record.reread && record.seq > lowSeq && record.seq <= highSeq;
		if (inWindow && transform)
			c.windowTransform.fetch_add(1, std::memory_order_relaxed);
		if (inWindow && bone >= 0)
			c.windowBones.fetch_add(1, std::memory_order_relaxed);
		const auto writer = record.writer;
		const auto published = record.sample;
		const auto publishedBones = bone >= 0 ? record.bones : std::vector<RE::NiTransform>{};
		guard.unlock();
		const auto* geometry = a_target.geometry;
		const auto name = fmt::format("{} / {}", OwnerName(geometry), NodeName(geometry));
		if (transform) {
			c.dueTransform.fetch_add(1, std::memory_order_relaxed);
			Note(kClassTransform, writer, name, fmt::format(" (moved {:.3f})", Distance(live.row.world, published.row.world)));
		}
		if (other) {
			c.dueOther.fetch_add(1, std::memory_order_relaxed);
			Note(kClassOther, writer, name, "");
		}
		if (bone >= 0) {
			c.dueBones.fetch_add(1, std::memory_order_relaxed);
			const auto* skin = geometry->GetGeometryRuntimeData().skinInstance.get();
			const auto* node = skin && skin->bones && static_cast<std::uint32_t>(bone) < skin->numMatrices ? skin->bones[bone] : nullptr;
			Note(kClassBones, writer, fmt::format("bone {}", NodeName(node)), BoneDetail(*geometry, bone, bones, publishedBones) + " " + OwnerName(geometry));
		}
	}

	void ObserveIdle()
	{
		if (!Observing() || !g_sample)
			return;
		Sample live;
		for (std::size_t n = 0; n < kIdleShardsPerJob; ++n) {
			auto& shard = shards[idleCursor];
			idleCursor = (idleCursor + 1) % kShards;
			std::scoped_lock guard(shard.lock);
			for (auto& [geometry, record] : shard.records) {
				if (record.dueJob == jobs)
					continue;
				auto& c = counts[static_cast<std::size_t>(record.writer)];
				c.idleChecked.fetch_add(1, std::memory_order_relaxed);
				g_sample(record.target, live);
				const bool transform = !SameTransform(record.sample, live, record.target.layer);
				const bool other = !SameOther(record.sample, live, record.target.layer);
				if ((!transform && !other) || record.countedSeq == record.seq)
					continue;
				record.countedSeq = record.seq;
				if (transform)
					c.idleTransform.fetch_add(1, std::memory_order_relaxed);
				else
					c.idleOther.fetch_add(1, std::memory_order_relaxed);
				Note(kClassIdle, record.writer, fmt::format("{}{} / {}", transform ? "" : "(other fields) ", OwnerName(geometry), NodeName(geometry)),
					transform ? fmt::format(" (moved {:.3f})", Distance(live.row.world, record.sample.row.world)) : std::string{});
			}
		}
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
					 "the sync point's republish, and with HDT-SMP the capture's republish of the actors whose skins it drives");
	}

	const ActorTable* ReadActors(const Simulation::Publication::Step* a_step)
	{
		return a_step ? a_step->Table<ActorTable>() : nullptr;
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

	const ObjectRecord* ObjectTable::Find(const RE::BSGeometry* a_geometry) const
	{
		const ObjectRecord* best = nullptr;
		for (const auto* map : { sealed.get(), main.get() })
			if (map)
				if (const auto it = map->find(a_geometry); it != map->end() && (!best || best->seq < it->second.seq))
					best = &it->second;
		// A geometry FrameValues stopped drawing since the last seal: its older records may name another object at a reused address.
		if (best && removed && !removed->empty())
			if (const auto it = removed->find(a_geometry); it != removed->end() && best->seq <= it->second)
				return nullptr;
		return best;
	}

	void InstallObjects()
	{
		using Simulation::Publication::Family;
		Simulation::Publication::RegisterFamily(Family::Objects, { .take = &Objects::Take, .stats = &Objects::Stats });
		logger::info("[SimPub] objects: publishing at graph animation, the cells' world pass, reference moves and projectiles (SWF moved events), at "
					 "Animated cell object update's end and after the material controllers' updates (SWF call events)");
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

	bool NewestProperty(const RE::BSShaderProperty* a_property, ControlledShading& a_out)
	{
		auto& shard = Objects::g_lastProperties[(reinterpret_cast<std::uintptr_t>(a_property) >> 6) % kShards];
		std::scoped_lock guard(shard.lock);
		const auto it = shard.values.find(a_property);
		if (it == shard.values.end())
			return false;
		a_out = it->second;
		return true;
	}

	bool TexcoordsAt(const RE::BSShaderMaterial* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, std::array<float, 4>& a_out)
	{
		if (!a_flips)
			return false;  // a frame capture with no flip count (not sampled)
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		const auto it = shard.materials.find(a_material);
		if (it == shard.materials.end())
			return false;
		const auto* record = Objects::TexcoordRecordAt(it->second, a_flips);
		if (!record)
			return false;
		std::memcpy(a_out.data(), record->values[a_buffer & 1], sizeof(float) * 4);
		Objects::g_texcoordReads.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	int TexcoordBuffersDiffer(const RE::BSShaderMaterial* a_material)
	{
		auto& shard = Objects::TexcoordShardOf(a_material);
		std::scoped_lock guard(shard.lock);
		const auto it = shard.materials.find(a_material);
		if (it == shard.materials.end() || !it->second.newest.flips)
			return -1;
		const auto& values = it->second.newest.values;
		return std::memcmp(values[0], values[1], sizeof(values[0])) != 0 ? 1 : 0;
	}

	void NotePropertyRead()
	{
		Objects::g_propertiesRead.fetch_add(1, std::memory_order_relaxed);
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

	std::string StatsLines()
	{
		if (!Observing())
			return {};
		const auto get = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
		std::string out = fmt::format("[DCLF] writer publish: {} sampling jobs; due movers checked {}, never published {}, repeats {}", get(sampleJobs), get(dueChecked),
			get(dueUnpublished), get(dueRepeat));
		for (std::size_t w = 0; w < kWriters; ++w) {
			const auto& c = counts[w];
			if (!get(c.publishes) && !get(c.probes) && !get(c.dueMatch) && !get(c.idleChecked))
				continue;
			out += fmt::format(
				"; {}: published {} (changed {}), checked between publishes {} (changed {}), due match {}, due mismatch transform {} other {} bones {} (written since the last job: transform {} bones {}), "
				"not due checked {} (transform {} other {})",
				kNames[w], get(c.publishes), get(c.changes), get(c.probes), get(c.probeMismatch), get(c.dueMatch), get(c.dueTransform), get(c.dueOther),
				get(c.dueBones), get(c.windowTransform), get(c.windowBones), get(c.idleChecked), get(c.idleTransform), get(c.idleOther));
		}
		std::vector<std::pair<std::uint64_t, std::uintptr_t>> sites;
		for (std::size_t i = 0; i < kCallers; ++i)
			if (const auto site = callerSites[i].load(std::memory_order_relaxed))
				sites.emplace_back(callerCounts[i].load(std::memory_order_relaxed), site);
		if (!sites.empty()) {
			std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			out += fmt::format("\n[DCLF] writer publish: NPC root updates {} before the update's render-safe barrier, {} after; callers (return address, image offset):",
				passesBeforeBarrier.load(std::memory_order_relaxed), passesAfterBarrier.load(std::memory_order_relaxed));
			for (const auto& [count, site] : sites)
				out += fmt::format(" {} +{:#x} x{};", kCallerHooks[(site >> kHookShift) % kCallerHooks.size()], site & ((std::uintptr_t(1) << kHookShift) - 1), count);
		}
		std::scoped_lock guard(namesLock);
		for (std::size_t k = 0; k < kClasses; ++k) {
			if (names[k].empty())
				continue;
			std::vector<std::pair<std::uint64_t, std::string_view>> top;
			for (const auto& [name, count] : names[k])
				top.emplace_back(count, name);
			std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			out += fmt::format("\n[DCLF] writer publish names, {} ({} names):", kClassNames[k], names[k].size());
			for (std::size_t i = 0; i < std::min<std::size_t>(top.size(), 10); ++i)
				out += fmt::format(" {} x{};", top[i].second, top[i].first);
		}
		return out;
	}
}
