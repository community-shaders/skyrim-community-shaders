#pragma once

// Per-object gates for portal-strict point lights. A strict light's engine cull decides about an object from its gating ancestors:
// rooms its walk reached, shared nodes it crossed, and kAllPass multibound nodes. The CPU side serves the receivers' bits. The GPU
// side publishes each gate's verdict per context each frame, which StrictGateRejects reads.

#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Gpu/SceneTreeQueries.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer::Direct
{
	struct StrictGates;
}

namespace DCLF::Portals
{
	struct GateLink
	{
		enum Kind : std::uint8_t
		{
			kRoom,     // BSMultiBoundRoom: program (1 + its room index; kPortalNoProgram: not the walked graph's), its culling mode
			kShared,   // BSPortalSharedNode
			kAllPass,  // BSMultiBoundNode with cullingMode kAllPass
		};
		Kind kind = kRoom;
		const void* node = nullptr;
		std::uint32_t program = kPortalNoProgram;
		std::uint32_t roomMode = 0;
		bool operator==(const GateLink&) const = default;
	};
	using GateChain = std::vector<GateLink>;  // top-down

	/**
	 * @brief a_object's chain and portal gates from the scene tree, nearest first. Any thread; nothing reads the engine. False for an object whose
	 * attach isn't in the tree yet (GatesVersion changes, so it is asked for again), and for one the tree never saw, which is counted.
	 */
	bool GateFactsOf(const void* a_object, ScenePublish::GateFacts& a_out);

	/**
	 * @brief a_object's gating ancestors, itself included, top-down. Empty (open everywhere) for a miss. The rooms' programs are FrameContext's, so
	 * only the render owner and the walk's thread may call it.
	 */
	void ChainOf(const void* a_object, GateChain& a_out);

	/**
	 * @brief The verdict that rejects every object. Gate 0 is the empty chain, open everywhere, used by objects past the column and gates past
	 * the count.
	 */
	inline constexpr std::uint32_t kGateClosed = 0xFFFFFFFEu;
	/**
	 * @brief What a strict light's cull does under a chain: kGateClosed, the room program whose compound frustum tests the object, or
	 * kPortalNoProgram for open.
	 */
	std::uint32_t GateWord(std::span<const GateLink> a_chain, const Context& a_context);

	/** @brief The gates a strict light's CPU cull reads, held by a_hold meanwhile. a_gates holds EncodeStrictGates' words. */
	Direct::StrictGates StrictGatesOf(std::span<const std::uint32_t> a_gates, std::span<const std::uint32_t> a_objectGates, std::shared_ptr<const void> a_hold);
}
