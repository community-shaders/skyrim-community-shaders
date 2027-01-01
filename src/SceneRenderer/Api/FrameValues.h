#pragma once

// Frame row sets: rows a feature samples every frame and sends to a scene-set buffer the GPU reads by descriptor.
// Palette rows: FrameValues items whose palette block a feature fills every frame, beside the skins' bone palettes.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "SceneRenderer/Api/RegistrationId.h"

namespace SceneRenderer::Api
{
	class FrameRowSetFrameStart;
	class FrameRowSetKick;
	class FrameRowSetProducer;
	class FrameRowSetRequirements;

	using FrameRowSetId = RegistrationId<struct FrameRowSetTag>;

	struct FrameValueInput
	{
		// Released on DCLF's pool, so it must hold no engine reference. Kick runs every frame, so pass a pointer you already hold.
		std::shared_ptr<const void> input;
	};

	/** @brief The bytes a copy of the frame values' scatter writes at once (FrameValuesScatterCS.hlsl). */
	inline constexpr std::uint32_t kFrameRowAlignment = 16;

	/**
	 * @brief A frame row set. The feature journals its rows, and each frame only the missing runs are sent, into one buffer that the frame
	 * values' scatter writes in place.
	 *
	 * - stride: a multiple of kFrameRowAlignment. The scatter copies whole blocks of that size, so a shorter row's copy would write over
	 *   the start of the next row.
	 * - require: snapshot builder, per revision. The rows the buffer must hold for the revision's tables. It may read only the tables and
	 *   the posted rows, because a revision whose inputs did not change is kept without calling it.
	 * - postRows: render thread, each frame. A row count that the tables do not hold. A change makes a new revision.
	 *   It never falls for a row set whose rows a shading field names (NamedRows).
	 * - frameStart: the game half, once per ticket. Reads frame-start engine state and drains the frame's requests. For a perRender row set
	 *   the ticket's sampling job may already run beside it.
	 * - kick: the game half with the ticket's sampling job, or for perRender the render thread with each upload job.
	 * - sample: in that job, on DCLF's pool. Jobs run one at a time in kick order, so state only they touch needs no lock. It runs beside
	 *   the game's jobs and reads no engine memory: kick hands it copies.
	 * - send: in each render's upload job. Hands the rows to FrameRowSetProducer::Send.
	 * - textureRegister: every DCLF draw reads the rows there, as a frame binding does. ~0u is none.
	 * A throw from sample or send fails the frame's values, and the frame draws what its versions already held.
	 */
	struct FrameRowSet
	{
		std::string_view name;     // the buffer is cs.dclf.frame-values.<name>
		std::uint32_t stride = 0;  // bytes per row
		// Sampled with each render's upload, from render-side state.
		bool perRender = false;
		// Its sample publishes the frame's CullFrame, which starts the culls, so it runs before the other perRender samples.
		bool startsCulls = false;
		// A pass writes every row each frame (FrameValues::DeclareRowSetWrite), so there is no sample, send or scatter.
		bool gpuWritten = false;
		void (*frameStart)(const FrameRowSetFrameStart& a_start) = nullptr;
		FrameValueInput (*kick)(const FrameRowSetKick& a_kick) = nullptr;
		void (*sample)(FrameRowSetProducer& a_producer) = nullptr;
		void (*send)(FrameRowSetProducer& a_producer) = nullptr;
		std::uint64_t (*require)(const FrameRowSetRequirements& a_requirements) = nullptr;
		std::uint32_t (*postRows)() = nullptr;
		std::uint32_t textureRegister = ~0u;
	};

	struct PaletteGeometrySource;
	class PaletteRowsKick;
	class PaletteRowsRun;
	class PaletteRowsChunk;
	class PaletteRowsExpand;

	/**
	 * @brief A class of FrameValues items, by what the palette block holds: a skinless particle system's quads, the points of the strips
	 * its particles trail (BSStripParticleSystem), or a shader effect's particle header and vertices.
	 */
	enum class FrameValueItemClass : std::uint8_t
	{
		None,
		ParticleSystem,
		ParticleStrips,
		EffectParticles,
		Count,
	};
	inline constexpr std::size_t kPaletteRowsClasses = static_cast<std::size_t>(FrameValueItemClass::Count) - 1;

	/** @brief Size of a class's trivially copyable frame input. */
	inline constexpr std::size_t kPaletteRowsInputBytes = 128;

	/**
	 * @brief A palette rows class, sampled every frame whether or not its items moved.
	 *
	 * - geometrySource: scene lane, per record write. Returns false when no geometry slot exists yet, so the record waits.
	 * - kick: the game half, with each ticket's sampling job. The input stays zero without one.
	 * - beginRun: lists this run's items of the class and sets each one's state.
	 * - sampleChunk: concurrent, on distinct items. Writes every row of each block, or with an expand hands over an immutable copy of its
	 *   source (PaletteRowsWrite::held). May supply the placement row's world and bound. Reads no engine memory.
	 * - expand: in every render's upload job, concurrent on disjoint blocks. Writes the rows of the blocks whose latest write handed over a
	 *   copy, faced to the camera the render draws with.
	 */
	struct PaletteRowsContribution
	{
		struct BlockRule
		{
			std::uint32_t rowsPerUnit = 0, minUnits = 0, maxUnits = 0;
			bool pow2 = false;
			// With pow2, sizes round up to one of this many equal steps per octave (a power of two). More steps waste fewer rows, but each size is
			// its own geometry slot.
			std::uint32_t octaveSteps = 1;

			constexpr std::uint32_t Units(std::uint32_t a_count) const
			{
				const std::uint32_t units = std::clamp(a_count, minUnits, maxUnits);
				if (!pow2)
					return units;
				const std::uint32_t octave = std::bit_floor(units);
				const std::uint32_t step = std::max(octave / std::max(octaveSteps, 1u), 1u);
				return (units + step - 1) / step * step;
			}
			constexpr std::uint32_t Rows(std::uint32_t a_count) const { return Units(a_count) * rowsPerUnit; }
		};

		std::string_view name;
		FrameValueItemClass itemClass = FrameValueItemClass::Count;
		BlockRule rule;
		bool (*geometrySource)(PaletteGeometrySource& a_source) = nullptr;
		void (*kick)(const PaletteRowsKick& a_kick) = nullptr;
		void (*beginRun)(const PaletteRowsRun& a_run) = nullptr;
		void (*sampleChunk)(const PaletteRowsChunk& a_chunk) = nullptr;
		void (*endRun)(const PaletteRowsRun& a_run) = nullptr;
		void (*expand)(const PaletteRowsExpand& a_expand) = nullptr;
	};
}
