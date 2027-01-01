#include "GrassCollision.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Wind.h"

#define I18N_KEY_PREFIX "feature.grass_collision."

static constexpr uint MAX_BOUNDING_BOXES = 64;
static constexpr uint MAX_COLLISIONS_PER_BOUNDING_BOX = 64;
static constexpr uint MAX_COLLISIONS = MAX_BOUNDING_BOXES * MAX_COLLISIONS_PER_BOUNDING_BOX;
static constexpr float MAX_ACTOR_DISTANCE = 2048.0f;
static constexpr float MAX_ACTOR_SQ_DISTANCE = MAX_ACTOR_DISTANCE * MAX_ACTOR_DISTANCE;
static constexpr float MIN_COLLISION_RADIUS_DISTANCE_SCALE = 0.001f;

struct GrassCollisionActorCandidate
{
	RE::ActorHandle handle;
	float sqDistance;
};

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

void GrassCollision::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable"), "Enable Grass Collision"), (bool*)&settings.EnableGrassCollision);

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

void GrassCollision::UpdateWindConstants(const RE::NiPoint3& eyePosition)
{
	if (!loaded || !windCB)
		return;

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
	// CS pause-aware clock, so the flutter stops while the game is paused. It is a float, so its steps get coarser over long sessions.
	const double seconds = static_cast<double>(globals::state->timer);
	const double rate = static_cast<double>(std::clamp(settings.WindFlutterSpeed, 2.0f, 15.0f)) * twoPi;
	const double phase = std::fmod(seconds * rate, twoPi * 4096.0);
	params.flutterPhase = static_cast<float>(phase);
	// The CS timer advanced by the full last-frame time (State::Reset), so step back by exactly that, uncapped: the previous phase and
	// gust then match last frame's and the motion vectors stay right at low frame rates.
	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const double frameTimeRaw = paused ? 0.0 : static_cast<double>(RE::GetSecondsSinceLastFrame());
	const double frameTime = std::isfinite(frameTimeRaw) ? std::max(frameTimeRaw, 0.0) : 0.0;
	params.flutterPrevPhase = static_cast<float>(phase - rate * frameTime);
	// Last frame's gust is this frame's table read that many seconds earlier (the shader clamps to the table's ends).
	params.gustPrevSeconds = static_cast<float>(frameTime);

	windCB->Update(params);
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

void GrassCollision::QueueCollisions()
{
	if (!settings.EnableGrassCollision)
		return;

	eastl::vector<GrassCollisionActorCandidate> actorCandidates{};
	RE::NiPoint3 cameraPosition = Util::GetEyePosition();

	auto addActorCandidate = [&](RE::ActorHandle a_handle) {
		auto actor = a_handle.get();
		if (actor && actor->Is3DLoaded()) {
			float sqDistance = cameraPosition.GetSquaredDistance(actor->GetPosition());
			if (sqDistance <= MAX_ACTOR_SQ_DISTANCE)
				actorCandidates.push_back({ a_handle, sqDistance });
		}
	};

	// Actor query code from po3 under MIT
	// https://github.com/powerof3/PapyrusExtenderSSE/blob/7a73b47bc87331bec4e16f5f42f2dbc98b66c3a7/include/Papyrus/Functions/Faction.h#L24C7-L46
	if (const auto processLists = RE::ProcessLists::GetSingleton(); processLists) {
		for (auto& actorHandle : processLists->highActorHandles) {
			addActorCandidate(actorHandle);
		}
	}

	if (auto player = RE::PlayerCharacter::GetSingleton()) {
		addActorCandidate(player->GetHandle());
	}

	std::sort(actorCandidates.begin(), actorCandidates.end(), [](const GrassCollisionActorCandidate& a, const GrassCollisionActorCandidate& b) {
		return a.sqDistance < b.sqDistance;
	});

	eastl::vector<BoundingBoxPacked> boundingBoxData{};
	boundingBoxData.reserve(MAX_BOUNDING_BOXES);

	eastl::vector<float4> collisionsData{};
	collisionsData.reserve(MAX_COLLISIONS);

	uint collisionIndexExtent = 0;

	for (const auto& actorCandidate : actorCandidates) {
		auto actor = actorCandidate.handle.get();
		if (actor && actor->Is3DLoaded()) {
			auto root = actor->Get3D(false);
			if (!root)
				continue;

			float distance = std::sqrt(actorCandidate.sqDistance);

			eastl::vector<float4> collisionShapes{};

			Util::TraverseCollision(root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
				RE::NiPoint3 centerPos;
				float radius;
				if (Util::GetShapeBound(a_object, centerPos, radius)) {
					if (radius < distance * MIN_COLLISION_RADIUS_DISTANCE_SCALE)
						return RE::BSVisit::BSVisitControl::kContinue;

					centerPos -= cameraPosition;

					float4 data{};
					data.x = centerPos.x;
					data.y = centerPos.y;
					data.z = centerPos.z;
					data.w = radius;

					collisionShapes.push_back(data);
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});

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
	}

	queuedBoundingBoxes = std::move(boundingBoxData);
	queuedCollisions = std::move(collisionsData);
}

void GrassCollision::UpdateCollisionData()
{
	static Util::FrameChecker frameChecker;
	if (frameChecker.IsNewFrame()) {
		PerFrame perFrameData{};

		perFrameData.BoundingBoxCount = 0;

		static float2 prevCellID = { 0, 0 };

		auto eyePosNI = Util::GetEyePosition();
		static auto prevEyePosNI = eyePosNI;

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

		perFrameData.TimeDelta = *globals::game::deltaTime * !globals::game::ui->GameIsPaused();

		perFrameData.CameraHeightDelta = prevEyePosNI.z - eyePosNI.z;

		perFrameData.BoundingBoxCount = std::min((uint)queuedBoundingBoxes.size(), MAX_BOUNDING_BOXES);

		auto context = globals::d3d::context;

		if (!queuedCollisions.empty()) {
			D3D11_MAPPED_SUBRESOURCE mapped;
			DX::ThrowIfFailed(context->Map(collisionInstances->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			size_t bytes = sizeof(float4) * queuedCollisions.size();
			memcpy_s(mapped.pData, bytes, queuedCollisions.data(), bytes);
			context->Unmap(collisionInstances->resource.get(), 0);
		}

		if (perFrameData.BoundingBoxCount > 0) {
			D3D11_MAPPED_SUBRESOURCE mapped;
			DX::ThrowIfFailed(context->Map(collisionBoundingBoxes->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			size_t bytes = sizeof(BoundingBoxPacked) * perFrameData.BoundingBoxCount;
			memcpy_s(mapped.pData, bytes, queuedBoundingBoxes.data(), bytes);
			context->Unmap(collisionBoundingBoxes->resource.get(), 0);
		}

		queuedBoundingBoxes.clear();
		queuedCollisions.clear();

		perFrame->Update(perFrameData);

		UpdateCollisionTexture();

		prevCellID = cellID;
		prevEyePosNI = eyePosNI;
	}
}

void GrassCollision::Update()
{
	UpdateCollisionData();
	BindGrassShaderResources(globals::d3d::context);
}

void GrassCollision::BindGrassShaderResources(ID3D11DeviceContext* context) const
{
	if (!context || !perFrame || !collisionTexture)
		return;

	ID3D11Buffer* buffer = perFrame->CB();
	context->VSSetConstantBuffers(11, 1, &buffer);
	ID3D11ShaderResourceView* srv = collisionTexture->srv.get();
	context->VSSetShaderResources(100, 1, &srv);
}

void GrassCollision::BindCullCollisionResources(ID3D11DeviceContext* context) const
{
	if (!context || !perFrame || !collisionTileMask)
		return;

	ID3D11Buffer* buffer = perFrame->CB();
	context->CSSetConstantBuffers(3, 1, &buffer);
	ID3D11ShaderResourceView* srv = collisionTileMask->srv.get();
	context->CSSetShaderResources(5, 1, &srv);
}

void GrassCollision::BindProceduralGrassGenerationResources(ID3D11DeviceContext* context) const
{
	if (!context || !perFrame || !collisionTexture)
		return;

	// b5 is occupied by SharedData in the generator.
	ID3D11Buffer* buffer = perFrame->CB();
	context->CSSetConstantBuffers(11, 1, &buffer);
	ID3D11ShaderResourceView* srv = collisionTexture->srv.get();
	context->CSSetShaderResources(100, 1, &srv);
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
}

void GrassCollision::SetupResources()
{
	delete perFrame;
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>());
	windCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<GrassWindCB>(), "GrassCollision::WindCB");

	{
		D3D11_TEXTURE2D_DESC texDesc = {
			.Width = 512,
			.Height = 512,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
		};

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

		delete collisionTexture;
		collisionTexture = new Texture2D(texDesc, "GrassCollision::Collision");
		collisionTexture->CreateSRV(srvDesc);
		collisionTexture->CreateUAV(uavDesc);

		texDesc.Width = 512 / 8;
		texDesc.Height = 512 / 8;
		texDesc.Format = DXGI_FORMAT_R8_UNORM;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;
		delete collisionTileMask;
		collisionTileMask = new Texture2D(texDesc, "GrassCollision::TileMask");
		collisionTileMask->CreateSRV(srvDesc);
		collisionTileMask->CreateUAV(uavDesc);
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

void GrassCollision::Hooks::MainUpdate_QueueCollisions::thunk()
{
	func();
	globals::features::grassCollision.QueueCollisions();
}

void GrassCollision::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::grassCollision.Update();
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
		context->ClearUnorderedAccessViewFloat(collisionTileMask->uav.get(), clearColor);
		globals::profiler->EndPass();
		return;
	}

	{
		ID3D11Buffer* buffers[1] = { *globals::game::perFrame };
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

		ID3D11UnorderedAccessView* uavs[] = { collisionTexture->uav.get(), collisionTileMask->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(GetCollisionUpdateCS(), nullptr, 0);
		globals::profiler->BeginPass("GrassCollision::CollisionUpdate");
		context->Dispatch(512 / 8, 512 / 8, 1);
		globals::profiler->EndPass();
	}

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11Buffer* null_buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &null_buffer);

	ID3D11UnorderedAccessView* null_uavs[2] = { nullptr, nullptr };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(null_uavs), null_uavs, nullptr);
}
#undef I18N_KEY_PREFIX
