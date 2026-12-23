#pragma once

// Particle shader snapshots for Features/ParticleShader. Included by the feature's sources only.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class BSGeometry;
}

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Features::ParticleShader
{
	/** @brief A particle shader vertex as the quad writer (AE 107051) lays it out: 0x30 bytes, four per quad. */
	inline constexpr std::uint32_t kVertexBytes = 0x30;
	inline constexpr std::uint32_t kQuadBytes = 4 * kVertexBytes;
	/** @brief The property bytes the draw's constants read: +0x30 (alpha) to +0x190 (the emitter). */
	inline constexpr std::size_t kPropertyStart = 0x30, kPropertyEnd = 0x190;

	/** @brief The quads a geometry's dynamic data holds now (its allocation, not its vertex count). */
	std::uint32_t AllocatedQuads(const RE::BSGeometry& a_geometry);

	/**
	 * @brief The particle shader geometries DCLF draws, so DCLF never reads their quads after the engine wrote them.
	 *
	 * The writer: a thunk after BSParticleShaderGeometry's UpdateDownwardPass (vtable slot 0x2C, AE 107058), which writes the
	 * quads, copies them and the property's values into the geometry's record, a triple buffer. It runs on the job thread that
	 * updates the particle shader root (AE 17341). The reader: the palette rows producer takes the newest snapshot that fits the
	 * geometry's block. The engine grows the allocation in that same slot (AE 70953) and never shrinks it. A snapshot bigger than
	 * the block is not taken: the writer pushes a re-capture, and the old snapshot draws until the bigger block is published.
	 * The followed-record table is immutable and republished on change, as ParticleSnapshots' is.
	 */
	class Snapshots
	{
	public:
		static Snapshots& Get();
		/** @brief Start-up: the snapshots\' rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief Installs the writer's thunk after checking the slot. Main thread, at install. */
		void Install(Api::InstallContext& a_context);
		bool Installed() const { return installed; }

		/** @brief A geometry's state as the writer took it. */
		struct Slot
		{
			std::vector<std::byte> vertices;  // quads * kQuadBytes
			std::uint32_t quads = 0;
			std::array<std::byte, kPropertyEnd - kPropertyStart> property{};
			float world[12]{};  // row-major 3x4: rotation times scale, translation in w
			float bound[4]{};
			float scale = 1.0f;
			std::uint64_t sequence = 0;  // 0: never written
		};

		class Record;
		/** @brief a_geometry's record, followed from now on. Producer only. */
		Record* Follow(const void* a_geometry);
		/**
		 * @brief The record's newest snapshot that fits a block of a_blockQuads quads, or null before one was written. Tells the
		 * writer the block's size. Producer, one thread per record.
		 */
		const Slot* Take(Record& a_record, std::uint32_t a_blockQuads);
		/** @brief Core captured a_geometry's record. Without a property in it, the writer has one to push again. Any thread. */
		void NoteCaptured(const RE::BSGeometry& a_geometry);
		/** @brief Prunes records, publishes a changed table and frees what no writer can hold. Producer, after its items. */
		void EndRun();

		struct Counters
		{
			std::uint64_t thunks = 0, captures = 0, contended = 0, grown = 0, unfit = 0, withoutSnapshot = 0, taken = 0, recaptured = 0;
			std::uint64_t published = 0, pruned = 0, leafRecaptured = 0;
			std::uint32_t followed = 0, peakQuads = 0;
		};
		Counters TakeCounters();

		~Snapshots();

	private:
		Snapshots();
		struct Table;
		struct UpdateHook;

		/** @brief Captures a_geometry after the engine wrote its quads. Any thread. */
		void Capture(const RE::BSGeometry& a_geometry);
		/** @brief Pushes a property recapture when its technique or textures changed. The record's writer only. */
		void NoteProperty(const RE::BSGeometry& a_geometry, Record& a_record);
		/** @brief Pushes a leaf recapture when a geometry no record follows has a property it has not pushed. Any thread. */
		void NoteUnfollowed(const RE::BSGeometry& a_geometry);
		const Table* PinTable() const;

		bool installed = false;
		std::atomic<const Table*> current{ nullptr };
		mutable std::atomic<std::uint32_t> writersInside{ 0 };

		std::unordered_map<const void*, std::unique_ptr<Record>> records;
		std::vector<std::unique_ptr<const Table>> tables;  // the published one last; the older ones until no writer can hold them
		std::vector<std::unique_ptr<Record>> retired;
		bool dirty = false;
		std::uint32_t runs = 0;
		std::atomic<std::uint32_t> runClock{ 0 };  // runs, for the writers

		/**
		 * @brief A geometry no record follows: the property its last leaf recapture pushed, and the run the writer last saw it in.
		 * Ends when Core captures the geometry without a property, as it does a new one at a reused address.
		 */
		struct Unfollowed
		{
			const void* property = nullptr;
			std::uint32_t run = 0;
		};
		std::mutex unfollowedLock;
		std::unordered_map<const void*, Unfollowed> unfollowed;

		std::atomic<std::uint64_t> thunks{ 0 }, captures{ 0 }, contended{ 0 }, grown{ 0 }, unfit{ 0 }, withoutSnapshot{ 0 }, taken{ 0 }, recaptured{ 0 };
		std::atomic<std::uint64_t> published{ 0 }, pruned{ 0 }, leafRecaptured{ 0 };
		std::atomic<std::uint32_t> waiting{ 0 };  // retired records and replaced tables at the last run's end (the holder table's)
		std::atomic<std::uint32_t> followed{ 0 }, peakQuads{ 0 };
	};
}
