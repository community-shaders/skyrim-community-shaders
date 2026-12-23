#pragma once

// What the presentation blend keeps per moving thing: up to three timed samples, by reference, and dense lists of them. Chain owned.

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
	/**
	 * @brief A growing array of plain values on 64-byte lines. New elements are not cleared: whoever grows it writes them. It keeps its
	 * storage, so a recycled one takes no fresh pages.
	 */
	template <class T>
	class PlainBuffer
	{
		static_assert(std::is_trivially_copyable_v<T>);

	public:
		/** @brief Adds a_count elements and returns the first one's index. */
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
		/** @brief Empty again. Lets go of storage that is much larger than what the last use took. */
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

	/** @brief What a track draws: its newest sample as it is, or its first pair at a factor. */
	struct Drawn
	{
		bool pair = false;
		float alpha = 1.0f;
	};

	/**
	 * @brief Up to three timed samples, oldest first. A sample is a reference to values that never change, so taking one, or dropping the
	 * older ones, moves no values. S has Take() and Drop(), which count its uses.
	 */
	template <class S>
	struct Track
	{
		std::array<S, 3> sample{};
		std::array<double, 3> time{};
		std::uint8_t count = 0;
		std::uint8_t clock = 0;          // the row clock's bits (FrameValues::Impl::RowClock)
		bool drewNewest = false;         // the last render drew the newest sample as it is
		std::array<Camera, 3> camera{};  // first person: each sample's anchor. Not set otherwise

		const S& Newest() const { return sample[count - 1]; }

		/** @brief Drops the a_count oldest samples. */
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

		/** @brief Adds a_sample, whose use is already counted, after the others. */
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

		/** @brief Puts a_sample, whose use is already counted, in the newest one's place: values beside the blended ones changed. */
		void ReplaceNewest(S a_sample)
		{
			sample[count - 1].Drop();
			sample[count - 1] = std::move(a_sample);
			drewNewest = false;
		}

		/** @brief What Push did. */
		enum class Pushed : std::uint8_t
		{
			Added,
			Broke,     // a_jumps: the track starts again from the sample
			Replaced,  // the same source time again (a later pass republished it): the newer value took its place
		};
		/**
		 * @brief The track's next sample, at a_time on its clock.
		 * @param a_before the clock's sample time before a_time. A value held since an older sample holds until then, then moves to the new one.
		 * @param a_camera the sample's anchor for a first-person member, else null.
		 * @param a_jumps (last, next): whether the step between them is too large to blend.
		 */
		template <class Jumps>
		Pushed Push(S a_sample, double a_time, double a_before, const Camera* a_camera, Jumps&& a_jumps)
		{
			drewNewest = false;
			if (count && a_time <= time[count - 1]) {
				sample[count - 1].Drop();
				sample[count - 1] = std::move(a_sample);
				if (a_camera)
					camera[count - 1] = *a_camera;
				return Pushed::Replaced;
			}
			auto pushed = Pushed::Added;
			if (count && a_jumps(sample[count - 1], a_sample)) {
				Clear();
				pushed = Pushed::Broke;
			}
			if (count && a_before > time[count - 1] && a_before < a_time) {
				S held = sample[count - 1];
				held.Take();
				const Camera at = a_camera ? camera[count - 1] : Camera{};
				Add(std::move(held), a_before, a_camera ? &at : nullptr);
			}
			Add(std::move(a_sample), a_time, a_camera);
			return pushed;
		}

		/**
		 * @brief What a render at a_present draws. Samples older than the pair go: the pair is the one whose start is at or before a_present
		 * (Snapshot/Presented.h). Without a_active, or with one sample, it is the newest.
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

		/** @brief Notes what was drawn. True when the newest sample was drawn twice running: it is still, and so is its previous value. */
		bool NoteDrawn(bool a_newest) { return std::exchange(drewNewest, a_newest) && a_newest; }
	};

	/** @brief Tracks side by side, found by a number each names: its slot, or any of the palette rows its block covers. */
	template <class T>
	class TrackList
	{
	public:
		std::vector<T>& All() { return tracks; }
		std::size_t Size() const { return tracks.size(); }
		bool Empty() const { return tracks.empty(); }

		T* Find(std::uint32_t a_key) { return a_key < at.size() && at[a_key] ? &tracks[at[a_key] - 1] : nullptr; }
		const T* Find(std::uint32_t a_key) const { return a_key < at.size() && at[a_key] ? &tracks[at[a_key] - 1] : nullptr; }

		/** @brief A new track of the numbers [a_first, a_first + a_count), which no track may name yet. */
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
		/** @brief Ends a track. The last one takes its place in All(). */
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
		/** @brief Ends every track that names one of [a_first, a_first + a_count). */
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
