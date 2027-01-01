#pragma once

// A pass takes its epoch from its context, never a literal, because the schedule decides.

#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/Render/Revision/Epochs.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/LinearDispatch.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <Render/PreparedPass.h>
#include <Render/RenderGraph/RenderGraphExtension.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/VersionedTexture.h>
#include <rhi.h>

#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace org::services
{
	class NamedVersions;
}

namespace SceneRenderer::Draws
{
	struct BuildState;
	struct GraphConditions;
	struct Resources;
	struct RevisionShapes;
	struct SceneBuffers;
	struct ShadowResources;
	struct ViewResources;
}

namespace SceneRenderer::Api
{
	// On the render thread. The scene's tables as far as they are made.
	class PassSetup
	{
	public:
		rhi::Device device;
		const Draws::SceneBuffers& scene;
	};

	// What a pass is made from at graph build.
	class PassContext
	{
	public:
		std::uint32_t row = 0;  // the epoch's, in the schedule
		RenderGraphRuntime::Segment segment{};
		std::uint32_t epoch = 0;                                          // RenderGraphRuntime::EpochOf(segment)
		const std::shared_ptr<Draws::Resources>* main = nullptr;          // Main shape, or a View shape's main resources
		const std::shared_ptr<Draws::ShadowResources>* shadow = nullptr;  // Shadow shape
		const std::shared_ptr<Draws::ViewResources>* view = nullptr;      // View shape, or a hosted epoch's view
		std::span<const std::shared_ptr<Draws::ViewResources>> hosted;    // in epoch row order, for a Main epoch that hosts view epochs
		std::shared_ptr<const void> state;                                // null when setup made none

		// A make reads views and shadow slots from here, never from live fields the render thread changes.
		const Draws::BuildState* build = nullptr;

		const std::shared_ptr<Draws::Resources>& Main() const
		{
			assert(main);
			return *main;
		}
		const std::shared_ptr<Draws::ShadowResources>& Shadow() const
		{
			assert(shadow);
			return *shadow;
		}
		const std::shared_ptr<Draws::ViewResources>& View() const
		{
			assert(view);
			return *view;
		}
		const Draws::BuildState& Build() const
		{
			assert(build);
			return *build;
		}

		// A pass that needs a condition at preparation or recording captures it here, at its make, so it never reads the attached graphs'.
		const Draws::GraphConditions& Conditions() const;

		template <class T>
		std::shared_ptr<const T> State() const
		{
			return std::static_pointer_cast<const T>(state);
		}

		// Whether the depth pyramid exists and the cull mode tests occlusion. The phase 2 block is added only then.
		bool PhaseTwo() const;

		// Exterior-only passes like grass and tree LOD are left out of an interior's graph.
		bool Interior() const;
	};

	// Where an anchor adds passes to its epoch, in order.
	class PassOut
	{
	public:
		PassOut(std::vector<org::ExternalPassDesc>& a_out, std::uint32_t a_epoch) :
			out(a_out), epoch(a_epoch) {}

		void Add(std::string a_name, PassKind a_kind, std::shared_ptr<org::RenderPass> a_pass, PassQueue a_queue = PassQueue::Default);
		// Diagnostics observers append finished descs here.
		std::vector<org::ExternalPassDesc>& Descs() { return out; }

	private:
		std::vector<org::ExternalPassDesc>& out;
		std::uint32_t epoch;
	};
}

namespace SceneRenderer::Draws
{
	// The graph then holds the resource strongly, tracks it and tags its memory with the id. Versioned buffers are not registered, because
	// that would pin the registered version for the graph's life. Their passes declare them.
	void RegisterPlain(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, std::shared_ptr<org::Resource> a_resource);
	template <class T>
	void Register(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, const std::shared_ptr<T>& a_resource)
	{
		if constexpr (!std::is_same_v<T, org::VersionedBuffer>)
			if (a_resource)
				RegisterPlain(a_graph, std::move(a_id), a_resource);
	}

	// An engine target's slot resolves the id, so the id follows the slot's versions.
	void Register(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, const FrameAnchors::Texture& a_texture);

	template <class Constants>
	std::span<const std::uint32_t> ConstantWords(const Constants& a_constants)
	{
		static_assert(sizeof(Constants) % sizeof(std::uint32_t) == 0);
		return { reinterpret_cast<const std::uint32_t*>(&a_constants), sizeof(Constants) / sizeof(std::uint32_t) };
	}

	// More than 65535 groups wrap into rows, which the shader folds back (LinearThread).
	template <class Constants>
	void RecordDispatch(org::RecordingContext& a_recording, const ComputeProgram& a_program, const Constants& a_constants, std::uint32_t a_groups)
	{
		const auto grid = ::RenderGraph::LinearGroups(a_groups);
		a_program.Dispatch(a_recording, ConstantWords(a_constants), grid.x, grid.y, 1);
	}
}
