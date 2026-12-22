#include "PoseCapture.h"

#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Observe/PoseEvents.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Publication.h"
#include "Utils/Hash.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <TlHelp32.h>

namespace PoseCapture
{
	namespace
	{
		namespace WP = SceneRenderer::WriterPublish;
		namespace Events = DCLF::Diagnostics;

		std::atomic<bool> g_recording{ false };

		// poses.bin: the header, then chunks of a tag byte, a u32 payload length and the payload. docs/development/diagnostic-capture.md
		// documents every tag.
		constexpr char kMagic[8] = { 'C', 'S', 'P', 'O', 'S', 'E', 'S', '\0' };
		constexpr std::uint32_t kVersion = 1;
		enum Tag : std::uint8_t
		{
			kActor = 1,
			kBone = 2,
			kBoneName = 3,
			kMesh = 4,
			kSkin = 5,
			kSample = 6,
			kBlock = 7,
			kRender = 8,
			kUpdate = 9,
			kWatchSlot = 10,
			kWatchHit = 11,
			kFrameName = 12,
			kFault = 13,
			kSummary = 14,
		};
		// A sample's stage: the record sources in WriterPublish::ActorSource's order, then the snapshot's capture.
		constexpr std::uint8_t kStageCapture = 4;

		constexpr std::size_t kMaxActors = 16;
		constexpr float kRange = 4096.0f;  // from the player, game units
		constexpr std::size_t kMaxBytes = 384ull << 20;
		constexpr std::uint32_t kFloatsPerBone = 13;  // NiTransform: rotation rows, translation, scale
		constexpr std::uint32_t kPlayer = 0x14;
		constexpr std::size_t kRecentHashes = 16;
		constexpr std::uint32_t kFaultAfterUpdates = 120;
		constexpr std::uint32_t kRearmUpdates = 120;
		constexpr std::size_t kStaleRenders = 30;

		/** @brief A palette block of a recorded skin. */
		struct Block
		{
			std::uint32_t offset = 0;
			std::uint32_t rows = 0;
			std::uint32_t skin = 0;
		};

		// A render's block's flags in the file.
		enum BlockFlags : std::uint8_t
		{
			kBlending = 1 << 0,       // a presentation blend entry drew it
			kFirstPerson = 1 << 1,    // a first-person member, placed by the render's eye
			kTurned = 1 << 2,         // the player's body turned by the drawn camera
			kMatchesLerp = 1 << 3,    // the uploaded rows are the blend of the two samples at alpha
			kMatchesNewest = 1 << 4,  // the uploaded rows are the entry's newest sample
			kRowsStored = 1 << 5,     // the rows follow
			kFaulted = 1 << 6,        // the palette fault test changed these rows
			kPivots = 1 << 7,         // the blend turned each bone's rows about the bone
		};

		struct Bone
		{
			std::uintptr_t world = 0;  // the world transform's address: a tree entry's or a node's
			bool named = false;
		};
		struct Actor
		{
			std::uint32_t id = 0;
			std::uint32_t formID = 0;
			const void* ref = nullptr;
			std::vector<Bone> bones;
			ankerl::unordered_dense::map<std::uintptr_t, std::uint32_t> boneOf;
			std::vector<std::array<std::uint32_t, kFloatsPerBone>> last;  // each bone's last written words, which the next sample XORs with
			std::vector<std::uint32_t> stamp;                             // the sample that took each bone last
			std::uint32_t stamps = 0;
			ankerl::unordered_dense::map<std::string, std::uint32_t> named;  // bone name -> id, once resolved
			bool pendingNames = false;
		};
		struct SkinKey
		{
			const void* geometry;
			const void* partition;
			const void* instance;
			bool operator==(const SkinKey&) const = default;
		};
		struct SkinKeyHash
		{
			std::size_t operator()(const SkinKey& a_key) const noexcept
			{
				return static_cast<std::size_t>(Util::Fnv1a{}.Mix(a_key.geometry).Mix(a_key.partition).Mix(a_key.instance).Value());
			}
		};
		struct Skin
		{
			std::uint32_t actor = 0;
			std::vector<std::uint32_t> bones;  // actor bone ids, in the skin's bone order
			std::deque<std::uint64_t> recent;  // the last record palettes' hashes
		};
		struct MeshKey
		{
			const void* partition;
			const void* data;
			bool operator==(const MeshKey&) const = default;
		};
		struct MeshKeyHash
		{
			std::size_t operator()(const MeshKey& a_key) const noexcept { return static_cast<std::size_t>(Util::Fnv1a{}.Mix(a_key.partition).Mix(a_key.data).Value()); }
		};

		enum class Fault : std::uint8_t
		{
			None,
			Bone,
			Palette
		};

		// The hardware watch of the player's named bones.
		constexpr std::size_t kSlots = 4;
		constexpr std::size_t kFrames = 6;
		constexpr std::size_t kMaxHits = 1u << 16;
		struct Hit
		{
			std::uint32_t update = 0;
			std::uint32_t slot = 0;
			std::uint32_t thread = 0;
			float value = 0.0f;
			std::array<std::uint64_t, kFrames> frames{};
		};
		struct Watch
		{
			std::vector<std::string> names;  // the bones to watch, from CS_CAPTURE_BONE_WATCH
			std::array<std::atomic<std::uintptr_t>, kSlots> address{};
			std::array<std::uint32_t, kSlots> bone{};
			std::array<std::uint8_t, kSlots> local{};
			std::atomic<bool> active{ false };   // hits are kept
			std::atomic<bool> handler{ false };  // the vectored handler is installed (never removed)
			std::atomic<std::uint32_t> hits{ 0 };
			std::vector<Hit> ring;  // kMaxHits, allocated at Begin
			std::uint32_t armedUpdate = 0;
			std::array<std::uintptr_t, kSlots> armed{};
			std::mutex armLock;
			std::condition_variable armWake;
			bool armRequested = false;
			std::array<std::uintptr_t, kSlots> armTo{};
			std::optional<std::thread> armer;
			std::atomic<std::uint64_t> arms{ 0 }, armedThreads{ 0 };
		};

		struct State
		{
			std::mutex lock;
			std::vector<std::byte> out;
			bool full = false;
			std::uint32_t update = 0;
			ankerl::unordered_dense::map<const void*, Actor> actors;
			std::uint32_t actorCount = 0;
			ankerl::unordered_dense::map<MeshKey, std::uint32_t, MeshKeyHash> meshes;
			ankerl::unordered_dense::map<SkinKey, std::uint32_t, SkinKeyHash> skinOf;
			ankerl::unordered_dense::map<std::pair<const void*, const void*>, std::uint32_t, decltype([](const std::pair<const void*, const void*>& a_key) noexcept {
				return static_cast<std::size_t>(Util::Fnv1a{}.Mix(a_key.first).Mix(a_key.second).Value());
			})>
				skinByGeometry;  // (geometry, partition) -> the newest skin id
			std::vector<Skin> skins;
			ankerl::unordered_dense::map<std::uint32_t, Block> blocks;  // by offset
			bool haveFocus = false;
			RE::NiPoint3 focus{};  // the player's last recorded position
			// The render being written, apart: other threads write their chunks meanwhile.
			std::vector<std::byte> render;
			// Counts for the summary.
			std::array<std::uint64_t, 5> samples{};
			std::uint64_t renders = 0, renderBlocksTotal = 0, rowsStored = 0, missingVertices = 0;
			ankerl::unordered_dense::set<const void*> refused;  // actors out of range or past kMaxActors at some record
			// The fault test.
			Fault fault = Fault::None;
			std::uint32_t faultUpdate = 0;
			bool faultDone = false;
			std::uint32_t faultSkin = ~0u;
			std::uint32_t faultOffset = ~0u;           // the block whose rows this render draws wrong
			std::deque<std::vector<float>> faultRows;  // the fault skin's uploaded rows, newest last
			// The hooks' cost.
			std::atomic<std::uint64_t> recordNs{ 0 }, captureNs{ 0 }, blockNs{ 0 }, renderNs{ 0 }, recordMaxNs{ 0 }, captureMaxNs{ 0 }, renderMaxNs{ 0 };
			std::atomic<std::uint64_t> recordCalls{ 0 }, renderCalls{ 0 };
		};
		State& S()
		{
			static State state;
			return state;
		}
		Watch& W()
		{
			static Watch watch;
			return watch;
		}

		std::uint64_t Now() { return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()); }

		void NoteMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			for (auto max = a_max.load(std::memory_order_relaxed); a_value > max && !a_max.compare_exchange_weak(max, a_value, std::memory_order_relaxed);) {}
		}

		/** @brief Times a hook into a total and a maximum. */
		struct Timed
		{
			std::atomic<std::uint64_t>& total;
			std::atomic<std::uint64_t>* max;
			std::uint64_t start = Now();
			~Timed()
			{
				const auto spent = Now() - start;
				total.fetch_add(spent, std::memory_order_relaxed);
				if (max)
					NoteMax(*max, spent);
			}
		};

		// ---- Writing chunks. Under State::lock. ----

		void Put(std::vector<std::byte>& a_out, const void* a_data, std::size_t a_size)
		{
			const auto* bytes = static_cast<const std::byte*>(a_data);
			a_out.insert(a_out.end(), bytes, bytes + a_size);
		}
		template <class T>
		void Put(std::vector<std::byte>& a_out, const T& a_value)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			Put(a_out, &a_value, sizeof(T));
		}
		void PutString(std::vector<std::byte>& a_out, std::string_view a_text)
		{
			const auto size = static_cast<std::uint16_t>(std::min<std::size_t>(a_text.size(), 0xFFFF));
			Put(a_out, size);
			Put(a_out, a_text.data(), size);
		}
		/** @brief Opens a chunk: its length is filled in by Close. */
		std::size_t Open(std::vector<std::byte>& a_out, Tag a_tag)
		{
			Put(a_out, static_cast<std::uint8_t>(a_tag));
			Put(a_out, std::uint32_t{ 0 });
			return a_out.size();
		}
		void Close(std::vector<std::byte>& a_out, std::size_t a_at)
		{
			const auto length = static_cast<std::uint32_t>(a_out.size() - a_at);
			std::memcpy(a_out.data() + a_at - sizeof(std::uint32_t), &length, sizeof(length));
		}
		/** @brief Whether more may be written. Past kMaxBytes the section stops growing and says so. */
		bool Room(State& a_s)
		{
			if (!a_s.full && a_s.out.size() > kMaxBytes)
				a_s.full = true;
			return !a_s.full;
		}

		/**
		 * @brief Writes a_words (whole 32-bit words) as 4 byte planes: every word's lowest byte, then the next. A transform's high bytes change
		 * least, so after the XOR with the last sample they are mostly zero and the zip's deflate takes them.
		 */
		void PutPlanes(std::vector<std::byte>& a_out, std::span<const std::uint32_t> a_words)
		{
			const auto at = a_out.size();
			a_out.resize(at + a_words.size() * 4);
			auto* dst = a_out.data() + at;
			for (std::size_t p = 0; p < 4; ++p)
				for (std::size_t i = 0; i < a_words.size(); ++i)
					*dst++ = static_cast<std::byte>((a_words[i] >> (8 * p)) & 0xFF);
		}

		std::string NameOf(const RE::TESObjectREFR& a_actor)
		{
			const char* name = const_cast<RE::TESObjectREFR&>(a_actor).GetName();
			return name ? name : "";
		}

		/** @brief a_skin's mesh id, written once per partition and skin data: bind transforms, vertices and triangles. Under the lock. */
		std::uint32_t MeshOf(State& a_s, const RE::BSGeometry& a_geometry, const RE::NiSkinInstance& a_skin)
		{
			const auto* data = a_skin.skinData.get();
			const auto* partition = a_skin.skinPartition.get();
			const MeshKey key{ partition, data };
			if (const auto it = a_s.meshes.find(key); it != a_s.meshes.end())
				return it->second;
			const auto id = static_cast<std::uint32_t>(a_s.meshes.size());
			a_s.meshes.emplace(key, id);
			auto& out = a_s.out;
			const auto at = Open(out, kMesh);
			Put(out, id);
			const std::uint32_t bones = data ? data->GetBoneCount() : 0u;
			Put(out, bones);
			for (std::uint32_t b = 0; b < bones; ++b)
				Put(out, &data->GetBoneDataSkinToBone(b), kFloatsPerBone * sizeof(float));
			// The vertices as CS draws them: the partitions share one vertex buffer, whose CPU copy every partition's renderer data holds.
			const RE::BSGraphics::TriShape* shape = partition && partition->numPartitions ? partition->partitions[0].buffData : nullptr;
			const std::uint64_t desc = shape ? std::bit_cast<std::uint64_t>(shape->vertexDesc) : 0u;
			const std::uint32_t stride = static_cast<std::uint32_t>(desc & 0xFu) * 4u;
			const std::uint32_t vertices = partition && shape && shape->rawVertexData && stride ? partition->vertexCount : 0u;
			if (!vertices)
				++a_s.missingVertices;
			Put(out, desc);
			Put(out, vertices);
			Put(out, stride);
			if (vertices)
				Put(out, shape->rawVertexData, std::size_t(vertices) * stride);
			// A dynamic shape (a face with its morphs) keeps its positions apart, a float4 each, and its vertices have none: they are taken
			// as they are now, under the shape's lock as its writers hold it.
			std::uint32_t dynamicCount = 0;
			auto* dynamic = const_cast<RE::BSGeometry&>(a_geometry).AsDynamicTriShape();
			std::optional<RE::BSSpinLockGuard> guard;
			if (dynamic) {
				auto& data = dynamic->GetDynamicTrishapeRuntimeData();
				guard.emplace(data.lock);
				if (data.dynamicData && vertices && data.dataSize >= vertices * 16u)
					dynamicCount = vertices;
			}
			Put(out, dynamicCount);
			if (dynamicCount)
				Put(out, dynamic->GetDynamicTrishapeRuntimeData().dynamicData, std::size_t(dynamicCount) * 16);
			guard.reset();
			const std::uint32_t partitions = partition ? partition->numPartitions : 0u;
			Put(out, partitions);
			for (std::uint32_t p = 0; p < partitions; ++p) {
				const auto& part = partition->partitions[p];
				// The index list the partition draws (its renderer data's), into the shared vertices. Its triList counts in the
				// partition's own vertex map.
				const std::uint16_t* indices = part.buffData ? part.buffData->rawIndexData : nullptr;
				const std::uint32_t triangles = indices ? part.triangles : 0u;
				Put(out, triangles);
				if (triangles)
					Put(out, indices, std::size_t(triangles) * 3 * sizeof(std::uint16_t));
				const std::uint16_t partBones = part.bones ? part.numBones : 0u;
				Put(out, partBones);
				if (partBones)
					Put(out, part.bones, std::size_t(partBones) * sizeof(std::uint16_t));
			}
			Close(out, at);
			return id;
		}

		/** @brief a_actor's bone id for a world transform address; new ones are written and wait for their name. Under the lock. */
		std::uint32_t BoneOf(State& a_s, Actor& a_actor, std::uintptr_t a_world)
		{
			if (const auto it = a_actor.boneOf.find(a_world); it != a_actor.boneOf.end())
				return it->second;
			const auto id = static_cast<std::uint32_t>(a_actor.bones.size());
			a_actor.bones.push_back({ a_world, false });
			a_actor.boneOf.emplace(a_world, id);
			a_actor.last.emplace_back();
			a_actor.stamp.push_back(0);
			a_actor.pendingNames = true;
			const auto at = Open(a_s.out, kBone);
			Put(a_s.out, a_actor.id);
			Put(a_s.out, id);
			Put(a_s.out, static_cast<std::uint64_t>(a_world));
			Close(a_s.out, at);
			return id;
		}

		/**
		 * @brief a_geometry's skin id in a_actor, written the first time: its mesh and its bones. ~0 without readable skin data. Under the
		 * lock, with the geometry's bones readable (WriterPublish's index lock, SkinBonesReadable).
		 */
		std::uint32_t SkinOf(State& a_s, Actor& a_actor, const RE::BSGeometry& a_geometry)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			const auto* data = skin ? skin->skinData.get() : nullptr;
			if (!data || !skin->boneWorldTransforms || !data->GetBoneCount())
				return ~0u;
			const SkinKey key{ &a_geometry, skin->skinPartition.get(), skin };
			if (const auto it = a_s.skinOf.find(key); it != a_s.skinOf.end())
				return it->second;
			const std::uint32_t bones = data->GetBoneCount();
			for (std::uint32_t b = 0; b < bones; ++b)
				if (!skin->boneWorldTransforms[b])
					return ~0u;
			const auto mesh = MeshOf(a_s, a_geometry, *skin);
			const auto id = static_cast<std::uint32_t>(a_s.skins.size());
			auto& entry = a_s.skins.emplace_back();
			entry.actor = a_actor.id;
			entry.bones.reserve(bones);
			for (std::uint32_t b = 0; b < bones; ++b)
				entry.bones.push_back(BoneOf(a_s, a_actor, reinterpret_cast<std::uintptr_t>(skin->boneWorldTransforms[b])));
			a_s.skinOf.emplace(key, id);
			a_s.skinByGeometry[{ &a_geometry, skin->skinPartition.get() }] = id;
			auto& out = a_s.out;
			const auto at = Open(out, kSkin);
			Put(out, id);
			Put(out, a_actor.id);
			Put(out, mesh);
			Put(out, a_s.update);
			Put(out, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&a_geometry)));
			PutString(out, a_geometry.name.c_str());
			Put(out, bones);
			Put(out, entry.bones.data(), entry.bones.size() * sizeof(std::uint32_t));
			Close(out, at);
			return id;
		}

		struct SampledSkin
		{
			std::uint32_t skin;
			std::uint8_t flags;  // 1: its bones were not readable, no pose
			std::uint64_t palette;
			const RE::NiSkinInstance* instance;
		};

		/** @brief Writes a pose: the skins' bones' world transforms now. Under the lock, with the bones readable. */
		void WriteSample(State& a_s, Actor& a_actor, std::uint8_t a_stage, std::uint64_t a_seq, std::uint8_t a_clock, const RE::NiPoint3& a_position,
			std::span<const SampledSkin> a_skins)
		{
			thread_local std::vector<std::uint32_t> t_ids, t_words;
			t_ids.clear();
			t_words.clear();
			const auto stamp = ++a_actor.stamps;
			for (const auto& skin : a_skins) {
				if (skin.flags & 1)
					continue;
				const auto& bones = a_s.skins[skin.skin].bones;
				for (std::size_t b = 0; b < bones.size(); ++b) {
					const auto id = bones[b];
					if (a_actor.stamp[id] == stamp)
						continue;
					a_actor.stamp[id] = stamp;
					t_ids.push_back(id);
					std::array<std::uint32_t, kFloatsPerBone> words;
					std::memcpy(words.data(), skin.instance->boneWorldTransforms[b], sizeof(words));
					auto& last = a_actor.last[id];
					for (std::size_t w = 0; w < kFloatsPerBone; ++w) {
						t_words.push_back(words[w] ^ last[w]);
						last[w] = words[w];
					}
				}
			}
			auto& out = a_s.out;
			const auto at = Open(out, kSample);
			Put(out, a_s.update);
			Put(out, a_stage);
			Put(out, a_clock);
			Put(out, a_seq);
			Put(out, a_actor.id);
			Put(out, Now());
			Put(out, a_position);
			Put(out, static_cast<std::uint16_t>(a_skins.size()));
			for (const auto& skin : a_skins) {
				Put(out, skin.skin);
				Put(out, skin.flags);
				Put(out, skin.palette);
			}
			Put(out, static_cast<std::uint32_t>(t_ids.size()));
			Put(out, t_ids.data(), t_ids.size() * sizeof(std::uint32_t));
			PutPlanes(out, t_words);
			Close(out, at);
			++a_s.samples[std::min<std::size_t>(a_stage, a_s.samples.size() - 1)];
		}

		/** @brief The recorded actor a record or the capture names, made on its first record within range. Under the lock. */
		Actor* ActorOf(State& a_s, const RE::TESObjectREFR& a_ref, const RE::NiPoint3& a_position, bool a_create)
		{
			if (const auto it = a_s.actors.find(&a_ref); it != a_s.actors.end())
				return it->second.formID == a_ref.GetFormID() ? &it->second : nullptr;
			if (!a_create)
				return nullptr;
			const bool player = a_ref.GetFormID() == kPlayer;
			if (!player && (a_s.actors.size() >= kMaxActors || (a_s.haveFocus && a_s.focus.GetDistance(a_position) > kRange))) {
				a_s.refused.insert(&a_ref);
				return nullptr;
			}
			auto& actor = a_s.actors[&a_ref];
			actor.id = a_s.actorCount++;
			actor.formID = a_ref.GetFormID();
			actor.ref = &a_ref;
			auto& out = a_s.out;
			const auto at = Open(out, kActor);
			Put(out, actor.id);
			Put(out, actor.formID);
			Put(out, static_cast<std::uint8_t>(player));
			PutString(out, NameOf(a_ref));
			Close(out, at);
			return &actor;
		}

		// ---- Bone names, at the capture, on the main thread. ----

		struct Found
		{
			std::string name;
			std::uintptr_t parent = 0;
			std::uint8_t kind = 0;  // 1 a flattened tree's entry, 2 a node
		};

		/** @brief Every node and flattened bone tree entry under a_root, by world transform address. Main thread. */
		void Walk(const RE::NiAVObject* a_root, ankerl::unordered_dense::map<std::uintptr_t, Found>& a_out)
		{
			std::vector<const RE::NiAVObject*> stack{ a_root };
			while (!stack.empty()) {
				const auto* object = stack.back();
				stack.pop_back();
				if (!object)
					continue;
				auto* node = const_cast<RE::NiAVObject*>(object)->AsNode();
				if (!node)
					continue;
				a_out.try_emplace(reinterpret_cast<std::uintptr_t>(&node->world),
					Found{ node->name.c_str(), node->parent ? reinterpret_cast<std::uintptr_t>(&node->parent->world) : 0u, 2 });
				if (auto* tree = netimmerse_cast<RE::BSFlattenedBoneTree*>(node)) {
					const auto& data = tree->GetRuntimeData();
					for (std::uint32_t i = 0; data.boneEntries && i < data.numBones; ++i) {
						const auto& entry = data.boneEntries[i];
						const std::int16_t parent = entry.parentIndex;
						const std::uintptr_t parentWorld = parent >= 0 && static_cast<std::uint32_t>(parent) < i ? reinterpret_cast<std::uintptr_t>(&data.boneEntries[parent].world) :
						                                                                                           reinterpret_cast<std::uintptr_t>(&tree->world);
						a_out.insert_or_assign(reinterpret_cast<std::uintptr_t>(&entry.world), Found{ entry.nodeName.c_str(), parentWorld, 1 });
					}
				}
				for (const auto& child : SceneRenderer::Engine::Children(*node))
					stack.push_back(child.get());
			}
		}

		/** @brief Names a_actor's new bones and adds their ancestors. Under the lock, with a_found walked on the main thread. */
		void NameBones(State& a_s, Actor& a_actor, const ankerl::unordered_dense::map<std::uintptr_t, Found>& a_found)
		{
			for (std::uint32_t id = 0; id < a_actor.bones.size(); ++id) {
				if (a_actor.bones[id].named)
					continue;
				a_actor.bones[id].named = true;
				const auto it = a_found.find(a_actor.bones[id].world);
				const Found none{ "", 0, 0 };
				const auto& found = it != a_found.end() ? it->second : none;
				// The parent joins the table: ancestors of a skin's bones are named and kept, whether or not a skin names them.
				std::int32_t parent = -1;
				if (found.parent && a_found.contains(found.parent))
					parent = static_cast<std::int32_t>(BoneOf(a_s, a_actor, found.parent));
				if (!found.name.empty())
					a_actor.named.insert_or_assign(found.name, id);
				auto& out = a_s.out;
				const auto at = Open(out, kBoneName);
				Put(out, a_actor.id);
				Put(out, id);
				Put(out, parent);
				Put(out, found.kind);
				PutString(out, found.name);
				Close(out, at);
			}
			a_actor.pendingNames = false;
		}

		// ---- The hardware watch. ----

		LONG CALLBACK OnTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto& w = W();
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0xF;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			if (!w.active.load(std::memory_order_acquire))
				return EXCEPTION_CONTINUE_EXECUTION;
			const std::size_t slot = static_cast<std::size_t>(std::countr_zero(which | 8u));
			const auto index = w.hits.fetch_add(1, std::memory_order_relaxed);
			if (index >= w.ring.size())
				return EXCEPTION_CONTINUE_EXECUTION;
			auto& hit = w.ring[index];
			hit.update = S().update;
			hit.slot = static_cast<std::uint32_t>(slot);
			hit.thread = GetCurrentThreadId();
			if (const auto address = w.address[slot].load(std::memory_order_relaxed))
				std::memcpy(&hit.value, reinterpret_cast<const void*>(address), sizeof(float));
			// The writer's own frames: the faulting instruction, then a walk from the trap's context.
			CONTEXT walk = *context;
			hit.frames[0] = walk.Rip;
			for (std::size_t i = 1; i < kFrames; ++i) {
				DWORD64 imageBase = 0;
				auto* function = RtlLookupFunctionEntry(walk.Rip, &imageBase, nullptr);
				if (!function) {
					walk.Rip = *reinterpret_cast<DWORD64*>(walk.Rsp);
					walk.Rsp += 8;
				} else {
					void* handlerData = nullptr;
					DWORD64 establisher = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, walk.Rip, function, &walk, &handlerData, &establisher, nullptr);
				}
				if (!walk.Rip)
					break;
				hit.frames[i] = walk.Rip;
			}
			return EXCEPTION_CONTINUE_EXECUTION;
		}

		/** @brief Sets DR0-DR3 to a_addresses (4-byte writes) on every thread but this one; all zero clears them. The arming thread. */
		void ArmAll(const std::array<std::uintptr_t, kSlots>& a_addresses)
		{
			DWORD64 dr7 = 0;
			for (std::size_t i = 0; i < kSlots; ++i)
				if (a_addresses[i])
					dr7 |= (1ull << (2 * i)) | (0xDull << (16 + 4 * i));  // local enable; RW 01 (write), LEN 11 (4 bytes)
			std::vector<DWORD> threads;
			threads.reserve(512);
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				return;
			THREADENTRY32 entry{ .dwSize = sizeof(entry) };
			const DWORD process = GetCurrentProcessId(), self = GetCurrentThreadId();
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
				if (entry.th32OwnerProcessID == process && entry.th32ThreadID != self)
					threads.push_back(entry.th32ThreadID);
			CloseHandle(snapshot);
			std::uint64_t armed = 0;
			for (const auto id : threads) {
				const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
				if (!thread)
					continue;
				// Nothing between the suspend and the resume allocates or locks.
				if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
					CONTEXT context{};
					context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
					if (GetThreadContext(thread, &context)) {
						context.Dr0 = a_addresses[0];
						context.Dr1 = a_addresses[1];
						context.Dr2 = a_addresses[2];
						context.Dr3 = a_addresses[3];
						context.Dr7 = dr7;
						if (SetThreadContext(thread, &context))
							++armed;
					}
					ResumeThread(thread);
				}
				CloseHandle(thread);
			}
			auto& w = W();
			w.arms.fetch_add(1, std::memory_order_relaxed);
			w.armedThreads.store(armed, std::memory_order_relaxed);
		}

		/** @brief Asks the arming thread to set a_addresses on every thread. Any thread. */
		void RequestArm(const std::array<std::uintptr_t, kSlots>& a_addresses)
		{
			auto& w = W();
			{
				std::scoped_lock lock(w.armLock);
				w.armTo = a_addresses;
				w.armRequested = true;
				if (!w.armer)
					w.armer.emplace([] {
						auto& w = W();
						for (;;) {
							std::unique_lock lock(w.armLock);
							w.armWake.wait(lock, [&] { return w.armRequested; });
							w.armRequested = false;
							const auto to = w.armTo;
							lock.unlock();
							ArmAll(to);
						}
					});
			}
			w.armWake.notify_one();
		}

		/** @brief Where a_rip is: the game's address as the address library gives it, else module+offset. */
		std::string FrameName(std::uintptr_t a_rip)
		{
			HMODULE module = nullptr;
			char name[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a_rip), &module))
				GetModuleFileNameA(module, name, MAX_PATH);
			std::string_view file(name);
			const auto slash = file.find_last_of("\\/");
			file = file.substr(slash == std::string_view::npos ? 0 : slash + 1);
			if (module == reinterpret_cast<HMODULE>(REL::Module::get().base()))
				return fmt::format("game {:#x}", a_rip - REL::Module::get().base() + 0x140000000);
			return fmt::format("{}+{:#x}", file, a_rip - reinterpret_cast<std::uintptr_t>(module));
		}

		/** @brief Points the watch at the player's named bones (re-armed when they move, and now and then for new threads). Under the lock. */
		void UpdateWatch(State& a_s)
		{
			auto& w = W();
			if (w.names.empty() || !w.handler.load(std::memory_order_relaxed))
				return;
			const auto player = std::ranges::find_if(a_s.actors, [](const auto& a_entry) { return a_entry.second.formID == kPlayer; });
			if (player == a_s.actors.end())
				return;
			const auto& actor = player->second;
			// World translation x of each named bone, then its local translation x while slots last. Both sit 0x34 apart in a tree entry
			// (BoneEntry) and in a node (NiAVObject::local, NiAVObject::world).
			std::array<std::uintptr_t, kSlots> to{};
			std::array<std::uint32_t, kSlots> bone{};
			std::array<std::uint8_t, kSlots> local{};
			std::size_t used = 0;
			for (int pass = 0; pass < 2; ++pass)
				for (const auto& name : w.names) {
					const auto it = actor.named.find(name);
					if (it == actor.named.end() || used == kSlots)
						continue;
					const auto world = actor.bones[it->second].world;
					to[used] = (pass ? world - 0x34 : world) + offsetof(RE::NiTransform, translate);
					bone[used] = it->second;
					local[used] = static_cast<std::uint8_t>(pass);
					++used;
				}
			if (!used)
				return;
			const bool moved = to != w.armed;
			if (!moved && a_s.update - w.armedUpdate < kRearmUpdates)
				return;
			w.armed = to;
			w.armedUpdate = a_s.update;
			for (std::size_t i = 0; i < kSlots; ++i) {
				w.address[i].store(to[i], std::memory_order_relaxed);
				w.bone[i] = bone[i];
				w.local[i] = local[i];
			}
			w.active.store(true, std::memory_order_release);
			RequestArm(to);
			if (!moved)
				return;
			for (std::size_t i = 0; i < used; ++i) {
				const auto at = Open(a_s.out, kWatchSlot);
				Put(a_s.out, a_s.update);
				Put(a_s.out, static_cast<std::uint32_t>(i));
				Put(a_s.out, actor.id);
				Put(a_s.out, bone[i]);
				Put(a_s.out, local[i]);
				Close(a_s.out, at);
			}
		}

		void WriteFault(State& a_s, std::uint8_t a_kind, std::uint32_t a_actor, std::uint32_t a_target, float a_amount)
		{
			const auto at = Open(a_s.out, kFault);
			Put(a_s.out, a_s.update);
			Put(a_s.out, a_kind);
			Put(a_s.out, a_actor);
			Put(a_s.out, a_target);
			Put(a_s.out, a_amount);
			Close(a_s.out, at);
		}

		void Reset(State& a_s)
		{
			a_s.out = {};
			a_s.full = false;
			a_s.update = 0;
			a_s.actors.clear();
			a_s.actorCount = 0;
			a_s.meshes.clear();
			a_s.skinOf.clear();
			a_s.skinByGeometry.clear();
			a_s.skins.clear();
			a_s.blocks.clear();
			a_s.haveFocus = false;
			a_s.samples = {};
			a_s.renders = a_s.renderBlocksTotal = a_s.rowsStored = a_s.missingVertices = 0;
			a_s.refused.clear();
			a_s.faultDone = false;
			a_s.faultSkin = ~0u;
			a_s.faultOffset = ~0u;
			a_s.faultRows.clear();
			for (auto* counter : { &a_s.recordNs, &a_s.captureNs, &a_s.blockNs, &a_s.renderNs, &a_s.recordMaxNs, &a_s.captureMaxNs, &a_s.renderMaxNs, &a_s.recordCalls, &a_s.renderCalls })
				counter->store(0, std::memory_order_relaxed);
		}

		/** @brief Stops the watch: hits after this are dropped, and every thread's breakpoints are cleared. */
		void StopWatch()
		{
			auto& w = W();
			if (!w.active.exchange(false, std::memory_order_acq_rel))
				return;
			w.armed = {};
			for (auto& address : w.address)
				address.store(0, std::memory_order_relaxed);
			RequestArm({});
		}

		/** @brief The hash poses.bin keys palettes by: FNV-1a over 64-bit words. */
		std::uint64_t Hash(const void* a_data, std::size_t a_bytes) noexcept
		{
			Util::Fnv1a hash;
			const auto* bytes = static_cast<const std::byte*>(a_data);
			std::size_t i = 0;
			for (; i + 8 <= a_bytes; i += 8) {
				std::uint64_t word;
				std::memcpy(&word, bytes + i, 8);
				hash.Mix(word);
			}
			for (; i < a_bytes; ++i)
				hash.Mix(static_cast<std::uint64_t>(bytes[i]));
			return hash.Value();
		}

		/** @brief The bone fault test, before a record samples its bones. The writer's thread. */
		void BeforeRecord(const RE::TESObjectREFR& a_actor)
		{
			if (!Recording() || a_actor.GetFormID() != kPlayer)
				return;
			auto& s = S();
			std::scoped_lock lock(s.lock);
			if (s.fault != Fault::Bone || s.faultDone || s.update < s.faultUpdate)
				return;
			const auto player = s.actors.find(&a_actor);
			if (player == s.actors.end())
				return;
			auto& actor = player->second;
			const auto it = actor.named.find("NPC R Finger21 [RF21]");
			if (it == actor.named.end())
				return;
			// The writer's thread, in its publish: the engine has written this update's pose. The next world update overwrites the offset.
			// Along x, which the bone watch watches, so a watched run names this function as the writer.
			constexpr float kOffset = 10.0f;
			auto* world = reinterpret_cast<RE::NiTransform*>(actor.bones[it->second].world);
			world->translate.x += kOffset;
			s.faultDone = true;
			WriteFault(s, static_cast<std::uint8_t>(Fault::Bone), actor.id, it->second, kOffset);
			logger::info("[PoseCapture] fault test: moved the player's NPC R Finger21 [RF21] {} units along x in update {}", kOffset, s.update);
		}

		/** @brief A record's pose. The writer's thread, under the record index's lock. */
		void OnRecord(const Events::ActorPoseSampled& a_event)
		{
			const auto& a_actor = a_event.actor;
			const auto& a_record = a_event.record;
			auto& s = S();
			const Timed timed{ s.recordNs, &s.recordMaxNs };
			s.recordCalls.fetch_add(1, std::memory_order_relaxed);
			std::scoped_lock lock(s.lock);
			if (!Recording() || !Room(s))
				return;
			if (a_record.formID == kPlayer) {
				s.focus = a_record.vitals.position;
				s.haveFocus = true;
			}
			bool anyPalette = false;
			for (const auto& geometry : a_record.geometries)
				anyPalette |= geometry.paletteRows != 0;
			if (!anyPalette)
				return;
			auto* actor = ActorOf(s, a_actor, a_record.vitals.position, true);
			if (!actor)
				return;
			thread_local std::vector<SampledSkin> t_skins;
			t_skins.clear();
			for (const auto& geometry : a_record.geometries) {
				if (!geometry.geometry || (!geometry.paletteRows && !geometry.bonesStale))
					continue;
				const auto* instance = geometry.geometry->GetGeometryRuntimeData().skinInstance.get();
				if (geometry.bonesStale) {
					// Its bones may be freed: no pose, only the mark, under the skin id its geometry had.
					const auto known = s.skinByGeometry.find({ geometry.geometry, geometry.skinPartition });
					if (known != s.skinByGeometry.end())
						t_skins.push_back({ known->second, 1, 0, nullptr });
					continue;
				}
				const auto skin = SkinOf(s, *actor, *geometry.geometry);
				if (skin == ~0u)
					continue;
				const auto hash = Hash(a_record.palette.data() + geometry.paletteAt, std::size_t(geometry.paletteRows) * sizeof(a_record.palette[0]));
				auto& recent = s.skins[skin].recent;
				recent.push_back(hash);
				if (recent.size() > kRecentHashes)
					recent.pop_front();
				t_skins.push_back({ skin, 0, hash, instance });
			}
			WriteSample(s, *actor, static_cast<std::uint8_t>(a_record.source), a_record.seq, static_cast<std::uint8_t>(a_record.clock), a_record.vitals.position, t_skins);
		}

		/** @brief At the snapshot's capture: the update's last pose of every recorded actor, the bone names, the watch. Main thread. */
		void OnCapture(Snapshot::Builder& a_builder)
		{
			if (!Recording())
				return;
			auto& s = S();
			const Timed timed{ s.captureNs, &s.captureMaxNs };
			struct Named
			{
				const void* ref;
				std::uint32_t formID;
				bool pending;
			};
			std::vector<Named> actors;
			{
				std::scoped_lock lock(s.lock);
				if (!Room(s))
					return;
				++s.update;
				const auto at = Open(s.out, kUpdate);
				Put(s.out, s.update);
				Put(s.out, a_builder.Built().id);
				Put(s.out, Now());
				Close(s.out, at);
				actors.reserve(s.actors.size());
				for (const auto& [ref, actor] : s.actors)
					actors.push_back({ ref, actor.formID, actor.pendingNames });
			}
			for (const auto& entry : actors) {
				// A reference unloaded since is not looked at: its form id no longer names the same reference.
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(entry.formID);
				if (!ref || static_cast<const void*>(ref) != entry.ref)
					continue;
				const auto position = ref->GetPosition();
				WP::VisitReadableSkins(*ref, [&](std::span<const RE::BSGeometry* const> a_skins) {
					std::scoped_lock lock(s.lock);
					auto* actor = ActorOf(s, *ref, position, false);
					if (!actor || !Room(s))
						return;
					thread_local std::vector<SampledSkin> t_skins;
					t_skins.clear();
					for (const auto* geometry : a_skins) {
						const auto skin = SkinOf(s, *actor, *geometry);
						if (skin != ~0u)
							t_skins.push_back({ skin, 0, 0, geometry->GetGeometryRuntimeData().skinInstance.get() });
					}
					WriteSample(s, *actor, kStageCapture, 0, 0, position, t_skins);
				});
				if (!entry.pending)
					continue;
				ankerl::unordered_dense::map<std::uintptr_t, Found> found;
				Walk(ref->Get3D(false), found);
				if (const auto* firstPerson = ref->Get3D(true); firstPerson && firstPerson != ref->Get3D(false))
					Walk(firstPerson, found);
				std::scoped_lock lock(s.lock);
				if (auto* actor = ActorOf(s, *ref, position, false))
					NameBones(s, *actor, found);
			}
			std::scoped_lock lock(s.lock);
			UpdateWatch(s);
			// The palette fault's skin: the player's smallest skin with the right hand.
			if (s.fault == Fault::Palette && s.faultSkin == ~0u) {
				const auto player = std::ranges::find_if(s.actors, [](const auto& a_entry) { return a_entry.second.formID == kPlayer; });
				if (player != s.actors.end())
					if (const auto hand = player->second.named.find("NPC R Hand [RHnd]"); hand != player->second.named.end())
						for (std::uint32_t id = 0; id < s.skins.size(); ++id) {
							const auto& skin = s.skins[id];
							if (skin.actor == player->second.id && std::ranges::contains(skin.bones, hand->second) &&
								(s.faultSkin == ~0u || skin.bones.size() < s.skins[s.faultSkin].bones.size()))
								s.faultSkin = id;
						}
			}
		}

		/** @brief Which recorded skin a palette block holds. Sampling jobs. */
		void OnBlock(const Events::PaletteBlockSampled& a_event)
		{
			const auto offset = a_event.offset, rows = a_event.rows;
			auto& s = S();
			const Timed timed{ s.blockNs, nullptr };
			std::scoped_lock lock(s.lock);
			if (!Recording())
				return;
			const auto known = s.skinByGeometry.find({ a_event.geometry, a_event.skinPartition });
			const bool ours = known != s.skinByGeometry.end() && s.actors.contains(a_event.actor);
			const auto it = s.blocks.find(offset);
			if (!ours) {
				// Another skin took the block: it leaves the record.
				if (it != s.blocks.end()) {
					s.blocks.erase(it);
					const auto at = Open(s.out, kBlock);
					Put(s.out, s.update);
					Put(s.out, offset);
					Put(s.out, std::uint32_t{ 0 });
					Put(s.out, ~0u);
					Close(s.out, at);
				}
				return;
			}
			if (it != s.blocks.end() && it->second.skin == known->second && it->second.rows == rows)
				return;
			s.blocks[offset] = { offset, rows, known->second };
			const auto at = Open(s.out, kBlock);
			Put(s.out, s.update);
			Put(s.out, offset);
			Put(s.out, rows);
			Put(s.out, known->second);
			Close(s.out, at);
		}

		/** @brief What a render draws in the recorded skins' blocks. The upload's thread. */
		void OnDrawn(const Events::PalettesDrawn& a_event)
		{
			auto& s = S();
			const auto start = Now();
			s.renderCalls.fetch_add(1, std::memory_order_relaxed);
			std::scoped_lock lock(s.lock);
			if (!Recording() || !Room(s))
				return;
			auto& out = s.render;
			out.clear();
			Put(out, a_event.render);
			Put(out, s.update);
			Put(out, start);
			const auto countAt = out.size();
			std::uint32_t count = 0;
			Put(out, count);
			for (const auto& [offset, block] : s.blocks) {
				Events::DrawnPalette drawn;
				if (!a_event.read(offset, block.rows, drawn))
					continue;
				const auto uploaded = Hash(drawn.rows.data(), drawn.rows.size_bytes());
				const bool faulted = s.faultOffset == offset;
				// The rows are kept when nothing else in the file gives them: neither the blend of its samples nor a record's palette.
				const bool known = drawn.matchesBlend || drawn.matchesNewest || std::ranges::contains(s.skins[block.skin].recent, uploaded);
				const bool stored = !known || faulted;
				const std::uint8_t flags = (drawn.blending ? kBlending : 0) | (drawn.firstPerson ? kFirstPerson : 0) | (drawn.turned ? kTurned : 0) |
				                           (drawn.matchesBlend ? kMatchesLerp : 0) | (drawn.matchesNewest ? kMatchesNewest : 0) | (stored ? kRowsStored : 0) |
				                           (faulted ? kFaulted : 0) | (drawn.pivots ? kPivots : 0);
				std::array<std::uint64_t, 2> samples{};
				for (std::size_t i = 0; i < samples.size(); ++i)
					if (!drawn.palette[i].empty())
						samples[i] = Hash(drawn.palette[i].data(), drawn.palette[i].size_bytes());
				Put(out, offset);
				Put(out, block.skin);
				Put(out, flags);
				Put(out, drawn.samples);
				Put(out, drawn.alpha);
				Put(out, drawn.time);
				Put(out, samples);
				Put(out, uploaded);
				Put(out, static_cast<std::uint32_t>(drawn.rows.size() / 4));
				if (stored) {
					Put(out, drawn.rows.data(), drawn.rows.size_bytes());
					++s.rowsStored;
				}
				++count;
				if (s.fault == Fault::Palette && block.skin == s.faultSkin && !s.faultDone) {
					s.faultRows.emplace_back(drawn.rows.begin(), drawn.rows.end());
					if (s.faultRows.size() > kStaleRenders)
						s.faultRows.pop_front();
				}
			}
			s.faultOffset = ~0u;
			std::memcpy(out.data() + countAt, &count, sizeof(count));
			const auto at = Open(s.out, kRender);
			Put(s.out, out.data(), out.size());
			Close(s.out, at);
			const auto spent = Now() - start;
			s.renderNs.fetch_add(spent, std::memory_order_relaxed);
			NoteMax(s.renderMaxNs, spent);
			++s.renders;
			s.renderBlocksTotal += count;
		}

		/** @brief The palette fault test: the fault skin's block draws its rows of kStaleRenders renders ago, once. The upload's thread. */
		bool StalePalette(std::uint32_t& a_offset, std::vector<float>& a_rows)
		{
			auto& s = S();
			std::scoped_lock lock(s.lock);
			if (!Recording() || s.faultDone || s.faultSkin == ~0u || s.update < s.faultUpdate || s.faultRows.size() < kStaleRenders)
				return false;
			const auto block = std::ranges::find_if(s.blocks, [&](const auto& a_entry) { return a_entry.second.skin == s.faultSkin; });
			if (block == s.blocks.end() || s.faultRows.front().size() != std::size_t(block->second.rows) * 4)
				return false;
			a_offset = s.faultOffset = block->first;
			a_rows = s.faultRows.front();
			s.faultDone = true;
			WriteFault(s, static_cast<std::uint8_t>(Fault::Palette), s.skins[s.faultSkin].actor, s.faultSkin, static_cast<float>(kStaleRenders));
			logger::info("[PoseCapture] fault test: drew skin {}'s rows of {} renders ago in update {}", s.faultSkin, kStaleRenders, s.update);
			return true;
		}

		/** @brief Turns the events on or off. */
		void SetRecording(bool a_on)
		{
			g_recording.store(a_on, std::memory_order_release);
			Events::SetRecording<Events::ActorPoseSampled>(a_on);
			Events::SetRecording<Events::PaletteBlockSampled>(a_on);
			Events::SetRecording<Events::PalettesDrawn>(a_on);
		}
	}

	bool Recording() noexcept { return g_recording.load(std::memory_order_relaxed); }

	void Install()
	{
		Events::SubscribeRecorder<Events::ActorPoseSampled>(&OnRecord);
		Events::SubscribeRecorder<Events::PaletteBlockSampled>(&OnBlock);
		Events::SubscribeRecorder<Events::PalettesDrawn>(&OnDrawn);
		Snapshot::RegisterCapture(&OnCapture);
		const auto fault = Switches::Value("CS_CAPTURE_POSE_FAULT");
		if (fault == "bone") {
			S().fault = Fault::Bone;
			SceneRenderer::Policy::poseFaults.beforeRecord = &BeforeRecord;
		} else if (fault == "palette") {
			S().fault = Fault::Palette;
			SceneRenderer::Policy::poseFaults.palette = &StalePalette;
		}
	}

	void Begin()
	{
		auto& s = S();
		{
			std::scoped_lock lock(s.lock);
			Reset(s);
			Put(s.out, kMagic);
			Put(s.out, kVersion);
			Put(s.out, std::uint32_t{ 0 });
			s.faultUpdate = kFaultAfterUpdates;
		}
		auto& w = W();
		w.names.clear();
		if (const auto names = Switches::Value("CS_CAPTURE_BONE_WATCH"); !names.empty() && names != "0") {
			if (Switches::On("CS_SIM_LANE_WATCH"))
				logger::warn("[PoseCapture] the bone watch is off: CS_SIM_LANE_WATCH holds the debug registers");
			else {
				if (names == "1")
					w.names = { "NPC R Finger21 [RF21]", "NPC R Hand [RHnd]" };
				else
					for (const auto& name : Switches::List("CS_CAPTURE_BONE_WATCH"))
						w.names.push_back(name);
				if (!w.handler.load(std::memory_order_relaxed)) {
					if (AddVectoredExceptionHandler(1, &OnTrap))
						w.handler.store(true, std::memory_order_relaxed);
					else
						logger::warn("[PoseCapture] no vectored handler; the bone watch is off");
				}
				if (w.ring.size() != kMaxHits)
					w.ring.assign(kMaxHits, Hit{});
				w.hits.store(0, std::memory_order_relaxed);
				w.armed = {};
				w.armedUpdate = 0;
			}
		}
		SetRecording(true);
	}

	void Cancel()
	{
		SetRecording(false);
		StopWatch();
		auto& s = S();
		std::scoped_lock lock(s.lock);
		Reset(s);
	}

	Result End()
	{
		SetRecording(false);
		StopWatch();
		auto& s = S();
		auto& w = W();
		std::vector<std::byte> out;
		std::string summary;
		{
			std::scoped_lock lock(s.lock);
			// The watch's hits, then where their frames are.
			const auto hits = std::min<std::size_t>(w.hits.load(std::memory_order_acquire), w.ring.size());
			ankerl::unordered_dense::set<std::uint64_t> frames;
			for (std::size_t i = 0; i < hits; ++i) {
				const auto& hit = w.ring[i];
				const auto at = Open(s.out, kWatchHit);
				Put(s.out, hit.update);
				Put(s.out, hit.slot);
				Put(s.out, hit.thread);
				Put(s.out, hit.value);
				Put(s.out, hit.frames);
				Close(s.out, at);
				for (const auto frame : hit.frames)
					if (frame)
						frames.insert(frame);
			}
			for (const auto frame : frames) {
				const auto at = Open(s.out, kFrameName);
				Put(s.out, frame);
				PutString(s.out, FrameName(static_cast<std::uintptr_t>(frame)));
				Close(s.out, at);
			}
			const auto ms = [](const std::atomic<std::uint64_t>& a_ns) { return static_cast<double>(a_ns.load(std::memory_order_relaxed)) / 1e6; };
			summary = fmt::format(
				"updates {}, actors {} ({} others refused at some record), skins {}, meshes {} ({} without CPU vertices), samples: actor-job {}, player-3d {}, republish {}, foreign {}, "
				"capture {}; renders {}, render blocks {}, rows stored {}; watch hits {} ({} arms, {} threads){}; hook time: records {:.1f} ms over {} (max {:.3f}), "
				"captures {:.1f} ms (max {:.3f}), blocks {:.1f} ms, renders {:.1f} ms over {} (max {:.3f}); {:.1f} MB before the zip",
				s.update, s.actors.size(), s.refused.size(), s.skins.size(), s.meshes.size(), s.missingVertices, s.samples[0], s.samples[1], s.samples[2], s.samples[3],
				s.samples[4], s.renders, s.renderBlocksTotal, s.rowsStored, hits, w.arms.load(), w.armedThreads.load(), s.full ? "; STOPPED at the size cap" : "",
				ms(s.recordNs), s.recordCalls.load(), ms(s.recordMaxNs), ms(s.captureNs), ms(s.captureMaxNs), ms(s.blockNs), ms(s.renderNs), s.renderCalls.load(),
				ms(s.renderMaxNs), static_cast<double>(s.out.size()) / (1 << 20));
			const auto at = Open(s.out, kSummary);
			PutString(s.out, summary);
			Close(s.out, at);
			out = std::move(s.out);
			Reset(s);
		}
		logger::info("[PoseCapture] {}", summary);
		return { "ok: " + summary, std::move(out) };
	}
}
