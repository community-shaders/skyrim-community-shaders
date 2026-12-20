#pragma once

// Particle snapshots for Features/Particles. Included by the feature's sources only.

#include "SceneRenderer/Api/FrameValues.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct ID3D11Buffer;

namespace RE
{
	class BSGeometry;
	class NiParticleSystem;
}

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Features::Particles
{
	/**
	 * @brief The particle systems DCLF draws, so DCLF never reads a system's particle data after the update.
	 *
	 * The writer: a thunk after each update slot copies the state DCLF needs into the system's record, a triple buffer. This runs
	 * on whatever thread updates the system. The reader: FrameValues' producer takes the newest snapshot and expands it as
	 * FUN_140e51320 does, into five palette rows per particle that Effect.hlsl pulls by vertex index. Natively the producer holds an
	 * immutable copy of it instead (Hold), and every render's upload expands the copy faced to the camera it draws with (ExpandHeld).
	 * The followed-record table is immutable and republished on change. Writers count themselves in (writersInside), so a replaced
	 * table is freed only after the count is seen at zero. Neither side waits, and no engine reference is held.
	 */
	class ParticleSnapshots
	{
	public:
		/** @brief The store of the particle systems drawn as quads. */
		static ParticleSnapshots& Get();
		/** @brief Start-up: the snapshots\' rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();
		/** @brief The store of the strip particle systems. Their snapshots are the rows their vertex stage pulls (CopyStrips). */
		static ParticleSnapshots& Strips();

		/** @brief Installs the writer's thunks in both systems' vtables after checking them. Render thread, at install. */
		static void Install(Api::InstallContext& a_context);

		// Four corner rows per particle, relative to the model bound's centre with the colour in w, then the subtexture rect.
		static constexpr std::uint32_t kRowsPerParticle = 5;
		// The engine draws at most 0x800 particles a system (FUN_1414f2ad0) with a quad index list of as many quads (FUN_140e4d280).
		static constexpr std::uint32_t kMaxQuads = 0x800;
		static constexpr std::uint32_t kMinQuads = 8;
		// Round capacity up to a quarter octave, not a power of two. With powers of two, large lists held three times their capacity.
		static constexpr std::uint32_t kOctaveSteps = 4;
		static constexpr Api::PaletteRowsContribution::BlockRule kBlockRule{ .rowsPerUnit = kRowsPerParticle, .minUnits = kMinQuads, .maxUnits = kMaxQuads,
			.pow2 = true, .octaveSteps = kOctaveSteps };
		/**
		 * @brief The particle quads' vertex description: only the static texcoord stream at stream 0.
		 * NiParticles' own description puts position and colour on stream 1, which DCLF reserves for face streams.
		 */
		static constexpr std::uint64_t kSlotVertexDesc = 0x0000200000000001ull;
		/**
		 * @brief A strip point's rows. The engine builds two ribbons from a point's four vertices (FUN_140e51f00): the first two, then the last two.
		 * Rows 0 to 3 hold the vertices' positions, with the packed colour, the texture's u, and each ribbon's packed normal in w. Row 4 holds
		 * the texture's v at each ribbon's first and second vertex, then (as uints) the strip's first point in the block and its count.
		 */
		static constexpr std::uint32_t kRowsPerStripPoint = 5;
		// Each point starts a quad in both ribbons, and 16-bit indices name 0x4000 quads.
		static constexpr std::uint32_t kMaxStripPoints = 0x2000;
		static constexpr Api::PaletteRowsContribution::BlockRule kStripBlockRule{ .rowsPerUnit = kRowsPerStripPoint, .minUnits = kMinQuads,
			.maxUnits = kMaxStripPoints, .pow2 = true, .octaveSteps = kOctaveSteps };
		/** @brief The quads a system of a_capacity particles is drawn with. */
		static std::uint32_t QuadsOf(std::uint32_t a_capacity);
		/** @brief The geometry slot key for a_quads quads: an address of DCLF's own, never an engine object's. */
		static const void* QuadSlotKey(std::uint32_t a_quads);

		/** @brief The renderer's quad buffers (FUN_140e4d280). Null before BeginFrame. */
		struct QuadBuffers
		{
			ID3D11Buffer* vertices = nullptr;
			ID3D11Buffer* indices = nullptr;
		};
		QuadBuffers EngineQuads() const;

		/** @brief The main camera a frame's quads face. */
		struct Camera
		{
			float up[3]{}, right[3]{}, forward[3]{}, eye[3]{};
			bool valid = false;
		};
		/** @brief Reads the frame's main camera, and the renderer's quads once. Render thread, at FrameDriver::BeginFrame. */
		void BeginFrame();
		/** @brief BeginFrame's camera. Render thread. */
		Camera FrameCamera() const { return frameCamera; }

		class Record;
		/** @brief a_geometry's record, followed from now on. Producer only. */
		Record* Follow(const void* a_geometry);
		/** @brief What Expand made of a record's newest snapshot. */
		struct Expanded
		{
			float world[12]{};
			float bound[4]{};
			std::uint32_t particles = 0;
			bool snapshot = false;  // false: no snapshot yet (the block is all degenerate quads, the placement the engine's)
		};
		/** @brief Expands a record's newest snapshot faced to a_camera into a_rows, back to front. One thread per record. */
		void Expand(Record& a_record, const Camera& a_camera, std::uint32_t a_quads, float* a_rows, Expanded& a_out);
		/** @brief Copies a strip record's newest snapshot into a_rows, a block of a_points points, and zeroes the rest. One thread per record. */
		void CopyStrips(Record& a_record, std::uint32_t a_points, float* a_rows, Expanded& a_out);
		/**
		 * @brief A record's newest snapshot as an immutable copy for the renders to expand (ExpandHeld), and its placement in a_out
		 * (world, bound and particles; no rows). The record hands out one copy while its snapshot is unchanged. Null, with
		 * a_out.snapshot false, before the record's first snapshot. One thread per record.
		 */
		std::shared_ptr<const void> Hold(Record& a_record, std::uint32_t a_quads, Expanded& a_out);
		/**
		 * @brief Expands a copy Hold made, faced to a_camera, into a_rows (a block of a_quads quads) as Expand does, and returns the quads
		 * it wrote. a_rows' quads from a_liveQuads on are zero already: past the quads it writes, it zeroes only those before
		 * a_liveQuads. No quads without a valid camera. Any thread: the copy is only read.
		 */
		std::uint32_t ExpandHeld(const void* a_held, const Camera& a_camera, std::uint32_t a_quads, std::uint32_t a_liveQuads, float* a_rows);
		/**
		 * @brief Expands a system's state read now, faced to a_camera, into a_rows as Expand does. For a menu scene, whose draws are
		 * made right after its update half. Main thread.
		 */
		static void ExpandNow(const RE::NiParticleSystem& a_system, const Camera& a_camera, std::uint32_t a_quads, float* a_rows, Expanded& a_out);
		/** @brief The renderer's particle quad index list (FUN_140e4d280), read now. Null before the renderer made it. */
		static ID3D11Buffer* QuadIndexBuffer();
		/** @brief Prunes records, publishes a changed table and frees what no writer can hold. Producer, after its items. */
		void EndRun();

		/** @brief A record whose snapshot has not changed for this many runs counts as frozen. */
		static constexpr std::uint32_t kFrozenRuns = 30;

		/** @brief The counters since the last Take. */
		struct Counters
		{
			std::uint64_t captures = 0, contended = 0, aligned = 0, expansions = 0, expandedParticles = 0, withoutSnapshot = 0;
			std::uint64_t published = 0, pruned = 0, unchanged = 0, frozen = 0;
			std::uint64_t holds = 0, copies = 0;  // Hold's calls, and the copies they made
			std::uint32_t followed = 0;
		};
		Counters Take();

		~ParticleSnapshots();

	private:
		ParticleSnapshots();
		struct Table;
		template <std::size_t kSlot, bool kStrips>
		struct UpdateHook;

		/** @brief Captures a_system after the engine updated it. Any thread. */
		void Capture(const RE::NiParticleSystem& a_system);
		const Table* PinTable() const;

		std::atomic<const Table*> current{ nullptr };
		mutable std::atomic<std::uint32_t> writersInside{ 0 };
		std::atomic<ID3D11Buffer*> quadVertices{ nullptr }, quadIndices{ nullptr };
		Camera frameCamera;  // render thread

		std::unordered_map<const void*, std::unique_ptr<Record>> records;
		std::vector<std::unique_ptr<const Table>> tables;  // the published one last; the older ones until no writer can hold them
		std::vector<std::unique_ptr<Record>> retired;
		bool dirty = false;
		std::atomic<std::uint32_t> runs{ 0 };

		std::atomic<std::uint64_t> captures{ 0 }, contended{ 0 }, aligned{ 0 }, expansions{ 0 }, expandedParticles{ 0 }, withoutSnapshot{ 0 };
		std::atomic<std::uint64_t> published{ 0 }, pruned{ 0 }, unchanged{ 0 }, frozen{ 0 };
		std::atomic<std::uint64_t> holds{ 0 }, copies{ 0 };
		std::atomic<std::uint32_t> waiting{ 0 };  // retired records and replaced tables at the last run's end (the holder table's)
		std::atomic<std::uint32_t> followed{ 0 };  // records.size() at the last run's end (the report's)
	};
}
