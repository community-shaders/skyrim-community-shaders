#pragma once

// The pass of an engine draw family whose draws share their targets: each latched draw once, in the engine's order, with its own program
// and push block. A family with more to do per draw has a pass of its own and shares DescOf.

#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace SceneRenderer::Family
{
	/** @brief What a pass draws into, and the key of its client's registration. */
	struct DrawTargets
	{
		std::vector<FrameAnchors::Texture> colours;
		FrameAnchors::Texture depth;  // empty: no depth target

		bool operator==(const DrawTargets&) const = default;
	};

	template <class Run>
	struct DrawClient : ClientState<Run>
	{
		std::int32_t order = 0;                              // among its anchor's passes
		bool repeats = false;                                // FrameAnchors::ClientDesc::repeats
		std::function<void(org::PassBuilder&)> declareMore;  // what the pass declares beside the targets and inputs. May be empty
		// By run, because the pass may record after the render thread published the next one.
		RunDraws<Run> draws;
	};

	/** @brief The run whose commit is running. Render thread. */
	inline org::RunRef CommittingRun() { return org::host::CurrentRun(*RenderGraphRuntime::Get().Host()); }

	/** @brief a_draw's viewport, stencil reference and counts, which come from the gate its commit opened. Its targets, constants and name are the caller's. */
	template <class Draw>
	RasterProgram::DrawDesc DescOf(const Draw& a_draw, const DrawStorage& a_storage, std::uint32_t a_index)
	{
		const auto& [rect, depthRange] = a_draw.viewport;
		RasterProgram::DrawDesc desc{ .viewport = { .x = rect[0], .y = rect[1], .width = rect[2], .height = rect[3], .minDepth = depthRange[0], .maxDepth = depthRange[1] },
			.indirect = &a_storage.gate->Latch(),
			.indirectOffset = a_storage.gate->Offset(a_index) };
		if constexpr (requires { a_draw.stencilRef; })
			desc.stencilReference = a_draw.stencilRef;
		return desc;
	}

	struct DrawPassBindings
	{
		::SharedConstants::Bindings shared;
		std::vector<org::DeclaredViewToken> colours;
		std::optional<org::DeclaredViewToken> depth;
	};

	/**
	 * @brief Traits has Run, Block (the push block, whose member shared, if it has one, gets CS's shared constants), kDebugName,
	 * Constants(draw), what the latch holds of a draw, and Fill(block, run, latch, runRef, offset) for the draw latched at offset.
	 */
	template <class Traits>
	class DrawPass final :
	    public org::TypedRenderGraphPass<DrawPass<Traits>, std::shared_ptr<const DrawClient<typename Traits::Run>>, DrawPassBindings>
	{
		using Client = DrawClient<typename Traits::Run>;
		using Frame = std::shared_ptr<const Client>;

	public:
		static constexpr bool kShared = requires(typename Traits::Block a_block) { a_block.shared; };
		// Record reads only its run's committed draws and latches, and what the client fixed at setup.
		static constexpr bool kRecordOnWorker = true;

		DrawPass(std::shared_ptr<Client> a_client, DrawTargets a_targets) :
			client(std::move(a_client)), targets(std::move(a_targets)) {}

		DrawPassBindings Declare(org::PassBuilder& a_builder)
		{
			DrawPassBindings bindings;
			if constexpr (kShared)
				bindings.shared = ::SharedConstants::Declare(a_builder);
			for (const auto& colour : targets.colours)
				bindings.colours.push_back(a_builder.RenderTarget(colour).View());
			if (targets.depth)
				bindings.depth = a_builder.DepthReadWrite(targets.depth).View();
			client->inputs.Declare(a_builder);
			if (client->declareMore)
				client->declareMore(a_builder);
			return bindings;
		}

		// The pass reads its run at execution, so a kept recording stays current.
		void Revision(std::vector<std::uint64_t>&) const {}

		Frame Prepare(const DrawPassBindings&, const org::PassPrepareContext&) const
		{
			return client;
		}

		static bool SkipsAtExecution(const DrawPassBindings&, const Frame& a_client, const org::PassRecordContext& a_recording)
		{
			return a_client->draws.Skips(a_recording.Run());
		}

		static void Record(const DrawPassBindings& a_bindings, const Frame& a_client, org::PassRecordContext& a_recording)
		{
			using Latched = std::remove_cvref_t<decltype(Traits::Constants(std::declval<const typename Traits::Run&>().draws.front()))>;
			const org::RunRef latchRun = a_recording.Run();
			const auto committed = a_client->draws.Find(latchRun);
			if (!committed)
				return;
			const auto& run = *committed->run;
			const auto& storage = *committed->storage;
			std::vector<RasterProgram::Colour> colours;
			for (const auto& colour : a_bindings.colours)
				colours.push_back({ .view = &colour });
			const RasterProgram::Depth depth{ .view = a_bindings.depth ? &*a_bindings.depth : nullptr, .readOnly = false };
			typename Traits::Block block{};
			if constexpr (kShared)
				block.shared = ::SharedConstants::Index(a_recording, a_bindings.shared);
			// Consecutive draws share one rendering pass.
			RasterProgram::PassRun passes(a_recording);
			for (std::uint32_t i = 0; i < run.draws.size(); ++i) {
				const auto& draw = run.draws[i];
				if (!draw.program)
					continue;
				Traits::Fill(block, run, *storage.latch, latchRun, i * static_cast<std::uint32_t>(sizeof(Latched)));
				auto desc = DescOf(draw, storage, i);
				desc.colours = colours;
				desc.depth = a_bindings.depth ? &depth : nullptr;
				desc.constants = ShaderBindings::Data(block);
				desc.debugName = Traits::kDebugName;
				static_cast<const RasterProgram*>(draw.program.get())->Draw(passes, desc);
			}
		}

	private:
		std::shared_ptr<Client> client;
		DrawTargets targets;
	};

	/** @brief Main thread, at setup: Client::Declare for a client drawn by DrawPass<Traits>. a_targets gives the registration's targets. */
	template <class Traits, class View>
	void DeclareDraws(Client<typename Traits::Run, View>& a_clients, View a_view, std::shared_ptr<DrawClient<typename Traits::Run>> a_client,
		::RenderGraph::Frame::Dependencies a_dependencies, std::function<std::optional<DrawTargets>(const ::RenderGraph::Frame::Inputs&)> a_targets)
	{
		a_clients.template Declare<DrawTargets>(a_view, a_client, std::move(a_dependencies), std::move(a_targets),
			[client = a_client](const DrawTargets& a_key, FrameAnchors::ClientDesc& a_desc) {
				if (std::ranges::any_of(a_key.colours, [](const auto& a_colour) { return !a_colour; })) {
					logger::error("[DCLF] a target cannot be imported for the {} client", client->id);
					return false;
				}
				a_desc.id = client->id;
				a_desc.sharedConstants = DrawPass<Traits>::kShared;
				a_desc.repeats = client->repeats;
				a_desc.passes.push_back({ .name = client->id + ".draws",
					.anchor = client->anchor,
					.order = client->order,
					.kind = FrameAnchors::PassKind::Render,
					.make = [client, targets = a_key]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<DrawPass<Traits>>(client, targets); },
					.atExecution = true });
				a_desc.commit = [client](const FrameAnchors::Point&) { client->draws.Commit(client->id, CommittingRun(), client->Current(), &Traits::Constants); };
				logger::info("[DCLF] the {} client is made (published inputs it may read: {})", client->id, client->inputs.Describe());
				return true;
			});
	}
}
