#pragma once

// Frame row sets: rows a feature samples every frame on DCLF's pool and sends to a scene-set buffer the GPU reads by descriptor.
// Palette rows: a class of FrameValues items whose palette block a feature fills every frame, beside the skins' bone palettes.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace SceneRenderer::Api
{
	// Defined in SceneRenderer/Extensions/FrameRowSets.h.
	class FrameRowSetFrameStart;
	class FrameRowSetKick;
	class FrameRowSetProducer;
	class FrameRowSetRequirements;

	/** @brief A registered row set. FrameValues::RowSetIndex finds the frame's version by this id. */
	struct FrameRowSetId
	{
		std::uint32_t index = ~0u;
		explicit operator bool() const { return index != ~0u; }
	};

	/** @brief What a row set's kick hands to the frame's producer. */
	struct FrameValueInput
	{
		// Released on DCLF's pool, so it must hold no engine reference. Kick runs every frame, so pass a pointer you already hold.
		std::shared_ptr<const void> input;
	};

	/**
	 * @brief A frame row set. The feature journals its rows, and each frame only the missing runs are sent.
	 * Its rows live in a buffer of the scene's set, one version at a time, which the frame values' scatter writes in place.
	 *
	 * - require: snapshot builder, per revision. The rows the row set's version must hold for the revision's tables. A set seals only
	 *   once it holds them. It may read only the tables and the posted rows, because a revision whose inputs did not change is kept
	 *   without calling it. Rows past the frame's version are not sent until a version holds them.
	 * - postRows: render thread, each frame. A count the row set's rows follow that the tables do not hold, such as a capture's
	 *   high-water mark. A change makes a new revision, whose require reads it.
	 * - frameStart: the game half, once per ticket, before it is known whether the ticket has a sampling job.
	 *   Read frame-start engine state here and drain the frame's queued requests. A perRender row set's runs after the ticket's sampling
	 *   job is dispatched, so that job may already run beside it.
	 * - kick: the game half with the ticket's sampling job (a perRender row set: the render thread with each upload job).
	 * - sample: on DCLF's pool, in the ticket's sampling job (perRender: in the render's upload job). Jobs run one at a time in kick
	 *   order, so state only they touch needs no lock. A game-side sampling job is a copy group member (Snapshot/CopyGroup.h), so
	 *   it may read the engine; a perRender row set runs on the render side and never reads it.
	 * - send: in each render's upload job, hands the rows to FrameRowSetProducer::Send.
	 * A throw from sample or send fails the frame's values. The frame then draws what its versions already held.
	 */
	struct FrameRowSet
	{
		std::string_view name;    // the buffer is cs.dclf.frame-values.<name>
		std::uint32_t stride = 0;  // bytes per row
		// Kicked and sampled with each render's upload, from render-side state (the render's view batches, its placement rows).
		bool perRender = false;
		// Its sample publishes the frame's CullFrame, which starts the culls: it runs before the other perRender row sets' samples.
		bool startsCulls = false;
		// A pass writes every row each frame (FrameValues::DeclareRowSetWrite). The row set has no sample or send, and the scatter skips it.
		bool gpuWritten = false;
		void (*frameStart)(const FrameRowSetFrameStart& a_start) = nullptr;
		FrameValueInput (*kick)(const FrameRowSetKick& a_kick) = nullptr;
		void (*sample)(FrameRowSetProducer& a_producer) = nullptr;
		void (*send)(FrameRowSetProducer& a_producer) = nullptr;
		std::uint64_t (*require)(const FrameRowSetRequirements& a_requirements) = nullptr;
		std::uint32_t (*postRows)() = nullptr;
	};

	// Defined in SceneRenderer/Extensions/PaletteRows.h.
	struct PaletteGeometrySource;
	class PaletteRowsKick;
	class PaletteRowsRun;
	class PaletteRowsChunk;
	class PaletteRowsExpand;

	/**
	 * @brief A class of FrameValues items. ParticleSystem is a skinless particle system whose block holds its quads.
	 * ParticleStrips is one whose particles trail strips (BSStripParticleSystem), and its block holds the strips' points.
	 * EffectParticles is a shader effect's particle shader geometry, whose block holds its header and vertices.
	 */
	enum class FrameValueItemClass : std::uint8_t
	{
		None,
		ParticleSystem,
		ParticleStrips,
		EffectParticles,
		Count,
	};
	inline constexpr std::size_t kPaletteRowsClasses = static_cast<std::size_t>(FrameValueItemClass::Count) - 1;  // None has none

	/** @brief Size of a palette rows class's frame input. It must be trivially copyable. */
	inline constexpr std::size_t kPaletteRowsInputBytes = 128;

	/**
	 * @brief A palette rows class. Its items are sampled every frame whether or not they moved, and the feature writes their blocks.
	 *
	 * - geometrySource: scene lane, per record write. Returns false when no geometry slot exists yet, so the record waits.
	 * - kick: the game half, with each ticket's sampling job. The input stays all zero without a kick.
	 * - beginRun: lists this run's items of the class and sets each one's state.
	 * - sampleChunk: runs concurrently with other chunks, and chunks hold distinct items. Writes every row of each block.
	 *   May also supply the placement row's world and bound. It reads no engine memory. Where the chunk allows it
	 *   (PaletteRowsChunk::renderExpands), a write may hand over an immutable copy of its source instead (PaletteRowsWrite::held).
	 * - expand: the render half, in every render's upload job: writes the rows of the blocks whose latest write handed a copy, faced
	 *   to the camera the render draws with. A block keeps its copy until a later write replaces or drops it, or its owner goes.
	 *   Calls run concurrently on disjoint blocks of one render.
	 */
	struct PaletteRowsContribution
	{
		struct BlockRule
		{
			std::uint32_t rowsPerUnit = 0, minUnits = 0, maxUnits = 0;
			bool pow2 = false;
			// With pow2, sizes round up to one of this many equal steps per octave. Must be a power of two.
			// More steps waste fewer rows but create more sizes, and each size is its own geometry slot.
			std::uint32_t octaveSteps = 1;

			/** @brief The units a geometry with a_count units gets a block for. */
			constexpr std::uint32_t Units(std::uint32_t a_count) const
			{
				const std::uint32_t units = std::clamp(a_count, minUnits, maxUnits);
				if (!pow2)
					return units;
				const std::uint32_t octave = std::bit_floor(units);
				const std::uint32_t step = std::max(octave / std::max(octaveSteps, 1u), 1u);
				return (units + step - 1) / step * step;
			}
			/** @brief The block's rows in the frame's palettes. */
			constexpr std::uint32_t Rows(std::uint32_t a_count) const { return Units(a_count) * rowsPerUnit; }
		};

		std::string_view name;
		FrameValueItemClass itemClass = FrameValueItemClass::Count;
		BlockRule rule;
		bool (*geometrySource)(PaletteGeometrySource& a_source) = nullptr;
		void (*frameStart)() = nullptr;
		void (*kick)(const PaletteRowsKick& a_kick) = nullptr;
		void (*beginRun)(const PaletteRowsRun& a_run) = nullptr;
		void (*sampleChunk)(const PaletteRowsChunk& a_chunk) = nullptr;
		void (*endRun)(const PaletteRowsRun& a_run) = nullptr;
		void (*expand)(const PaletteRowsExpand& a_expand) = nullptr;
	};
}
