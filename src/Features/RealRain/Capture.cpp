// What the rain takes from the game: read as it draws in the D3D11 mode, and from the frame snapshot in the graph modes.

#include "Features/RealRain.h"

#include "EnginePorts/Engine.h"
#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/Common.h"
#include "Features/WindFeature.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/Publication.h"
#include "Wind.h"

namespace
{
	/** @brief One weather's rain; 0 density without rain. */
	RealRain::WeatherRain GetRainOf(RE::TESWeather* a_weather)
	{
		if (!a_weather || !a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) || !a_weather->precipitationData)
			return {};
		const float density = a_weather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
		return {
			.density = std::isfinite(density) ? std::clamp(density, 0.0f, RealRain::kMaxWeatherDensity) : 1.0f,
			// Frequency 255 means no thunder or lightning
			.storm = static_cast<std::uint8_t>(a_weather->data.thunderLightningFrequency) != 255 ? 1.0f : 0.0f,
			.wind = a_weather->data.windSpeed / 255.0f
		};
	}

	/** @brief The current weather's rain, blended with the previous weather's while it transitions. */
	RealRain::WeatherRain GetWeatherRain(const RE::Sky* a_sky)
	{
		// No sky (interiors): settings apply unscaled
		if (!a_sky || !a_sky->currentWeather)
			return { .density = 1.0f };
		const RealRain::WeatherRain current = GetRainOf(a_sky->currentWeather);
		const float share = std::clamp(a_sky->currentWeatherPct, 0.0f, 1.0f);
		if (share >= 1.0f || !a_sky->lastWeather)
			return current;
		const RealRain::WeatherRain previous = GetRainOf(a_sky->lastWeather);
		return { std::lerp(previous.density, current.density, share), std::lerp(previous.storm, current.storm, share), std::lerp(previous.wind, current.wind, share) };
	}

	RealRain::SkyColors GetSkyColors(const RE::Sky* a_sky)
	{
		RealRain::SkyColors colors{};
		if (!a_sky || a_sky->mode.get() != RE::Sky::Mode::kFull)
			return colors;
		colors.full = true;
		colors.upper = a_sky->skyColor[(uint)RE::TESWeather::ColorTypes::kSkyUpper];
		colors.horizon = a_sky->skyColor[(uint)RE::TESWeather::ColorTypes::kHorizon];

		// The cloud layers the vanilla sky draws: colours averaged by layer opacity, and the sky share they cover together
		const auto* clouds = a_sky->clouds;
		if (!clouds)
			return colors;
		RE::NiColor sum{};
		float weight = 0.0f;
		float clear = 1.0f;
		const int layers = std::min<int>(clouds->numLayers, RE::Clouds::kTotalLayers);
		for (int i = 0; i < layers; ++i) {
			const float alpha = std::clamp(clouds->alphas[i], 0.0f, 1.0f);
			if (!clouds->clouds[i] || alpha <= 0.0f)
				continue;
			sum.red += clouds->colors[i].red * alpha;
			sum.green += clouds->colors[i].green * alpha;
			sum.blue += clouds->colors[i].blue * alpha;
			weight += alpha;
			clear *= 1.0f - alpha;
		}
		if (weight > 0.0f) {
			colors.cloud = { sum.red / weight, sum.green / weight, sum.blue / weight };
			colors.cloudCover = 1.0f - clear;
		}
		return colors;
	}

	/** @brief The rain emitter that draws: the incoming weather's, else the outgoing one's. Null without rain. */
	const RE::BSParticleShaderCubeEmitter* GetRainEmitter(const RE::Sky* a_sky)
	{
		const auto* precipitation = a_sky ? a_sky->precip : nullptr;
		if (!precipitation)
			return nullptr;
		for (const auto* geometry : { precipitation->currentPrecip.get(), Snapshot::PrecipitationOcclusion::FadingFall(*precipitation) }) {
			if (!geometry || !geometry->parent)
				continue;
			const auto* property = netimmerse_cast<RE::BSParticleShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
			const auto* emitter = property ? property->particleEmitter : nullptr;
			if (!emitter || emitter->emitterType.get() != RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain)
				continue;
			const auto* cube = static_cast<const RE::BSParticleShaderCubeEmitter*>(emitter);
			if (cube->density > 0.0f)
				return cube;
		}
		return nullptr;
	}

	/** @brief The captured lights' positions, blended to the drawn frame's time. Render thread. */
	Snapshot::PresentationTrack& LightTrack()
	{
		static Snapshot::PresentationTrack track;
		return track;
	}
}

std::uint32_t RealRain::CollectRainLights(const RE::NiPoint3& a_eye, bool a_capture, std::span<RainLight> a_out)
{
	const auto* smState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);
	auto* shadowSceneNode = smState ? smState->shadowSceneNode[0] : nullptr;
	if (!shadowSceneNode)
		return 0;
	// Engine data only, so the drops are lit with or without Light Limit Fix. Its extension data (inverse-square flag,
	// emitter size) overlays engine fields and is only read while it is loaded
	const bool lightLimitFix = globals::features::lightLimitFix.loaded;
	std::uint32_t count = 0;
	std::array<float, kMaxCandidateLights> ranks{};
	const auto consider = [&](const RE::NiPointer<RE::BSLight>& a_entry) {
		auto* bsLight = a_entry.get();
		auto* niLight = bsLight ? bsLight->light.get() : nullptr;
		if (!niLight || bsLight->ambientLight)
			return;
		const bool shadowLight = bsLight->IsShadowLight();
		// Spotlights light a cone, which the drops' point falloff can't follow
		if (shadowLight && static_cast<RE::BSShadowLight*>(bsLight)->GetIsFrustumLight())
			return;

		RainLight light{ .key = reinterpret_cast<std::uintptr_t>(niLight) };
		// A light the simulation's step writes takes its values from the scene family's record: the step may be writing it now
		if (SceneRenderer::ScenePublish::LightRecord record{}; a_capture && SceneRenderer::ScenePublish::ReadLight(*bsLight, record)) {
			if (record.hidden)
				return;
			light.position = { record.position[0], record.position[1], record.position[2] };
			light.diffuse = { record.diffuse[0], record.diffuse[1], record.diffuse[2] };
			light.fade = record.fade;
			light.lane = true;
		} else {
			if (niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			light.position = niLight->world.translate;
			light.diffuse = niLight->GetLightRuntimeData().diffuse;
			light.fade = niLight->GetLightRuntimeData().fade;
		}
		// A shadow light's lodDimmer drops to zero past the shadow distance; the drops take it unshadowed at any distance
		if (!shadowLight)
			light.fade *= bsLight->lodDimmer;
		light.softening = kMinLightSoftening;
		if (lightLimitFix) {
			// Mirrors LightLimitFix::ProcessLight; 0.8 m^2 in game units mirrors LightLimitFix::ScaledUnitsSq
			const auto* ext = LLFCommon::RuntimeLightDataExt::Get(niLight);
			if (bsLight->pointLight && ext->flags.any(LightLimitFix::LightFlags::InverseSquare)) {
				constexpr float scaledUnitsSq = 0.8f * 70.0f * 70.0f;
				light.fade *= 4.0f;
				light.softening = std::max(light.softening, scaledUnitsSq * ext->size * ext->size * 0.5f);
			}
		}
		// Keep the strongest at the eye
		const float rank = (light.diffuse.red + light.diffuse.green + light.diffuse.blue) * light.fade / (light.position.GetSquaredDistance(a_eye) + light.softening);
		if (!(rank > 0.0f))
			return;
		std::uint32_t slot = count;
		if (count == a_out.size()) {
			slot = static_cast<std::uint32_t>(std::min_element(ranks.begin(), ranks.begin() + count) - ranks.begin());
			if (rank <= ranks[slot])
				return;
		} else {
			++count;
		}
		a_out[slot] = light;
		ranks[slot] = rank;
	};
	const auto& runtimeData = shadowSceneNode->GetRuntimeData();
	for (const auto& entry : runtimeData.activeLights)
		consider(entry);
	for (const auto& entry : runtimeData.activeShadowLights)
		consider(entry);
	return count;
}

void RealRain::PostPostLoad()
{
	Snapshot::RegisterCapture(&RealRain::Capture);
}

void RealRain::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::realRain.loaded || !RenderGraph::Engine::GraphMode())
		return;
	Block block{};
	const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	block.weather = GetWeatherRain(sky);
	block.sky = GetSkyColors(sky);
	if (const auto* timer = CS_ENGINE_READ(Timer, CapturePoint, RE::BSTimer::GetSingleton());
		timer && std::isfinite(timer->realTimeDelta) && timer->realTimeDelta > 0.0f && std::isfinite(timer->delta) && timer->delta > 0.0f)
		block.gameRate = timer->delta / timer->realTimeDelta;
	if (const auto* emitter = GetRainEmitter(sky)) {
		block.raining = true;
		block.windVelocity = emitter->windVelocity;
		block.velocity = emitter->windVelocity + emitter->gravityVelocity;
		block.cubeSize = std::max(emitter->cubeSize, 1.0f);
		block.lightCount = CollectRainLights(a_builder.GameCamera().position, true, block.lights);
	}
	a_builder.Set(std::move(block));
}

RealRain::FrameInputs RealRain::EngineInputs()
{
	FrameInputs inputs{};
	const auto* sky = globals::game::sky;
	inputs.raining = true;
	inputs.weather = GetWeatherRain(sky);
	inputs.sky = GetSkyColors(sky);
	if (sky) {
		inputs.wind = true;
		inputs.windAngle = sky->windAngle;
		inputs.windSpeed = sky->windSpeed;
	}
	const auto* timer = RE::BSTimer::GetSingleton();
	inputs.gameSeconds = timer->delta;
	inputs.realSeconds = timer->realTimeDelta;
	const float4& eye = GetRainCameraPosition();
	inputs.eye = { eye.x, eye.y, eye.z };
	// The two camera sources can hold different cameras, so a switch between them starts the measurement afresh
	const bool fromRain = HasRecentRainCamera();
	inputs.cameraCut = fromRain != lastCameraFromRain;
	lastCameraFromRain = fromRain;
	return inputs;
}

RealRain::FrameInputs RealRain::SnapshotInputs()
{
	FrameInputs inputs{};
	// Takes the drawn camera, which fixes this render's presentation times first
	inputs.eye = Snapshot::FrameCamera::DrawnEye();
	const auto& snapshot = Snapshot::Current();
	const auto* block = Snapshot::CurrentBlock<Block>();
	if (!snapshot || !block)
		return inputs;
	inputs.raining = block->raining;
	inputs.weather = block->weather;
	inputs.sky = block->sky;
	if (const auto* wind = Snapshot::CurrentBlock<::Wind::Block>()) {
		inputs.wind = true;
		inputs.windAngle = wind->windAngle;
		inputs.windSpeed = wind->windSpeed;
	}
	// One step per drawn frame, by how far the presented game time moved: a snapshot drawn again adds nothing, and a frame
	// between two updates adds its share
	const double gameTime = Snapshot::PresentationClock::GameTime(*snapshot);
	inputs.cameraCut = Snapshot::HistoryBreak() || lastGameTime < 0.0;
	inputs.gameSeconds = inputs.cameraCut ? 0.0f : static_cast<float>(std::max(gameTime - lastGameTime, 0.0));
	lastGameTime = gameTime;
	if (inputs.cameraCut) {
		// What moved before the cut belongs to another place
		cameraVelocity = float2{};
		motionHistoryReset = true;
	}
	if (block->gameRate > 0.0f)
		gameRate = block->gameRate;
	inputs.realSeconds = inputs.gameSeconds / gameRate;

	if (!block->raining)
		return inputs;
	// The emitter's own drift, and what the shared wind adds to it
	RE::NiPoint3 velocity = block->velocity;
	if (auto& wind = globals::features::wind; wind.DriftsPrecipitation()) {
		const float2 drift = wind.StepPrecipitationDrift(true, block->windVelocity);
		velocity.x += drift.x;
		velocity.y += drift.y;
	}
	SetDropVelocity(velocity, block->cubeSize, inputs.gameSeconds);

	const std::span<const RainLight> captured{ block->lights.data(), block->lightCount };
	inputs.lights.assign(captured.begin(), captured.end());
	auto& track = LightTrack();
	track.BeginRender(Snapshot::PresentationClock::Current());
	if (track.BeginFeed(snapshot->id)) {
		using Clock = Snapshot::PresentationTrack::Clock;
		const double mainTime = Snapshot::PresentationClock::MainTime(*snapshot);
		const double laneTime = snapshot->sim ? Snapshot::PresentationClock::LaneTime(*snapshot->sim) : 0.0;
		for (const auto& light : captured)
			track.Feed(light.key, light.lane ? Clock::Lane : Clock::Main, light.lane ? laneTime : mainTime, std::span<const float>(&light.position.x, 3));
		track.EndFeed();
	}
	for (auto& light : inputs.lights)
		track.Evaluate(light.key, std::span<float>(&light.position.x, 3));
	return inputs;
}

void RealRain::SetDropVelocity(const RE::NiPoint3& a_velocity, float a_cubeSize, float a_gameSeconds)
{
	// The same fall the D3D11 path measures: terminal velocity over game time, so rain slows with Slow Time and kill cams.
	// Velocities are per real second, for a real shutter
	const float fall = -ReferenceFallSpeed();
	rainCubeSize = a_cubeSize;
	fallPhase = std::fmod(fallPhase + static_cast<double>(fall) * a_gameSeconds, static_cast<double>(kFallSpeedSteps) * a_cubeSize);
	if (std::isfinite(a_velocity.x) && std::isfinite(a_velocity.y))
		dropVelocity = float4{ a_velocity.x * gameRate, a_velocity.y * gameRate, fall * gameRate, 1.0f };
}
