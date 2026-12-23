#pragma once

#include "RenderGraph/Port.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine
{
	struct TonemapTargets;
}

/**
* @brief Effects11's ORG FX runtime, in graph mode. The preset's .fx passes run as graph passes at the Tonemap anchor in place
* of EffectManager::ExecuteEffects. See docs/development/org-fx-runtime.md.
*
* Effect::LoadFXFile parses each effect from its preprocessed text (FX11 never compiles it in graph mode); the runtime lowers it to
* bindless HLSL.
* Prepare observes what the chain is planned from: the tonemap's targets, the effects that run, and each one's selected techniques
* with their UIBindings. The chain is one declared program on that: its key is the chain's shape, and the programs lane plans it,
* with FX11's ping-pong resolved into fixed images, and builds every program the plan names. The client's key is the built plan, and
* its make only looks up the images' textures. So a plan and its programs cannot disagree, a new plan and the textures' new versions
* switch in together, and the render thread never compiles.
* Each effect's values are Effect::values (org::services::fx::Values), which the UI and EffectManager write; the commit copies
* their constant buffers into one latch region per pass.
* A .fx file the graph cannot run (an encrypted one, a parse, lowering or DXC failure) is skipped: the plan is made
* without it, or no chain runs without enbeffect.fx, and GraphSkips lists it. Any other plan or build failure is fatal.
* FX11 never draws the chain in graph mode: a frame without a held plan (no stage holds the chain, or it lags behind a
* revision) draws the game's own tonemap, logged. A reload after the plan runs the plan's last values.
* Render thread, except the program builds. Free of ORG/Vulkan includes.
*/
class ORGFxRuntime : public RenderGraph::Port<ORGFxRuntime>
{
public:
	static constexpr std::string_view kName = "Effects11";

	/** @brief Call before Effects11 reloads the effects, whose values the commit reads. The next revision plans again. */
	void Invalidate();

	/**
	* @brief At the tonemap hook, before the anchor runs. Notes the frame's targets, and whether the graph runs the chain. Its state
	* is made on the first call, so IsActive is true from then on.
	*/
	void Prepare(const RenderGraph::Engine::TonemapTargets& a_targets);

	/** @brief When true Effects11 skips FX11. In graph mode (IsActive) FX11 never runs, whatever this says. */
	bool RanThisFrame() const;

	/** @brief The .fx files the render graph skips, with why: file name, then reason. Render thread. */
	std::vector<std::pair<std::string, std::string>> GraphSkips() const;
	~ORGFxRuntime();

	struct Impl;

private:
	friend class RenderGraph::Port<ORGFxRuntime>;
	ORGFxRuntime();

	std::unique_ptr<Impl> impl;
};
