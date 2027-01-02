#include "PoseCapture.h"

#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Observe/PoseEvents.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Publication.h"
#include "Utils/Clocks.h"
#include "Utils/Hash.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace PoseCapture
{
	namespace
	{
		namespace WP = SceneRenderer::WriterPublish;
		namespace Events = DCLF::Diagnostics;

		Events::Arm g_recording;

		// poses.bin: the header, then chunks of a tag byte, a u32 payload length and the payload. tools/capture/poses.py
		// reads every tag. Tags 10 to 13 and bit 6 of BlockFlags mean something else in older files of this version: don't reuse them.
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

		struct Block
		{
			std::uint32_t offset = 0;
			std::uint32_t rows = 0;
			std::uint32_t skin = 0;
		};

		enum BlockFlags : std::uint8_t
		{
			kBlending = 1 << 0,       // a presentation blend entry drew it
			kFirstPerson = 1 << 1,    // a first-person member, placed by the render's eye
			kTurned = 1 << 2,         // the player's body turned by the drawn camera
			kMatchesLerp = 1 << 3,    // the uploaded rows are the blend of the two samples at alpha
			kMatchesNewest = 1 << 4,  // the uploaded rows are the entry's newest sample
			kRowsStored = 1 << 5,     // the rows follow
			kPivots = 1 << 7,         // the blend turned each bone's rows about the bone
		};

		struct Bone
		{
			std::uintptr_t world = 0;  // the world transform's address: a tree entry's or a node's
			bool named = false;
			std::array<std::uint32_t, kFloatsPerBone> last{};  // its last written words, which the next sample XORs with
			std::uint32_t stamp = 0;                           // the sample that took it last
		};
		struct Actor
		{
			std::uint32_t id = 0;
			std::uint32_t formID = 0;
			const void* ref = nullptr;
			std::vector<Bone> bones;
			ankerl::unordered_dense::map<std::uintptr_t, std::uint32_t> boneOf;
			std::uint32_t stamps = 0;
			bool pendingNames = false;
		};
		/** @brief A key of N engine objects' addresses, which are only compared. */
		template <std::size_t N>
		using PointersKey = std::array<const void*, N>;
		struct PointersHash
		{
			template <std::size_t N>
			std::size_t operator()(const PointersKey<N>& a_key) const noexcept
			{
				Util::Fnv1a hash;
				for (const void* pointer : a_key)
					hash.Mix(pointer);
				return static_cast<std::size_t>(hash.Value());
			}
		};
		struct Skin
		{
			std::uint32_t actor = 0;
			std::vector<std::uint32_t> bones;  // actor bone ids, in the skin's bone order
			std::deque<std::uint64_t> recent;  // the last record palettes' hashes
		};

		/** @brief What a capture holds, under State::lock. */
		struct Recorded
		{
			std::vector<std::byte> out;
			bool full = false;
			std::uint32_t update = 0;
			ankerl::unordered_dense::map<const void*, Actor> actors;
			std::uint32_t actorCount = 0, meshCount = 0;
			ankerl::unordered_dense::map<PointersKey<2>, std::uint32_t, PointersHash> meshes;          // by partition and skin data
			ankerl::unordered_dense::map<PointersKey<3>, std::uint32_t, PointersHash> skinOf;          // by geometry, partition and skin instance
			ankerl::unordered_dense::map<PointersKey<2>, std::uint32_t, PointersHash> skinByGeometry;  // by geometry and partition, the newest skin id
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
		};
		struct State : Recorded
		{
			std::mutex lock;
		};
		State& S()
		{
			static State state;
			return state;
		}

		// Writing chunks: all under State::lock.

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
		/** @brief Each value's bytes, one after the other. Their types are the file's format. */
		template <class... T>
		void PutAll(std::vector<std::byte>& a_out, const T&... a_values)
		{
			(Put(a_out, a_values), ...);
		}
		/** @brief A whole chunk of the values. */
		template <class... T>
		void PutChunk(std::vector<std::byte>& a_out, Tag a_tag, const T&... a_values)
		{
			const auto at = Open(a_out, a_tag);
			PutAll(a_out, a_values...);
			Close(a_out, at);
		}
		/** @brief Whether more may be written. Past kMaxBytes the section stops growing and says so. */
		bool Room(State& a_s)
		{
			if (!a_s.full && a_s.out.size() > kMaxBytes)
				a_s.full = true;
			return !a_s.full;
		}

		/**
		 * @brief Writes a_words as 4 byte planes: every word's lowest byte, then the next. A transform's high bytes change least, so after the
		 * XOR with the last sample they are mostly zero and compress well.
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

		/**
		 * @brief a_skin's mesh id, written once per partition and skin data: bind transforms, vertices and triangles. a_again: their addresses may
		 * have been used again, so it is written anew. Under the lock.
		 */
		std::uint32_t MeshOf(State& a_s, const RE::BSGeometry& a_geometry, const RE::NiSkinInstance& a_skin, bool a_again)
		{
			const auto* data = a_skin.skinData.get();
			const auto* partition = a_skin.skinPartition.get();
			const PointersKey<2> key{ partition, data };
			if (const auto it = a_s.meshes.find(key); it != a_s.meshes.end() && !a_again)
				return it->second;
			const auto id = a_s.meshCount++;
			a_s.meshes.insert_or_assign(key, id);
			auto& out = a_s.out;
			const auto at = Open(out, kMesh);
			Put(out, id);
			const std::uint32_t bones = data ? data->GetBoneCount() : 0u;
			Put(out, bones);
			for (std::uint32_t b = 0; b < bones; ++b)
				Put(out, &data->GetBoneDataSkinToBone(b), kFloatsPerBone * sizeof(float));
			// The partitions share one vertex buffer, whose CPU copy every partition's renderer data holds.
			const RE::BSGraphics::TriShape* shape = partition && partition->numPartitions ? partition->partitions[0].buffData : nullptr;
			const std::uint64_t desc = shape ? std::bit_cast<std::uint64_t>(shape->vertexDesc) : 0u;
			const std::uint32_t stride = static_cast<std::uint32_t>(desc & 0xFu) * 4u;
			const std::uint32_t vertices = partition && shape && shape->rawVertexData && stride ? partition->vertexCount : 0u;
			if (!vertices)
				++a_s.missingVertices;
			PutAll(out, desc, vertices, stride);
			if (vertices)
				Put(out, shape->rawVertexData, std::size_t(vertices) * stride);
			// A dynamic shape (a face with its morphs) keeps its positions apart from its vertices, a float4 each. Its writers hold its lock.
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
				// The renderer data's indices name the shared vertices. triList would name the partition's own vertex map.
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
			a_actor.bones.push_back({ .world = a_world });
			a_actor.boneOf.emplace(a_world, id);
			a_actor.pendingNames = true;
			PutChunk(a_s.out, kBone, a_actor.id, id, static_cast<std::uint64_t>(a_world));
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
			// Each time, since the engine may fill or clear an entry of a skin that is known.
			const std::uint32_t bones = data->GetBoneCount();
			for (std::uint32_t b = 0; b < bones; ++b)
				if (!skin->boneWorldTransforms[b])  // lifetime-ok: the caller checked that they are readable
					return ~0u;
			const PointersKey<3> key{ &a_geometry, skin->skinPartition.get(), skin };
			// Nothing holds the objects, so another actor's may have the addresses of a skin that is gone. Its bones tell.
			const auto isStill = [&](const Skin& a_known) {
				if (a_known.actor != a_actor.id || a_known.bones.size() != bones)
					return false;
				for (std::uint32_t b = 0; b < bones; ++b)
					if (a_actor.bones[a_known.bones[b]].world != reinterpret_cast<std::uintptr_t>(skin->boneWorldTransforms[b]))  // lifetime-ok: as above, and only the address is taken
						return false;
				return true;
			};
			const auto cached = a_s.skinOf.find(key);
			const bool stale = cached != a_s.skinOf.end() && !isStill(a_s.skins[cached->second]);
			if (cached != a_s.skinOf.end() && !stale)
				return cached->second;
			const auto mesh = MeshOf(a_s, a_geometry, *skin, stale);
			const auto id = static_cast<std::uint32_t>(a_s.skins.size());
			auto& entry = a_s.skins.emplace_back();
			entry.actor = a_actor.id;
			entry.bones.reserve(bones);
			for (std::uint32_t b = 0; b < bones; ++b)
				entry.bones.push_back(BoneOf(a_s, a_actor, reinterpret_cast<std::uintptr_t>(skin->boneWorldTransforms[b])));  // lifetime-ok: as above, and only the address is taken
			a_s.skinOf.insert_or_assign(key, id);
			a_s.skinByGeometry[{ &a_geometry, skin->skinPartition.get() }] = id;
			auto& out = a_s.out;
			const auto at = Open(out, kSkin);
			PutAll(out, id, a_actor.id, mesh, a_s.update, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&a_geometry)));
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
					auto& bone = a_actor.bones[bones[b]];
					if (bone.stamp == stamp)
						continue;
					bone.stamp = stamp;
					t_ids.push_back(bones[b]);
					std::array<std::uint32_t, kFloatsPerBone> words;
					std::memcpy(words.data(), skin.instance->boneWorldTransforms[b], sizeof(words));  // lifetime-ok: SkinOf read them under the same lock
					for (std::size_t w = 0; w < kFloatsPerBone; ++w)
						t_words.push_back(words[w] ^ bone.last[w]);
					bone.last = words;
				}
			}
			auto& out = a_s.out;
			const auto at = Open(out, kSample);
			PutAll(out, a_s.update, a_stage, a_clock, a_seq, a_actor.id, Util::ClockNs(), a_position, static_cast<std::uint16_t>(a_skins.size()));
			for (const auto& skin : a_skins)
				PutAll(out, skin.skin, skin.flags, skin.palette);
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
			PutAll(out, actor.id, actor.formID, static_cast<std::uint8_t>(player));
			PutString(out, NameOf(a_ref));
			Close(out, at);
			return &actor;
		}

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
					Found{ node->name.c_str(), node->parent ? reinterpret_cast<std::uintptr_t>(&node->parent->world) : 0u, 2 });  // lifetime-ok: only its address is taken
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
				// Ancestors of a skin's bones are named and kept, whether or not a skin names them.
				std::int32_t parent = -1;
				if (found.parent && a_found.contains(found.parent))
					parent = static_cast<std::int32_t>(BoneOf(a_s, a_actor, found.parent));
				auto& out = a_s.out;
				const auto at = Open(out, kBoneName);
				PutAll(out, a_actor.id, id, parent, found.kind);
				PutString(out, found.name);
				Close(out, at);
			}
			a_actor.pendingNames = false;
		}

		void Reset(State& a_s)
		{
			static_cast<Recorded&>(a_s) = Recorded();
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

		/** @brief A record's pose. The writer's thread, under the record index's lock. */
		void OnRecord(const Events::ActorPoseSampled& a_event)
		{
			const auto& a_actor = a_event.actor;
			const auto& a_record = a_event.record;
			auto& s = S();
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

		/** @brief At the snapshot's capture: the update's last pose of every recorded actor, and the bone names. Main thread. */
		void OnCapture(Snapshot::Builder& a_builder)
		{
			if (!Recording())
				return;
			auto& s = S();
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
				PutChunk(s.out, kUpdate, s.update, a_builder.Built().id, Util::ClockNs());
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
		}

		/** @brief Which recorded skin a palette block holds. Sampling jobs. */
		void OnBlock(const Events::PaletteBlockSampled& a_event)
		{
			const auto offset = a_event.offset, rows = a_event.rows;
			auto& s = S();
			std::scoped_lock lock(s.lock);
			if (!Recording() || !Room(s))
				return;
			const auto known = s.skinByGeometry.find({ a_event.geometry, a_event.skinPartition });
			const bool ours = known != s.skinByGeometry.end() && s.actors.contains(a_event.actor);
			const auto it = s.blocks.find(offset);
			if (!ours) {
				// Another skin took the block: it leaves the record.
				if (it != s.blocks.end()) {
					s.blocks.erase(it);
					PutChunk(s.out, kBlock, s.update, offset, std::uint32_t{ 0 }, ~0u);
				}
				return;
			}
			if (it != s.blocks.end() && it->second.skin == known->second && it->second.rows == rows)
				return;
			s.blocks[offset] = { offset, rows, known->second };
			PutChunk(s.out, kBlock, s.update, offset, rows, known->second);
		}

		/** @brief What a render draws in the recorded skins' blocks. The upload's thread. */
		void OnDrawn(const Events::PalettesDrawn& a_event)
		{
			auto& s = S();
			const auto start = Util::ClockNs();
			std::scoped_lock lock(s.lock);
			if (!Recording() || !Room(s))
				return;
			auto& out = s.render;
			out.clear();
			PutAll(out, a_event.render, s.update, start);
			const auto countAt = out.size();
			std::uint32_t count = 0;
			Put(out, count);
			for (const auto& [offset, block] : s.blocks) {
				Events::DrawnPalette drawn;
				if (!a_event.read(offset, block.rows, drawn))
					continue;
				const auto uploaded = Hash(drawn.rows.data(), drawn.rows.size_bytes());
				std::array<std::uint64_t, 2> samples{};
				for (std::size_t i = 0; i < samples.size(); ++i)
					if (!drawn.palette[i].empty())
						samples[i] = Hash(drawn.palette[i].data(), drawn.palette[i].size_bytes());
				// A reader rebuilds the rows from recorded palettes alone. A sample from before the recording began is in no record.
				const auto& recent = s.skins[block.skin].recent;
				const auto recorded = [&](std::uint64_t a_hash) { return std::ranges::contains(recent, a_hash); };
				const bool blendRecorded = drawn.matchesBlend && std::ranges::all_of(samples, [&](std::uint64_t a_hash) { return !a_hash || recorded(a_hash); });
				const bool stored = !blendRecorded && !recorded(uploaded);
				const std::uint8_t flags = (drawn.blending ? kBlending : 0) | (drawn.firstPerson ? kFirstPerson : 0) | (drawn.turned ? kTurned : 0) |
				                           (drawn.matchesBlend ? kMatchesLerp : 0) | (drawn.matchesNewest ? kMatchesNewest : 0) | (stored ? kRowsStored : 0) |
				                           (drawn.pivots ? kPivots : 0);
				PutAll(out, offset, block.skin, flags, drawn.samples, drawn.alpha, drawn.time, samples, uploaded, static_cast<std::uint32_t>(drawn.rows.size() / 4));
				if (stored) {
					Put(out, drawn.rows.data(), drawn.rows.size_bytes());
					++s.rowsStored;
				}
				++count;
			}
			std::memcpy(out.data() + countAt, &count, sizeof(count));
			const auto at = Open(s.out, kRender);
			Put(s.out, out.data(), out.size());
			Close(s.out, at);
			++s.renders;
			s.renderBlocksTotal += count;
		}
	}

	bool Recording() noexcept { return g_recording.On(); }

	void Install()
	{
		Events::Subscribe<Events::ActorPoseSampled>(&OnRecord, &g_recording);
		Events::Subscribe<Events::PaletteBlockSampled>(&OnBlock, &g_recording);
		Events::Subscribe<Events::PalettesDrawn>(&OnDrawn, &g_recording);
		Snapshot::RegisterCapture(&OnCapture);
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
		}
		g_recording.Set(true);
	}

	void Cancel()
	{
		g_recording.Set(false);
		auto& s = S();
		std::scoped_lock lock(s.lock);
		Reset(s);
	}

	Result End()
	{
		g_recording.Set(false);
		auto& s = S();
		std::vector<std::byte> out;
		std::string summary;
		{
			std::scoped_lock lock(s.lock);
			summary = fmt::format(
				"updates {}, actors {} ({} others refused at some record), skins {}, meshes {} ({} without CPU vertices), samples: actor-job {}, player-3d {}, republish {}, foreign {}, "
				"capture {}; renders {}, render blocks {}, rows stored {}{}; {:.1f} MB before the zip",
				s.update, s.actors.size(), s.refused.size(), s.skins.size(), s.meshCount, s.missingVertices, s.samples[0], s.samples[1], s.samples[2], s.samples[3],
				s.samples[4], s.renders, s.renderBlocksTotal, s.rowsStored, s.full ? "; STOPPED at the size cap" : "",
				static_cast<double>(s.out.size()) / (1 << 20));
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
