#include "GrassFrame.h"

#include "Utils/Zones.h"
#include <ORGModuleServices/Async/PublishedValue.h>

namespace GrassShared
{
	namespace
	{
		constexpr uint32_t kMaxStoodDownCallbacks = 4;

		std::atomic<bool> dclfOwned{ false };

		// Filled during PostPostLoad, then only read; the count publishes each entry.
		std::array<void (*)(const StoodDownFrame&), kMaxStoodDownCallbacks> stoodDownCallbacks{};
		std::atomic<uint32_t> stoodDownCount{ 0 };

		// Written by the settings UI and the render thread, read by DCLF: each publish swaps in a whole snapshot.
		org::async::PublishedValue<const CullSettings> settings;
		org::async::PublishedValue<const Collision> collision;

		std::atomic<WindSource> windSource{ nullptr };
	}

	bool DclfOwned()
	{
		return dclfOwned.load(std::memory_order_acquire);
	}

	void SetDclfOwned(bool owned)
	{
		dclfOwned.store(owned, std::memory_order_release);
	}

	void OnStoodDownFrame(void (*callback)(const StoodDownFrame& frame))
	{
		if (!callback)
			return;
		const uint32_t n = stoodDownCount.load(std::memory_order_relaxed);
		if (n >=kMaxStoodDownCallbacks) {
			logger::error("[GRASS SHARED] stood-down callback rejected: all {} slots are taken", kMaxStoodDownCallbacks);
			return;
		}
		stoodDownCallbacks[n] = callback;
		stoodDownCount.store(n + 1, std::memory_order_release);
	}

	void RunStoodDownFrame(const StoodDownFrame& frame)
	{
		const uint32_t n = stoodDownCount.load(std::memory_order_acquire);
		for (uint32_t i = 0; i < n; ++i)
			stoodDownCallbacks[i](frame);
	}

	void PublishSettings(const CullSettings& published)
	{
		auto snapshot = std::make_shared<CullSettings>(published);
		snapshot->valid = true;
		settings.Publish(std::move(snapshot));
	}

	CullSettings Settings()
	{
		if (auto snapshot = settings.Load())
			return *snapshot;
		return {};
	}

	void SetWindSource(WindSource a_source)
	{
		windSource.store(a_source, std::memory_order_release);
	}

	bool StepWind(const float (&a_eye)[3], float a_waveStep, WindFrame& a_out)
	{
		DCLF_ZONE("CS.Grass.StepWind");
		const auto source = windSource.load(std::memory_order_acquire);
		return source && source(a_eye, a_waveStep, a_out);
	}

	void PublishCollision(const Collision& published)
	{
		collision.Publish(std::make_shared<const Collision>(published));
	}

	bool LatestCollision(Collision& out)
	{
		auto snapshot = collision.Load();
		if (!snapshot)
			return false;
		out = *snapshot;
		return true;
	}
}
