#include "GrassCollision.h"
#include "GrassCollision/ORGGrassCollision.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"

#include <ankerl/unordered_dense.h>

#include "Globals.h"
#include "GrassShared/GrassFrame.h"
#include "I18n/I18n.h"
#include "RenderGraph/Switches.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Simulation/Lane.h"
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
	bool StillOf(const CachedBody& a_body, const RE::NiAVObject* a_root)
	{
		if (!a_root || !a_body.node)
			return false;
		const auto* object = a_body.node->collisionObject.get();
		if (!object || object != a_body.object || static_cast<const RE::bhkNiCollisionObject*>(object)->body.get() != a_body.body)
			return false;
		RE::NiPointer<RE::NiAVObject> above = a_body.node;
		for (std::uint32_t depth = 0; above && depth < 256; ++depth) {
			if (above.get() == a_root)
				return true;
			above = RE::NiPointer<RE::NiAVObject>(above->parent);
		}
		return false;
	}

	/** @brief a_actor's bodies for this capture: walked again when its 3D changed, a kept body left it, or the walk is due. */
	const std::vector<CachedBody>& BodiesOf(BodyCache& a_cache, RE::Actor& a_actor, RE::NiAVObject* a_root)
	{
		static const std::vector<CachedBody> none;
		if (!a_root)
			return none;
		const auto handle = a_actor.GetHandle().native_handle();
		auto [it, added] = a_cache.actors.try_emplace(handle);
		auto& entry = it->second;
		entry.seen = a_cache.capture;
		if (added || entry.root != a_root || a_cache.capture - entry.walked >= kRewalkCaptures) {
			Walk(a_cache, entry, a_root);
			// A new actor's next walk is placed in the cycle by its handle, so the actors' walks spread over the captures.
			if (added)
				entry.walked -= handle % kRewalkCaptures;
			return entry.bodies;
		}
		for (const auto& body : entry.bodies)
			if (!StillOf(body, a_root)) {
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
		a_out.bodies.clear();
		for (const auto& cached : BodiesOf(a_cache, a_actor, a_root)) {
			RE::hkVector4 massCenter;
			cached.body->GetCenterOfMassWorld(massCenter);
			float massTrans[4];
			_mm_storeu_ps(massTrans, massCenter.quad);
			const RE::NiPoint3 center = RE::NiPoint3(massTrans[0], massTrans[1], massTrans[2]) * RE::bhkWorld::GetWorldScaleInverse();
			a_out.bodies.push_back({ center.x, center.y, center.z, cached.radius });
		}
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
	if (!self.settings.EnableGrassCollision.Adopted() || !camera.valid) {
		Clear(cache);
		npcs.actors.clear();
		npcs.generation = 0;
		a_builder.Set(block);
		return;
	}
	const RE::NiPoint3 cameraPosition = camera.position;
	// A load lets go of every actor's 3D.
	const auto epoch = a_builder.Built().loadEpoch;
	if (epoch != cache.loadEpoch) {
		Clear(cache);
		cache.loadEpoch = epoch;
	}
	// The NPCs again only after a lane step (or a load). The body cache counts these reads.
	const auto generation = Simulation::Lane::NpcGeneration();
	const bool readNpcs = generation != npcs.generation || epoch != npcs.loadEpoch;
	if (readNpcs) {
		++cache.capture;
		npcs.generation = generation;
		npcs.loadEpoch = epoch;
		npcs.actors.clear();
		constexpr float range = MAX_ACTOR_DISTANCE + kNpcRangeMargin;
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
	}

	// The player at every capture.
	ActorRow playerRow;
	bool havePlayer = false;
	if (auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()); player && player->Is3DLoaded()) {
		if (auto* root = player->Get3D(false)) {
			ReadActor(cache, *player, root, playerRow);
			havePlayer = true;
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

		std::sort(collisionShapes.begin(), collisionShapes.end(), [](const float4& a, const float4& b) {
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
			collisionIndexExtent = boundingBox.IndexEnd;
			if (boundingBoxData.size() == MAX_BOUNDING_BOXES)
				break;
		}
	}

	// Actors not read this time are let go only when the NPCs were read: the player alone does not see them.
	if (readNpcs)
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

		const auto& block = FrameBlock();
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

	// The main view's eye, the snapshot's main camera: the colliders are relative to it.
	const auto& snapshot = Snapshot::Current();
	if (!snapshot || !snapshot->cameras.Current(Snapshot::ViewId::Main).valid)
		return;
	const auto& block = FrameBlock();
	const PerFrame perFrameData = NextPerFrame(snapshot->cameras.Current(Snapshot::ViewId::Main).position, block);
	LogColliders("ORG", block);

	// The frame's update, as the D3D11 path uploads it: the graph's path stages it for the anchor.
	const size_t collisions = std::min(block.collisions.size(), (size_t)MAX_COLLISIONS);
	graph.Stage({ .perFrame = std::as_bytes(std::span(&perFrameData, 1)),
		.boxes = std::as_bytes(std::span(block.boxes.data(), perFrameData.BoundingBoxCount)),
		.instances = std::as_bytes(std::span(block.collisions.data(), perFrameData.BoundingBoxCount ? collisions : 0)),
		.enabled = settings.EnableGrassCollision });

	// The engine's grass reads these from its first SetupGeometry of the frame; DCLF's grass from the depth commit.
	perFrame->Update(perFrameData);
	lastPerFrame = perFrameData;
	if (GrassShared::DclfOwned())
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
