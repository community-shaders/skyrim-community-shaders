#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/EngineEvents.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include <array>
#include <cstdint>
#include <vector>

namespace RE
{
	class NiAVObject;
}

namespace DCLF::Features::Lod::LodGates
{
	// LOD gates hold the engine's LOD swaps until DCLF has the new blocks ready, so no frame shows a hole.
	// A swap hides the incoming blocks and steals the outgoing ones so the engine does not release them. The scene decides when the new
	// blocks replace the old ones in the picture. The engine side follows at its next LOD drain: it shows the incoming blocks and releases
	// the outgoing through the engine's own functions. All of it runs under the terrain manager's lock, which the engine holds there.

	/** @brief Must run before any gate opens. */
	void NoteRegistered(Api::EngineChannelId a_channel);

	void Install();
	/** @brief Checks every hook site before anything is written. */
	void Preflight();

	/** @brief The show veto of the engine's LOD show stores. Any thread, lock-free. True for an incoming node its gate still hides. */
	bool Vetoes(const void* a_object);

	/** @brief The frame shows the gate's new blocks from now on. Any thread, lock-free. Means nothing for a gate that was force-released. */
	void Flip(std::uint64_t a_token);

	/**
	 * @brief What became of a gate. A non-null kept names a held block the engine made current again, so the scene must stop holding
	 * its geometries out.
	 */
	struct Outcome
	{
		std::uint64_t token = 0;
		bool forced = false;                // released without a flip, so the coordinator drops the gate's state
		std::array<const void*, 2> kept{};  // the block's root keys: the object NiNode, or the terrain land and water nodes
	};
	/** @brief Appends every outcome posted since the last call, oldest first. */
	void DrainOutcomes(std::vector<Outcome>& a_out);
}
