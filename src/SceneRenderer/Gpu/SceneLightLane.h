#pragma once

#include "SceneRenderer/Gpu/SceneTable.h"

namespace RE
{
	class NiLight;
}

/**
* The scene's lights. Hooks log what they read on the writer's thread (SceneLights.h). The main thread keeps the newest
* values and makes the table a step carries.
*/
namespace SceneRenderer::ScenePublish::LightLane
{
	struct Counters
	{
		std::atomic<std::uint64_t> checked{ 0 }, unreported{ 0 };
		std::atomic<std::uint64_t> missing{ 0 };  // reads of lights with no record
		std::atomic<std::uint64_t> doubted{ 0 };  // reads at the seal of lights a capture found with other values
	};
	extern Counters g_counts;

	LightRecord RecordOf(const RE::NiLight& a_light);

	// ---- The hooks: any thread, after the engine's write ----

	/** @brief Queued for the main scene's lists. */
	void Track(RE::BSLight* a_light);
	/** @brief Queued for removal. */
	void Forget(const void* a_light);
	/** @brief A writer moved what a light names by a_key. */
	void Refresh(const void* a_key);
	/** @brief a_node was attached: the lights under it, or the light that it is, may have other keys and another reference. */
	void Rekey(const void* a_node);
	/** @brief a_light may be any object. */
	void Written(const void* a_light);
	/** @brief Main thread, for the hidden sweep. Reads a light again whose values have the other bit. */
	void Recheck(const RE::NiAVObject& a_object, bool a_hidden);
	/** @brief The engine wrote the colours that follow the weather in a_cell's lights. */
	void CellColours(const void* a_cell);
	/** @brief The engine applied its light queues, once a drawn frame, so the lights queued before are written by their makers. */
	void QueuesApplied();

	// ---- The main thread ----

	/** @brief The lights of every hook that returned before this call. */
	std::shared_ptr<const SceneStep::Lights> Seal();
	/** @brief After each Seal, for the value check: counts lights that had changed at the last a_read (which reads them all) without a hook. */
	void Check(bool a_read);
	/** @brief The last Seal's, null before the first. */
	const std::shared_ptr<const SceneStep::Lights>& Sealed();
	/**
	 * @brief Main thread, where a capture visits the drawn lights, with what it takes for a_light. Plugins that animate a light (Light Placer)
	 * store into the NiLight, which no hook sees. If its values differ, the seals read it from the next one on until they stay. They aren't
	 * used here: the step's writers may be at them.
	 */
	void Compare(const RE::BSLight& a_light, const LightRecord& a_held);
	/** @brief Null for an unknown light. Valid until the next call to anything here. */
	const LightRecord* Newest(const void* a_light);
}
