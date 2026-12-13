#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"

#include <atomic>
#include <cstdint>
#include <memory>

namespace RE
{
	class NiLight;
}

/**
* The scene's lights, for ScenePublish. Hooks read them on the writer's thread and log what they read (SceneLights.h). The main thread takes the logs, keeps the newest
* values and makes the table that a step carries.
*/
namespace DCLF::ScenePublish::LightLane
{
	struct Counters
	{
		std::atomic<std::uint64_t> sealed{ 0 }, tables{ 0 }, tracked{ 0 }, forgotten{ 0 }, swept{ 0 }, refreshed{ 0 }, rekeyed{ 0 }, checked{ 0 }, unreported{ 0 };
	};
	extern Counters g_counts;

	/** @brief a_light's values now, without whose it is. */
	LightRecord RecordOf(const RE::NiLight& a_light);

	// ---- The hooks: any thread, after the engine's write ----

	/** @brief a_light was queued for the main scene's lists. */
	void Track(RE::BSLight* a_light);
	/** @brief a_light was queued for removal. */
	void Forget(const void* a_light);
	/** @brief A writer moved what it names by a_key. */
	void Refresh(const void* a_key);
	/** @brief a_node was attached: the lights under it may have other keys, and another reference. */
	void Rekey(const void* a_node);
	/** @brief a_light was written. It may be any object. */
	void Written(const void* a_light);
	/** @brief The colours that follow the weather were written in a_cell's lights. */
	void CellColours(const void* a_cell);
	/** @brief The engine applied its light queues, once a drawn frame: the makers of the lights queued before this have written them. */
	void QueuesApplied();

	// ---- The main thread ----

	/** @brief The lights of every hook that returned before this call. */
	std::shared_ptr<const SceneStep::Lights> Seal();
	/** @brief After each Seal, for the value check: counts the lights that had changed at the last a_read with no hook that said so. a_read: reads them all. */
	void Check(bool a_read);
	/** @brief The last Seal's, null before the first. */
	const std::shared_ptr<const SceneStep::Lights>& Sealed();
	/** @brief a_light's newest values, or null. Until the next call to anything here. */
	const LightRecord* Newest(const void* a_light);
}
