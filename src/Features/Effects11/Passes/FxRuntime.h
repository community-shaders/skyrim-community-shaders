#pragma once

#include "RenderGraph/Port.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine
{
	struct TonemapTargets;
}

/**
* @brief Effects11's ORG FX runtime. The preset's .fx passes run as graph passes at the Tonemap anchor in place of the game's
* tonemap. Where a preset can see a difference (lookup order, a state a pass leaves unset, an unbound texture), the answer is the one of
* Microsoft's effects framework on D3D11, since authors tuned their files against it.
*
* Prepare observes what the chain is planned from. The chain is one declared program on that: the programs lane plans it and builds
* every program the plan names. The plan is the finished list of passes and the client's key, so a plan and its programs cannot
* disagree, and the render thread never compiles. Its textures are slots and its sizes are read at each commit, so a resize keeps it.
* A .fx file the graph cannot run is skipped, and GraphSkips lists it. Without enbeffect.fx the preset is off (PresetFailure). Any other plan or build failure is fatal.
* Render thread, except the program builds.
*/
class FxRuntime : public RenderGraph::Port<FxRuntime>
{
public:
	static constexpr std::string_view kName = "Effects11";

	/** @brief Call before Effects11 reloads the effects. The next revision plans again. */
	void Invalidate();

	/** @brief At the tonemap hook, before the anchor runs. IsActive is true from the first call on. */
	void Prepare(const RenderGraph::Engine::TonemapTargets& a_targets);

	/** @brief Whether the chain drew this frame's tonemap. */
	bool RanThisFrame() const;

	/** @brief The .fx files that the preset runs without: file name, then reason. */
	std::vector<std::pair<std::string, std::string>> GraphSkips() const;

	/** @brief Why the loaded enbeffect.fx does not run, once its build has shown that. The preset needs it. */
	std::optional<std::string> PresetFailure() const;
	~FxRuntime();

	struct Impl;

private:
	friend class RenderGraph::Port<FxRuntime>;
	FxRuntime();

	std::unique_ptr<Impl> impl;
};
