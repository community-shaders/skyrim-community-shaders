#pragma once

#include "Features/DrawcallLimitFix/Features/Particles/KeyedSnapshots.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace RE
{
	class BSGeometry;
}

namespace DCLF::Features::ParticleShader
{
	/** @brief As the quad writer (AE 107051) lays a vertex out, four per quad. */
	inline constexpr std::uint32_t kVertexBytes = 0x30;
	inline constexpr std::uint32_t kQuadBytes = 4 * kVertexBytes;
	/** @brief The property bytes the draw's constants read: alpha to the emitter. */
	inline constexpr std::size_t kPropertyStart = 0x30, kPropertyEnd = 0x190;

	/** @brief By the dynamic data's allocation, not the vertex count. */
	std::uint32_t AllocatedQuads(const RE::BSGeometry& a_geometry);

	/**
	 * @brief The particle shader geometries' quads, so DCLF never reads them after the engine wrote them.
	 *
	 * A thunk after BSParticleShaderGeometry's UpdateDownwardPass (slot 0x2C, AE 107058), which writes the quads, copies them and the
	 * property's values into the geometry's record, on the job thread that updates the particle shader root (AE 17341). The palette rows
	 * producer takes the newest snapshot that fits the geometry's block. The engine may grow the allocation in that slot (AE 70953) and never
	 * shrinks it: for a snapshot bigger than the block the writer pushes a re-capture, and the old one draws until the bigger block is published.
	 */
	namespace Snapshots
	{
		/** @brief Main thread, at install. */
		void Install();

		struct Slot
		{
			std::vector<std::byte> vertices;  // quads * kQuadBytes
			std::uint32_t quads = 0;
			std::array<std::byte, kPropertyEnd - kPropertyStart> property{};
			float world[12]{};  // row-major 3x4: rotation times scale, translation in w
			float bound[4]{};
			float scale = 1.0f;
		};
		struct WriterState
		{
			// The reader tells the writer the block's quads. The other is the allocation the writer last asked a bigger block for.
			std::atomic<std::uint32_t> blockQuads{ 0 };
			std::uint32_t askedQuads = 0;
			// What the material record was derived from, as the writer last saw it.
			const void* property = nullptr;
			std::uint32_t technique = 0;
			std::array<const void*, 2> textures{};
			const void* alpha = nullptr;
			std::uint16_t alphaFlags = 0;
		};
		using Table = KeyedSnapshots<Slot, WriterState>;  // a copy's note is its quads
		extern Table table;

		/** @brief The newest snapshot that fits a_blockQuads quads, or null. Tells the writer the block's size. Producer, one thread per record. */
		const Slot* Take(Table::Record& a_record, std::uint32_t a_blockQuads);
		/**
		 * @brief Core is about to capture a_geometry's property. One the engine has not finished yet is remembered, and the writer pushes the
		 * geometry again once it is. Any thread.
		 */
		void NoteCaptured(const RE::BSGeometry& a_geometry);
	}
}
