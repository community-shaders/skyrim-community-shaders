#include "GrassCollision.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"
#include "GrassCollision/ORGGrassCollision.h"
#include "Simulation/Publication.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "StallProbe.h"

#include <ankerl/unordered_dense.h>

#include "Globals.h"
#include "GrassShared/GrassFrame.h"
#include "I18n/I18n.h"
#include "RenderGraph/Switches.h"
#include "Simulation/Lane.h"
#include "Simulation/Physics.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"

#define I18N_KEY_PREFIX "feature.grass_collision."

static constexpr uint MAX_BOUNDING_BOXES = 64;
static constexpr uint MAX_COLLISIONS_PER_BOUNDING_BOX = 64;
static constexpr uint MAX_COLLISIONS = MAX_BOUNDING_BOXES * MAX_COLLISIONS_PER_BOUNDING_BOX;
static constexpr float MAX_ACTOR_DISTANCE = 2048.0f;
static constexpr float MAX_ACTOR_SQ_DISTANCE = MAX_ACTOR_DISTANCE * MAX_ACTOR_DISTANCE;
static constexpr float MIN_COLLISION_RADIUS_DISTANCE_SCALE = 0.001f;

// The collision texture: 512x512 cells of 8 units (4096 units across), RGBA16F.
static D3D11_TEXTURE2D_DESC CollisionTextureDesc()
{
	return {
		.Width = 512,
		.Height = 512,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
		.SampleDesc = { .Count = 1 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
	};
}

namespace
{
	// An actor's bodies are found again by a walk of its whole 3D at most this many captures apart. Between walks the capture
	// checks each body it kept, so a body that left the actor's 3D is dropped at once and a new one shows within this many updates.
	constexpr std::uint32_t kRewalkCaptures = 16;

	/** @brief One collision body of an actor's 3D, as the last walk found it. */
	struct CachedBody
	{
		RE::NiPointer<RE::NiAVObject> node;   // the body's scene object, held so the pointers below stay comparable
		const RE::NiCollisionObject* object;  // node->collisionObject at the walk
		RE::bhkRigidBody* body;               // object->body at the walk
		float radius;                         // the shape's bound radius (Util::ExtractShapeBound)
	};

	struct ActorBodies
	{
		const RE::NiAVObject* root = nullptr;
		std::uint32_t walked = 0;  // the capture that walked it
		std::uint32_t seen = 0;    // the last capture that used it
		std::uint32_t step = 0;    // the publisher's cache: the NPC read (PublishedBodies::step) that last used it
		std::vector<CachedBody> bodies;
	};

	/**
	* @brief The actors' collision bodies, kept across captures. The walk of an actor's whole 3D was the capture's largest cost with
	* many actors (about 15 us an actor), and an actor's bodies rarely change. Main thread (Snapshot::Build).
	*/
	struct BodyCache
	{
		ankerl::unordered_dense::map<std::uint32_t, ActorBodies> actors;
		std::uint32_t capture = 0;
		std::uint64_t loadEpoch = 0;
		// Nodes let go: the last reference may run engine destructors, so they go to the retire queue's engine lane.
		std::vector<RE::NiPointer<RE::NiAVObject>> released;
	};

	BodyCache& Bodies()
	{
		static BodyCache cache;
		return cache;
	}

	void Release(BodyCache& a_cache, std::vector<CachedBody>& a_bodies)
	{
		for (auto& body : a_bodies)
			a_cache.released.push_back(std::move(body.node));
		a_bodies.clear();
	}

	void RetireReleased(BodyCache& a_cache)
	{
		if (a_cache.released.empty())
			return;
		struct Held
		{
			std::vector<RE::NiPointer<RE::NiAVObject>> nodes;
		};
		auto held = std::make_shared<Held>();
		held->nodes.swap(a_cache.released);
		Snapshot::Retire::Push(Snapshot::Retire::Lane::Engine, std::move(held), 0);
	}

	/** @brief The rigid body and radius Util::GetShapeBound reads for a_object, without the centre. False where it returns false. */
	bool BodyOf(RE::bhkNiCollisionObject* a_object, RE::bhkRigidBody*& a_body, float& a_radius)
	{
		auto* rigid = a_object->body.get() ? a_object->body.get()->AsBhkRigidBody() : nullptr;
		auto* havok = rigid ? skyrim_cast<RE::hkpRigidBody*>(rigid->referencedObject.get()) : nullptr;
		if (!rigid || !havok || skyrim_cast<RE::hkpListShape*>(havok))
			return false;
		a_body = rigid;
		return Util::ExtractShapeBound(havok->collidable.GetShape(), a_radius);
	}

	/** @brief Walks a_root's 3D for its collision bodies, in the walk's order. Util::TraverseCollision holds each node it visits. */
	void Walk(BodyCache& a_cache, ActorBodies& a_actor, RE::NiAVObject* a_root)
	{
		Release(a_cache, a_actor.bodies);
		a_actor.root = a_root;
		a_actor.walked = a_cache.capture;
		Util::TraverseCollision(a_root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			RE::bhkRigidBody* body = nullptr;
			float radius = 0.0f;
			if (a_object->sceneObject && BodyOf(a_object, body, radius))
				a_actor.bodies.push_back({ RE::NiPointer<RE::NiAVObject>(a_object->sceneObject), a_object, body, radius });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}

	/**
	* @brief Whether a kept body is still a_root's: the same collision object and body on its node, and the node under a_root.
	* As Util::TraverseCollision does for the walk, each node climbed through is held while it is read.
	*/
	bool StillOf(const CachedBody& a_body, const RE::NiAVObject* a_root, bool a_hold)
	{
		if (!a_root || !a_body.node)
			return false;
		const auto* object = a_body.node->collisionObject.get();
		if (!object || object != a_body.object || static_cast<const RE::bhkNiCollisionObject*>(object)->body.get() != a_body.body)
			return false;
		// The publisher runs on the actor's own writer thread, which no other writer of its 3D runs beside: no node needs holding.
		if (!a_hold) {
			for (const RE::NiAVObject* above = a_body.node.get(); above; above = above->parent)
				if (above == a_root)
					return true;
			return false;
		}
		RE::NiPointer<RE::NiAVObject> above = a_body.node;
		for (std::uint32_t depth = 0; above && depth < 256; ++depth) {
			if (above.get() == a_root)
				return true;
			above = RE::NiPointer<RE::NiAVObject>(above->parent);
		}
		return false;
	}

	/**
	* @brief The bodies of the actor keyed a_handle for this capture: walked again when its 3D changed, a kept body left it, or the walk
	* is due. a_step marks the entry for the publisher's prune.
	*/
	const std::vector<CachedBody>& BodiesOf(BodyCache& a_cache, std::uint32_t a_handle, RE::NiAVObject* a_root, std::uint32_t a_step = 0, bool a_hold = true)
	{
		static const std::vector<CachedBody> none;
		if (!a_root)
			return none;
		const auto handle = a_handle;
		auto [it, added] = a_cache.actors.try_emplace(handle);
		auto& entry = it->second;
		entry.seen = a_cache.capture;
		entry.step = a_step;
		if (added || entry.root != a_root || a_cache.capture - entry.walked >= kRewalkCaptures) {
			Walk(a_cache, entry, a_root);
			// A new actor's next walk is placed in the cycle by its handle, so the actors' walks spread over the captures.
			if (added)
				entry.walked -= handle % kRewalkCaptures;
			return entry.bodies;
		}
		for (const auto& body : entry.bodies)
			if (!StillOf(body, a_root, a_hold)) {
				Walk(a_cache, entry, a_root);
				break;
			}
		return entry.bodies;
	}

	/** @brief Lets go of the actors this capture did not use. */
	void Prune(BodyCache& a_cache)
	{
		for (auto it = a_cache.actors.begin(); it != a_cache.actors.end();) {
			if (it->second.seen != a_cache.capture) {
				Release(a_cache, it->second.bodies);
				it = a_cache.actors.erase(it);
			} else
				++it;
		}
	}

	void Clear(BodyCache& a_cache)
	{
		for (auto& [handle, entry] : a_cache.actors)
			Release(a_cache, entry.bodies);
		a_cache.actors.clear();
		RetireReleased(a_cache);
	}

	/** @brief The bodies' world centres (from their rigid bodies' centres of mass) and radii, in the walk's order. */
	template <class T>
	void Centres(const std::vector<CachedBody>& a_bodies, std::vector<T>& a_out)
	{
		a_out.clear();
		for (const auto& cached : a_bodies) {
			RE::hkVector4 massCenter;
			cached.body->GetCenterOfMassWorld(massCenter);
			float massTrans[4];
			_mm_storeu_ps(massTrans, massCenter.quad);
			const RE::NiPoint3 center = RE::NiPoint3(massTrans[0], massTrans[1], massTrans[2]) * RE::bhkWorld::GetWorldScaleInverse();
			a_out.push_back({ center.x, center.y, center.z, cached.radius });
		}
	}

	/**
	* @brief The actor family's body sampler (snapact2.md): each actor's bodies are read where its record is made, on its writer's
	* thread after the world pass, so the capture reads no Havok body. The kept bodies are sharded by actor, since actors publish on
	* many threads at once.
	*/
	struct PublishedBodies
	{
		static constexpr std::size_t kShards = 64;
		// Entries no publish used for this many NPC reads are let go (the actor unloaded or stopped publishing).
		static constexpr std::uint32_t kStaleSteps = 8;
		struct Shard
		{
			std::mutex lock;
			BodyCache cache;  // capture counts the shard's publishes
		};
		std::array<Shard, kShards> shards;
		std::atomic<std::uint32_t> step{ 1 };  // stepped at each NPC read of the capture
		std::atomic<bool> on{ false };         // Grass Collision is enabled: records carry bodies
	};

	PublishedBodies& Published()
	{
		static PublishedBodies published;
		return published;
	}

	/** @brief WriterPublish's bodies sampler. The actor's writer thread, after its write. */
	bool SampleBodies(RE::Actor& a_actor, std::vector<std::array<float, 4>>& a_out)
	{
		auto& published = Published();
		if (!published.on.load(std::memory_order_relaxed))
			return false;
		a_out.clear();
		auto* root = a_actor.Get3D(false);
		if (!root)
			return true;
		const std::uint32_t key = a_actor.GetFormID();
		auto& shard = published.shards[(key * 2654435761u >> 16) % PublishedBodies::kShards];
		std::scoped_lock guard(shard.lock);
		++shard.cache.capture;
		Centres(BodiesOf(shard.cache, key, root, published.step.load(std::memory_order_relaxed), false), a_out);
		return true;
	}

	/** @brief Main thread, at the capture: lets go of the publisher's entries no publish used lately, or all of them. */
	void PrunePublished(bool a_all)
	{
		auto& published = Published();
		const auto step = published.step.load(std::memory_order_relaxed);
		for (auto& shard : published.shards) {
			std::scoped_lock guard(shard.lock);
			auto& cache = shard.cache;
			for (auto it = cache.actors.begin(); it != cache.actors.end();) {
				if (a_all || step - it->second.step > PublishedBodies::kStaleSteps) {
					Release(cache, it->second.bodies);
					it = cache.actors.erase(it);
				} else
					++it;
			}
			RetireReleased(cache);
		}
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GrassCollision::Settings,
	EnableGrassCollision,
	TrackRagdolls)

GrassCollision::GrassCollision()
{
	settings.EnableGrassCollision.Bind(CS::SettingRegistry::Declare("GrassCollision.EnableGrassCollision"));
}

void GrassCollision::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable Grass Collision"), settings.EnableGrassCollision);
}

namespace
{
	// An actor kept between lane steps (NPCs) or read now (the player): its position and its bodies' world centres and radii.
	struct ActorRow
	{
		RE::NiPoint3 position;
		std::vector<float4> bodies;  // world centre and radius, in the walk's order
		const void* actor = nullptr;  // observe mode: the record's key
		std::uint32_t formID = 0;
		std::uint8_t clock = GrassCollision::Block::kNoClock;  // from a record: its presentation clock
	};

	/**
	* @brief The NPCs' rows, read once a lane step (Simulation::Lane::NpcGeneration). NPCs move only in the lane step, so the captures
	* between two steps reuse them and read no NPC memory; the player is read at every capture.
	*/
	struct NpcRows
	{
		std::uint64_t generation = 0;
		std::uint64_t loadEpoch = ~0ull;
		std::vector<ActorRow> actors;
	};

	NpcRows& Npcs()
	{
		static NpcRows rows;
		return rows;
	}

	// NPCs this far past the collision range at a lane step are left out until the next one: the camera moves little in between.
	constexpr float kNpcRangeMargin = 512.0f;

	void ReadActor(BodyCache& a_cache, RE::Actor& a_actor, RE::NiAVObject* a_root, ActorRow& a_out)
	{
		a_out.position = a_actor.GetPosition();
		a_out.actor = &a_actor;
		a_out.formID = a_actor.GetFormID();
		Centres(BodiesOf(a_cache, a_actor.GetHandle().native_handle(), a_root), a_out.bodies);
	}

	/** @brief A row from the actor's record (free): no engine memory is read. */
	void RowOfRecord(const DCLF::WriterPublish::ActorRecord& a_record, ActorRow& a_out)
	{
		a_out.position = a_record.vitals.position;
		a_out.actor = a_record.actor;
		a_out.formID = a_record.formID;
		a_out.clock = static_cast<std::uint8_t>(a_record.clock);
		a_out.bodies.resize(a_record.bodies.size());
		std::memcpy(a_out.bodies.data(), a_record.bodies.data(), a_record.bodies.size() * sizeof(float4));
	}

	/** @brief Observe mode: a live row against its actor's newest record. */
	void ObserveRow(const ActorRow& a_row)
	{
		using DCLF::WriterPublish::ActorReader;
		using DCLF::WriterPublish::ReaderCheck;
		const auto record = DCLF::WriterPublish::NewestActorRecord(a_row.actor);
		if (!record || record->formID != a_row.formID) {
			DCLF::WriterPublish::NoteReaderMiss(ActorReader::GrassBodies, fmt::format("{:08X}", a_row.formID));
			return;
		}
		if (!record->hasBodies) {
			DCLF::WriterPublish::NoteReader(ActorReader::GrassBodies, ReaderCheck::NoField);
			return;
		}
		// The player's position is written on the main thread after its 3D update (its movement), so free reads it live at the
		// capture, as the main thread's own state; only its bodies come from the record.
		const bool position = a_row.formID != 0x14 && std::memcmp(&a_row.position, &record->vitals.position, sizeof(RE::NiPoint3)) != 0;
		const bool bodies = a_row.bodies.size() != record->bodies.size() ||
		                    std::memcmp(a_row.bodies.data(), record->bodies.data(), a_row.bodies.size() * sizeof(float4)) != 0;
		if (!position && !bodies) {
			DCLF::WriterPublish::NoteReader(ActorReader::GrassBodies, ReaderCheck::Match);
			return;
		}
		float moved = 0.0f;
		std::size_t body = 0;
		if (bodies && a_row.bodies.size() == record->bodies.size())
			for (; body < a_row.bodies.size(); ++body) {
				const auto& a = a_row.bodies[body];
				const auto& b = record->bodies[body];
				if (std::memcmp(&a, b.data(), sizeof(float4)) != 0) {
					moved = std::sqrt((a.x - b[0]) * (a.x - b[0]) + (a.y - b[1]) * (a.y - b[1]) + (a.z - b[2]) * (a.z - b[2]));
					break;
				}
			}
		DCLF::WriterPublish::NoteReaderMismatch(ActorReader::GrassBodies, a_row.formID,
			fmt::format("position {}, bodies {} (live {}, published {}; body {} moved {:.3f}; record from {})", position, bodies, a_row.bodies.size(),
				record->bodies.size(), body, moved, DCLF::WriterPublish::SourceName(record->source)));
	}
}

void GrassCollision::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::grassCollision;
	if (!self.loaded)
		return;
	Block block{};
	const auto& camera = a_builder.Built().cameras.Current(Snapshot::ViewId::Main);
	auto& cache = Bodies();
	auto& npcs = Npcs();
	// The adopted value: the menu may write the setting on another thread once rendering moves off the game thread.
	auto& published = Published();
	if (!self.settings.EnableGrassCollision.Adopted() || !camera.valid) {
		Clear(cache);
		npcs.actors.clear();
		npcs.generation = 0;
		if (published.on.exchange(false, std::memory_order_relaxed))
			PrunePublished(true);
		a_builder.Set(block);
		return;
	}
	published.on.store(true, std::memory_order_relaxed);
	const RE::NiPoint3 cameraPosition = camera.position;
	// A load lets go of every actor's 3D.
	const auto epoch = a_builder.Built().loadEpoch;
	if (epoch != cache.loadEpoch) {
		Clear(cache);
		PrunePublished(true);
		cache.loadEpoch = epoch;
	}
	constexpr float range = MAX_ACTOR_DISTANCE + kNpcRangeMargin;
	// The simulation publication (snapact2.md): free takes every actor's row from its record, observe compares the live rows with
	// the newest records.
	using DCLF::WriterPublish::ActorReader;
	using DCLF::WriterPublish::ReaderCheck;
	const auto* records = DCLF::WriterPublish::ReadActors(a_builder.Built().sim.get());
	const bool observe = Simulation::Publication::Observes(Simulation::Publication::Family::Actors);
	// The NPCs again only after a lane step (or a load). The body cache counts these reads.
	const auto generation = Simulation::Lane::NpcGeneration();
	const bool readNpcs = generation != npcs.generation || epoch != npcs.loadEpoch;
	ActorRow playerRow;
	bool havePlayer = false;
	if (readNpcs) {
		published.step.fetch_add(1, std::memory_order_relaxed);
		PrunePublished(false);
	}
	if (records) {
		// Every capture: the rows cost no engine reads. A record without bodies (published before Grass Collision was on) is left out
		// until the actor's next publish.
		npcs.generation = generation;
		npcs.loadEpoch = epoch;
		npcs.actors.clear();
		records->ForEach([&](const void*, const DCLF::WriterPublish::ActorRecord& a_record) {
			if (!a_record.hasBodies) {
				DCLF::WriterPublish::NoteReader(ActorReader::GrassBodies, ReaderCheck::NoField);
				return;
			}
			DCLF::WriterPublish::NoteReader(ActorReader::GrassBodies, ReaderCheck::FromRecord);
			if (a_record.formID == 0x14) {
				RowOfRecord(a_record, playerRow);
				if (const auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))
					playerRow.position = player->GetPosition();
				havePlayer = true;
			} else if (cameraPosition.GetSquaredDistance(a_record.vitals.position) <= range * range)
				RowOfRecord(a_record, npcs.actors.emplace_back());
		});
	} else {
		if (readNpcs) {
			++cache.capture;
			npcs.generation = generation;
			npcs.loadEpoch = epoch;
			npcs.actors.clear();
			if (const auto processLists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton()); processLists) {
				for (auto& actorHandle : processLists->highActorHandles) {
					auto actor = actorHandle.get();
					if (!actor || !actor->Is3DLoaded())
						continue;
					auto* root = actor->Get3D(false);
					if (!root || cameraPosition.GetSquaredDistance(actor->GetPosition()) > range * range)
						continue;
					ReadActor(cache, *actor, root, npcs.actors.emplace_back());
				}
			}
			if (observe)
				for (const auto& row : npcs.actors)
					ObserveRow(row);
		}

		// The player at every capture. With CS_HAVOK_SPLIT=async the lane's Havok step may run beside this pass and move the player's
		// keyframed bodies: then the bodies of the last capture that read them are kept, under the player's position now.
		if (auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()); player && player->Is3DLoaded()) {
			if (auto* root = player->Get3D(false)) {
				static ActorRow s_lastPlayer;
				static bool s_lastValid = false;
				if (Simulation::Physics::QuietBegin()) {
					ReadActor(cache, *player, root, playerRow);
					Simulation::Physics::QuietEnd();
					s_lastPlayer = playerRow;
					s_lastValid = true;
					havePlayer = true;
					if (observe)
						ObserveRow(playerRow);
				} else if (s_lastValid) {
					playerRow = s_lastPlayer;
					playerRow.position = player->GetPosition();
					havePlayer = true;
				}
			}
		}
	}

	struct Candidate
	{
		const ActorRow* row;
		float sqDistance;
	};
	eastl::vector<Candidate> actorCandidates{};
	const auto addActorCandidate = [&](const ActorRow& a_row) {
		const float sqDistance = cameraPosition.GetSquaredDistance(a_row.position);
		if (sqDistance <= MAX_ACTOR_SQ_DISTANCE)
			actorCandidates.push_back({ &a_row, sqDistance });
	};
	for (const auto& row : npcs.actors)
		addActorCandidate(row);
	if (havePlayer)
		addActorCandidate(playerRow);

	std::sort(actorCandidates.begin(), actorCandidates.end(), [](const Candidate& a, const Candidate& b) {
		return a.sqDistance < b.sqDistance;
	});

	auto& boundingBoxData = block.boxes;
	boundingBoxData.reserve(MAX_BOUNDING_BOXES);

	auto& collisionsData = block.collisions;
	collisionsData.reserve(MAX_COLLISIONS);

	uint collisionIndexExtent = 0;
	// One actor's shapes at a time; kept across actors so its storage is reused.
	eastl::vector<float4> collisionShapes;

	for (const auto& actorCandidate : actorCandidates) {
		float distance = std::sqrt(actorCandidate.sqDistance);

		collisionShapes.clear();

		// The bodies in the walk's order, each centre relative to the camera.
		for (const auto& body : actorCandidate.row->bodies) {
			if (body.w < distance * MIN_COLLISION_RADIUS_DISTANCE_SCALE)
				continue;
			collisionShapes.push_back({ body.x - cameraPosition.x, body.y - cameraPosition.y, body.z - cameraPosition.z, body.w });
		}

		// Stable: the same bodies keep their order from capture to capture, so the presentation blend pairs them.
		std::stable_sort(collisionShapes.begin(), collisionShapes.end(), [](const float4& a, const float4& b) {
			return a.w > b.w;
		});

		BoundingBoxPacked boundingBox;
		boundingBox.MinExtent = { FLT_MAX, FLT_MAX };
		boundingBox.MaxExtent = { -FLT_MAX, -FLT_MAX };

		boundingBox.IndexStart = collisionIndexExtent;
		boundingBox.IndexEnd = collisionIndexExtent;

		uint boundingBoxCollisions = 0;

		for (const auto& data : collisionShapes) {
			collisionsData.push_back(data);

			float2 pointMin(data.x - data.w, data.y - data.w);
			float2 pointMax(data.x + data.w, data.y + data.w);

			boundingBox.MinExtent.x = std::min(boundingBox.MinExtent.x, pointMin.x);
			boundingBox.MinExtent.y = std::min(boundingBox.MinExtent.y, pointMin.y);

			boundingBox.MaxExtent.x = std::max(boundingBox.MaxExtent.x, pointMax.x);
			boundingBox.MaxExtent.y = std::max(boundingBox.MaxExtent.y, pointMax.y);

			boundingBox.IndexEnd++;

			boundingBoxCollisions++;

			if (boundingBoxCollisions == MAX_COLLISIONS_PER_BOUNDING_BOX)
				break;
		}

		if (boundingBox.IndexStart != boundingBox.IndexEnd) {
			boundingBoxData.push_back(boundingBox);
			block.sources.push_back({ actorCandidate.row->formID, actorCandidate.row->clock });
			collisionIndexExtent = boundingBox.IndexEnd;
			if (boundingBoxData.size() == MAX_BOUNDING_BOXES)
				break;
		}
	}

	// Actors not read this time are let go only when the NPCs were read: the player alone does not see them.
	if (readNpcs && !records)
		Prune(cache);
	RetireReleased(cache);
	a_builder.Set(std::move(block));
}

const GrassCollision::Block& GrassCollision::FrameBlock()
{
	static const Block empty{};
	const Block* block = Snapshot::CurrentBlock<Block>();
	return block ? *block : empty;
}

const GrassCollision::Block& GrassCollision::PresentedBlock(const Block& a_block)
{
	using Clock = Simulation::Publication::Clock;
	if (!Snapshot::PresentationClock::Available() || !Snapshot::FrameCamera::Owned() || a_block.sources.size() != a_block.boxes.size())
		return a_block;
	const auto& snapshot = Snapshot::Current();
	if (!snapshot)
		return a_block;
	const auto& camera = snapshot->cameras.Current(Snapshot::ViewId::Main);
	if (!camera.valid)
		return a_block;
	// The frame camera's take starts the render's presentation clocks.
	(void)Snapshot::FrameCamera::View();
	static Snapshot::PresentationTrack track;
	static Block presented, rebased;
	static std::vector<float> values;
	// The shapes are relative to the snapshot's eye: the samples are kept in world space.
	const RE::NiPoint3 eye = camera.position;
	// The shader takes them relative to the frame camera's eye (CameraPosAdjust), the drawn camera, which the presentation blend and
	// late look move off the snapshot's: the result moves by the difference.
	const auto& frameEye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	const RE::NiPoint3 shift{ eye.x - frameEye.x, eye.y - frameEye.y, eye.z - frameEye.z };
	const auto rebase = [&](const Block& a_out) -> const Block& {
		if (shift.x == 0.0f && shift.y == 0.0f && shift.z == 0.0f)
			return a_out;
		if (&rebased != &a_out)
			rebased = a_out;
		for (auto& shape : rebased.collisions) {
			shape.x += shift.x;
			shape.y += shift.y;
			shape.z += shift.z;
		}
		for (auto& box : rebased.boxes) {
			box.MinExtent = { box.MinExtent.x + shift.x, box.MinExtent.y + shift.y };
			box.MaxExtent = { box.MaxExtent.x + shift.x, box.MaxExtent.y + shift.y };
		}
		return rebased;
	};
	track.BeginRender(Snapshot::PresentationClock::Current());
	// The adopted snapshot has Motion Interpolation off: the bodies as captured.
	if (!Snapshot::PresentationClock::Current().enabled) {
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Grass, 0);
		return rebase(a_block);
	}
	const auto boxShapes = [&](std::size_t a_box) {
		const auto& box = a_block.boxes[a_box];
		const std::size_t first = (std::min)(static_cast<std::size_t>(box.IndexStart), a_block.collisions.size());
		const std::size_t end = std::clamp(static_cast<std::size_t>(box.IndexEnd), first, a_block.collisions.size());
		return std::pair{ first, end };
	};
	if (track.BeginFeed(snapshot->id + 1)) {
		std::array<double, 2> times{ Snapshot::PresentationClock::MainTime(*snapshot), snapshot->sim ? Snapshot::PresentationClock::LaneTime(*snapshot->sim) : 0.0 };
		for (std::size_t b = 0; b < a_block.boxes.size(); ++b) {
			const auto& source = a_block.sources[b];
			if (source.clock >= times.size())
				continue;
			const auto [first, end] = boxShapes(b);
			values.clear();
			for (std::size_t k = first; k < end; ++k) {
				const auto& shape = a_block.collisions[k];
				values.insert(values.end(), { shape.x + eye.x, shape.y + eye.y, shape.z + eye.z, shape.w });
			}
			track.Feed(source.formID, static_cast<Clock>(source.clock), times[source.clock], values, 4);
		}
		track.EndFeed();
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Grass, track.Size());
	}
	// The presentation measurement: the centre of the player's and the watched NPC's bodies, drawn and newest.
	const std::uint32_t watched = StallProbe::On() ? StallProbe::WatchedNpc() : 0u;
	const auto probe = [&](const RE::FormID a_formID, std::size_t a_first, std::size_t a_end, const float* a_drawn) {
		if (!StallProbe::On() || a_end <= a_first || (a_formID != 0x14 && (!watched || a_formID != watched)))
			return;
		RE::NiPoint3 drawn{}, newest{};
		for (std::size_t k = a_first; k < a_end; ++k) {
			const auto& shape = a_block.collisions[k];
			newest += RE::NiPoint3(shape.x, shape.y, shape.z);
			const float* v = a_drawn ? a_drawn + (k - a_first) * 4 : nullptr;
			drawn += v ? RE::NiPoint3(v[0] - eye.x, v[1] - eye.y, v[2] - eye.z) : RE::NiPoint3(shape.x, shape.y, shape.z);
		}
		const float n = static_cast<float>(a_end - a_first);
		const bool player = a_formID == 0x14;
		StallProbe::OnDrawnPoint(player ? StallProbe::WatchedPoint::PlayerGrass : StallProbe::WatchedPoint::NpcGrass, drawn / n + eye);
		StallProbe::OnDrawnPoint(player ? StallProbe::WatchedPoint::PlayerGrassNewest : StallProbe::WatchedPoint::NpcGrassNewest, newest / n + eye);
	};
	bool any = false;
	for (std::size_t b = 0; b < a_block.boxes.size(); ++b) {
		const auto& source = a_block.sources[b];
		if (source.clock == Block::kNoClock)
			continue;
		const auto [first, end] = boxShapes(b);
		values.resize((end - first) * 4);
		if (!track.Evaluate(source.formID, values)) {
			probe(source.formID, first, end, nullptr);
			continue;
		}
		probe(source.formID, first, end, values.data());
		if (!any) {
			presented = a_block;
			any = true;
		}
		auto& box = presented.boxes[b];
		box.MinExtent = { FLT_MAX, FLT_MAX };
		box.MaxExtent = { -FLT_MAX, -FLT_MAX };
		for (std::size_t k = first; k < end; ++k) {
			const float* v = values.data() + (k - first) * 4;
			auto& shape = presented.collisions[k];
			shape = { v[0] - eye.x, v[1] - eye.y, v[2] - eye.z, v[3] };
			box.MinExtent.x = std::min(box.MinExtent.x, shape.x - shape.w);
			box.MinExtent.y = std::min(box.MinExtent.y, shape.y - shape.w);
			box.MaxExtent.x = std::max(box.MaxExtent.x, shape.x + shape.w);
			box.MaxExtent.y = std::max(box.MaxExtent.y, shape.y + shape.w);
		}
	}
	return rebase(any ? presented : a_block);
}

GrassCollision::PerFrame GrassCollision::NextPerFrame(const RE::NiPoint3& a_eye, const Block& a_block)
{
	PerFrame perFrameData{};

	auto eyePosNI = a_eye;
	if (!std::exchange(hasPrevEye, true))
		prevEyePos = eyePosNI;

	auto eyePos = float2{ eyePosNI.x, eyePosNI.y };

	float worldSize = 4096.0f;
	uint textureArrayDims = 512;

	float cellSize = worldSize / textureArrayDims;

	auto cellID = eyePos / cellSize;
	cellID = { round(cellID.x), round(cellID.y) };
	auto cellOrigin = cellID * cellSize;

	float2 cellIDDiff = prevCellID - cellID;
	prevCellID = cellID;

	perFrameData.PosOffset = cellOrigin - eyePos;

	perFrameData.ArrayOrigin = {
		((int)cellID.x - textureArrayDims / 2) % textureArrayDims,
		((int)cellID.y - textureArrayDims / 2) % textureArrayDims
	};

	perFrameData.ValidMargin = { (int)cellIDDiff.x, (int)cellIDDiff.y };

	// The grass springs back in game time (0 while paused), stepped once per new snapshot: a repeat holds it.
	perFrameData.TimeDelta = Snapshot::StepOnce(steppedSnapshot);

	perFrameData.CameraHeightDelta = prevEyePos.z - eyePosNI.z;

	perFrameData.BoundingBoxCount = std::min((uint)a_block.boxes.size(), MAX_BOUNDING_BOXES);

	prevEyePos = eyePosNI;
	return perFrameData;
}

void GrassCollision::Update(const RE::NiPoint3& a_eye)
{
	static Util::FrameChecker frameChecker;
	if (frameChecker.IsNewFrame()) {
		if (!collisionTexture)
			return;

		const auto& block = PresentedBlock(FrameBlock());
		const PerFrame perFrameData = NextPerFrame(a_eye, block);
		LogColliders("D3D11", block);

		auto context = globals::d3d::context;

		if (!block.collisions.empty()) {
			D3D11_MAPPED_SUBRESOURCE mapped;
			DX::ThrowIfFailed(context->Map(collisionInstances->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			size_t bytes = sizeof(float4) * block.collisions.size();
			memcpy_s(mapped.pData, bytes, block.collisions.data(), bytes);
			context->Unmap(collisionInstances->resource.get(), 0);
		}

		if (perFrameData.BoundingBoxCount > 0) {
			D3D11_MAPPED_SUBRESOURCE mapped;
			DX::ThrowIfFailed(context->Map(collisionBoundingBoxes->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			size_t bytes = sizeof(BoundingBoxPacked) * perFrameData.BoundingBoxCount;
			memcpy_s(mapped.pData, bytes, block.boxes.data(), bytes);
			context->Unmap(collisionBoundingBoxes->resource.get(), 0);
		}

		perFrame->Update(perFrameData);
		lastPerFrame = perFrameData;

		UpdateCollisionTexture();
		BindCollision();
	}
}

void GrassCollision::BindCollision() const
{
	auto context = globals::d3d::context;
	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->VSSetConstantBuffers(5, ARRAYSIZE(buffers), buffers);
	ID3D11ShaderResourceView* srvs[] = { CollisionSRV() };
	context->VSSetShaderResources(100, ARRAYSIZE(srvs), srvs);
}

void GrassCollision::LoadSettings(json& o_json)
{
	settings = o_json;
}

void GrassCollision::SaveSettings(json& o_json)
{
	o_json = settings;
}

void GrassCollision::RestoreDefaultSettings()
{
	settings = {};
}

void GrassCollision::PostPostLoad()
{
	Hooks::Install();
	Snapshot::RegisterCapture(&GrassCollision::Capture);
	if (Simulation::Publication::Publishes(Simulation::Publication::Family::Actors))
		DCLF::WriterPublish::SetBodiesSampler(&SampleBodies);
	GrassShared::OnStoodDownFrame(&GrassCollision::StoodDownUpdate);
}

ID3D11ShaderResourceView* GrassCollision::CollisionSRV() const
{
	if (auto* view = ORGGrassCollision::Get().CollisionSRV())
		return view;
	return collisionTexture ? collisionTexture->srv.get() : nullptr;
}

void GrassCollision::PublishCollision() const
{
	static_assert(sizeof(PerFrame) <= sizeof(GrassShared::Collision::perFrame));
	GrassShared::Collision published;
	published.texture = CollisionSRV();
	std::memcpy(published.perFrame.data(), &lastPerFrame, sizeof(PerFrame));
	GrassShared::PublishCollision(published);
}

void GrassCollision::LogColliders(const char* a_path, const Block& a_block)
{
	static const bool requested = Switches::On("CS_GRASS_COLLISION_STATS");
	const auto frame = globals::state->frameCount;
	if (!requested || frame % 120 != 0)
		return;
	logger::info("[GRASS COLLISION] frame {} ({}): {} colliders, {} collision shapes", frame, a_path,
		std::min((uint)a_block.boxes.size(), MAX_BOUNDING_BOXES), a_block.collisions.size());
}

void GrassCollision::StoodDownUpdate(const GrassShared::StoodDownFrame& a_frame)
{
	auto& self = globals::features::grassCollision;
	// The render graph's path updates and publishes at EarlyPrepass, before DCLF's depth commit reads what is published.
	if (!self.collisionTexture || !self.perFrame || ORGGrassCollision::Get().IsActive())
		return;

	self.Update(RE::NiPoint3(a_frame.eye[0], a_frame.eye[1], a_frame.eye[2]));
	self.PublishCollision();
}

void GrassCollision::EarlyPrepass()
{
	auto& graph = ORGGrassCollision::Get();
	if (!graph.IsActive() || !perFrame)
		return;

	// The main view's eye, the frame camera's (the drawn camera): PresentedBlock makes the colliders relative to it.
	const auto& snapshot = Snapshot::Current();
	if (!snapshot || !snapshot->cameras.Current(Snapshot::ViewId::Main).valid)
		return;
	const auto& block = PresentedBlock(FrameBlock());
	RE::NiPoint3 eye = snapshot->cameras.Current(Snapshot::ViewId::Main).position;
	if (Snapshot::FrameCamera::Owned()) {
		const auto& frameEye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		eye = { frameEye.x, frameEye.y, frameEye.z };
	}
	const PerFrame perFrameData = NextPerFrame(eye, block);
	LogColliders("ORG", block);

	// The frame's update, as the D3D11 path uploads it: the graph's path stages it for the anchor.
	const size_t collisions = std::min(block.collisions.size(), (size_t)MAX_COLLISIONS);
	graph.Stage({ .perFrame = std::as_bytes(std::span(&perFrameData, 1)),
		.boxes = std::as_bytes(std::span(block.boxes.data(), perFrameData.BoundingBoxCount)),
		.instances = std::as_bytes(std::span(block.collisions.data(), perFrameData.BoundingBoxCount ? collisions : 0)),
		.enabled = settings.EnableGrassCollision });

	// The engine's grass reads these from its first SetupGeometry of the frame; DCLF's grass from the depth commit, later on this
	// thread. They place the texture's cells, so DCLF must draw with this frame's values: they are published every frame. A draw
	// with an older frame's values reads each cell where the eye was then, and the grass bends ahead of a moving player.
	// GrassShared::DclfOwned is no gate here: the game half sets it and the render's BeginFrame clears it.
	perFrame->Update(perFrameData);
	lastPerFrame = perFrameData;
	PublishCollision();
}

void GrassCollision::SetupResources()
{
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>(), "GrassCollision::PerFrameCB");

	const ORGGrassCollision::Limits limits{ .perFrameBytes = sizeof(PerFrame),
		.maxBoxes = MAX_BOUNDING_BOXES,
		.boxStride = sizeof(BoundingBoxPacked),
		.maxInstances = MAX_COLLISIONS,
		.instanceStride = sizeof(float4),
		.texture = CollisionTextureDesc() };
	// The render graph's collision texture replaces the D3D11 one.
	if (!ORGGrassCollision::Get().Setup(limits))
		CreateD3D11Resources();
}

void GrassCollision::CreateD3D11Resources()
{
	if (collisionTexture)
		return;

	{
		const D3D11_TEXTURE2D_DESC texDesc = CollisionTextureDesc();

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 1 }
		};

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		collisionTexture = new Texture2D(texDesc, GrassShared::kCollisionGraphId.data());
		collisionTexture->CreateSRV(srvDesc);
		collisionTexture->CreateUAV(uavDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(BoundingBoxPacked);
		sbDesc.ByteWidth = sizeof(BoundingBoxPacked) * MAX_BOUNDING_BOXES;
		collisionBoundingBoxes = eastl::make_unique<Buffer>(sbDesc, nullptr, "GrassCollision::BoundingBoxes");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_BOUNDING_BOXES;
		collisionBoundingBoxes->CreateSRV(srvDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(float4);
		sbDesc.ByteWidth = sizeof(float4) * MAX_COLLISIONS;
		collisionInstances = eastl::make_unique<Buffer>(sbDesc, nullptr, "GrassCollision::Instances");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_COLLISIONS;
		collisionInstances->CreateSRV(srvDesc);
	}
}

bool GrassCollision::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Grass:
		return true;
	default:
		return false;
	}
}

void GrassCollision::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	auto& self = globals::features::grassCollision;
	if (ORGGrassCollision::Get().IsActive()) {
		// The render graph updated the texture at EarlyPrepass: bind it and its constants for the frame's grass.
		static Util::FrameChecker frameChecker;
		if (frameChecker.IsNewFrame() && self.perFrame)
			self.BindCollision();
	} else
		self.Update(Util::GetEyePosition());
	func(This, Pass, RenderFlags);
}

void GrassCollision::ClearShaderCache()
{
	if (collisionUpdateCS)
		collisionUpdateCS->Release();
	collisionUpdateCS = nullptr;
}

ID3D11ComputeShader* GrassCollision::GetCollisionUpdateCS()
{
	if (!collisionUpdateCS) {
		logger::debug("Compiling CollisionUpdateCS");
		collisionUpdateCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GrassCollision\\CollisionUpdateCS.hlsl", {}, "cs_5_0"));
	}
	return collisionUpdateCS;
}

void GrassCollision::UpdateCollisionTexture()
{
	auto context = globals::d3d::context;

	if (!settings.EnableGrassCollision) {
		float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		globals::profiler->BeginPass("GrassCollision::Clear");
		context->ClearUnorderedAccessViewFloat(collisionTexture->uav.get(), clearColor);
		globals::profiler->EndPass();
		return;
	}

	{
		ID3D11Buffer* buffers[1] = { *CS_ENGINE_READ(BoundState, BoundState, globals::game::perFrame) };
		context->CSSetConstantBuffers(12, 1, buffers);
	}

	{
		ID3D11Buffer* buffers[1] = { perFrame->CB() };
		context->CSSetConstantBuffers(0, 1, buffers);

		ID3D11ShaderResourceView* srvs[] = {
			collisionBoundingBoxes->srv.get(),
			collisionInstances->srv.get(),
		};

		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

		ID3D11UnorderedAccessView* uavs[] = { collisionTexture->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(GetCollisionUpdateCS(), nullptr, 0);
		globals::profiler->BeginPass("GrassCollision::CollisionUpdate");
		context->Dispatch(512 / 8, 512 / 8, 1);
		globals::profiler->EndPass();
	}

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11Buffer* null_buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &null_buffer);

	ID3D11UnorderedAccessView* null_uavs[1] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
}
#undef I18N_KEY_PREFIX
