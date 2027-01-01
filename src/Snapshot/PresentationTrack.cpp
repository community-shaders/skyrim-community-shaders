
#include "Snapshot/PresentationTrack.h"

#include "Snapshot/FrameCamera.h"

#include <algorithm>
#include <cstring>

namespace Snapshot
{
	namespace
	{
		// The rows' limit too (FrameValues' Discontinuous).
		constexpr float kJump = 1024.0f;
	}

	void PresentationTrack::Traits::Lerp(const std::vector<float>& a_a, const std::vector<float>& a_b, float a_t, std::vector<float>& a_out)
	{
		a_out.resize(a_a.size());
		for (std::size_t k = 0; k < a_a.size(); ++k)
			a_out[k] = a_a[k] + (a_b[k] - a_a[k]) * a_t;
	}

	bool PresentationTrack::Traits::Discontinuous(const std::vector<float>& a_a, const std::vector<float>& a_b) const
	{
		const std::size_t width = (std::min)(a_a.size(), a_b.size());
		for (std::size_t p = 0; p + 3 <= width; p += (std::max)(stride, 3u)) {
			const float dx = a_b[p] - a_a[p], dy = a_b[p + 1] - a_a[p + 1], dz = a_b[p + 2] - a_a[p + 2];
			if (dx * dx + dy * dy + dz * dz > kJump * kJump)
				return true;
		}
		return false;
	}

	bool PresentationTrack::Begin(std::uint64_t a_id)
	{
		// The frame camera's take starts the render's presentation clocks.
		(void)FrameCamera::View();
		frame = PresentationClock::Current();
		const bool sameEpoch = std::exchange(epoch, frame.epoch) == frame.epoch;
		if (!frame.enabled) {
			entries.clear();
			return false;
		}
		if (!sameEpoch)
			for (auto& [key, entry] : entries)
				entry.samples.Collapse();
		if (std::exchange(lastSet, a_id) == a_id)
			return false;
		++sets;
		feeding = true;
		return true;
	}

	void PresentationTrack::Feed(std::uint64_t a_key, Clock a_clock, double a_time, std::span<const float> a_value, std::uint32_t a_stride)
	{
		if (!feeding)
			return;
		if (!(a_time > 0.0) || a_value.empty()) {
			entries.erase(a_key);
			return;
		}
		const auto width = static_cast<std::uint32_t>(a_value.size());
		auto [it, made] = entries.try_emplace(a_key);
		auto& entry = it->second;
		entry.fed = sets;
		if (made || entry.width != width || entry.clock != a_clock) {
			entry.clock = a_clock;
			entry.width = width;
			entry.samples.Clear();
		}
		entry.samples.traits.stride = a_stride;
		scratch.assign(a_value.begin(), a_value.end());
		entry.samples.Push(a_time, scratch);
	}

	void PresentationTrack::EndFeed()
	{
		if (!std::exchange(feeding, false))
			return;
		std::erase_if(entries, [&](const auto& a_item) { return a_item.second.fed != sets; });
	}

	bool PresentationTrack::Evaluate(std::uint64_t a_key, std::span<float> a_out)
	{
		if (!frame.active)
			return false;
		const auto it = entries.find(a_key);
		if (it == entries.end())
			return false;
		auto& entry = it->second;
		if (entry.samples.Count() < 2 || entry.width != a_out.size())
			return false;
		if (entry.samples.Evaluate(frame.present[static_cast<std::size_t>(entry.clock)], true, scratch))
			return false;
		std::memcpy(a_out.data(), scratch.data(), a_out.size() * sizeof(float));
		return true;
	}
}
