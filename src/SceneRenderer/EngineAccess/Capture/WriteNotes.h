#pragma once

// The write hooks' notes on watched objects: which hook wrote which fields of which object, and when. No engine types: the CPU tests
// compile it. A diagnostic, with a lock on the hooks' path.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace SceneRenderer
{
	/** @brief What of an object a note's fields are bits of. */
	enum class NoteKind : std::uint8_t
	{
		Node,
		Geometry,
		Property,
		Alpha,
		Material,
		Texture,
		Bound,
		Shading,
	};

	/** @brief The hook a note came from: an SWF event, or with none the address that noted it. */
	struct NoteWriter
	{
		std::uint32_t event = 0;
		const void* caller = nullptr;
		bool operator==(const NoteWriter&) const = default;
	};

	class WriteNotes
	{
	public:
		struct Note
		{
			NoteWriter writer;
			NoteKind kind = NoteKind::Node;
			std::uint32_t fields = 0;
			std::uint64_t number = 0;  // of the newest such write
		};

		/** @brief Any thread. The number to take before Watch: every note of a write that lands after it has a higher one. */
		std::uint64_t Now() const noexcept { return number.load(std::memory_order_acquire); }

		/** @brief Any thread. Notes on a_key are kept until as many Unwatch calls. */
		void Watch(const void* a_key)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			++shard.keys[a_key].watchers;
		}

		void Unwatch(const void* a_key)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.keys.find(a_key); it != shard.keys.end() && !--it->second.watchers)
				shard.keys.erase(it);
		}

		/** @brief Any thread, after the write. a_writer is asked only for a watched key. Returns whether the key is watched. */
		template <class Writer>
		bool Add(const void* a_key, NoteKind a_kind, std::uint32_t a_fields, Writer&& a_writer)
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.keys.find(a_key);
			if (it == shard.keys.end())
				return false;
			const NoteWriter writer = a_writer();
			const auto at = number.fetch_add(1, std::memory_order_acq_rel) + 1;
			for (auto& note : it->second.notes)
				if (note.kind == a_kind && note.fields == a_fields && note.writer == writer) {
					note.number = at;
					return true;
				}
			it->second.notes.push_back({ writer, a_kind, a_fields, at });
			return true;
		}

		/**
		 * @brief The bits of a_fields that some write of a_kind on a_key numbered above a_since covers. The notes that cover any of them are
		 * added to a_by.
		 */
		std::uint32_t Covered(const void* a_key, NoteKind a_kind, std::uint32_t a_fields, std::uint64_t a_since, std::vector<Note>* a_by = nullptr) const
		{
			auto& shard = ShardOf(a_key);
			const std::scoped_lock lock(shard.lock);
			const auto it = shard.keys.find(a_key);
			if (it == shard.keys.end())
				return 0;
			std::uint32_t covered = 0;
			for (const auto& note : it->second.notes)
				if (note.kind == a_kind && note.number > a_since && (note.fields & a_fields)) {
					covered |= note.fields & a_fields;
					if (a_by)
						a_by->push_back(note);
				}
			return covered;
		}

		std::size_t Watched() const
		{
			std::size_t count = 0;
			for (auto& shard : shards) {
				const std::scoped_lock lock(shard.lock);
				count += shard.keys.size();
			}
			return count;
		}

	private:
		struct Entry
		{
			std::uint32_t watchers = 0;
			std::vector<Note> notes;
		};
		struct Shard
		{
			std::mutex lock;
			std::unordered_map<const void*, Entry> keys;
		};
		Shard& ShardOf(const void* a_key) const { return shards[(reinterpret_cast<std::uintptr_t>(a_key) * 0x9E3779B97F4A7C15ull) >> 58]; }

		mutable std::array<Shard, 64> shards;
		std::atomic<std::uint64_t> number{ 0 };
	};
}
