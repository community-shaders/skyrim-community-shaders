#include "Features/PhysicalSky.h"
#include "Snapshot/FrameCamera.h"

#include <cctype>
#include <cfloat>
#include <cmath>
#include <fstream>
#include <imgui_stdlib.h>
#include <sstream>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PhysicalSky/CloudMaps.h"
#include "I18n/I18n.h"
#include "Util.h"
#include "Utils/Form.h"

#define I18N_KEY_PREFIX "feature.physical_sky."

namespace
{
	constexpr const char* kStormsDirectory = "Data/Textures/PhysicalSky/Storms";
	constexpr uint32_t kDimension = 512;

	std::filesystem::path StormAssetPath(const std::string& instance, const std::string& asset)
	{
		const std::filesystem::path relative(asset);
		if (asset.empty() || relative.has_root_path() || std::ranges::any_of(relative, [](const auto& part) { return part == ".."; }))
			return {};
		return std::filesystem::path(kStormsDirectory) / instance / relative;
	}

	using StormSelection = std::map<std::string, bool>;

	const nlohmann::json* ReadStormSelection(const nlohmann::json& state)
	{
		const auto& value = state["value"];
		const auto found = value.find("instances");
		return found != value.end() && found->is_object() ? &*found : nullptr;
	}

	float GetStormActivation(const SceneBlend& selection, const std::string& id, bool enabled)
	{
		// A missing scene selection keeps the instance's original worldspace setting.
		float strength = enabled ? 1.f : 0.f;
		for (const auto& state : selection.states) {
			if (const auto* entries = ReadStormSelection(state)) {
				const auto entry = entries->find(id);
				const bool selected = entry != entries->end() && entry->is_boolean() && entry->get<bool>();
				strength += state["weight"].get<float>() * (static_cast<float>(selected) - static_cast<float>(enabled));
			}
		}
		return std::clamp(strength, 0.f, 1.f);
	}

	CloudMap2D StormTexture(uint32_t count, const char* name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = kDimension;
		desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.ArraySize = count;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return CloudMaps::MakeTexture2D(desc, name, true);
	}
}

CloudStormManager::InstanceFiles CloudStormManager::ReadInstances()
{
	InstanceFiles files;
	std::error_code ec;
	for (std::filesystem::directory_iterator it(kStormsDirectory, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code fileError;
		if (!it->is_directory(fileError))
			continue;
		const auto path = it->path() / "Instance.json";
		if (!std::filesystem::is_regular_file(path, fileError))
			continue;
		try {
			std::ifstream stream(path);
			files.instances.emplace(it->path().filename().string(), nlohmann::json::parse(stream).get<CloudStormSettings>());
		} catch (const std::exception& exception) {
			files.error = Util::PathHelpers::ToUtf8(path.filename()) + ": " + exception.what();
			logger::error("PhysicalSky storm instance {}: {}", Util::PathHelpers::ToUtf8(path), exception.what());
		}
	}
	return files;
}

void CloudStormManager::LoadInstances()
{
	instanceRead.Start(PhysicalSkyFiles(), &CloudStormManager::ReadInstances);
	instancesRequested = true;
}

void CloudStormManager::TakeInstances()
{
	if (!instancesRequested)
		LoadInstances();
	auto files = instanceRead.Take();
	if (!files)
		return;
	instances = std::move(files->instances);
	error = std::move(files->error);
	if (!instances.contains(selected))
		selected = instances.empty() ? "" : instances.begin()->first;
	std::erase_if(activation, [&](const auto& entry) { return !instances.contains(entry.first); });
	key.reset();
	++storms.revision;
}

void CloudStormManager::Update(TextureManager& textures, const CloudTexture& pattern, uint64_t noiseRevision,
	const std::string& worldspace, bool enabled, const SceneBlend& selection, double time, float transitionSeconds)
{
	TakeInstances();
	if (!enabled || !pattern) {
		storms.active.clear();
		activeIds.clear();
		activation.clear();
		activeWorldspace.clear();
		storms.wind.clear();
		storms.replacement.reset();
		key.reset();
		storms.altitude = float2{};
		return;
	}
	const bool worldChanged = activeWorldspace != worldspace || time < activationTime;
	const float step = worldChanged || transitionSeconds <= 0.f ?
	                       1.f :
	                       std::min(static_cast<float>((time - activationTime) / transitionSeconds), 1.f);
	activationTime = time;
	activeWorldspace = worldspace;
	if (worldChanged)
		activation.clear();
	bool discontinuous = worldChanged && !storms.active.empty();
	NdfKey nextKey{ textures.revision, noiseRevision, {} };
	for (const auto& [id, instance] : instances) {
		if (instance.worldspace.empty() || instance.worldspace != worldspace)
			continue;
		auto& weight = activation[id];
		const float previous = weight;
		if (instance.mode == "Volcanic") {
			weight = instance.enabled ? 1.f : 0.f;
		} else {
			const float target = GetStormActivation(selection, id, instance.enabled);
			weight = std::clamp(target, weight - step, weight + step);
		}
		if ((worldChanged && weight > 0.f) || (step >= 1.f && std::abs(weight - previous) > 0.25f))
			discontinuous = true;
		if (weight > 0.f)
			nextKey.instances.push_back(id);
	}
	if (discontinuous)
		++storms.revision;
	if (!worldChanged && key == nextKey) {
		for (size_t index = 0; index < storms.active.size(); ++index)
			storms.active[index].lifecycle.x = activation.at(activeIds[index]);
		return;
	}
	const bool preserveMotion = key.has_value() && !worldChanged;
	const auto previousIds = std::exchange(activeIds, {});
	const auto previousStorms = std::exchange(storms.active, {});
	const auto previousWind = std::exchange(storms.wind, {});
	storms.replacement.reset();
	storms.altitude = float2{ FLT_MAX, -FLT_MAX };
	auto next = std::make_shared<Replacement>();
	std::vector<std::array<CloudTexture, 5>> sources;
	for (const auto& id : nextKey.instances) {
		if (storms.active.size() == CloudStormSet::kMaxStorms) {
			static bool logged = false;
			if (!std::exchange(logged, true))
				logger::warn("PhysicalSky: more than {} storms are active ({}); the rest are left out", CloudStormSet::kMaxStorms, nextKey.instances.size());
			break;
		}
		const auto& instance = instances.at(id);
		const float values[] = { instance.center.x, instance.center.y, instance.radius, instance.backHalfSize,
			instance.backRotation, instance.coreHeight, instance.altitude, instance.height, instance.strength,
			instance.topOffset.x, instance.topOffset.y, instance.windInfluence, instance.rotation, instance.updraft,
			instance.density, instance.albedo, instance.emission.x, instance.emission.y, instance.emission.z, instance.emissionHeight };
		if (!std::ranges::all_of(values, [](float v) { return std::isfinite(v); }) ||
			instance.radius < 1.f || instance.height < 1.f || instance.strength <= 0.f || instance.density <= 0.f)
			continue;
		NdfTextureSet maps;
		if (!instance.asset.empty()) {
			const auto path = StormAssetPath(id, instance.asset);
			if (path.empty())
				continue;
			const auto heightPath = (path / "Height.dds").string();
			const auto modelingPath = (path / "Modeling.dds").string();
			textures.EnsureLoaded(heightPath);
			textures.EnsureLoaded(modelingPath);
			maps = { textures.Query(heightPath), textures.Query(modelingPath) };
			if (!NdfManager::IsTexturePair(maps))
				continue;
		}
		NdfTextureSet coreMaps;
		if (!instance.coreAsset.empty()) {
			const auto path = StormAssetPath(id, instance.coreAsset);
			if (path.empty())
				continue;
			const auto heightPath = (path / "Height.dds").string();
			const auto modelingPath = (path / "Modeling.dds").string();
			textures.EnsureLoaded(heightPath);
			textures.EnsureLoaded(modelingPath);
			coreMaps = { textures.Query(heightPath), textures.Query(modelingPath) };
			if (!NdfManager::IsTexturePair(coreMaps))
				continue;
		}
		// The reference core pattern is Perlin-Worley. Weather noise slots are editable and
		// our default slot 2 is Perlin, so an authored storm must carry its own
		// core pattern rather than inherit that slot's different morphology.
		auto corePattern = pattern;
		const auto patternPath = std::filesystem::path(kStormsDirectory) / id / "Pattern.dds";
		if (!coreMaps) {
			textures.EnsureLoaded(patternPath.string(), true);
			// Its arrival raises the textures' revision, which runs this again.
			if (textures.Waiting(patternPath.string()))
				continue;
			if (!textures.Absent(patternPath.string())) {
				corePattern = textures.Query(patternPath.string());
				if (!NdfManager::IsTextureNdf(corePattern.file, 1)) {
					logger::error("PhysicalSky storm instance {}: invalid core pattern {}", id, patternPath.string());
					continue;
				}
			}
		}
		CloudStormData gpu;
		gpu.centerRadiusStrength = float4{ instance.center.x, instance.center.y, std::clamp(instance.radius, 1.f, 16000.f), std::clamp(instance.strength, 0.f, 1.f) };
		gpu.altitudeMotion = float4{ std::clamp(instance.altitude, -24000.f, 48000.f), std::clamp(instance.height, 1.f, 24000.f),
			std::clamp(instance.rotation, -4.f, 4.f), std::clamp(instance.updraft, -80.f, 80.f) };
		gpu.driftDensity = float4{ instance.mode == "Volcanic" ? std::clamp(instance.topOffset.x, -16000.f, 16000.f) : 0.f,
			instance.mode == "Volcanic" ? std::clamp(instance.topOffset.y, -16000.f, 16000.f) : 0.f,
			std::clamp(instance.density, 0.f, 4.f), std::clamp(instance.albedo, 0.f, 0.9999f) };
		gpu.emission = float4{ std::max(instance.emission.x, 0.f), std::max(instance.emission.y, 0.f), std::max(instance.emission.z, 0.f), std::clamp(instance.emissionHeight, 0.001f, 1.f) };
		const float backSize = std::clamp(instance.backHalfSize, 1.f, 16000.f);
		gpu.animation = float4{ 0.f, 0.f, maps ? std::max(gpu.centerRadiusStrength.z, backSize) : gpu.centerRadiusStrength.z, backSize };
		gpu.generation = float4{ instance.backRotation * 0.01745329252f, instance.mirrorBack ? 1.f : 0.f, std::clamp(instance.coreHeight, 0.f, 1.f), (maps ? 1.f : 0.f) + (coreMaps ? 2.f : 0.f) + (instance.mode == "Volcanic" ? 4.f : 0.f) };
		gpu.lifecycle.x = activation.at(id);
		storms.wind.push_back({ .baseOffset = { gpu.driftDensity.x, gpu.driftDensity.y },
			.influence = instance.mode == "Volcanic" ? std::clamp(instance.windInfluence, 0.f, 2.f) : 0.f });
		if (preserveMotion && instance.mode == "Volcanic") {
			const auto previous = std::ranges::lower_bound(previousIds, id);
			if (previous != previousIds.end() && *previous == id) {
				const auto index = static_cast<size_t>(previous - previousIds.begin());
				storms.wind.back() = previousWind[index];
				gpu.parcels = previousStorms[index].parcels;
				gpu.plumeLower = previousStorms[index].plumeLower;
				gpu.plumeUpper = previousStorms[index].plumeUpper;
			}
		}
		storms.active.push_back(gpu);
		activeIds.push_back(id);
		for (const auto& node : instance.replacementNodes)
			if (!node.empty())
				next->nodes.emplace_back(node);
		sources.push_back({ corePattern, maps.height, maps.modeling, coreMaps.height, coreMaps.modeling });
		if (const auto formID = instance.replacementReference.empty() ? 0 : Util::SpidToFormId(instance.replacementReference))
			next->referenceIds.push_back(formID);
		for (const auto& referenceID : instance.replacementReferences)
			if (const auto form = Util::SpidToFormId(referenceID))
				next->referenceIds.push_back(form);
		for (const auto& texture : instance.replacementTextures)
			if (!texture.empty())
				next->textures.push_back(texture);
		storms.altitude.x = std::min(storms.altitude.x, gpu.altitudeMotion.x);
		storms.altitude.y = std::max(storms.altitude.y, gpu.altitudeMotion.x + gpu.altitudeMotion.y);
	}
	nextKey.textureRevision = textures.revision;
	key = std::move(nextKey);
	storms.lightingDiameter = -1.f;
	if (!storms.active.empty())
		storms.replacement = std::move(next);
	if (storms.active.empty()) {
		storms.altitude = float2{};
		return;
	}
	const auto count = storms.Count();
	// Other sources need another registration. The clouds draw the last storms from the last maps until then, so those stay as they are.
	if (!height || mapSources != sources) {
		mapSources = sources;
		height = StormTexture(count, "PhysicalSky::StormHeight");
		modeling = StormTexture(count, "PhysicalSky::StormModeling");
		++mapSet;
	}
	using Input = CloudMaps::Input;
	std::vector<CloudMaps::Step> steps;
	for (uint32_t i = 0; i < count; ++i) {
		CloudMaps::Step step{ .name = std::format("storm.{}", i),
			.program = CloudMaps::Program::StormNdf,
			.inputs = { Input::Srv(sources[i][0]), Input::Srv(sources[i][1]), Input::Srv(sources[i][2]), Input::Srv(sources[i][3]), Input::Srv(sources[i][4]),
				Input::UavArray(height), Input::UavArray(modeling), Input::SamplerOf(CloudMaps::Sampler::WrapLinear),
				Input::Latch(), Input::Word(i) },
			.groups = { kDimension / 8, kDimension / 8, 1 } };
		step.Constants(storms.active[i]);
		steps.push_back(std::move(step));
	}
	CloudMaps::Get().Submit(CloudMaps::Owner::Storm, std::move(steps));
}

void CloudStormSet::UpdatePlume(CloudStormData& instance, WindState& motion, float2 lowWind, float2 highWind, float lowAltitude, float highAltitude, double time)
{
	if ((static_cast<uint32_t>(instance.generation.w) & 4u) == 0u)
		return;
	const bool initialize = motion.time < 0.0 || time < motion.time;
	const float dt = initialize ? 0.f : static_cast<float>(time - motion.time);
	const float span = instance.altitudeMotion.y, radius = instance.centerRadiusStrength.z;
	const float rise = std::max(instance.altitudeMotion.w, 1.f);
	const float travel = span / rise;
	const auto velocityAt = [&](float z) {
		const float blend = std::clamp((z - lowAltitude) / std::max(highAltitude - lowAltitude, 1.f), 0.f, 1.f);
		return (lowWind + (highWind - lowWind) * blend) * motion.influence;
	};
	constexpr float heights[] = { .05f, .22f, .41f, .63f, .79f, .79f, .76f, .72f };
	constexpr float sizes[] = { .11f, .17f, .24f, .32f, .36f, .40f, .45f, .50f };
	float2 target{}, horizontal{};
	float age = 0.f;
	instance.plumeLower = float4{ FLT_MAX, FLT_MAX, FLT_MAX, 0.f };
	instance.plumeUpper = float4{ -FLT_MAX, -FLT_MAX, -FLT_MAX, 0.f };
	for (size_t i = 0; i < instance.parcels.size(); ++i) {
		auto& parcel = instance.parcels[i];
		const float z = instance.altitudeMotion.x + heights[i] * span;
		const float r = sizes[i] * radius;
		float vertical = rise * (1.6f - heights[i]);
		if (i > 0 && i < 5) {
			// Integrate entrained horizontal momentum along the rising trajectory.
			// The vent is fixed, but every subsequent section responds to the wind.
			const float segmentTime = (heights[i] - heights[i - 1]) * span / vertical;
			const float entrainment = std::max(r / rise, 1.f);
			const float2 ambient = velocityAt(z - .5f * (heights[i] - heights[i - 1]) * span);
			const float response = -std::expm1(-segmentTime / entrainment);
			target += ambient * segmentTime + (horizontal - ambient) * (entrainment * response);
			horizontal += (ambient - horizontal) * response;
			age += segmentTime;
		} else if (i >= 5) {
			const float segmentTime = travel * .35f;
			horizontal = velocityAt(instance.altitudeMotion.x + .79f * span);
			target += horizontal * segmentTime;
			age += segmentTime;
			vertical = (heights[i] - heights[i - 1]) * span / segmentTime;
		}
		const float manualBlend = heights[i] * heights[i];
		float2 centre = float2{ instance.centerRadiusStrength.x, instance.centerRadiusStrength.y } + target + motion.baseOffset * manualBlend;
		if (i == 0)
			centre = float2{ instance.centerRadiusStrength.x, instance.centerRadiusStrength.y };
		const float responseTime = std::clamp(age * .2f, 2.f, 45.f);
		const float blend = initialize ? 1.f : -std::expm1(-dt / responseTime);
		if (!initialize)
			centre = float2{ parcel.sphere.x, parcel.sphere.y } + (centre - float2{ parcel.sphere.x, parcel.sphere.y }) * blend;
		// Bound each connected segment, not the whole plume. Long downwind
		// transport remains possible without opening holes between the parcels.
		if (i > 0) {
			const auto& previous = instance.parcels[i - 1].sphere;
			float2 delta = centre - float2{ previous.x, previous.y };
			const float separation = .98f * (previous.w + r);
			const float dz = z - previous.z;
			const float limit = std::sqrt(std::max(separation * separation - dz * dz, 0.f));
			const float length = delta.Length();
			if (length > limit && length > 0.f)
				centre = float2{ previous.x, previous.y } + delta * (limit / length);
		}
		parcel.sphere = float4{ centre.x, centre.y, z, r };
		const float dilution = i < 5 ? 1.f : std::pow(sizes[4] / sizes[i], 3.f) * std::exp(-1.5f * static_cast<float>(i - 4));
		parcel.flow = float4{ horizontal.x, horizontal.y, vertical, dilution };
		// Independently orient each local roll around the trajectory. Use rigid
		// transforms only: neither bending nor downwind spread scales the noise.
		float3 tangent{ horizontal.x, horizontal.y, vertical };
		if (tangent.LengthSquared() < 1e-6f)
			tangent = float3{ 0.f, 0.f, 1.f };
		tangent.Normalize();
		const float azimuth = static_cast<float>(i) * 2.39996323f;
		float3 outward{ std::cos(azimuth), std::sin(azimuth), 0.f };
		const float windSpeed = horizontal.Length();
		if (i >= 4 && windSpeed > 1.f) {
			outward += float3{ horizontal.x / windSpeed, horizontal.y / windSpeed, 0.f } * 1.5f;
			outward.Normalize();
		}
		float3 axis = tangent.Cross(outward);
		if (axis.LengthSquared() < 1e-6f)
			axis = float3{ 0.f, 1.f, 0.f };
		axis.Normalize();
		const float omega = rise / std::max(r, 1.f) * (.45f + .15f * std::sin(azimuth)) * instance.altitudeMotion.z;
		if (initialize) {
			parcel.rotation = float4{ 0.f, 0.f, 0.f, 1.f };
			parcel.noiseOffset = float4{ -centre.x, -centre.y, -z, 0.f };
		} else {
			using DirectX::SimpleMath::Quaternion;
			Quaternion rotation{ parcel.rotation.x, parcel.rotation.y, parcel.rotation.z, parcel.rotation.w };
			rotation *= Quaternion::CreateFromAxisAngle(axis, -omega * dt);
			rotation.Normalize();
			parcel.rotation = float4{ rotation.x, rotation.y, rotation.z, rotation.w };
			const float3 velocity = float3::Transform(float3{ parcel.flow.x, parcel.flow.y, parcel.flow.z }, rotation);
			parcel.noiseOffset.x += velocity.x * dt;
			parcel.noiseOffset.y += velocity.y * dt;
			parcel.noiseOffset.z += velocity.z * dt;
		}
		if (initialize)
			motion.history[i] = parcel;
		const float extent = r + 200.f;
		instance.plumeLower.x = std::min(instance.plumeLower.x, centre.x - extent);
		instance.plumeLower.y = std::min(instance.plumeLower.y, centre.y - extent);
		instance.plumeLower.z = std::min(instance.plumeLower.z, z - extent);
		instance.plumeUpper.x = std::max(instance.plumeUpper.x, centre.x + extent);
		instance.plumeUpper.y = std::max(instance.plumeUpper.y, centre.y + extent);
		instance.plumeUpper.z = std::max(instance.plumeUpper.z, z + extent);
	}
}

void CloudStormSet::UpdateMotion(double time, double previousTime, float2 lowWind, float2 highWind, float lowWindAltitude, float highWindAltitude)
{
	if (active.empty())
		return;
	for (size_t index = 0; index < active.size(); ++index) {
		auto& instance = active[index];
		auto& motion = wind[index];
		if (motion.time != time) {
			UpdatePlume(instance, motion, lowWind, highWind, lowWindAltitude, highWindAltitude, time);
			motion.time = time;
		}
		instance.animation.x = static_cast<float>(time);
		instance.animation.y = static_cast<float>(previousTime);
		for (size_t i = 0; i < instance.parcels.size(); ++i) {
			auto& parcel = instance.parcels[i];
			const auto& previous = previousTime != time ? motion.history[i] : parcel;
			parcel.previousSphere = previous.sphere;
			parcel.previousRotation = previous.rotation;
			parcel.previousNoiseOffset = previous.noiseOffset;
		}
	}
}

void CloudStormSet::CommitMotion()
{
	for (size_t index = 0; index < active.size(); ++index)
		wind[index].history = active[index].parcels;
}

bool CloudStormReplacement::Replaces(const RE::BSGeometry* geometry) const
{
	if (!geometry)
		return false;
	for (const RE::NiAVObject* node = geometry; node; node = node->parent) {
		if (NamesNode(node->name))
			return true;
		for (const auto* reference : references)
			if (reference && node == reference->Get3D())
				return true;
	}
	if (!textures.empty()) {
		auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
		auto* material = property ? property->GetBaseMaterial() : nullptr;
		if (material && material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
			const auto* effect = static_cast<const RE::BSEffectShaderMaterial*>(material);
			return NamesTexture(effect->sourceTexturePath.c_str());
		}
	}
	return false;
}

bool CloudStormReplacement::NamesTexture(std::string_view path) const
{
	const auto normalize = [](char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
	return std::ranges::any_of(textures, [&](const std::string& expected) {
		return std::ranges::equal(path, expected, {}, normalize, normalize);
	});
}

Util::ScreenRect CloudStormSet::ScreenRect(float bottomZ, uint32_t width, uint32_t viewHeight, float2 weatherAltitude, float curvatureRadius) const
{
	const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	Util::ScreenRect rect;
	for (const auto& storm : active) {
		// Include the longest local light probe, so an off-screen storm can still
		// shadow a visible cloud. Distant lighting and reflections use the full path.
		const float extent = storm.animation.z + 270.f;
		float3 lower{ storm.centerRadiusStrength.x + std::min(storm.driftDensity.x, 0.f) - extent,
			storm.centerRadiusStrength.y + std::min(storm.driftDensity.y, 0.f) - extent, storm.altitudeMotion.x - 270.f };
		float3 upper{ storm.centerRadiusStrength.x + std::max(storm.driftDensity.x, 0.f) + extent,
			storm.centerRadiusStrength.y + std::max(storm.driftDensity.y, 0.f) + extent, storm.altitudeMotion.x + storm.altitudeMotion.y + 270.f };
		if ((static_cast<uint32_t>(storm.generation.w) & 4u) != 0u) {
			lower = float3{ storm.plumeLower.x - 270.f, storm.plumeLower.y - 270.f, storm.plumeLower.z - 270.f };
			upper = float3{ storm.plumeUpper.x + 270.f, storm.plumeUpper.y + 270.f, storm.plumeUpper.z + 270.f };
		} else {
			// Match SupercellInfluenceBounds: NDF replacement includes the old
			// weather layer, not just the new storm's visible height range.
			const float farX = std::abs(storm.centerRadiusStrength.x - camera.x * 0.01428f) + extent;
			const float farY = std::abs(storm.centerRadiusStrength.y - camera.y * 0.01428f) + extent;
			const float curvature = (farX * farX + farY * farY) / (curvatureRadius * 0.01428f);
			lower.z = std::min(lower.z, weatherAltitude.x * 0.01428f - curvature - 270.f);
			upper.z = std::max(upper.z, weatherAltitude.y * 0.01428f + 270.f);
		}
		const float3 center = (lower + upper) * 0.5f / 0.01428f + float3{ 0.f, 0.f, bottomZ };
		rect.Include(Util::ProjectBoxToScreenRect(center, (upper - lower) * 0.5f / 0.01428f, { (float)width, (float)viewHeight }));
	}
	if (rect.Empty())
		return {};
	// Round out to whole groups.
	return { rect.left & ~7u, rect.top & ~7u, std::min((rect.right + 7u) & ~7u, width), std::min((rect.bottom + 7u) & ~7u, viewHeight) };
}

void PhysicalSky::UpdateCloudStorm(const std::string& worldspace)
{
	auto* scene = SceneSettingsManager::GetSingleton();
	cloudStormManager.Update(ndfTexManager, ndfManager.GetNoiseInputs()[2], ndfManager.GetNoiseRevision(), worldspace,
		IsActive() && VolumetricCloudsEnabled(), settings.supercellStorms, volWind.stormTime,
		scene->GetTransitionControl(SceneSettingsManager::TransitionControl::LocationSeconds));
}

bool PhysicalSky::IsReplacedSkyGeometry(const RE::BSGeometry* geometry) const
{
	if (!loaded)
		return false;
	const auto replacement = skyReplacement.Load();
	return replacement && replacement->Replaces(geometry);
}

void PhysicalSky::DrawCloudStormSection()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();
	const char* label = scene ? T(TKEY("supercell_storms"), "Supercell Storms") : T(TKEY("storm_section"), "Storm Instances");
	if (!ImGui::CollapsingHeader(label, ImGuiTreeNodeFlags_SpanAvailWidth))
		return;
	if (scene)
		cloudStormManager.DrawSceneSettings();
	else
		cloudStormManager.DrawSettings();
}

void CloudStormManager::DrawSceneSettings()
{
	const auto* armed = SceneWidgetInterceptor::GetArmedContext();
	auto* manager = SceneSettingsManager::GetSingleton();
	const SceneSettingsManager::SettingIdentity identity{ "PhysicalSky", {}, "supercellStorms" };
	const auto index = manager->FindContextUserEntry(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
	const auto entries = manager->GetContextEntries(armed->contextId);
	if (!index || *index >= entries.size() || entries[*index].deleted) {
		if (Util::Button(T(TKEY("supercell_override"), "Override Supercell Storms in this scene"))) {
			if (index)
				manager->ClearContextTombstone(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
			manager->AddContextSetting(armed->contextId, identity.featureShortName, identity.settingPath, identity.settingKey);
		}
		return;
	}
	if (Util::Button(T(TKEY("supercell_inherit"), "Remove Supercell Storm override / inherit"))) {
		manager->RemoveContextSetting(armed->contextId, *index);
		return;
	}

	const auto authored = entries[*index].value.get<SceneBlend>();
	StormSelection storms;
	const auto endpoint = std::ranges::max_element(authored.states, {}, [](const auto& state) { return state["weight"].template get<float>(); });
	const auto* selectedStorms = endpoint != authored.states.end() ? ReadStormSelection(*endpoint) : nullptr;
	if (selectedStorms) {
		for (const auto& [id, state] : selectedStorms->items())
			if (state.is_boolean())
				storms.emplace(id, state.get<bool>());
	} else {
		for (const auto& [id, instance] : instances)
			if (instance.mode != "Volcanic" && instance.enabled)
				storms.emplace(id, true);
	}
	ImGui::TextWrapped("%s", T(TKEY("supercell_scene_hint"), "Add instances saved under Physical Sky's Storm Instances. Weather and scene changes build up and dissipate their cloud fields."));
	Util::DisableGuard disabled(entries[*index].paused);
	bool changed = false;
	if (ImGui::BeginCombo(T(TKEY("supercell_add"), "Add Supercell Storm"), "")) {
		for (const auto& [id, storm] : instances)
			if (storm.mode != "Volcanic" && !storms.contains(id) && ImGui::Selectable(id.c_str())) {
				storms.emplace(id, true);
				changed = true;
			}
		ImGui::EndCombo();
	}
	for (auto it = storms.begin(); it != storms.end();) {
		ImGui::PushID(it->first.c_str());
		changed |= ImGui::Checkbox(it->first.c_str(), &it->second);
		ImGui::SameLine();
		if (Util::Button(T(TKEY("supercell_remove"), "Remove storm"))) {
			it = storms.erase(it);
			changed = true;
		} else {
			++it;
		}
		ImGui::PopID();
	}
	if (changed) {
		SceneBlend updated;
		updated.states.push_back({ { "value", { { "instances", storms } } }, { "weight", 1.f } });
		const SceneSettingsManager::EntryValueUpdate update{ *index, updated };
		manager->UpdateContextEntryValues(armed->contextId, { &update, 1 }, true);
	}
}

void CloudStormManager::DrawSettings()
{
	ImGui::TextWrapped("%s", T(TKEY("storm_description"), "World-placed storm instances combine a supercell back template, mesocyclone NDF and rotating noise bands. Each instance has its own placement and replacement reference."));
	ImGui::TextUnformatted(kStormsDirectory);
	if (Util::Button(T(TKEY("storm_reload"), "Reload instances")))
		LoadInstances();
	ImGui::SameLine();
	// The files that are being read replace every instance, so an edit made now would be lost.
	const Util::DisableGuard reading(instanceRead.Pending());
	if (Util::Button(T(TKEY("storm_new"), "New instance"))) {
		for (uint32_t i = 1;; ++i) {
			const auto id = std::format("Storm{}", i);
			if (instances.contains(id))
				continue;
			selected = id;
			auto& instance = instances[id];
			instance.name = id;
			instance.enabled = false;
			break;
		}
	}
	if (ImGui::BeginCombo(T(TKEY("storm_instance"), "Instance"), selected.c_str())) {
		for (const auto& [id, instance] : instances)
			if (ImGui::Selectable(id.c_str(), id == selected))
				selected = id;
		ImGui::EndCombo();
	}
	const auto found = instances.find(selected);
	if (found != instances.end()) {
		auto& storm = found->second;
		bool changed = false;
		changed |= ImGui::InputText(T(TKEY("storm_name"), "Name"), &storm.name);
		if (ImGui::BeginCombo(T(TKEY("storm_mode"), "Storm mode"), storm.mode.c_str())) {
			for (const char* mode : { "Supercell", "Volcanic" })
				if (ImGui::Selectable(mode, storm.mode == mode)) {
					storm.mode = mode;
					changed = true;
				}
			ImGui::EndCombo();
		}
		Util::HoverTip(T(TKEY("storm_mode_tooltip"), "Supercell builds a rotating thunderstorm with banded inflow and an anvil. Volcanic builds a rising, rotating eruption plume that bends with the wind."));
		changed |= ImGui::Checkbox(T(TKEY("storm_enabled"), "Enable storm"), &storm.enabled);
		changed |= ImGui::InputText(T(TKEY("storm_asset"), "Storm back folder (relative to instance)"), &storm.asset);
		changed |= ImGui::InputText(T(TKEY("storm_core_asset"), "Core NDF folder (relative to instance, optional)"), &storm.coreAsset);
		changed |= ImGui::InputText(T(TKEY("storm_replacement_reference"), "Replaced reference (0xFormID~Plugin)"), &storm.replacementReference);
		const auto editRules = [&](const char* label, std::vector<std::string>& rules) {
			std::string text;
			for (const auto& rule : rules) {
				if (!text.empty())
					text += '\n';
				text += rule;
			}
			if (!ImGui::InputTextMultiline(label, &text))
				return false;
			rules.clear();
			std::istringstream lines(text);
			for (std::string line; std::getline(lines, line);)
				if (!line.empty())
					rules.push_back(line);
			return true;
		};
		changed |= editRules(T(TKEY("storm_replacement_references"), "Additional references (one per line)"), storm.replacementReferences);
		changed |= editRules(T(TKEY("storm_replacement_nodes"), "Replaced node names (one per line)"), storm.replacementNodes);
		changed |= editRules(T(TKEY("storm_replacement_textures"), "Replaced effect textures (one per line)"), storm.replacementTextures);
		changed |= ImGui::InputText(T(TKEY("storm_worldspace"), "Storm worldspace Editor ID"), &storm.worldspace);
		changed |= ImGui::DragFloat2(T(TKEY("storm_center"), "Storm center X / Y (m)"), &storm.center.x, 10.f);
		Util::HoverTip(T(TKEY("storm_center_tooltip"), "World position of the storm's center in metres. The storm stays anchored there rather than drifting with the weather."));
		changed |= ImGui::DragFloat(T(TKEY("storm_radius"), "Vortex radius (m)"), &storm.radius, 10.f, 1.f, 16000.f);
		changed |= ImGui::DragFloat(T(TKEY("storm_back_half_size"), "Storm back half-size (m)"), &storm.backHalfSize, 10.f, 1.f, 16000.f);
		Util::HoverTip(T(TKEY("storm_back_half_size_tooltip"), "Half the width of the area covered by the storm back template."));
		changed |= ImGui::DragFloat(T(TKEY("storm_back_rotation"), "Storm back rotation (degrees)"), &storm.backRotation, 1.f);
		changed |= ImGui::Checkbox(T(TKEY("storm_back_mirror"), "Mirror storm back"), &storm.mirrorBack);
		changed |= ImGui::SliderFloat(T(TKEY("storm_core_height"), "Core height within NDF span"), &storm.coreHeight, 0.f, 1.f);
		Util::HoverTip(T(TKEY("storm_core_height_tooltip"), "Normalized height of the analytic core and the back template within the storm's height span."));
		changed |= ImGui::DragFloat(T(TKEY("storm_altitude"), "NDF height zero (m)"), &storm.altitude, 10.f, -24000.f, 48000.f);
		Util::HoverTip(T(TKEY("storm_altitude_tooltip"), "Altitude of the storm's height 0 above the worldspace ground level."));
		changed |= ImGui::DragFloat(T(TKEY("storm_height"), "NDF height span (m)"), &storm.height, 10.f, 1.f, 24000.f);
		Util::HoverTip(T(TKEY("storm_height_tooltip"), "Vertical distance covered by the storm's normalized heights, from height 0 to 1."));
		changed |= ImGui::SliderFloat(T(TKEY("storm_strength"), "Storm strength"), &storm.strength, 0.f, 1.f);
		Util::HoverTip(T(TKEY("storm_strength_tooltip"), "How strongly the storm replaces the surrounding weather clouds and how far its core reaches. 1 is the full authored storm."));
		if (storm.mode == "Volcanic") {
			changed |= ImGui::DragFloat2(T(TKEY("storm_top_offset"), "Plume top offset X / Y (m)"), &storm.topOffset.x, 10.f, -16000.f, 16000.f);
			Util::HoverTip(T(TKEY("storm_top_offset_tooltip"), "Extra horizontal shift of the plume top relative to the vent, added to any wind bending."));
			changed |= ImGui::SliderFloat(T(TKEY("storm_wind_influence"), "Wind bending strength"), &storm.windInfluence, 0.f, 2.f);
			Util::HoverTip(T(TKEY("storm_wind_influence_tooltip"), "How strongly the wind bends the rising column and carries its outflow downwind. 0 keeps the plume upright."));
		}
		changed |= ImGui::SliderFloat(T(TKEY("storm_rotation"), "Storm rotation speed"), &storm.rotation, -4.f, 4.f);
		Util::HoverTip(T(TKEY("storm_rotation_tooltip"), "Multiplies how fast the storm's noise bands rotate. Negative values reverse the direction."));
		changed |= ImGui::SliderFloat(T(TKEY("storm_updraft"), "Storm updraft (m/s)"), &storm.updraft, -80.f, 80.f);
		Util::HoverTip(T(TKEY("storm_updraft_tooltip"), "Supercell: how fast the anvil lifts. Volcanic: vent speed, which scales the rise and the crown outflow."));
		changed |= ImGui::SliderFloat(T(TKEY("storm_density"), "Storm density"), &storm.density, 0.f, 4.f);
		Util::HoverTip(T(TKEY("storm_density_tooltip"), "Extinction multiplier for the storm cloud, independent of the weather clouds' extinction scale."));
		changed |= ImGui::SliderFloat(T(TKEY("storm_albedo"), "Storm single scattering albedo"), &storm.albedo, 0.f, 0.9999f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("storm_albedo_tooltip"), "Fraction of light the storm cloud scatters rather than absorbs. Lower values give darker storms, such as ash plumes."));
		changed |= ImGui::ColorEdit3(T(TKEY("storm_emission"), "Storm emission"), &storm.emission.x, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
		Util::HoverTip(T(TKEY("storm_emission_tooltip"), "Light emitted by the storm cloud itself, strongest at its base, such as lava glow on an eruption plume. Black disables it."));
		changed |= ImGui::SliderFloat(T(TKEY("storm_emission_height"), "Emitting height fraction"), &storm.emissionHeight, 0.001f, 1.f);
		Util::HoverTip(T(TKEY("storm_emission_height_tooltip"), "How far up the storm the emission reaches, as a fraction of its height. The glow fades exponentially with height."));
		if (changed) {
			key.reset();
			++storms.revision;
			globals::features::physicalSky.volMainHistoryValid = false;
		}
		if (Util::Button(T(TKEY("storm_save"), "Save instance"))) {
			try {
				const auto folder = std::filesystem::path(kStormsDirectory) / selected;
				std::filesystem::create_directories(folder);
				const auto path = folder / "Instance.json";
				std::ofstream stream(path);
				stream << nlohmann::json(storm).dump(4) << '\n';
				if (!stream)
					throw std::runtime_error("Cannot write instance");
				error.clear();
			} catch (const std::exception& exception) {
				error = exception.what();
			}
		}
	}
	ImGui::TextWrapped("%s", T(TKEY("storm_asset_hint"), "In the storm back asset, Modeling alpha is the template blend weight. The generator combines this template with the mesocyclone and writes the final storm mask separately. The optional core asset supplies final NDF channels within its valid height footprint; profile reconstruction and animated noise stay shared. Asset folders are relative to the instance folder; use . for textures beside Instance.json."));
	ImGui::TextWrapped("%s", T(TKEY("storm_replacement_hint"), "Only active, successfully generated instances hide their configured references. Disable an instance and save it to restore its original geometry."));
	if (!error.empty())
		ImGui::TextWrapped("%s", error.c_str());
}

#undef I18N_KEY_PREFIX
