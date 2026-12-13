#include "RenderGraph/Frame/Transients.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Host/HostFramePlacement.h>
#include <Render/RenderGraph/FrameAliasArena.h>
#include <Resources/PixelBuffer.h>

#include <atomic>

namespace RenderGraph::Frame::Transients
{
	namespace
	{
		using Recipes::StageId;

		constexpr std::uint32_t Pos(StageId a_stage) { return static_cast<std::uint32_t>(a_stage); }

		struct State
		{
			std::atomic<bool> on{ false };
			org::GraphHost* host = nullptr;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		Span FromAlias(org::AliasSpan a_span) { return { a_span.first, a_span.last }; }

		/** @brief Native mode with CS stages. Set by Install. */
		bool On() { return Get().on.load(std::memory_order_acquire); }
	}

	std::string Describe(Span a_span)
	{
		if (a_span.Empty())
			return "none (nothing uses it yet)";
		const auto name = [](std::uint32_t a_position) -> std::string { return Recipes::StageName(static_cast<StageId>(a_position)); };
		return a_span.first == a_span.last ? name(a_span.first) : fmt::format("{} to {}", name(a_span.first), name(a_span.last));
	}

	bool Install(org::GraphHost& a_host)
	{
		// Every world recipe epoch gets a position, DCLF's too, since they bind the G-buffer from the Z-prepass to first person.
		// Only CS's stages put their own transients in the arena, since DCLF's epochs run a varying number of times a frame.
		std::vector<org::FramePosition> positions;
		std::string list;
		for (const auto& entry : Recipes::PositionedEpochs()) {
			const bool own = entry.owner == Recipes::Owner::Cs;
			positions.push_back({ entry.epoch, Pos(entry.stage), own });
			list += fmt::format("{}{} (epoch {}, position {}{})", list.empty() ? "" : ", ", Recipes::StageName(entry.stage), entry.epoch, Pos(entry.stage),
				own ? "" : ", shared arena");
		}
		a_host.SetFramePositions(std::move(positions));
		auto& state = Get();
		state.host = &a_host;
		state.on.store(true, std::memory_order_release);
		logger::info("[ORG] frame arena: epochs by their place in the frame (CS stages' transients share one arena by it; every graph counts for "
					 "the frame transients' derived spans): {}",
			list);
		return true;
	}

	std::optional<std::pair<std::string, Span>> FrameTransientOf(std::string_view a_name)
	{
		auto& state = Get();
		if (!On() || !state.host)
			return std::nullopt;
		const auto found = state.host->FrameTransientOf(a_name);
		if (!found)
			return std::nullopt;
		return std::pair{ found->label, FromAlias(found->span) };
	}
}

