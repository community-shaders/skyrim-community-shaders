#pragma once

#include "Features/ViewAtmosphere.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/Declare.h"

#include <cstdint>
#include <memory>

namespace org
{
	class LatchBlock;
	class RenderGraph;
}

namespace RenderGraph
{
	class RunGate;
}

/**
 * @brief The shared atmosphere and fog volume, whose passes ViewAtmospherePasses' medium client adds while it is on. Per grid, the inject
 * pass writes the source volume from the history, then the integrate pass writes the medium. A pyramid of the farthest depth comes first,
 * since cells hidden behind it are lit less often.
 * The source and the history are a pair of textures. Both directions are registered, and the commit opens one, so no pointer is swapped.
 * Render thread. Setup failures are fatal.
 */
class ViewAtmosphereVolume
{
public:
	/** @brief Part of the medium client's key. The rest of what the inject pass reads is published for the session. */
	struct Key
	{
		// Whether the engine made the targets, which it does once.
		bool cascades = false;
		bool engineShadows = false;
		RenderGraph::AnchorPasses::Bind depth;  // the farthest-depth pyramid's source

		bool operator==(const Key&) const = default;
	};

	struct AtlasDeclaration
	{
		RenderGraph::Frame::Dependencies dependencies;
		RenderGraph::Frame::Texture3DDescFn desc;
		RenderGraph::Frame::Existence exists;
	};

	ViewAtmosphereVolume();
	~ViewAtmosphereVolume();

	void Setup(const AtlasDeclaration& a_atlas);

	/** @brief What KeyAt reads. */
	static RenderGraph::Frame::Dependencies Dependencies();

	static Key KeyAt(const RenderGraph::Frame::Inputs& a_in);

	/** @brief a_builder has this class's latch and gate. */
	void AddPasses(const Key& a_key, RenderGraph::AnchorPasses::Builder& a_builder, const GraphResources::Resource& a_luminance,
		const GraphResources::Resource& a_transmittance, const GraphResources::Resource& a_parameters);

	std::shared_ptr<const org::LatchBlock> Latch() const;

	std::shared_ptr<RenderGraph::RunGate> Gate() const;

	void RegisterResources(org::RenderGraph& a_graph) const;

	/** @brief In the medium client's commit, on a run whose registration and adopted revision have the shared volume. Returns the run's parameters. */
	ViewAtmosphere::Parameters Commit();

	/** @brief After a submitted run: the source it wrote is the next frame's history. */
	void Executed();

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};
