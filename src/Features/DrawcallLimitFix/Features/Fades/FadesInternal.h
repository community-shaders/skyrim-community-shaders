#pragma once

// The install calls these registrations in a fixed order.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Fades
{
	void RegisterScene(Api::InstallContext& a_context);
	void RegisterRender(Api::InstallContext& a_context);
	// Snaps register before amounts.
	void RegisterEngine(Api::InstallContext& a_context, Api::EngineChannelId& a_snaps, Api::EngineChannelId& a_amounts);
	// Must be last, to keep the order of work at Main::Update's entry.
	void RegisterWriters(Api::InstallContext& a_context);
	// The writer hooks do not chain to other plugins' hooks at those sites, so each site must still hold the engine's own code.
	void PreflightWriters();
	void InstallEarlyHooks();
	/**
	 * @brief Main thread. Rereads a newly seeded actor root's fadeAmount. The listing may have caught it mid-fade after a cell load, and the actor
	 * would stay translucent.
	 */
	void RecheckFadeAmount(RE::NiAVObject* a_node);
	/**
	 * @brief Main thread, at the frame start before the culls. Sends the fadeAmount of the player's two roots when it moved. Camera mods hide the
	 * body or arms by storing 0 there, with no engine call to hook.
	 */
	void RecheckPlayerFades();
	/**
	 * @brief Main thread. Whether the fade was stored straight on the node after its last seed was read. A fade reported from that seed must not go
	 * over it, or the next seed would start from it.
	 */
	bool FadeStoredSinceSeed(const void* a_node);
	/** @brief Main thread, after new writer tables. A root that left them gets no seed, and no fade of its listing is written any more. */
	void ForgetUnlistedStoredFades();
	/** @brief Main thread. The node was read for a seed, with what was stored. */
	void NoteFadeSeeded(const void* a_node);
	void RegisterDiagnostics(Api::InstallContext& a_context);
}
