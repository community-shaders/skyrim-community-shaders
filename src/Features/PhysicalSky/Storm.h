#pragma once

#include "Ndf.h"
#include "Utils/Game.h"

struct CloudStormSettings
{
	std::string name;
	std::string mode = "Supercell";
	bool enabled = true;
	std::string asset;
	std::string coreAsset;
	std::string replacementReference;
	std::vector<std::string> replacementNodes;
	std::vector<std::string> replacementReferences;
	std::vector<std::string> replacementTextures;
	std::string worldspace;
	float2 center = {};
	float radius = 1000.f;
	float backHalfSize = 2000.f;
	float backRotation = 0.f;
	bool mirrorBack = false;
	float coreHeight = 0.3f;
	float altitude = 256.f;
	float height = 1792.f;
	float strength = 1.f;
	float2 topOffset = {};
	float windInfluence = 0.f;
	float rotation = 1.f;
	float updraft = 7.f;
	float density = 0.75f;
	float albedo = 0.999f;
	float3 emission = {};
	float emissionHeight = 0.2f;
};

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudStormSettings, name, mode, enabled, asset, coreAsset, replacementReference, replacementNodes, replacementReferences, replacementTextures, worldspace, center, radius,
	backHalfSize, backRotation, mirrorBack, coreHeight, altitude, height, strength,
	topOffset, windInfluence, rotation, updraft, density, albedo, emission, emissionHeight)

struct CloudStormParcel
{
	float4 sphere = {};
	float4 rotation = { 0.f, 0.f, 0.f, 1.f };
	float4 noiseOffset = {};
	float4 previousSphere = {};
	float4 previousRotation = { 0.f, 0.f, 0.f, 1.f };
	float4 previousNoiseOffset = {};
	float4 flow = {};  // tangent velocity (m/s), relative concentration
};

struct CloudStormData
{
	float4 centerRadiusStrength = {};  // world XY / vortex radius (m), strength
	float4 altitudeMotion = {};        // height zero / span (m), rotation speed, updraft (m/s)
	float4 driftDensity = {};          // top offset XY (m), extinction (m^-1), single scattering albedo
	float4 emission = {};              // linear source RGB, vertical falloff fraction
	float4 animation = {};             // current / previous time (s), NDF half-size / back half-size (m)
	float4 generation = {};            // back angle (rad), mirror, core height, resource flags
	float4 ambientPhase = {};          // reduced extinction, reduced albedo, phase moments
	std::array<float4, 49> msCalibration = {};
	std::array<CloudStormParcel, 8> parcels = {};
	float4 plumeLower = {}, plumeUpper = {};
	float4 lifecycle = {};  // Scene activation in x. The cached NDF uses authored strength.
};
static_assert(sizeof(CloudStormParcel) == 112 && sizeof(CloudStormData) == 1840 && offsetof(CloudStormData, msCalibration) == 112 && offsetof(CloudStormData, parcels) == 896);

struct CloudStormSet
{
	// The storms the cloud passes' latch holds.
	static constexpr uint32_t kMaxStorms = 16;

	struct WindState
	{
		float2 baseOffset = {};
		float influence = 0.f;
		double time = -1.0;
		std::array<CloudStormParcel, 8> history = {};
	};
	std::vector<CloudStormData> active;
	std::vector<WindState> wind;
	float2 altitude = {};
	// Counts the changes that cloud history does not survive.
	uint64_t revision = 0;

	void UpdateMotion(double time, double previousTime, float2 lowWind, float2 highWind, float lowWindAltitude, float highWindAltitude);
	void CommitMotion();
	/// Conservative low-resolution pixel rectangle, including local light probes.
	Util::ScreenRect ScreenRect(float bottomZ, uint32_t width, uint32_t height, float2 weatherAltitude, float curvatureRadius) const;
	bool VolcanicOnly() const
	{
		return !active.empty() && std::ranges::all_of(active, [](const auto& storm) { return (static_cast<uint32_t>(storm.generation.w) & 4u) != 0u; });
	}
	uint32_t Count() const { return static_cast<uint32_t>(active.size()); }
	bool Empty() const { return active.empty(); }

private:
	static void UpdatePlume(CloudStormData& instance, WindState& motion, float2 lowWind, float2 highWind, float lowAltitude, float highAltitude, double time);
};

/// World-placed storm instances and supercell NDF generation.
struct CloudStormManager
{
	// What the active storms hide of the engine's sky and world. It never changes once built, so the sky's capture and the scene lane
	// may hold it. The render side names references by form id, and the game side looks them up (PhysicalSky::ResolveSkyReplacement).
	struct Replacement
	{
		std::vector<RE::FormID> referenceIds;
		std::vector<RE::TESObjectREFR*> references;  // filled on the game side
		std::vector<RE::BSFixedString> nodes;
		std::vector<std::string> textures;
		bool Replaces(const RE::BSGeometry* geometry) const;
		// For a reader that has an object's records instead of the object. Any thread.
		bool NamesNode(const RE::BSFixedString& name) const { return std::ranges::find(nodes, name) != nodes.end(); }
		bool NamesReference(RE::FormID formID) const { return formID && std::ranges::find(referenceIds, formID) != referenceIds.end(); }
		bool NamesTexture(std::string_view path) const;
	};

	/// Reads the instance files on a worker. The last instances stay until then.
	void LoadInstances();
	/// Applies the resolved scene selection and advances interrupted or instantaneous transitions.
	void Update(TextureManager& textures, const CloudTexture& pattern, uint64_t noiseRevision,
		const std::string& worldspace, bool enabled, const SceneBlend& selection, double time, float transitionSeconds);
	/// Rebuilds instance scattering calibration only when albedo or phase changes.
	void UpdateLighting(float dropletDiameter);
	void DrawSettings();
	/// Edits the Supercell selection for the scene armed in Scene Manager.
	void DrawSceneSettings();
	// Null without an active storm.
	std::shared_ptr<const Replacement> CurrentReplacement() const { return replacement; }
	CloudStormSet& Storms() { return storms; }
	const CloudStormSet& Storms() const { return storms; }
	uint64_t MapSet() const { return mapSet; }
	CloudTexture Height() const { return height; }
	CloudTexture Modeling() const { return modeling; }

private:
	struct InstanceFiles
	{
		std::map<std::string, CloudStormSettings> instances;
		std::string error;
	};
	static InstanceFiles ReadInstances();
	void TakeInstances();
	std::map<std::string, CloudStormSettings> instances;
	std::string selected, error;
	Util::FileRead<InstanceFiles> instanceRead;
	bool instancesRequested = false;
	struct NdfKey
	{
		uint64_t textureRevision;
		uint64_t noiseRevision;
		std::vector<std::string> instances;
		bool operator==(const NdfKey&) const = default;
	};
	std::optional<NdfKey> key;
	std::string activeWorldspace;
	double activationTime = 0.0;
	std::map<std::string, float> activation;
	std::vector<std::string> activeIds;
	uint64_t mapSet = 0;
	uint64_t lightingRevision = ~uint64_t(0);
	float lightingDiameter = -1.f;
	CloudStormSet storms;
	std::shared_ptr<const Replacement> replacement;
	CloudMap2D height, modeling;
	std::vector<std::array<CloudTexture, 5>> mapSources;  // by slice, what the maps were made from
};
