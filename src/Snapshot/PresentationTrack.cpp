// Keyed values blended to presentation time on the render side. See PresentationTrack.h.

#include "Snapshot/PresentationTrack.h"

#include <algorithm>
#include <cstring>

namespace Snapshot
{
	namespace
	{
		// The rows' break: a point that moved further than this between two samples draws the newest (FrameValues' Discontinuous).
		constexpr float kJump = 1024.0f;
	}

	void PresentationTrack::Drop(Entry& a_entry, std::size_t a_first)
	{
		const std::size_t keep = a_entry.count - a_first;
		std::memmove(a_entry.Sample(0), a_entry.Sample(a_first), keep * a_entry.width * sizeof(float));
		for (std::size_t k = 0; k < keep; ++k)
			a_entry.time[k] = a_entry.time[k + a_first];
		a_entry.count = static_cast<std::uint8_t>(keep);
	}

	void PresentationTrack::BeginRender(const PresentationClock::Frame& a_frame)
	{
		frame = a_frame;
		// Motion Interpolation off: nothing is held, so turning it on starts from fresh samples.
		if (!a_frame.enabled) {
			Clear();
			epoch = a_frame.epoch;
			return;
		}
		if (std::exchange(epoch, a_frame.epoch) == a_frame.epoch)
			return;
		// A reset: every key draws its newest sample from here.
		for (auto& [key, entry] : entries)
			if (entry.count > 1)
				Drop(entry, entry.count - 1);
	}

	bool PresentationTrack::BeginFeed(std::uint64_t a_id)
	{
		if (!frame.enabled || a_id == lastSet)
			return false;
		lastSet = a_id;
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
			entry.count = 0;
			entry.values.assign(std::size_t(width) * 3, 0.0f);
		}
		const std::size_t bytes = std::size_t(width) * sizeof(float);
		if (entry.count) {
			const double newest = entry.time[entry.count - 1];
			if (a_time == newest) {
				// The same source time again (a later capture republished it): the newer value replaces it.
				std::memcpy(entry.Sample(entry.count - 1), a_value.data(), bytes);
				return;
			}
			bool jump = a_time < newest;
			const float* last = entry.Sample(entry.count - 1);
			for (std::uint32_t p = 0; !jump && p + 3 <= width; p += (std::max)(a_stride, 3u)) {
				const float dx = a_value[p] - last[p], dy = a_value[p + 1] - last[p + 1], dz = a_value[p + 2] - last[p + 2];
				jump = dx * dx + dy * dy + dz * dz > kJump * kJump;
			}
			if (jump)
				entry.count = 0;
		}
		if (entry.count == 3)
			Drop(entry, 1);
		std::memcpy(entry.Sample(entry.count), a_value.data(), bytes);
		entry.time[entry.count] = a_time;
		++entry.count;
	}

	void PresentationTrack::EndFeed()
	{
		if (!std::exchange(feeding, false))
			return;
		for (auto it = entries.begin(); it != entries.end();)
			if (it->second.fed != sets)
				it = entries.erase(it);
			else
				++it;
	}

	bool PresentationTrack::Evaluate(std::uint64_t a_key, std::span<float> a_out)
	{
		if (!frame.active)
			return false;
		const auto it = entries.find(a_key);
		if (it == entries.end())
			return false;
		auto& entry = it->second;
		if (entry.count < 2 || entry.width != a_out.size())
			return false;
		// The pair whose start is at or before the presentation time. Older samples go.
		const double present = frame.present[static_cast<std::size_t>(entry.clock)];
		std::size_t i = 0;
		while (i + 2 < entry.count && entry.time[i + 1] <= present)
			++i;
		if (i)
			Drop(entry, i);
		const float alpha = frame.Alpha(entry.clock, entry.time[0], entry.time[1]);
		if (alpha >= 1.0f && entry.count == 2)
			return false;
		const float* a = entry.Sample(0);
		const float* b = entry.Sample(1);
		for (std::size_t k = 0; k < a_out.size(); ++k)
			a_out[k] = a[k] + (b[k] - a[k]) * alpha;
		++blended;
		return true;
	}

	void PresentationTrack::Clear()
	{
		entries.clear();
		feeding = false;
	}
}
