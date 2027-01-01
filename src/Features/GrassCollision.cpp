#include "GrassCollision.h"
#include "GrassCollision/GrassCollisionPasses.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "Simulation/Publication.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Holders.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"

#include <ankerl/unordered_dense.h>

#include "Globals.h"
#include "I18n/I18n.h"
#include "Simulation/Step.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/Zones.h"
#include "Wind.h"

#define I18N_KEY_PREFIX "feature.grass_collision."

static constexpr uint MAX_BOUNDING_BOXES = 64;
static constexpr uint MAX_COLLISIONS_PER_BOUNDING_BOX = 64;
static constexpr uint MAX_COLLISIONS = MAX_BOUNDING_BOXES * MAX_COLLISIONS_PER_BOUNDING_BOX;
static constexpr float MAX_ACTOR_DISTANCE = 2048.0f;
static constexpr float MAX_ACTOR_SQ_DISTANCE = MAX_ACTOR_DISTANCE * MAX_ACTOR_DISTANCE;
static constexpr float MIN_COLLISION_RADIUS_DISTANCE_SCALE = 0.001f;

namespace
{
	// Reads of an actor's bodies between two walks of its whole 3D. A new body shows only at the next walk.
	constexpr std::uint32_t kRewalkReads = 16;

	struct CachedBody
	{
		RE::NiPointer<RE::NiAVObject> node;  // the body's scene object, held so the pointers below stay comparable
		const RE::NiCollisionObject* object;
		RE::bhkRigidBody* body;
		float radius;
	};

	struct ActorBodies
	{
		const RE::NiAVObject* root = nullptr;
		std::uint32_t walked = 0;  // the read that walked it
		std::uint32_t step = 0;    // the NPC step (PublishedBodies::step) that last used it
		std::vector<CachedBody> bodies;
	};

	/** @brief Kept across reads, because a walk of an actor's whole 3D is slow. */
	struct BodyCache
	{
		ankerl::unordered_dense::map<std::uint32_t, ActorBodies> actors;
		std::uint32_t reads = 0;
		// Released on the retire queue's engine lane, since the last reference to a node may run engine destructors.
		std::vector<RE::NiPointer<RE::NiRefObject>> released;
	};

	void Release(BodyCache& a_cache, std::vector<CachedBody>& a_bodies)
	{
		for (auto& body : a_bodies)
			a_cache.released.emplace_back(std::move(body.node));
		a_bodies.clear();
	}

	void RetireReleased(BodyCache& a_cache)
	{
		Snapshot::Retire::ReleaseAll(std::exchange(a_cache.released, {}));
	}

	/** @brief What Util::GetShapeBound reads, without the centre. False where it returns false. */
	bool BodyOf(RE::bhkNiCollisionObject* a_object, RE::bhkRigidBody*& a_body, float& a_radius)
	{
		auto* rigid = a_object->body.get() ? a_object->body.get()->AsBhkRigidBody() : nullptr;
		auto* havok = rigid ? skyrim_cast<RE::hkpRigidBody*>(rigid->referencedObject.get()) : nullptr;
		if (!rigid || !havok || skyrim_cast<RE::hkpListShape*>(havok))
			return false;
		a_body = rigid;
		return Util::ExtractShapeBound(havok->collidable.GetShape(), a_radius);
	}

	/** @brief Util::TraverseCollision holds each node it visits. */
	void Walk(BodyCache& a_cache, ActorBodies& a_actor, RE::NiAVObject* a_root)
	{
		Release(a_cache, a_actor.bodies);
		a_actor.root = a_root;
		a_actor.walked = a_cache.reads;
		Util::TraverseCollision(a_root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			RE::bhkRigidBody* body = nullptr;
			float radius = 0.0f;
			if (a_object->sceneObject && BodyOf(a_object, body, radius))
				a_actor.bodies.push_back({ RE::NiPointer<RE::NiAVObject>(a_object->sceneObject), a_object, body, radius });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}

	/** @brief Runs on the 3D's only writer thread, so no node needs holding. */
	bool StillOf(const CachedBody& a_body, const RE::NiAVObject* a_root)
	{
		if (!a_root || !a_body.node)
			return false;
		const auto* object = a_body.node->collisionObject.get();
		if (!object || object != a_body.object || static_cast<const RE::bhkNiCollisionObject*>(object)->body.get() != a_body.body)
			return false;
		for (const RE::NiAVObject* above = a_body.node.get(); above; above = above->parent)
			if (above == a_root)
				return true;
		return false;
	}

	const std::vector<CachedBody>& BodiesOf(BodyCache& a_cache, std::uint32_t a_formID, RE::NiAVObject* a_root, std::uint32_t a_step)
	{
		auto [it, added] = a_cache.actors.try_emplace(a_formID);
		auto& entry = it->second;
		entry.step = a_step;
		if (added || entry.root != a_root || a_cache.reads - entry.walked >= kRewalkReads) {
			Walk(a_cache, entry, a_root);
			// Spreads the actors' walks over the reads.
			if (added)
				entry.walked -= a_formID % kRewalkReads;
			return entry.bodies;
		}
		for (const auto& body : entry.bodies)
			if (!StillOf(body, a_root)) {
				Walk(a_cache, entry, a_root);
				break;
			}
		return entry.bodies;
	}

	/** @brief The bodies' centres of mass in the world and their radii. */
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

	/** @brief Read on the actors' writer threads after the world pass. Sharded by actor, since many publish at once. */
	struct PublishedBodies
	{
		static constexpr std::size_t kShards = 64;
		// Entries unused for this many NPC reads are let go.
		static constexpr std::uint32_t kStaleSteps = 8;
		struct Shard
		{
			std::mutex lock;
			BodyCache cache;
		};
		std::array<Shard, kShards> shards;
		std::atomic<std::uint32_t> step{ 1 };  // stepped by the capture at each new NPC step
		std::atomic<bool> on{ false };         // new records carry bodies
	};

	PublishedBodies& Published()
	{
		// Never destroyed: nothing may release engine objects while the process is torn down.
		static auto& published = *new PublishedBodies;
		return published;
	}

	::Snapshot::Holders::Count PublishedCount(bool a_released)
	{
		::Snapshot::Holders::Count count;
		for (auto& shard : Published().shards) {
			std::scoped_lock guard(shard.lock);
			if (a_released)
				count.items += shard.cache.released.size();
			else
				for (const auto& [key, actor] : shard.cache.actors)
					count.items += actor.bodies.size();
		}
		return count;
	}

	[[maybe_unused]] const bool g_grassCollisionHolders = ::Snapshot::Holders::Register({ .name = "GrassCollision.Bodies", .bound = ::Snapshot::Holders::Bound::Record, .side = ::Snapshot::Holders::Side::Any, .count = [] { return PublishedCount(false); }, .holds = "an actor's collision body node reference, cached for the grass" });
	[[maybe_unused]] const bool g_grassCollisionReleasedHolders = ::Snapshot::Holders::Register({ .name = "GrassCollision.Released", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Any, .count = [] { return PublishedCount(true); }, .holds = "a body node let go of, waiting for the next prune to push it to the engine lane" });

	/** @brief WriterPublish's bodies sampler. */
	void SampleBodies(RE::Actor& a_actor, std::vector<std::array<float, 4>>& a_out)
	{
		auto& published = Published();
		if (!published.on.load(std::memory_order_relaxed))
			return;
		auto* root = a_actor.Get3D(false);
		if (!root)
			return;
		const std::uint32_t key = a_actor.GetFormID();
		auto& shard = published.shards[(key * 2654435761u >> 16) % PublishedBodies::kShards];
		std::scoped_lock guard(shard.lock);
		// The capture clears it, then prunes each shard once: bodies added after that would stay.
		if (!published.on.load(std::memory_order_relaxed))
			return;
		++shard.cache.reads;
		Centres(BodiesOf(shard.cache, key, root, published.step.load(std::memory_order_relaxed)), a_out);
	}

	/** @brief Main thread, at the capture. */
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
	WindFollowShared,
	WindStormBoost,
	WindGustStrength,
	WindFlutterStrength,
	WindFlutterSpeed,
	WindStormRipple,
	WindStormWaveSpeed,
	WindStormWaveVariation,
	WindGustFront,
	WindFrontSpeed)

GrassCollision::GrassCollision()
{
	CS_BIND_SETTINGS("GrassCollision", settings, EnableGrassCollision);
}

void GrassCollision::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable Grass Collision"), settings.EnableGrassCollision);

	DrawWindSettings();
}

void GrassCollision::DrawWindSettings()
{
	ImGui::SeparatorText(T(TKEY("wind"), "Wind"));
	{
		const auto& wind = Wind::Get();
		const float gustNow = Wind::GetCameraGust() * settings.WindGustStrength;
		ImGui::Text("%s", std::vformat(T(TKEY("wind_gust_status"), "Gust now: {:.2f}"), std::make_format_args(gustNow)).c_str());
		// Front nearby: 0 with no gust in range, rising as a gust front approaches, 1 when a full gust is at the player, falling as it moves away.
		// Sampled with the same camera shift as the rendered table, so it matches the gusts reaching the player's grass.
		// With the gust front off every blade gets the current gust at once, so the readout is that gust.
		float frontNearby = settings.WindGustFront ? 0.0f : std::clamp(wind.gust, 0.0f, 1.0f);
		if (settings.WindGustFront) {
			for (uint32_t i = 0; i < kGustTableSize; ++i) {
				const float offset = GustTableOffset(i);
				frontNearby = std::max(frontNearby, Wind::GetGustAtOffset(offset - frontCameraDelay) * (1.0f - std::abs(offset) / kGustTableHalfWindow));
			}
		}
		ImGui::Text("%s", std::vformat(T(TKEY("wind_front_status"), "Gust front nearby: {:.2f}"), std::make_format_args(frontNearby)).c_str());
	}
	ImGui::Checkbox(T(TKEY("wind_follow_shared"), "Follow Shared Wind Direction"), &settings.WindFollowShared);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_follow_shared_tooltip"),
							  "Grass leans along the same wind direction as rain, snow and Tree Wind. Off = the engine's fixed grass wind direction."));
	}
	ImGui::SliderFloat(T(TKEY("wind_storm_boost"), "Storm Sway Boost"), &settings.WindStormBoost, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_storm_boost_tooltip"),
							  "Extra grass sway in a full storm, on top of the weather's own grass wind. 1 = twice as strong at full storminess. 0 = off."));
	}
	ImGui::SliderFloat(T(TKEY("wind_gust_strength"), "Gust Strength"), &settings.WindGustStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_gust_strength_tooltip"),
							  "How hard a gust pushes the grass over along the wind, and how much the ripple fades while it lasts. Gusts are rarer and weaker in calm weather. 0 = no gusts."));
	}
	ImGui::SliderFloat(T(TKEY("wind_flutter_strength"), "Flutter Strength"), &settings.WindFlutterStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_flutter_strength_tooltip"), "Fast shaking of the grass on top of the lean. Only during gusts: none as a gust starts, strongest at its peak, none as it ends. The same at a gust peak in calm and storm weather; rain adds 25%. Storms bring more and longer gusts. 0 = off."));
	}
	ImGui::SliderFloat(T(TKEY("wind_flutter_speed"), "Flutter Speed"), &settings.WindFlutterSpeed, 2.0f, 15.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_flutter_speed_tooltip"), "How fast the grass shakes, in shakes per second."));
	}
	ImGui::SliderFloat(T(TKEY("wind_storm_ripple"), "Storm Ripple"), &settings.WindStormRipple, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_storm_ripple_tooltip"), "How much of the rolling ripple is left in a full storm. 1 = unchanged. Lower = storms are mostly gusts and flutter."));
	}
	ImGui::SliderFloat(T(TKEY("wind_storm_wave_speed"), "Storm Wave Speed"), &settings.WindStormWaveSpeed, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_storm_wave_speed_tooltip"), "How much faster the grass waves move in a full storm. 0 = vanilla speed, 1 = twice as fast, 2 = three times as fast."));
	}
	ImGui::SliderFloat(T(TKEY("wind_storm_wave_variation"), "Storm Wave Variation"), &settings.WindStormWaveVariation, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_storm_wave_variation_tooltip"), "How irregular storm waves are: random length and height instead of a steady wave. 0 = steady."));
	}
	ImGui::Checkbox(T(TKEY("wind_gust_front"), "Gust Front"), &settings.WindGustFront);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_gust_front_tooltip"), "A gust sweeps across the land along the wind, reaching grass downwind later. Off = a gust reaches all grass at the same moment."));
	}
	ImGui::SliderFloat(T(TKEY("wind_front_speed"), "Front Speed"), &settings.WindFrontSpeed, kMinFrontSpeed, 4000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_front_speed_tooltip"), "How fast a gust front travels, in game units per second. Lower = a slower, more visible sweep; higher = nearly at once."));
	}
}

GrassCollision::GrassWindCB GrassCollision::StepWindConstants(const RE::NiPoint3& eyePosition)
{
	GrassWindCB params{};
	const auto& wind = Wind::Get();
	params.gust = settings.WindGustStrength;
	// Flutter follows the gust at each instance: 0 as a gust starts, most at its peak, 0 as it ends.
	// Calm-weather gusts peak lower, so the gain is raised to match: a calm gust shakes the grass as much as a storm gust at its peak,
	// and rainy weather shakes it a little more. Storms still shake more overall because they bring more and longer gusts.
	const float storm = std::clamp(wind.storminess, 0.0f, 1.0f);
	const float peak = Wind::GetGustPeak(storm);
	params.flutter = settings.WindFlutterStrength * (1.0f + 0.25f * std::clamp(wind.rain, 0.0f, 1.0f)) / peak;

	params.rippleScale = std::lerp(1.0f, settings.WindStormRipple, storm);

	// With both storm wave sliders at 0 the storm waves equal the normal ones, so the shader skips them.
	params.stormWave = settings.WindStormWaveSpeed > 0.0f || settings.WindStormWaveVariation > 0.0f ? storm : 0.0f;
	params.stormVariation = settings.WindStormWaveVariation;

	// Gust front: the shader looks each instance's gust up in this table, shifted by how far downwind it is.
	const bool front = settings.WindGustFront;
	// The front sweeps along the weather's wind, not the storm shifts, so a turn does not re-time the whole field.
	params.frontDir[0] = wind.baseDirection.x;
	params.frontDir[1] = wind.baseDirection.y;
	params.frontSecondsPerUnit = front ? 1.0f / settings.WindFrontSpeed : 0.0f;
	// The shader measures distance from the camera, so shift the table by the camera's own travel along the wind. That keeps the
	// front fixed to the land: a moving camera does not carry the front with it. The travel is added up step by step, so a wind
	// turn rotates the front around the camera and does not re-time it by the camera's distance from the world origin.
	// Measured along frontDir, the same direction the shader uses. The settings readout reuses this delay.
	frontTravelDelay += (static_cast<double>(params.frontDir[0]) * (eyePosition.x - frontEyePosition.x) + static_cast<double>(params.frontDir[1]) * (eyePosition.y - frontEyePosition.y)) * static_cast<double>(params.frontSecondsPerUnit);
	frontEyePosition = eyePosition;
	const double cameraDelay = front ? frontTravelDelay : 0.0;
	frontCameraDelay = static_cast<float>(cameraDelay);
	Wind::SetCameraGustDelay(frontCameraDelay);
	for (uint32_t i = 0; i < kGustTableSize; ++i) {
		// Filled over time in both modes: with the front off the shader's spatial delay and cameraDelay are 0, so every blade reads
		// the middle sample (now), and the previous-frame read still gets last frame's gust for the motion vectors.
		params.gustTable[i] = Wind::GetGustAtOffset(static_cast<float>(GustTableOffset(i) - cameraDelay));
	}

	// Whole turns are dropped so the phase stays small as a float; the shader uses only whole multiples of the phase.
	constexpr double twoPi = 6.283185307179586;
	// The pause-aware clock, so the flutter stops while the game is paused.
	const double seconds = Wind::GetSeconds();
	const double rate = static_cast<double>(settings.WindFlutterSpeed) * twoPi;
	const double phase = std::fmod(seconds * rate, twoPi * 4096.0);
	params.flutterPhase = static_cast<float>(phase);
	// Exactly what the clock moved since the last cull, uncapped, so the motion vectors stay right at low frame rates.
	const double frameTime = windSeconds < 0.0 ? 0.0 : std::max(seconds - windSeconds, 0.0);
	windSeconds = seconds;
	params.flutterPrevPhase = static_cast<float>(phase - rate * frameTime);
	// Last frame's gust is this frame's table read that many seconds earlier (the shader clamps to the table's ends).
	params.gustPrevSeconds = static_cast<float>(frameTime);
	return params;
}

bool GrassCollision::StepSharedWind(const RE::NiPoint3& a_eye, float a_waveStep, GrassShared::WindFrame& a_out)
{
	if (!loaded)
		return false;
	DCLF_ZONE("CS.Grass.StepWind");
	Wind::Update();
	AdvanceStormTime(a_waveStep);
	a_out.constants = StepWindConstants(a_eye);
	a_out.stormTime[0] = static_cast<float>(stormTimeExtra);
	a_out.stormTime[1] = static_cast<float>(stormTimeExtraPrev);
	a_out.followShared = settings.WindFollowShared;
	const auto& wind = Wind::Get();
	a_out.direction[0] = wind.direction.x;
	a_out.direction[1] = wind.direction.y;
	a_out.swayScale = 1.0f + settings.WindStormBoost * wind.storminess;
	return true;
}

void GrassCollision::AdvanceStormTime(float a_step)
{
	// Storm waves run faster: extra wave time grows by the wave's own time step times speed gain times storminess.
	// The cap only catches pauses and loads (a normal step is well under 1, even at low frame rates).
	const double step = std::clamp(static_cast<double>(a_step), 0.0, 2.0);
	stormTimeExtraPrev = stormTimeExtra;
	stormTimeExtra += step * settings.WindStormWaveSpeed * std::clamp(Wind::Get().storminess, 0.0f, 1.0f);
	if (!std::isfinite(stormTimeExtra))
		stormTimeExtra = stormTimeExtraPrev = 0.0;
}

namespace
{
	void Enclose(GrassCollision::BoundingBoxPacked& a_box, std::span<const float4> a_spheres)
	{
		a_box.MinExtent = float2{ FLT_MAX, FLT_MAX };
		a_box.MaxExtent = float2{ -FLT_MAX, -FLT_MAX };
		for (const auto& sphere : a_spheres) {
			a_box.MinExtent.x = std::min(a_box.MinExtent.x, sphere.x - sphere.w);
			a_box.MinExtent.y = std::min(a_box.MinExtent.y, sphere.y - sphere.w);
			a_box.MaxExtent.x = std::max(a_box.MaxExtent.x, sphere.x + sphere.w);
			a_box.MaxExtent.y = std::max(a_box.MaxExtent.y, sphere.y + sphere.w);
		}
	}
}

void GrassCollision::PruneBodies(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::grassCollision;
	if (!self.loaded)
		return;
	auto& published = Published();
	if (!self.settings.EnableGrassCollision.Adopted() || !a_builder.GameCamera().valid) {
		if (published.on.exchange(false, std::memory_order_relaxed))
			PrunePublished(true);
		return;
	}
	published.on.store(true, std::memory_order_relaxed);
	static std::uint64_t s_loadEpoch = ~0ull;
	static Snapshot::LaneStep s_generation;
	const bool loaded = std::exchange(s_loadEpoch, a_builder.Built().loadEpoch) != a_builder.Built().loadEpoch;
	if (const auto generation = Simulation::NpcGeneration(); std::exchange(s_generation, generation) != generation || loaded) {
		published.step.fetch_add(1, std::memory_order_relaxed);
		PrunePublished(loaded);
	}
}

namespace
{
	/** @brief Render owner. */
	struct NearActors
	{
		struct Actor
		{
			RE::FormID formID = 0;
			Simulation::Publication::Clock clock{};
		};
		std::uint64_t taken = 0;     // the snapshot's id plus one
		std::vector<Actor> actors;   // by box
		std::vector<float4> bodies;  // as published, in the world, by the boxes' indices
		Snapshot::PresentationTrack track;
		GrassCollision::Colliders drawn;
	};

	/** @brief The nearest actors' bodies in a_step. Fills all but the drawn boxes' extents and the drawn spheres. */
	void TakeNearActors(NearActors& a_near, const Simulation::Publication::Step* a_step, const RE::NiPoint3& a_eye)
	{
		using SceneRenderer::WriterPublish::ActorRecord;
		struct Candidate
		{
			const ActorRecord* record;  // the snapshot holds it
			float sqDistance;
		};
		static std::vector<Candidate> candidates;
		candidates.clear();
		a_near.actors.clear();
		a_near.bodies.clear();
		a_near.drawn.boxes.clear();
		// A record from before Grass Collision was on has no bodies until the actor's next publish.
		if (const auto* records = SceneRenderer::WriterPublish::ReadActors(a_step))
			records->ForEach([&](const void*, const ActorRecord& a_record) {
				const float sqDistance = a_eye.GetSquaredDistance(a_record.vitals.position);
				if (!a_record.bodies.empty() && sqDistance <= MAX_ACTOR_SQ_DISTANCE)
					candidates.push_back({ &a_record, sqDistance });
			});
		std::ranges::sort(candidates, {}, &Candidate::sqDistance);

		for (const auto& [record, sqDistance] : candidates) {
			const float minRadius = std::sqrt(sqDistance) * MIN_COLLISION_RADIUS_DISTANCE_SCALE;
			const auto first = a_near.bodies.size();
			for (const auto& [x, y, z, radius] : record->bodies)
				if (!(radius < minRadius))
					a_near.bodies.push_back({ x, y, z, radius });
			// Stable, so the presentation blend can pair the bodies from one snapshot to the next.
			std::ranges::stable_sort(std::span(a_near.bodies).subspan(first), std::ranges::greater{}, &float4::w);
			a_near.bodies.resize(std::min<std::size_t>(a_near.bodies.size(), first + MAX_COLLISIONS_PER_BOUNDING_BOX));
			if (a_near.bodies.size() == first)
				continue;
			a_near.drawn.boxes.push_back({ .IndexStart = static_cast<uint>(first), .IndexEnd = static_cast<uint>(a_near.bodies.size()) });
			a_near.actors.push_back({ record->formID, record->clock });
			if (a_near.actors.size() == MAX_BOUNDING_BOXES)
				break;
		}
	}

	std::span<float> Floats(std::span<float4> a_spheres) { return { &a_spheres.front().x, a_spheres.size() * 4 }; }

}

const GrassCollision::Colliders& GrassCollision::DrawnColliders()
{
	static_assert(sizeof(float4) == 4 * sizeof(float));
	static NearActors nearby;
	auto& [taken, actors, bodies, track, drawn] = nearby;
	const auto& snapshot = Snapshot::Current();
	if (!snapshot || !globals::features::grassCollision.settings.EnableGrassCollision.Adopted()) {
		nearby = {};
		return drawn;
	}
	const RE::NiPoint3 eye = Snapshot::FrameCamera::DrawnEye();
	if (std::exchange(taken, snapshot->id + 1) != snapshot->id + 1)
		TakeNearActors(nearby, snapshot->sim.get(), eye);
	drawn.spheres = bodies;
	const auto spheresOf = [](std::vector<float4>& a_spheres, const BoundingBoxPacked& a_box) {
		return std::span(a_spheres).subspan(a_box.IndexStart, a_box.IndexEnd - a_box.IndexStart);
	};

	if (track.Begin(snapshot->id)) {
		const std::array<double, 2> times{ Snapshot::PresentationClock::MainTime(*snapshot), snapshot->sim ? Snapshot::PresentationClock::LaneTime(*snapshot->sim) : 0.0 };
		for (std::size_t i = 0; i < actors.size(); ++i)
			track.Feed(actors[i].formID, actors[i].clock, times[static_cast<std::size_t>(actors[i].clock)], Floats(spheresOf(bodies, drawn.boxes[i])), 4);
		track.EndFeed();
	}
	for (std::size_t i = 0; i < actors.size(); ++i) {
		auto& box = drawn.boxes[i];
		const auto spheres = spheresOf(drawn.spheres, box);
		// Without a blend they keep the newest.
		(void)track.Evaluate(actors[i].formID, Floats(spheres));
		for (auto& sphere : spheres) {
			sphere.x -= eye.x;
			sphere.y -= eye.y;
			sphere.z -= eye.z;
		}
		Enclose(box, spheres);
	}
	return drawn;
}

void GrassCollision::LoadSettings(json& o_json)
{
	settings = o_json;
	// The wind uses the values unchecked, so only the sliders' ranges get in.
	settings.WindStormBoost = std::clamp(settings.WindStormBoost, 0.0f, 2.0f);
	settings.WindGustStrength = std::clamp(settings.WindGustStrength, 0.0f, 2.0f);
	settings.WindFlutterStrength = std::clamp(settings.WindFlutterStrength, 0.0f, 2.0f);
	settings.WindFlutterSpeed = std::clamp(settings.WindFlutterSpeed, 2.0f, 15.0f);
	settings.WindStormRipple = std::clamp(settings.WindStormRipple, 0.0f, 1.0f);
	settings.WindStormWaveSpeed = std::clamp(settings.WindStormWaveSpeed, 0.0f, 2.0f);
	settings.WindStormWaveVariation = std::clamp(settings.WindStormWaveVariation, 0.0f, 1.0f);
	settings.WindFrontSpeed = std::clamp(settings.WindFrontSpeed, kMinFrontSpeed, 4000.0f);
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
	Snapshot::RegisterCapture(&GrassCollision::PruneBodies);
	SceneRenderer::WriterPublish::SetBodiesSampler(&SampleBodies);
}

void GrassCollision::SetupResources()
{
	GrassCollisionPasses::Get().Setup(MAX_BOUNDING_BOXES, MAX_COLLISIONS);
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

#undef I18N_KEY_PREFIX
