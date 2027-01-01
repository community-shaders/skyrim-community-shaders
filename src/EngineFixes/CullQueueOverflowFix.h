#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps the culling queue for ordered geometry from running out of entries.
 *
 * BSCullingProcess::AppendVirtual queues geometry under a BSOrderedNode in a fixed 4096-entry pool that
 * is only refilled after the whole walk, and writes through the popped entry without a null check.
 * Once the pool is nearly empty, geometry is appended directly like unordered geometry: it still
 * renders, only without its ordered node's sorting. Drawcall Limit Fix's culling has no such pool, so this is for
 * the culls that still use the engine's process, such as a plugin's own scene.
 */
struct CullQueueOverflowFix : EngineFix
{
	std::string GetName() override { return "Cull Queue Overflow Fix"; }

	Result Install() override;

private:
	/** @brief Hook of AppendVirtual; each culling vtable needs its own instance to keep its own original. */
	template <class Process>
	struct AppendVirtual
	{
		static void thunk(RE::BSCullingProcess* process, RE::BSGeometry& geometry, std::int32_t alphaGroupIndex);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
