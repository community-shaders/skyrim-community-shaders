#pragma once

// The ray scene's registry: which objects it holds, and the distinct geometries they are made of. The snapshot builder keeps it with
// every main payload (a payload product), so the render thread adopts it together with the object slots it names.

#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "Snapshot/Holders.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace org
{
	class Range;
}

namespace DCLF::Features::RayScene
{
	/** @brief The pool ranges a structure is built from. A held range keeps its bytes and its place. */
	struct GeometryInputs
	{
		std::shared_ptr<const org::Range> vertices, indices;
	};

	/** @brief One distinct geometry. Its bottom level structure is made on the render thread. */
	struct Geometry : ::Snapshot::Holders::Live<Geometry>
	{
		GeometryKey key;
		// The render thread takes them when it first sees the geometry, and lets go once the structure is built. Holding them
		// longer would keep the pool from emptying their pages.
		mutable std::atomic<std::shared_ptr<const GeometryInputs>> inputs;
	};

	// An object slot's row, as RayInstancesCS.hlsl reads it: its geometry's index plus one, or 0 when the ray scene does not hold the
	// object, and flags in the top bits.
	inline constexpr std::uint32_t kRowGeometryMask = 0x00FFFFFFu;
	inline constexpr std::uint32_t kRowTwoSided = 1u << 31;
	/** @brief The most distinct geometries. The address table is made for this many. */
	inline constexpr std::uint32_t kMaxGeometries = 1u << 17;

	/** @brief What one payload's objects need. Immutable. */
	struct Scene
	{
		std::vector<std::uint32_t> rows;                                                 // by object slot
		std::vector<std::shared_ptr<const Geometry>> geometries;                         // by geometry index. Null for a free index.
		std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> verdicts{};  // live objects by Classify's answer
		std::uint32_t geometryCount = 0;                                                 // those that are not null
		std::shared_ptr<void> registry;                                                  // the builder's own state, which the next build goes on from
	};

	/** @brief Install. a_install runs on the render thread with the adopted scene, or null when the payload goes. */
	void RegisterRegistry(Api::InstallContext& a_context, void (*a_install)(std::shared_ptr<const void> a_scene));
}
