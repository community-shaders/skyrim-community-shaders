#pragma once

// The diagnostic capture's water record: the capture's water/ folder. Water moves when every link of a chain moves:
// - TESWaterSystem::Update steps the water clock, unless the system is off, told to skip, locked, or the engine's frame counter stood.
// - Its normals entries (TESWaterNormals, one per water form) each write speed times clock, along the form's directions, into one
//   material's normal scroll. A drawn material no entry points at keeps its scroll. Unified Water takes its distant tiles out of the water
//   system, so a tile moves only while a loaded water shares its material.
// - Flowing water does not use the scroll: it moves by the engine's reflection timer along the flow map.
// - DCLF's material pool samples the scroll at each kick and its producer sends the rows.
// - Each render moves the scroll and the timer to its own game time.
// The record keeps each link's values over the capture's window, and summary.txt names what stood still. It holds CPU values only:
// whether the GPU read the rows is not in it.
// Off, each call costs one relaxed load. In every build.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class BSWaterShaderMaterial;
}

namespace DCLF::Features::Water::Trace
{
	namespace Detail
	{
		inline std::atomic<bool> recording{ false };
	}

	/** @brief True while a capture's window records. Any thread; a relaxed load. */
	inline bool Active() { return Detail::recording.load(std::memory_order_relaxed); }

	/** @brief Starts a recording, dropping an earlier one. Any thread. */
	void Begin();

	/** @brief Stops recording and returns the folder's files, (name, text). Empty when none ran. Any thread. */
	std::vector<std::pair<std::string, std::string>> End();

	/** @brief NormalsScroll0 and 1. */
	using Scroll = std::array<std::array<float, 4>, 2>;

	/** @brief What native's game half did with a world update's water (RenderGraph::Engine::Native::WaterEffects::Capture). */
	enum class Outcome : std::uint8_t
	{
		NoSystem,    // no water system, or no water culler
		EffectsOff,  // the engine's water effects switch is off
		WaterOff,    // water is toggled off, or the interior has none
		Updated,     // TESWaterSystem::Update was called
		Count
	};

	/** @brief Game thread, native, before the water update can run: the engine's state it decides by. */
	void BeforeUpdate();
	/** @brief Game thread, native, after it: what was done for a_snapshot and the displacement steps it recorded. */
	void AfterUpdate(std::uint64_t a_snapshot, double a_gameTime, Outcome a_outcome, std::size_t a_displacementSteps);

	/** @brief One material of the pool at a kick. The pointer is read inside OnKick only. */
	struct KickMaterial
	{
		std::uint32_t row = 0;
		const RE::BSWaterShaderMaterial* material = nullptr;
		std::uint32_t members = 0, flowMembers = 0;  // the drawn objects that use it, and those of them with a flow map
		std::uint32_t tileMembers = 0;               // and those under the LOD water root: Unified Water's distant tiles
		Scroll scroll{};
	};
	/** @brief Game thread, in the pool's kick: every live material with the scroll DCLF read, and the frame's reflection timer. */
	void OnKick(double a_gameTime, float a_timer, std::span<const KickMaterial> a_materials);

	/** @brief The material producer, per input row of a build: the scroll it sends for a_row. */
	void OnProduced(std::uint32_t a_row, const Scroll& a_scroll);

	/** @brief Render thread, in the depth commit: the frame row's timer and its game seconds from the ticket to the render. */
	void OnRender(float a_timer, float a_toPresent);
}
