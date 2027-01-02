#pragma once

#include "RenderGraph/BufferRef.h"

#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <Render/ResourceUseDeclaration.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <rhi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace org::services
{
	class NamedVersions;
}

namespace org
{
	class Buffer;
	class RenderPassBuilder;
}

namespace SceneRenderer
{
	struct FamilyBuild;

	namespace Draws
	{
		struct SceneBuffers;
		struct ViewResources;
		struct UnitGroup;
	}
}

namespace SceneRenderer::Api
{
	class DrawFamilyFrame
	{
	public:
		std::uint32_t frame = 0;
		Draws::SceneBuffers* scene = nullptr;  // null during serve
		DrawFamily family = DrawFamily::Count;
		FamilyBuild* build = nullptr;  // for decide, which Pipelines fills
		// Set by Pipelines when the family can draw something and is waiting for it.
		bool* waits = nullptr;
		// Set by decide when the family has nothing to draw, so leaving it out leaves nothing missing.
		bool* empty = nullptr;

		// For decide. Posts the program source and requests the slot's pipelines. Returns true once they exist and a_drawable is set. A
		// drawable family that is not ready sets waits.
		bool Pipelines(bool a_drawable) const;
	};

	// A pass's declarations at graph build. view is null for the main pass, and set for a trees view's faces.
	class DrawFamilyDeclare
	{
	public:
		org::RenderPassBuilder& builder;
		const Draws::SceneBuffers& scene;
		const Draws::ViewResources* view;
		std::span<org::ResourceBindingToken> arguments;
		RenderGraph::BufferRef row;  // out, main pass only, fixed with the family's tables
									 // Out, main pass only: the family's own index buffer, declared IndexBuffer. Record gets its handle as indices.
		org::ResourceBindingToken* indices = nullptr;
		// The main pass's depth shape, which draws only the depth programs. Without it, also declare what only the colour programs read.
		bool depth = false;
	};

	// The family's main draw for the CPU-driven pipeline, at the depth commit. The caller holds the arguments with the frame.
	class DrawFamilyDirect
	{
	public:
		const Draws::SceneBuffers& scene;
		const org::services::NamedVersions& adopted;
		RenderGraph::BufferRef row;
		std::shared_ptr<org::Buffer> arguments;
		std::shared_ptr<const org::BufferVersion> indices;  // the family's own index buffer, or null
	};

	class DrawFamilyRevision
	{
	public:
		const Draws::SceneBuffers& scene;
		const std::shared_ptr<const void>& pipelines;  // null when the shape's own pipelines apply
	};

	enum class DrawFamilyPass : std::uint8_t
	{
		Depth,          // the depth segment's phase 1 (z.depth)
		DepthPhaseTwo,  // its phase 2 (depth-phase2)
		Colour,         // the colour segment (main-opaque), under the Z-prepass layout
		Face,           // a trees view's face
	};

	// Recorded inside the pass's render pass.
	class DrawFamilyRecord
	{
	public:
		rhi::CommandList& commands;
		DrawFamilyPass pass;
		const std::shared_ptr<const void>& drawn;
		RenderGraph::BufferRef row;
		rhi::ResourceHandle arguments;
		rhi::PipelineHandle pipeline;
		rhi::CommandSignatureHandle signature;
		// The index buffer the family declared or gave its direct draw, or null. The caller binds its own again afterwards.
		rhi::ResourceHandle indices;

		// The slot's pipelines as FamilyPipelines. The feature binds the colour pipeline for each draw in the colour pass.
		template <class T>
		const T& Drawn() const
		{
			return *static_cast<const T*>(drawn.get());
		}
	};

	// A trees view's epoch commit. Writes the zeroed row the faces' latch takes and holds what the row binds. Without owners it only
	// reports whether the last depth commit's row draws.
	class DrawFamilyFaceRow
	{
	public:
		const Draws::SceneBuffers& scene;
		bool viewDraws;
		std::span<std::byte> row;
		std::vector<std::shared_ptr<const void>>* owners;
	};

	// A trees view's faces' lists, whose units come from the family's tables.
	class DrawFamilyLists
	{
	public:
		const Draws::SceneBuffers& scene;
		std::span<const std::uint32_t> inputs;
		Draws::UnitGroup* tables = nullptr;  // these three are out
		std::uint64_t required = 0;          // the units the revision needs
		std::uint32_t current = 0;           // what the current versions hold
	};

	// One face of a trees view's epoch commit. Writes the face's row and its list's header.
	class DrawFamilyFaceWrite
	{
	public:
		std::span<const std::byte> commitRow;
		RenderGraph::BufferRef listRef;
		bool drawn = false;
		std::span<std::byte> row;
		std::span<std::byte> header;
	};
}

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kDrawFamilies = static_cast<std::size_t>(Api::DrawFamily::Count);

	// Where a family's face values sit in the face latch, after the face block and earlier families in family order.
	struct DrawFamilyFaceLayout
	{
		std::uint32_t rowInFace = 0, headerInFace = 0;
	};

	using DrawFamilySet = std::array<Api::DrawFamilyContribution, kDrawFamilies>;

	// Fatal if a family is missing.
	void ResolveDrawFamilies(const DrawFamilySet& a_registered);
	const DrawFamilySet& DrawFamilies();
	inline const Api::DrawFamilyContribution& DrawFamilyOf(Api::DrawFamily a_family) { return DrawFamilies()[static_cast<std::size_t>(a_family)]; }
	// Whether the family writes IDs in the Z-prepass, in a raster pass of its own, and its feature's resolve pass is its colour.
	inline bool Resolves(std::size_t a_family) { return DrawFamilies()[a_family].program.build == Api::DrawFamilyBuild::VisibilityThenResolve; }
	// The family whose program uses a_shaderType, or Count.
	Api::DrawFamily DrawFamilyOfShader(std::uint8_t a_shaderType);
	const DrawFamilyFaceLayout& DrawFamilyFacePlace(std::size_t a_family);
	// Bytes of a trees view's face latch values, rounded to 256.
	std::uint32_t DrawFamilyFaceBytes();
	inline bool DrawFamilyHasFaces(Api::DrawFamily a_family) { return DrawFamilyOf(a_family).faces.face; }

	// Render thread, at the frame requests, in family order.
	void ServeDrawFamilies(std::uint32_t a_frame);
}
