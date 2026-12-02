#pragma once

// Simple Dual Sheath (SimpleDualSheath.dll) moves a weapon between its hand and sheath nodes and then shows it with its own store
// to the hidden bit (Controller::ProcessWeaponDrawnChange: AttachToNode, then SetVisible(true)). SceneWriterFramework patches only
// the engine's stores, so DCLF's mirror keeps the weapon hidden: in guest and native the left-hand weapon is missing from its
// sheath. This file reports such shows to SWF on the mod's behalf: each child attached hidden is compared with its live bit at each
// idle main tick until it changes or a few seconds pass. The mod could instead show the weapon with SWF's
// Write(SWF_WRITE_HIDDEN) (external-mod-requirements.md), and this file would go.

namespace Compat::SimpleDualSheath
{
	/**
	 * @brief Main thread, at kPostPostLoad after DCLF installed. While the mod is loaded: notes each child attached hidden, and reports the
	 * ones shown since through SWF's NotifyWritten at the idle main ticks after. Does nothing without the mod or a provider that writes.
	 */
	void Install();
}
