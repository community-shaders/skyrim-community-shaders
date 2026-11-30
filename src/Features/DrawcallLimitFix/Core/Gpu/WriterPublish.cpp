// Writers publish (B3): each value writer copies the rows of what it moved into a record per geometry; the sampling job can
// collect them, and observe mode compares them with the live reads. See WriterPublish.h and docs/development/plans/rw-b3.md.

#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"

#include "RenderGraph/Switches.h"
#include "Scheduling/EngineJobs.h"
#include "Testing/Testing.h"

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
#include <vector>

namespace DCLF::WriterPublish
{
	namespace
	{
		constexpr std::array<const char*, kWriters> kNames{ "graph-place", "reference-3d", "graph-animation", "world-pass", "projectile", "havok-node",
			"player-3d", "actor-update" };
		// The row's transform part: world, previousWorld and bound. sunEntry, lodFadeNode and forwardSort follow.
		constexpr std::size_t kTransformBytes = offsetof(BindlessPlacement, sunEntry);
		static_assert(kTransformBytes == 112);

		constexpr bool IsValueWriter(Writer a_writer)
		{
			return a_writer != Writer::GraphPlace;
		}

		struct Mode
		{
			bool observe = false;
			std::array<bool, kWriters> collect{};
			bool any = false;
			bool anyCollect = false;
		};

		const Mode& GetMode()
		{
			static const Mode mode = [] {
				Mode m;
				m.observe = Switches::On("CS_WRITER_OBSERVE");
				// Unset: the writers observe mode found no mismatch for in any run (rw-b3.md). "none" turns collect off.
				auto names = Switches::List("CS_WRITER_COLLECT");
				if (!Switches::IsSet("CS_WRITER_COLLECT"))
					names = { "actor-update", "graph-animation", "reference-3d" };
				for (const auto& name : names) {
					bool known = false;
					for (std::size_t w = 0; w < kWriters; ++w)
						if ((name == kNames[w] || name == "all") && IsValueWriter(static_cast<Writer>(w))) {
							m.collect[w] = true;
							known = true;
						}
					if (!known && name != "none")
						logger::warn("[DCLF] writer publish: CS_WRITER_COLLECT names {}, which is no value writer (graph-animation, reference-3d, world-pass, projectile, havok-node, player-3d, actor-update, all)", name);
				}
				m.anyCollect = std::ranges::any_of(m.collect, [](bool a_on) { return a_on; });
				m.any = m.observe || m.anyCollect;
				return m;
			}();
			return mode;
		}

		SampleFn g_sample = nullptr;

		// The index: move key -> the movers it names. The chain writes it, the writers read it.
		std::shared_mutex indexLock;
		ankerl::unordered_dense::map<const void*, std::vector<Target>> index;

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
				dueBones{ 0 }, windowTransform{ 0 }, windowBones{ 0 }, idleChecked{ 0 }, idleTransform{ 0 }, idleOther{ 0 }, collected{ 0 }, collectedStale{ 0 };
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
			kClassStale,
			kClasses
		};
		constexpr std::array<const char*, kClasses> kClassNames{ "due transform", "due other fields", "due bones", "not due (no key)", "between publishes",
			"due, never published", "collected but stale" };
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

		// Observe mode: has anything changed since the last publish? A change there came from a writer CS does not hook.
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

		void PublishKey(const void* a_key, Writer a_writer)
		{
			const bool bones = Observing();
			ForTargets(a_key, [&](const Target& a_target) { PublishTarget(a_target, a_writer, bones); });
		}

		void ProbeKey(const void* a_key, Writer a_writer)
		{
			ForTargets(a_key, [&](const Target& a_target) { ProbeTarget(a_target, a_writer); });
		}

		bool Wanted(Writer a_writer)
		{
			const auto& mode = GetMode();
			return mode.observe || mode.collect[static_cast<std::size_t>(a_writer)];
		}

		/** The player's third-person 3D update in Non render-safe AI (SE 39446 / AE 40522 +0x94: NiAVObject::Update on the root). */
		struct PlayerThirdPersonUpdate
		{
			static void thunk(RE::NiAVObject* a_root, RE::NiUpdateData* a_data)
			{
				func(a_root, a_data);
				if (auto* player = RE::PlayerCharacter::GetSingleton(); player && Wanted(Writer::PlayerThird))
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

		/** NiAVObject::Update (SE 68900 / AE 70251): an NPC's 3D root updated by any caller publishes as actor-update. */
		struct ObjectUpdate
		{
			static void thunk(RE::NiAVObject* a_object, RE::NiUpdateData* a_data)
			{
				func(a_object, a_data);
				auto* owner = a_object ? a_object->GetUserData() : nullptr;
				if (!owner || owner->GetFormType() != RE::FormType::ActorCharacter || owner->IsPlayerRef() || owner->Get3D() != a_object)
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
				if (!owner || owner->GetFormType() != RE::FormType::ActorCharacter || owner->IsPlayerRef() || owner->Get3D() != a_object)
					return;
				NoteCaller(reinterpret_cast<std::uintptr_t>(_ReturnAddress()), Hook);
				// The caller's caller names the engine job that updates the NPC (observe mode only: a stack walk).
				if (Observing()) {
					void* frames[2]{};
					if (::RtlCaptureStackBackTrace(1, 2, frames, nullptr) == 2)
						NoteCaller(reinterpret_cast<std::uintptr_t>(frames[1]), 5, false);
				}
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

	const char* NameOf(Writer a_writer)
	{
		return a_writer < Writer::kCount ? kNames[static_cast<std::size_t>(a_writer)] : "?";
	}

	bool Observing()
	{
		return GetMode().observe;
	}

	bool Collects(Writer a_writer)
	{
		return a_writer < Writer::kCount && GetMode().collect[static_cast<std::size_t>(a_writer)];
	}

	bool Publishing()
	{
		return GetMode().any;
	}

	void Install()
	{
		if (!Publishing() || REL::Module::IsVR())
			return;
		const auto call = REL::RelocationID(39446, 40522).address() + 0x94;
		if (*reinterpret_cast<const std::uint8_t*>(call) != 0xE8)
			SKSE::stl::report_and_fail("writer publish: the player's 3D update (SE 39446 / AE 40522) has no call at +0x94");
		stl::write_thunk_call<PlayerThirdPersonUpdate>(call);
		if (Wanted(Writer::ActorUpdate))
		{
			stl::detour_thunk<ObjectUpdate>(REL::RelocationID(68900, 70251));
			AttachNodePasses();
		}
		// The run's totals: the periodic lines miss the jobs after the last one.
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLines()); });
		std::string collected;
		for (std::size_t w = 0; w < kWriters; ++w)
			if (GetMode().collect[w])
				collected += fmt::format("{}{}", collected.empty() ? "" : ", ", kNames[w]);
		const bool cbpc = ::GetModuleHandleW(L"cbp.dll") != nullptr, smp = ::GetModuleHandleW(L"hdtSMP64.dll") != nullptr;
		logger::info("[DCLF] writer publish: on (observe {}, collect: {}); the player's 3D update is hooked; physics plugins loaded: CBPC {}, HDT-SMP {}",
			Observing(), collected.empty() ? "none" : collected, cbpc, smp);
	}

	void SetSampler(SampleFn a_sample)
	{
		g_sample = a_sample;
	}

	void Index(std::span<const void* const> a_keys, const Target& a_target)
	{
		if (!Publishing())
			return;
		std::unique_lock guard(indexLock);
		for (const void* key : a_keys)
			index[key].push_back(a_target);
	}

	void Unindex(std::span<const void* const> a_keys, const RE::BSGeometry* a_geometry)
	{
		if (!Publishing())
			return;
		{
			std::unique_lock guard(indexLock);
			for (const void* key : a_keys)
				if (const auto it = index.find(key); it != index.end()) {
					std::erase_if(it->second, [&](const Target& a_target) { return a_target.geometry == a_geometry; });
					if (it->second.empty())
						index.erase(it);
				}
		}
		auto& shard = ShardOf(a_geometry);
		std::scoped_lock guard(shard.lock);
		shard.records.erase(a_geometry);
	}

	void Clear()
	{
		if (!Publishing())
			return;
		{
			std::unique_lock guard(indexLock);
			index.clear();
		}
		for (auto& shard : shards) {
			std::scoped_lock guard(shard.lock);
			shard.records.clear();
		}
	}

	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind)
	{
		if (!Publishing() || !a_key)
			return;
		switch (a_swfWriter) {
		case SWF_MOVE_ANIMATION_GRAPH_PLACE:
			if (Observing())
				ProbeKey(a_key, Writer::GraphPlace);
			return;
		case SWF_MOVE_GRAPH_ANIMATION:
			// A non-actor reference's animation (banners, mill wheels, effects): it moves the world transforms of its 3D. The check first
			// finds what changed since the last publish, this call included; the publish then holds what the call left.
			if (Observing())
				ProbeKey(a_key, Writer::GraphAnimation);
			if (Wanted(Writer::GraphAnimation))
				PublishKey(a_key, Writer::GraphAnimation);
			return;
		case SWF_MOVE_REFERENCE_3D_POSITION:
			if (Wanted(Writer::Reference3D))
				PublishKey(a_key, Writer::Reference3D);
			return;
		case SWF_MOVE_PROJECTILE_3D:
			if (Wanted(Writer::Projectile))
				PublishKey(a_key, Writer::Projectile);
			return;
		case SWF_MOVE_SELECTIVE_UPDATE:
			if (!Wanted(Writer::WorldPass))
				return;
			PublishKey(a_key, Writer::WorldPass);
			// The Dynamic node's pass: each child is a reference's 3D root (or an unowned node), and the pass just updated it.
			if (a_keyKind == SWF_MOVED_KEY_NODE)
				if (auto* node = const_cast<RE::NiAVObject*>(static_cast<const RE::NiAVObject*>(a_key))->AsNode())
					for (const auto& child : node->GetChildren())
						if (const auto* object = child.get()) {
							const void* owner = object->GetUserData();
							PublishKey(owner ? owner : object, Writer::WorldPass);
						}
			return;
		default:
			return;
		}
	}

	void OnHavokNode(const RE::NiAVObject* a_node)
	{
		if (!a_node || !Wanted(Writer::HavokNode))
			return;
		PublishKey(a_node, Writer::HavokNode);
		if (const auto* owner = OwnerOf(a_node))
			PublishKey(owner, Writer::HavokNode);
	}

	void BeginSample()
	{
		if (!Publishing())
			return;
		lowSeq = highSeq;
		highSeq = g_seq.load(std::memory_order_acquire);
		++jobs;
		sampleJobs.fetch_add(1, std::memory_order_relaxed);
		// Cumulative, so a run's last lines are its totals.
		if (jobs % kLineJobs == 0)
			logger::info("{}", StatsLines());
	}

	bool Collected(const RE::BSGeometry& a_geometry, Sample& a_out)
	{
		if (!GetMode().anyCollect)
			return false;
		auto& shard = ShardOf(&a_geometry);
		std::scoped_lock guard(shard.lock);
		const auto it = shard.records.find(&a_geometry);
		if (it == shard.records.end())
			return false;
		const auto& record = it->second;
		if (record.reread || record.seq <= lowSeq || record.seq > highSeq || !Collects(record.writer))
			return false;
		a_out = record.sample;
		counts[static_cast<std::size_t>(record.writer)].collected.fetch_add(1, std::memory_order_relaxed);
		return true;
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
		// A record written since the last sampling job is what collect would take; an older one is never collected.
		const bool inWindow = !record.reread && record.seq > lowSeq && record.seq <= highSeq;
		const bool collectedNow = inWindow && Collects(record.writer);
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
		// Collect takes only the transform half, so only a transform mismatch drew a stale row.
		if (collectedNow && transform) {
			c.collectedStale.fetch_add(1, std::memory_order_relaxed);
			Note(kClassStale, writer, name, "");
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

	std::string StatsLines()
	{
		if (!Publishing())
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
				"not due checked {} (transform {} other {}), collected {} (stale {})",
				kNames[w], get(c.publishes), get(c.changes), get(c.probes), get(c.probeMismatch), get(c.dueMatch), get(c.dueTransform), get(c.dueOther),
				get(c.dueBones), get(c.windowTransform), get(c.windowBones), get(c.idleChecked), get(c.idleTransform), get(c.idleOther), get(c.collected), get(c.collectedStale));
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
