#pragma once

#include "Features/DrawcallLimitFix/Features/Particles/KeyedSnapshots.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Extensions/PaletteRows.h"

#include <cstdint>
#include <memory>
#include <vector>

/**
 * @brief The particle systems' state, so DCLF never reads a system's particle data after the update.
 * A thunk after each update slot copies the state into the system's record, on whatever thread updates it. FrameValues' producer holds an
 * immutable copy of the newest quads (Hold), which every render's upload expands for its camera (ExpandHeld), as the engine's expansion
 * (AE 77463), into palette rows that Effect.hlsl pulls by vertex index. Strips are the same for every camera, so the producer writes their rows.
 */
namespace DCLF::Features::Particles::ParticleSnapshots
{
	/** @brief Render thread, at install. */
	void Install();

	// Four corner rows per particle, relative to the model bound's centre with the colour in w, then the subtexture rect.
	inline constexpr std::uint32_t kRowsPerParticle = 5;
	// The engine draws at most 0x800 particles a system (AE 107637) with a quad index list of as many quads (AE 77401).
	inline constexpr std::uint32_t kMaxQuads = 0x800;
	inline constexpr std::uint32_t kMinQuads = 8;
	// A quarter octave: powers of two leave large lists at up to three times their capacity.
	inline constexpr std::uint32_t kOctaveSteps = 4;
	inline constexpr Api::PaletteRowsContribution::BlockRule kBlockRule{ .rowsPerUnit = kRowsPerParticle, .minUnits = kMinQuads, .maxUnits = kMaxQuads, .pow2 = true, .octaveSteps = kOctaveSteps };
	/**
	 * @brief The engine builds two ribbons from a point's four vertices (AE 77464). Rows 0 to 3 hold the vertices' positions, with the packed
	 * colour, the texture's u, and each ribbon's packed normal in w. Row 4 holds the texture's v at each ribbon's first and second vertex, then
	 * (as uints) the strip's first point in the block and its count.
	 */
	inline constexpr std::uint32_t kRowsPerStripPoint = 5;
	// Each point starts a quad in both ribbons, and 16-bit indices name 0x4000 quads.
	inline constexpr std::uint32_t kMaxStripPoints = 0x2000;
	inline constexpr Api::PaletteRowsContribution::BlockRule kStripBlockRule{ .rowsPerUnit = kRowsPerStripPoint, .minUnits = kMinQuads, .maxUnits = kMaxStripPoints, .pow2 = true, .octaveSteps = kOctaveSteps };

	struct Camera
	{
		float up[3]{}, right[3]{}, forward[3]{}, eye[3]{};
		bool valid = false;
	};

	/** @brief What places a system. */
	struct System
	{
		RE::NiTransform world;
		float worldBound[4]{};
		float modelCentre[3]{};
		bool worldSpace = false;  // its particles lie in world space: world does not carry them
	};
	struct Particle
	{
		float position[3];
		float size;
		float colour[4];    // white without a colour array
		float angle;        // the rotation angle, with a rotation array
		float rect[4];      // IndexedTexCoord[textureIndex], the identity without subtextures
		float velocity[3];  // NiParticleInfo::velocity for aligned quads, else zero
	};
	struct Quads : System
	{
		std::vector<Particle> particles;
		float fadeDistances[4]{};
		bool rotations = false;
		// The data's aspect flags (AE 77463, without rotations). +0x88 aligns the long axis with the projected velocity, and +0x89
		// scales the aspect by that speed using +0x6c to +0x78.
		bool alignVelocity = false, speedAspect = false;
		float aspect[4]{};
	};
	struct Strips : System
	{
		std::vector<float> rows;  // the points, as the vertex stage pulls them
	};

	/** @brief The engine passes a system twice a frame, so an update pass with no system update and no movement copies nothing. */
	struct LastUpdate
	{
		bool captured = false;
		float time = 0.0f;
		RE::NiTransform world;
	};
	/** @brief Hold's copy: which one the producer took, and its write's firstPerson. */
	struct HeldQuads
	{
		std::shared_ptr<const Quads> copy;
		std::uint64_t taken = 0;
		bool blends = false;
	};
	using QuadSnapshots = KeyedSnapshots<Quads, LastUpdate, HeldQuads>;
	using StripSnapshots = KeyedSnapshots<Strips, LastUpdate>;
	extern QuadSnapshots quadSnapshots;
	extern StripSnapshots stripSnapshots;

	/**
	 * @brief Hands a_write a copy of its record's newest snapshot for ExpandHeld, the same one while the snapshot is unchanged, and places it.
	 * Does nothing before the first snapshot. A render may draw a first-person item's placement between two snapshots' (PaletteRowsWrite::blends).
	 * A system in its own space then has its quads relative to the system, not to the bound's centre, which moves with the particles.
	 */
	void Hold(Api::PaletteRowsWrite& a_write);
	/** @brief Writes and places a_write's strips, and zeroes the rows past them. */
	void CopyStrips(Api::PaletteRowsWrite& a_write);
	/**
	 * @brief Expands a copy into a_rows (a block of a_quads quads), back to front, and returns the quads it wrote: none without a valid camera.
	 * a_rows' quads from a_liveQuads on must be zero already. Any thread.
	 */
	std::uint32_t ExpandHeld(const void* a_held, const Camera& a_camera, std::uint32_t a_quads, std::uint32_t a_liveQuads, float* a_rows);
	/** @brief ExpandHeld for a system's state read now, for a menu scene, whose draws are made right after its update half. Main thread. */
	std::uint32_t ExpandNow(const RE::NiParticleSystem& a_system, const Camera& a_camera, std::uint32_t a_quads, float* a_rows);
	/** @brief A strip system's points read now, as CopyStrips hands them out, for a menu scene. Main thread. */
	std::vector<float> StripsNow(const RE::NiParticleSystem& a_system);
}
