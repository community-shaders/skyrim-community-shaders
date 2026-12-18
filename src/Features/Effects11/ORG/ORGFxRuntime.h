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
* bindless HLSL on the render thread.
* The chain is planned with FX11's ping-pong resolved into fixed textures, declared on the display size. The chain's programs are
* one declared program on the display size and Effects11's shape writes: its key lists every program
* the plan asks for, and the programs lane compiles them before the revision starts. The client is declared on the same values:
* its key reads the shape and the built programs, and its make builds the chain. So a new plan, its builds and the textures' new
* versions switch in together, and the render thread never compiles. The tonemap's targets and the loaded effects are not
* frame variables: Prepare observes them and invalidates both keys when they change.
* Each effect's values are Effect::values (org::services::fx::Values), which the UI and EffectManager write; the commit copies
* their constant buffers into one latch region per pass.
* A .fx file the graph cannot run (an encrypted one, a parse, lowering or DXC failure) is skipped: the chain runs
* without it, or not at all without enbeffect.fx, and GraphSkips lists it. Any other plan or build failure is fatal.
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

	/** @brief The .fx files the render graph skips since the last reload, with why: file name, then reason. Any thread. */
	std::vector<std::pair<std::string, std::string>> GraphSkips() const;
	~ORGFxRuntime();

	struct Impl;

private:
	friend class RenderGraph::Port<ORGFxRuntime>;
	ORGFxRuntime();

	std::unique_ptr<Impl> impl;
};
