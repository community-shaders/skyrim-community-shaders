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

		std::atomic<org::GraphHost*> arenaHost{ nullptr };  // set by Install
	}

	std::string Describe(Span a_span)
	{
		if (a_span.Empty())
			return "none (nothing uses it yet)";
		const auto name = [](std::uint32_t a_position) -> std::string { return Recipes::StageName(static_cast<StageId>(a_position)); };
		return a_span.first == a_span.last ? name(a_span.first) : fmt::format("{} to {}", name(a_span.first), name(a_span.last));
	}

	void Install(org::GraphHost& a_host)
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
		arenaHost.store(&a_host, std::memory_order_release);
		logger::info(
			"[ORG] frame arena: epochs by their place in the frame (CS stages' transients share one arena by it; every graph counts for "
			"the frame transients' derived spans): {}",
			list);
	}

	std::optional<std::pair<std::string, Span>> FrameTransientOf(std::string_view a_name)
	{
		const auto* host = arenaHost.load(std::memory_order_acquire);
		if (!host)
			return std::nullopt;
		const auto found = host->FrameTransientOf(a_name);
		if (!found)
			return std::nullopt;
		return std::pair{ found->label, Span{ found->span.first, found->span.last } };
	}
}
