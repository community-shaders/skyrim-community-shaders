#pragma once

// A read of the live scene outside the write hooks and the captures: every update the main thread reads the hidden bits of a few objects
// of the live scene graph, round and round.
//
// SceneWriterFramework reports most stores to the hidden bit. A plugin that uses CommonLib's SetAppCulled has the store compiled into its own
// code, where nothing sees it, and an object it shows would stay away until its next capture. The scene lane compares what was read with the
// mirror, and a bit that differs becomes a hidden event. It repairs, up to a round late, so nothing may rely on when it comes.
//
// Don't add another such poll: a value whose writer can be hooked needs the hook. This one is safe because it runs where none of the engine's
// jobs does, keeps no address between updates, reads a limited number of slots, and reads a bit that can't be half written.

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace SceneRenderer::HiddenSweep
{
	/**
	 * @brief Child slots read an update. The actors' shares go to the world's when they are not used up. After a batch with many wrong bits
	 * (ManyDiffer) the next updates read kManySlots, so a mod that hides or shows the whole world is followed within a fraction of a second.
	 */
	inline constexpr std::uint32_t kSlots = 256;
	inline constexpr std::uint32_t kManySlots = 4096;
	inline constexpr std::uint32_t kPlayerSlots = 64;
	inline constexpr std::uint32_t kActorSlots = 64;

	/** @brief The address is a key. */
	struct Sample
	{
		std::uintptr_t packed = 0;

		Sample() = default;
		Sample(const void* a_object, bool a_hidden) :
			packed(reinterpret_cast<std::uintptr_t>(a_object) | (a_hidden ? 1u : 0u)) {}
		const void* Key() const { return reinterpret_cast<const void*>(packed & ~std::uintptr_t{ 1 }); }
		bool Hidden() const { return (packed & 1u) != 0; }
	};

	/** @brief One update's reads. A fixed number of them goes back and forth between the main thread and the scene lane. */
	struct Batch
	{
		Batch* next = nullptr;
		std::uint64_t sequence = 0;  // SceneCapture::NextSequence before the first read: any store numbered below it is in them
		std::uint32_t count = 0;
		std::array<Sample, kManySlots> samples;

		std::span<const Sample> Samples() const { return { samples.data(), count }; }
	};

	/** @brief Main thread, at load. */
	void Install();

	// The scene lane's.

	/** @brief The oldest batch numbered below a_floor, or null. Every event numbered before it was taken by now. Give it back with Return. */
	Batch* Take(std::uint64_t a_floor);
	void Return(Batch* a_batch);

	/** @brief An object that was just updated, on the updating thread. Its bit is compared with the next batches, ahead of its turn in the round. */
	void Ask(const RE::NiAVObject& a_object);
	struct Asked
	{
		Asked* next = nullptr;
		std::uint64_t sequence = 0;  // as a batch's
		Sample sample;
	};
	/** @brief The scene lane's: appends the asked ones numbered below a_floor, in order. */
	void TakeAsked(std::uint64_t a_floor, std::vector<std::unique_ptr<Asked>>& a_out);

	/** @brief a_name and a_form say what it is on, for the log. */
	struct Mismatch
	{
		const void* key = nullptr;
		bool hidden = false;
		std::string_view name;
		std::uint32_t form = 0;  // of the nearest reference above it, 0 for none
	};
	void NoteMismatch(const Mismatch& a_mismatch);
	/** @brief Once for each batch: how many of its a_count bits differed. It sets how much the next updates read. */
	void NoteShare(std::uint32_t a_differ, std::uint32_t a_count);
}
