#pragma once

// Hook points of the poses, from the bones' writers to the palettes a render draws, for a recorder (Hooks.h). Each is announced on the
// thread its comment names.

#include "SceneRenderer/Observe/Hooks.h"

#include <array>
#include <cstdint>
#include <functional>
#include <span>

namespace RE
{
	class BSGeometry;
	class TESObjectREFR;
}

namespace SceneRenderer::WriterPublish
{
	struct ActorRecord;
}

namespace DCLF::Diagnostics
{
	/** @brief An actor's record was sampled from its bones. The writer's thread, under the record index's lock, which keeps its geometries alive. */
	struct ActorPoseSampled
	{
		const RE::TESObjectREFR& actor;
		const SceneRenderer::WriterPublish::ActorRecord& record;  // vitals hold the position only
	};

	/** @brief A skin's palette was sampled into its block. Sampling jobs. */
	struct PaletteBlockSampled
	{
		const void* actor;  // the record's, or null without one
		const RE::BSGeometry* geometry;
		const void* skinPartition;
		std::uint32_t offset;
		std::uint32_t rows;
	};

	/** @brief What a render draws in one palette block, and where it comes from. The spans are valid during the event. */
	struct DrawnPalette
	{
		std::span<const float> rows;  // as uploaded
		bool blending = false;        // a presentation blend entry drew it, which the rest describes
		bool firstPerson = false;     // a first-person member, placed by the render's eye
		bool turned = false;          // the player's body, turned by the drawn camera
		bool pivots = false;          // the blend turned each bone's rows about the bone
		bool matchesBlend = false;    // the rows are the blend of the two samples at alpha
		bool matchesNewest = false;   // the rows are the entry's newest sample
		std::uint8_t samples = 0;     // the entry's
		float alpha = 1.0f;
		std::array<double, 2> time{};                     // of the pair the render drew between, oldest first
		std::array<std::span<const float>, 2> palette{};  // of that pair
	};

	/** @brief A render's palettes are final and about to be uploaded. The upload's thread. */
	struct PalettesDrawn
	{
		std::uint64_t render;
		/** @brief The block at a_offset. False when the render has no such block. */
		const std::function<bool(std::uint32_t a_offset, std::uint32_t a_rows, DrawnPalette& a_out)>& read;
	};
}
