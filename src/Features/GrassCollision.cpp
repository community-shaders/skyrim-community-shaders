#include "GrassCollision.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "Snapshot/Holders.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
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
#include "Simulation/Step.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/Switches.h"
#include "Wind.h"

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
		.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
		.SampleDesc = { .Count = 1 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
	};
}

namespace
{
	// An actor's bodies are found again by a walk of its whole 3D at most this many reads of its cache apart. Between walks a read
	// checks each body it kept, so a body that left the actor's 3D is dropped at once and a new one shows within this many reads.
	constexpr std::uint32_t kRewalkReads = 16;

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
		std::uint32_t walked = 0;  // the read that walked it
		std::uint32_t step = 0;    // the NPC step (PublishedBodies::step) that last used it
		std::vector<CachedBody> bodies;
	};

	/**
	* @brief The actors' collision bodies, kept across reads: a walk of an actor's whole 3D takes about 15 us, and its bodies rarely
	* change.
	*/
	struct BodyCache
	{
		ankerl::unordered_dense::map<std::uint32_t, ActorBodies> actors;
		std::uint32_t reads = 0;
		// Nodes let go: the last reference may run engine destructors, so they go to the retire queue's engine lane.
		std::vector<RE::NiPointer<RE::NiAVObject>> released;
	};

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
		SceneRenderer::EngineReleases::PushOwner(std::move(held));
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
		a_actor.walked = a_cache.reads;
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
	* On the actor's own writer thread, which no other writer of its 3D runs beside, so no node needs holding.
	*/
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

	/**
	* @brief The bodies of the actor a_formID: walked again when its 3D changed, a kept body left it, or the walk is due. a_step marks the
	* entry for the prune.
	*/
	const std::vector<CachedBody>& BodiesOf(BodyCache& a_cache, std::uint32_t a_formID, RE::NiAVObject* a_root, std::uint32_t a_step)
	{
		auto [it, added] = a_cache.actors.try_emplace(a_formID);
		auto& entry = it->second;
		entry.step = a_step;
		if (added || entry.root != a_root || a_cache.reads - entry.walked >= kRewalkReads) {
			Walk(a_cache, entry, a_root);
			// A new actor's next walk is placed in the cycle by its form id, so the actors' walks spread over the reads.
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
	* @brief The actor family's body sampler: each actor's bodies are read where its record is made, on its writer's
	* thread after the world pass, and the capture reads no Havok body. The kept bodies are sharded by actor, since actors publish on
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
			BodyCache cache;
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

	[[maybe_unused]] const bool g_grassCollisionHolders = ::Snapshot::Holders::Register({ .name = "GrassCollision.Bodies", .bound = ::Snapshot::Holders::Bound::Record,
		.side = ::Snapshot::Holders::Side::Any, .count = [] { return PublishedCount(false); },
		.holds = "an actor's collision body node reference, cached for the grass" });
	[[maybe_unused]] const bool g_grassCollisionReleasedHolders = ::Snapshot::Holders::Register({ .name = "GrassCollision.Released", .bound = ::Snapshot::Holders::Bound::Frame,
		.side = ::Snapshot::Holders::Side::Any, .count = [] { return PublishedCount(true); },
		.holds = "a body node let go of, waiting for the next prune to push it to the engine lane" });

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
		++shard.cache.reads;
		Centres(BodiesOf(shard.cache, key, root, published.step.load(std::memory_order_relaxed)), a_out);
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
	TrackRagdolls,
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
	settings.EnableGrassCollision.Bind(CS::SettingRegistry::Declare("GrassCollision.EnableGrassCollision"));
}

void GrassCollision::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable Grass Collision"), settings.EnableGrassCollision);

	DrawWindSettings();
}

void GrassCollision::DrawWindSettings()
{
	ImGui::SeparatorText(T(TKEY("wind"), "Wind"));
	ImGui::TextDisabled("%s", T(TKEY("wind_requires_optimizations"), "Applies to grass drawn by Grass Optimizations."));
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

float2 GrassCollision::GetWindDirection(float2 a_engineDirection) const
{
	if (!loaded || !settings.WindFollowShared)
		return a_engineDirection;
	const auto& wind = Wind::Get();
	return { wind.direction.x, wind.direction.y };
}

float GrassCollision::GetWindSwayScale() const
{
	return loaded ? 1.0f + settings.WindStormBoost * Wind::Get().storminess : 1.0f;
}

GrassCollision::GrassWindCB GrassCollision::StepWindConstants(const RE::NiPoint3& eyePosition)
{
	GrassWindCB params{};
	const auto& wind = Wind::Get();
	params.gust = std::clamp(settings.WindGustStrength, 0.0f, 2.0f);
	// Flutter follows the gust at each instance: 0 as a gust starts, most at its peak, 0 as it ends.
	// Calm-weather gusts peak lower, so the gain is raised to match: a calm gust shakes the grass as much as a storm gust at its peak,
	// and rainy weather shakes it a little more. Storms still shake more overall because they bring more and longer gusts.
	const float storm = std::clamp(wind.storminess, 0.0f, 1.0f);
	const float peak = Wind::GetGustPeak(storm);
	params.flutter = std::clamp(settings.WindFlutterStrength, 0.0f, 2.0f) * (1.0f + 0.25f * std::clamp(wind.rain, 0.0f, 1.0f)) / peak;

	params.rippleScale = std::lerp(1.0f, std::clamp(settings.WindStormRipple, 0.0f, 1.0f), storm);

	// With both storm wave sliders at 0 the storm waves equal the normal ones, so the shader skips them.
	params.stormWave = settings.WindStormWaveSpeed > 0.0f || settings.WindStormWaveVariation > 0.0f ? storm : 0.0f;
	params.stormVariation = std::clamp(settings.WindStormWaveVariation, 0.0f, 1.0f);

	// Gust front: the shader looks each instance's gust up in this table, shifted by how far downwind it is.
	const bool front = settings.WindGustFront;
	// The front sweeps along the weather's wind, not the storm shifts, so a turn does not re-time the whole field.
	params.frontDir[0] = wind.baseDirection.x;
	params.frontDir[1] = wind.baseDirection.y;
	params.frontSecondsPerUnit = front ? 1.0f / std::max(settings.WindFrontSpeed, kMinFrontSpeed) : 0.0f;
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
	// The wind's pause-aware clock, so the flutter stops while the game is paused and moves with the gusts.
	const double seconds = Wind::GetSeconds();
	const double rate = static_cast<double>(std::clamp(settings.WindFlutterSpeed, 2.0f, 15.0f)) * twoPi;
	const double phase = std::fmod(seconds * rate, twoPi * 4096.0);
	params.flutterPhase = static_cast<float>(phase);
	// Step back by exactly what the clock moved since the last cull, uncapped: the previous phase and gust then match last frame's and
	// the motion vectors stay right at low frame rates.
	const double frameTime = windSeconds < 0.0 ? 0.0 : std::max(seconds - windSeconds, 0.0);
	windSeconds = seconds;
	params.flutterPrevPhase = static_cast<float>(phase - rate * frameTime);
	// Last frame's gust is this frame's table read that many seconds earlier (the shader clamps to the table's ends).
	params.gustPrevSeconds = static_cast<float>(frameTime);
	return params;
}

void GrassCollision::UpdateWindConstants(const RE::NiPoint3& eyePosition)
{
	if (loaded && windCB)
		windCB->Update(StepWindConstants(eyePosition));
}

bool GrassCollision::StepSharedWind(const float (&a_eye)[3], float a_waveStep, GrassShared::WindFrame& a_out)
{
	auto& self = globals::features::grassCollision;
	if (!self.loaded)
		return false;
	Wind::Update();
	self.AdvanceStormTime(a_waveStep);
	const GrassWindCB constants = self.StepWindConstants({ a_eye[0], a_eye[1], a_eye[2] });
	static_assert(sizeof(constants) == sizeof(a_out.constants));
	std::memcpy(a_out.constants.data(), &constants, sizeof(constants));
	a_out.stormTime[0] = static_cast<float>(self.stormTimeExtra);
	a_out.stormTime[1] = static_cast<float>(self.stormTimeExtraPrev);
	a_out.followShared = self.settings.WindFollowShared;
	const auto& wind = Wind::Get();
	a_out.direction[0] = wind.direction.x;
	a_out.direction[1] = wind.direction.y;
	a_out.swayScale = self.GetWindSwayScale();
	return true;
}

void GrassCollision::BindWindConstants(ID3D11DeviceContext* context) const
{
	if (!loaded || !windCB)
		return;

	ID3D11Buffer* buffer = windCB->CB();
	context->CSSetConstantBuffers(2, 1, &buffer);
}

void GrassCollision::AdvanceStormTime(float a_step)
{
	// Storm waves run faster: extra wave time grows by the wave's own time step times speed gain times storminess.
	// The cap only catches pauses and loads (a normal step is well under 1, even at low frame rates).
	const double step = std::clamp(static_cast<double>(a_step), 0.0, 2.0);
	stormTimeExtraPrev = stormTimeExtra;
	stormTimeExtra += step * std::clamp(settings.WindStormWaveSpeed, 0.0f, 2.0f) * std::clamp(Wind::Get().storminess, 0.0f, 1.0f);
	if (!std::isfinite(stormTimeExtra))
		stormTimeExtra = stormTimeExtraPrev = 0.0;
}

float2 GrassCollision::GetStormTimers(float a_timeBase, float a_prevTimeBase, float a_wavePeriod) const
{
	// The timer is wrapped into [-100 pi, 100 pi), the range where D3D guarantees sin/cos precision; the instance's local position term in
	// StormWindScalar adds on top, as in vanilla's own wave. The waves repeat every 200 pi, so the shift is invisible.
	const auto wrap = [&](float a_base, double a_extra) {
		double t = std::fmod((static_cast<double>(a_base) + a_extra) * static_cast<double>(a_wavePeriod), kStormTimerWrap);
		if (t < 0.0)
			t += kStormTimerWrap;
		if (t >= 0.5 * kStormTimerWrap)
			t -= kStormTimerWrap;
		return static_cast<float>(t);
	};
	return { wrap(a_timeBase, stormTimeExtra), wrap(a_prevTimeBase, stormTimeExtraPrev) };
}

namespace
{
	// An actor's record: its position and its bodies' world centres and radii.
	struct ActorRow
	{
		RE::NiPoint3 position;
		std::vector<float4> bodies;  // world centre and radius, in the walk's order
		std::uint32_t formID = 0;
		std::uint8_t clock = GrassCollision::Block::kNoClock;  // its presentation clock
	};

	// NPCs this far past the collision range at a lane step are left out until the next one: the camera moves little in between.
	constexpr float kNpcRangeMargin = 512.0f;

	/** @brief A row from the actor's record. */
	void RowOfRecord(const SceneRenderer::WriterPublish::ActorRecord& a_record, ActorRow& a_out)
	{
		a_out.position = a_record.vitals.position;
		a_out.formID = a_record.formID;
		a_out.clock = static_cast<std::uint8_t>(a_record.clock);
		a_out.bodies.resize(a_record.bodies.size());
		std::memcpy(a_out.bodies.data(), a_record.bodies.data(), a_record.bodies.size() * sizeof(float4));
	}
}

void GrassCollision::Capture(Snapshot::Builder& a_builder)
{
	auto& self = globals::features::grassCollision;
	if (!self.loaded)
		return;
	Block block{};
	const auto& camera = a_builder.GameCamera();
	// The adopted value: the menu may write the setting on another thread once rendering moves off the game thread.
	auto& published = Published();
	if (!self.settings.EnableGrassCollision.Adopted() || !camera.valid) {
		if (published.on.exchange(false, std::memory_order_relaxed))
			PrunePublished(true);
		a_builder.Set(block);
		return;
	}
	published.on.store(true, std::memory_order_relaxed);
	const RE::NiPoint3 cameraPosition = camera.position;
	block.eye = cameraPosition;
	// A load lets go of every actor's 3D. Otherwise the bodies no publish used lately go, once a step.
	static std::uint64_t s_loadEpoch = ~0ull;
	static Snapshot::LaneStep s_generation;
	const bool loaded = std::exchange(s_loadEpoch, a_builder.Built().loadEpoch) != a_builder.Built().loadEpoch;
	if (const auto generation = Simulation::NpcGeneration(); std::exchange(s_generation, generation) != generation || loaded) {
		published.step.fetch_add(1, std::memory_order_relaxed);
		PrunePublished(loaded);
	}
	constexpr float range = MAX_ACTOR_DISTANCE + kNpcRangeMargin;
	// Every actor's row from its record. A record without bodies (published before Grass Collision was on) is left out until the actor's
	// next publish.
	using SceneRenderer::WriterPublish::ActorReader;
	using SceneRenderer::WriterPublish::ReaderCheck;
	static std::vector<ActorRow> rows;
	rows.clear();
	if (const auto* records = SceneRenderer::WriterPublish::ReadActors(a_builder.Built().sim.get()))
		records->ForEach([&](const void*, const SceneRenderer::WriterPublish::ActorRecord& a_record) {
			SceneRenderer::WriterPublish::NoteReader(ActorReader::GrassBodies, a_record.hasBodies ? ReaderCheck::FromRecord : ReaderCheck::NoRecord);
			if (!a_record.hasBodies)
				return;
			if (a_record.formID == 0x14) {
				auto& row = rows.emplace_back();
				RowOfRecord(a_record, row);
				// The player's position is the main thread's own state (its movement runs after its 3D update).
				if (const auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))
					row.position = player->GetPosition();
			} else if (cameraPosition.GetSquaredDistance(a_record.vitals.position) <= range * range)
				RowOfRecord(a_record, rows.emplace_back());
		});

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
	for (const auto& row : rows)
		addActorCandidate(row);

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
		boundingBox.MinExtent = float2{ FLT_MAX, FLT_MAX };
		boundingBox.MaxExtent = float2{ -FLT_MAX, -FLT_MAX };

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
	// The frame camera's take starts the render's presentation clocks.
	(void)Snapshot::FrameCamera::View();
	static Snapshot::PresentationTrack track;
	static Block presented, rebased;
	static std::vector<float> values;
	// The shapes are relative to the capture's eye: the samples are kept in world space.
	const RE::NiPoint3 eye = a_block.eye;
	// The shader takes them relative to the drawn eye (CameraPosAdjust), which the presentation blend and late look move off the
	// capture's: the result moves by the difference.
	const auto frameEye = Snapshot::FrameCamera::DrawnEye();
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
			box.MinExtent = float2{ box.MinExtent.x + shift.x, box.MinExtent.y + shift.y };
			box.MaxExtent = float2{ box.MaxExtent.x + shift.x, box.MaxExtent.y + shift.y };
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
		box.MinExtent = float2{ FLT_MAX, FLT_MAX };
		box.MaxExtent = float2{ -FLT_MAX, -FLT_MAX };
		for (std::size_t k = first; k < end; ++k) {
			const float* v = values.data() + (k - first) * 4;
			auto& shape = presented.collisions[k];
			shape = float4{ v[0] - eye.x, v[1] - eye.y, v[2] - eye.z, v[3] };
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
	cellID = float2{ round(cellID.x), round(cellID.y) };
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
	// Keep loaded wind values inside the slider ranges so the panel shows what the shader uses.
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
	Hooks::Install();
	Snapshot::RegisterCapture(&GrassCollision::Capture);
	SceneRenderer::WriterPublish::SetBodiesSampler(&SampleBodies);
	GrassShared::OnStoodDownFrame(&GrassCollision::StoodDownUpdate);
	GrassShared::SetWindSource(&GrassCollision::StepSharedWind);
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

void GrassCollision::StoodDownUpdate()
{
	auto& self = globals::features::grassCollision;
	// The render graph's path updates and publishes at EarlyPrepass, before DCLF's depth commit reads what is published.
	if (!self.collisionTexture || !self.perFrame || ORGGrassCollision::Get().IsActive())
		return;

	// The drawn main view's eye. The renderer's posAdjust belongs to the last pass here, not to the main view.
	self.Update(Snapshot::FrameCamera::DrawnEye());
	self.PublishCollision();
}

void GrassCollision::EarlyPrepass()
{
	auto& graph = ORGGrassCollision::Get();
	if (!graph.IsActive() || !perFrame)
		return;

	// The main view's eye, the drawn camera's: PresentedBlock makes the colliders relative to it.
	if (!Snapshot::Current() || !Snapshot::FrameCamera::View().valid)
		return;
	const auto& block = PresentedBlock(FrameBlock());
	const RE::NiPoint3 eye = Snapshot::FrameCamera::DrawnEye();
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
	windCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<GrassWindCB>(), "GrassCollision::WindCB");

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
