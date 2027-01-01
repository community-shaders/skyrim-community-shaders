#pragma once

// What the presentation blend keeps per moving thing. Chain owned.

#include "SceneRenderer/Gpu/Blend/Kernels.h"
#include "Snapshot/Presented.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace SceneRenderer::Blend
{
	/** @brief A growing array on 64-byte lines, whose new elements are not cleared. A recycled one keeps its storage. */
	template <class T>
	class PlainBuffer
	{
		static_assert(std::is_trivially_copyable_v<T>);

	public:
		/** @brief Returns the first new element's index. */
		std::size_t Grow(std::size_t a_count)
		{
			const std::size_t first = count;
			if (count + a_count > capacity) {
				const std::size_t next = (std::max)(count + a_count, capacity + capacity / 2);
				Storage grown(static_cast<T*>(::operator new(next * sizeof(T), kAlign)));
				if (count)
					std::memcpy(static_cast<void*>(grown.get()), data.get(), count * sizeof(T));
				data = std::move(grown);
				capacity = next;
			}
			count += a_count;
			return first;
		}
		/** @brief Lets go of storage much larger than the last use took. */
		void Clear()
		{
			constexpr std::size_t kKeepBytes = std::size_t(4) << 20;
			if (capacity * sizeof(T) > kKeepBytes && capacity > 4 * count) {
				data.reset();
				capacity = 0;
			}
			count = 0;
		}
		std::size_t Size() const { return count; }
		T* Data() { return data.get(); }
		const T* Data() const { return data.get(); }
		T& operator[](std::size_t a_index) { return data.get()[a_index]; }
		const T& operator[](std::size_t a_index) const { return data.get()[a_index]; }

	private:
		static constexpr std::align_val_t kAlign{ 64 };
		struct Free
		{
			void operator()(T* a_data) const { ::operator delete(a_data, kAlign); }
		};
		using Storage = std::unique_ptr<T, Free>;
		Storage data;
		std::size_t count = 0, capacity = 0;
	};

	/** @brief The newest sample as it is, or the first pair at a factor. */
	struct Drawn
	{
		bool pair = false;
		float alpha = 1.0f;
	};

	/**
	 * @brief Up to three timed samples, oldest first, each a reference to values that never change. S has Take() and Drop(), which count uses.
	 */
	template <class S>
	struct Track
	{
		std::array<S, 3> sample{};
		std::array<double, 3> time{};
		std::uint8_t count = 0;
		std::uint8_t clock = 0;  // FrameValues::Impl::RowClock
		bool drewNewest = false;
		std::array<Camera, 3> camera{};  // first person only: each sample's anchor

		const S& Newest() const { return sample[count - 1]; }

		void DropOldest(std::size_t a_count, bool a_cameras)
		{
			for (std::size_t i = 0; i < a_count; ++i)
				sample[i].Drop();
			for (std::size_t i = a_count; i < count; ++i) {
				sample[i - a_count] = std::move(sample[i]);
				time[i - a_count] = time[i];
				if (a_cameras)
					camera[i - a_count] = camera[i];
			}
			count = static_cast<std::uint8_t>(count - a_count);
		}
		void Clear() { DropOldest(count, false); }

		/** @brief a_sample's use is already counted. */
		void Add(S a_sample, double a_time, const Camera* a_camera)
		{
			if (count == sample.size())
				DropOldest(1, a_camera != nullptr);
			sample[count] = std::move(a_sample);
			time[count] = a_time;
			if (a_camera)
				camera[count] = *a_camera;
			++count;
		}

		/** @brief The same, in the newest one's place: values beside the blended ones changed. */
		void ReplaceNewest(S a_sample)
		{
			sample[count - 1].Drop();
			sample[count - 1] = std::move(a_sample);
			drewNewest = false;
		}

		enum class Pushed : std::uint8_t
		{
			Added,
			Broke,     // a_jumps: the track starts again
			Replaced,  // the same source time again: the newer value took its place
		};
		/**
		 * @brief The track's next sample.
		 * @param a_before the clock's sample time before a_time. A value held since an older sample holds until then, then moves to the new one.
		 * @param a_camera a first-person member's anchor, else null.
		 * @param a_jumps (last, next): whether the step is too large to blend. last is the sample at count - 1 then.
		 */
		template <class Jumps>
		Pushed Push(S a_sample, double a_time, double a_before, const Camera* a_camera, Jumps&& a_jumps)
		{
			drewNewest = false;
			auto pushed = Pushed::Added;
			if (count && a_time <= time[count - 1]) {
				// Compared with the sample before the one it replaces: a teleport can arrive this way too.
				a_time = time[count - 1];
				sample[--count].Drop();
				pushed = Pushed::Replaced;
			}
			if (count && a_jumps(sample[count - 1], a_sample)) {
				Clear();
				pushed = Pushed::Broke;
			}
			if (pushed == Pushed::Added && count && a_before > time[count - 1] && a_before < a_time) {
				S held = sample[count - 1];
				held.Take();
				const Camera at = a_camera ? camera[count - 1] : Camera{};
				Add(std::move(held), a_before, a_camera ? &at : nullptr);
			}
			Add(std::move(a_sample), a_time, a_camera);
			return pushed;
		}

		/**
		 * @brief The pair whose start is at or before a_present (Snapshot/Presented.h). Older samples go. The newest without a_active or a pair.
		 */
		Drawn At(double a_present, bool a_active, bool a_cameras)
		{
			if (count < 2 || !a_active)
				return {};
			if (const std::size_t first = Snapshot::PairStart(time.data(), count, a_present))
				DropOldest(first, a_cameras);
			const float alpha = Snapshot::PairAlpha(a_present, time[0], time[1]);
			if (alpha >= 1.0f && count == 2)
				return {};
			return { true, alpha };
		}

		/** @brief True when the newest sample was drawn twice running: it is still, and so is its previous value. */
		bool NoteDrawn(bool a_newest) { return std::exchange(drewNewest, a_newest) && a_newest; }
	};

	/** @brief Dense tracks, found by the numbers they name: a slot, or the palette rows of a block. */
	template <class T>
	class TrackList
	{
	public:
		std::vector<T>& All() { return tracks; }
		std::size_t Size() const { return tracks.size(); }
		bool Empty() const { return tracks.empty(); }

		T* Find(std::uint32_t a_key) { return a_key < at.size() && at[a_key] ? &tracks[at[a_key] - 1] : nullptr; }
		const T* Find(std::uint32_t a_key) const { return a_key < at.size() && at[a_key] ? &tracks[at[a_key] - 1] : nullptr; }

		/** @brief No track may name one of the numbers yet. */
		T& Make(std::uint32_t a_first, std::uint32_t a_count)
		{
			if (at.size() < std::size_t(a_first) + a_count)
				at.resize(std::size_t(a_first) + a_count, 0);
			auto& track = tracks.emplace_back();
			track.first = a_first;
			track.numbers = a_count;
			Name(track, static_cast<std::uint32_t>(tracks.size()));
			return track;
		}
		/** @brief The last track takes its place in All(). */
		void Remove(T& a_track)
		{
			a_track.Clear();
			Name(a_track, 0);
			if (&a_track != &tracks.back()) {
				a_track = std::move(tracks.back());
				Name(a_track, static_cast<std::uint32_t>(&a_track - tracks.data()) + 1);
			}
			tracks.pop_back();
		}
		void RemoveRange(std::uint32_t a_first, std::uint32_t a_count)
		{
			if (tracks.empty())
				return;
			const std::size_t end = (std::min)(at.size(), std::size_t(a_first) + a_count);
			for (std::size_t i = a_first; i < end; ++i)
				if (at[i])
					Remove(tracks[at[i] - 1]);
		}

	private:
		void Name(const T& a_track, std::uint32_t a_place)
		{
			for (std::uint32_t i = 0; i < a_track.numbers; ++i)
				at[a_track.first + i] = a_place;
		}
		std::vector<T> tracks;
		std::vector<std::uint32_t> at;  // by number: the track's place + 1, or 0
	};
}
