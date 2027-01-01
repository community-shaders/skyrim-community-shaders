#pragma once

// First, since it gives the checks of PassRuns.h CS's vector types.
#include "RenderGraph/ConstantFields.h"

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RasterProgram.h"

#include <ORGModuleServices/Passes/LatchCopyPass.h>
#include <ORGModuleServices/Passes/PassList.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GraphResources
{
	class Resource;
}

using ComputeProgram = org::services::ComputeProgram;

namespace RenderGraph
{
	class RunGate;
}

/**
* @brief Passes for frame anchor clients, made from plain descriptions, so that a port lists its steps instead of writing pass classes.
* Fill a Builder in the client's make, and call its Finish last:
*
*     Builder builder(FrameAnchors::Anchor::PostComposite, "cs.my-feature");
*     builder.Add(Dispatch{ .name = "blur",
*         .program = program.Get(),
*         .bindings = { Bind::Srv(input), Bind::Uav(*output), Bind::Constants<BlurConstants>() },  // in the order of the shader's list
*         .prepare = [](Run<BlurConstants>& a_run) { a_run.Dispatch({ .Radius = Radius() }, Util::RenderDispatchCount()); } });
*     builder.Finish(a_client);
*
* The descriptions and what makes passes of them are OMS's: Bind, Draw, Dispatch, Copy, Clear and Custom are in its Passes/PassList.h, and
* what a prepare takes is in Passes/PassRuns.h. This gives them to a client of the frame anchors.
*
* A prepare runs on the render owner, in the client's commit, on every run the client is active in. It may read adopted settings, snapshot
* blocks and what the render side owns, but not engine memory. A client can write its values itself instead, with Bind::Latch(offset), the
* gate fields and a commit, and end with TakeOrFatal. One client may mix both, one form per pass.
*
* A Clear is for per-run behaviour, such as a reset a user asked for; a version's first contents are its Birth (Frame/Birth.h).
*/
namespace RenderGraph::AnchorPasses
{
	using org::services::LatchPart;
	using org::services::passes::Bind;
	using org::services::passes::Clear;
	using org::services::passes::ClearRun;
	using org::services::passes::Copy;
	using org::services::passes::CopyRun;
	using org::services::passes::Custom;
	using org::services::passes::Dispatch;
	using org::services::passes::Draw;
	using org::services::passes::DrawRun;
	using org::services::passes::Groups;
	using org::services::passes::kAllMips;
	using org::services::passes::NoConstants;
	using org::services::passes::PassResource;
	using org::services::passes::PerRun;
	using org::services::passes::RecordRun;
	using org::services::passes::Run;

	/** @brief org::services::MakeLatchCopyPass. */
	std::shared_ptr<org::RenderPass> MakeLatchCopy(std::vector<LatchPart> a_parts, std::shared_ptr<const org::LatchBlock> a_latch,
		std::shared_ptr<const RunGate> a_gate = {}, std::uint32_t a_entry = 0);

	/** @brief A twin's slot when it is versioned, else its graph resource. */
	FrameAnchors::Texture TextureOf(const GraphResources::Resource& a_twin);

	Clear ClearOf(std::string a_name, const GraphResources::Resource& a_twin, std::array<float, 4> a_value = {}, std::optional<std::uint32_t> a_gate = {});

	/** @brief The size is baked in, so a resize needs a new registration. */
	Copy CopyOf(std::string a_name, const GraphResources::Resource& a_source, const GraphResources::Resource& a_target, std::uint32_t a_width,
		std::uint32_t a_height);

	/** @brief One client's passes for one anchor: a PassList whose result goes to a ClientDesc. */
	class Builder : private org::services::passes::PassList
	{
	public:
		/** @brief a_prefix is the client's id. a_latch and a_gate are for passes that a commit of the client's own feeds. */
		Builder(FrameAnchors::Anchor a_anchor, std::string a_prefix, std::int32_t a_orderBase = 0, std::shared_ptr<const org::LatchBlock> a_latch = {},
			std::shared_ptr<const RunGate> a_gate = {});

		using PassList::Add;
		using PassList::EachRun;
		using PassList::Fail;
		using PassList::Failed;
		using PassList::Failure;

		/** @brief Whether the client has to set ClientDesc::sharedConstants. */
		bool ReadsSharedConstants() const { return ReadsShared(); }

		/**
		* @brief Hands the passes to the client. Call it last: it adds to the commit and registerResources that the client has. It fills in id,
		* passes and sharedConstants, and registers the graph resources that the passes name. Register others yourself, such as those only a
		* Custom declares. The prepares run after the client's own commit, in the order of the passes. A failed builder is fatal.
		*/
		void Finish(FrameAnchors::ClientDesc& a_client);

		/** @brief For a caller that handles Failed(). Others use TakeOrFatal. A pass with a prepare needs Finish, and is fatal here. */
		std::vector<FrameAnchors::PassDesc> Take();

		/** @brief For the ClientDesc::passes of a client with a commit of its own. A failed builder is fatal. */
		std::vector<FrameAnchors::PassDesc> TakeOrFatal(std::string_view a_area);

	private:
		FrameAnchors::Anchor anchor;
	};

	/** @brief The words a_bindings take, for a program's constantWords. */
	std::uint32_t WordCount(const std::vector<Bind>& a_bindings);

	/** @brief Defines as programs take them. ASCII only. */
	std::vector<std::pair<std::wstring, std::wstring>> Defines(const std::vector<std::pair<std::string, std::string>>& a_defines);

	/** @brief Render thread, at CS's setup, before any client adds a copy. Queues the depth copy programs. */
	void QueuePrograms();
}
