#pragma once

#include "Buffer.h"
#include "LightningPulse.h"

#include <array>
#include <atomic>
#include <memory>
#include <ORGModuleServices/Async/PublishedValue.h>

struct PhysicalSky;

/// One active discharge and one pending cloud source; lighting and thunder use only the active one.
class SkyLightning
{
public:
	struct Segment
	{
		float4 start;  // absolute game units, channel radius in w
		float4 end;    // absolute game units, relative energy in w
	};
	static_assert(sizeof(Segment) == 32);
	static constexpr uint32_t kCandidates = 32;
	static constexpr uint32_t kMaxSegments = 128;

	/// Installs the SE/AE weather-sound filter; unrelated weather sounds keep their normal path.
	static void InstallHooks();
	/// Creates the candidate readback and immutable-per-discharge channel upload.
	void SetupResources();
	/// Advances the pause-aware event and fills Physical Sky's shared shader data.
	void Update(PhysicalSky& sky, const std::string& worldspace, bool available);
	/// Submits a density-only placement query using the cloud renderer's current resources.
	/// On the render graph it asks the cloud client for the query instead, and the shader is unused.
	void QuerySource(ID3D11ComputeShader* shader);
	/// Counts successful cloud updates, rather than display frames, for mask preparation.
	void CloudFrameComplete(bool historyValid);
	/// Replays the last channel seed for visual comparisons, without waiting for weather.
	void Replay();
	/// Searches for a new discharge using the current distance, size and type settings.
	void Trigger();
	/// Asks the next available Update for Trigger with this random seed, from any thread. Test runs use it ("call physicalsky.lightning").
	void RequestTrigger(uint32_t a_seed) { requestedSeed.store(a_seed ? a_seed : 1u, std::memory_order_relaxed); }
	/// Reports ownership even between flashes, so vanilla cannot start a second scheduler.
	bool OwnsWeather() const { return ownsWeather.load(std::memory_order_relaxed); }
	/// Clears an existing vanilla flash and stops a thunder sound already playing at takeover.
	void SuppressVanilla(RE::Sky* sky) const;
	ID3D11ShaderResourceView* Segments() const { return segments ? segments->SRV() : nullptr; }
	bool HasSource() const { return phase == Phase::Preparing || phase == Phase::Flashing; }
	/// The channel Segments() holds, without its padding, for the render graph's latch (ORGVolumetricClouds).
	const std::vector<Segment>& Channel() const { return channel; }

private:
	enum class Phase
	{
		Idle,
		Query,
		Readback,
		Preparing,
		Flashing
	};
	/** @brief A thunder the render side times. Its sound plays on the game thread (PlayThunder in Lightning.cpp). */
	struct Thunder
	{
		RE::FormID descriptor = 0;
		RE::NiPoint3 position;
		double time = 0;
		float volume = 1.f;
		bool played = false;
	};
	/** @brief A grounded strike's ground candidates, picked on the game thread. */
	struct GroundPickRequest
	{
		uint32_t generation = 0;
		float3 source = {};
		float bottomZ = 0;
		std::array<float2, 8> candidates = {};
	};
	/** @brief The pick's result: how many candidates it tried, and the ground height of the last if it hit. Immutable once published. */
	struct GroundPick
	{
		uint32_t generation = 0;
		uint32_t attempts = 0;
		bool hit = false;
		float z = 0;
	};
	org::async::PublishedValue<const GroundPick> groundPick;
	bool thunderPlayed = false;
	std::atomic_bool ownsWeather = false;
	std::atomic<uint32_t> requestedSeed = 0;  // zero when no trigger is asked for
	uint32_t triggerSeed = 0;                 // the asked-for seed until its event starts
	Phase phase = Phase::Idle;
	// The pending source owns the other mask lane, but never contributes light or sound.
	Phase pendingPhase = Phase::Idle;
	float4 pendingPositionRadius = {};
	float pendingHeight = 0, pendingChannelRadius = 0.12f;
	float2 pendingDistanceRange = {};
	bool pendingGrounded = false, pendingCloudBase = false;
	uint32_t pendingSeed = 0, pendingFrames = 0, activeLane = 0;
	std::string worldspace;
	uint32_t randomState = 0x82a1f37bu, eventSeed = 0, generation = 0, preparedFrames = 0;
	double time = 0, previousTime = 0, nextEvent = 0, flashStart = 0, queryStart = 0;
	double eventHazard = 0, targetHazard = 1;
	float sourceHeight = 0;
	float3 source = {}, ground = {}, color = { 0.78f, 0.82f, 1.f };
	float radius = 0;
	float channelRadius = 0.12f;
	float4 channelEmitter = {};
	float2 distanceRange = {};
	LightningPulse::Parameters pulseParameters;
	float lastPulse = 0;
	bool replay = false, grounded = false, cloudBase = false;
	std::vector<Segment> channel;
	std::vector<Thunder> thunder;
	eastl::unique_ptr<Buffer> candidates;
	eastl::unique_ptr<StructuredBuffer> segments;
	winrt::com_ptr<ID3D11Buffer> readback;

	float Random();
	void Cancel();
	void ReadSource(PhysicalSky& sky);
	void SelectSource(PhysicalSky& sky, const float4* positions);
	void PromoteSource(PhysicalSky& sky);
	void BuildChannel(float bottomZ);
	/** @brief Posts the pending source's ground pick to the game thread. Render side. */
	void RequestGroundPick(float bottomZ);
	/** @brief The Havok picks BuildChannel's ground needs. Game thread. */
	static GroundPick PickGround(const GroundPickRequest& a_request);
	/** @brief Whether the pending source can be promoted: it needs no ground, or the game thread's pick for it arrived. */
	bool GroundPickReady() const;
	void StartFlash(const PhysicalSky& physicalSky);
};
