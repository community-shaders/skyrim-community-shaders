#include "EnginePorts/Targets/DisplayFill.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/RunGate.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace RenderGraph::Engine::Targets::DisplayFill
{
	namespace
	{
		// Open entries leave a copy out, so a frame that opens none has both.
		constexpr std::uint32_t kNoColour = 0;
		constexpr std::uint32_t kNoDepth = 1;
		constexpr std::uint32_t kEntries = 2;

		struct State
		{
			std::shared_ptr<RunGate> gate = RunGate::Create("Engine::DisplayFill", kEntries);
			Frame::OneShot depth{ "the display depth's first copy", [] { return DisplayDepth().Version(); } };
			std::string client;  // the last client that took the copies. Only one of its kind is declared

			State() { depth.Request(); }
		};

		State& Fill()
		{
			static State state;
			return state;
		}
	}

	void Declare()
	{
		constexpr const char* kClientId = "cs.engine.display-fill";
		static const auto s_client = Frame::DeclareClient(kClientId, [](FrameAnchors::ClientDesc& a_client) {
			Add(a_client, kClientId, 0, true);
			a_client.commit = [](const FrameAnchors::Point&) { Commit(); };
			return true;
		});
	}

	FrameAnchors::Texture SceneDepth(bool a_worldAtDisplaySize)
	{
		return a_worldAtDisplaySize ? Slot(Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN))) : DisplayDepth();
	}

	void Add(FrameAnchors::ClientDesc& a_client, std::string_view a_id, std::int32_t a_order, bool a_colour)
	{
		auto& fill = Fill();
		const auto main = Slot(Colour(static_cast<std::uint32_t>(RE::RENDER_TARGET::kMAIN)));
		const auto depth = Slot(Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)));
		if (!main || !depth || !DisplayColour() || !DisplayDepth())
			RenderGraph::Fatal("engine targets", "the display pair or kMAIN is not declared, so nothing after the upscale has the scene");
		AnchorPasses::Builder builder(FrameAnchors::Anchor::Upscale, std::string(a_id), a_order, nullptr, fill.gate);
		if (a_colour)
			builder.Add(AnchorPasses::Copy{ .name = "colour", .source = main, .target = DisplayColour(), .skipGate = kNoColour, .mayNotWrite = true });
		builder.Add(AnchorPasses::Copy{ .name = "depth", .source = depth, .target = DisplayDepth(), .skipGate = kNoDepth, .mayNotWrite = true });
		for (auto& pass : builder.TakeOrFatal("engine targets"))
			a_client.passes.push_back(std::move(pass));
		fill.client = a_id;
	}

	void Commit()
	{
		auto& fill = Fill();
		if (fill.depth.Due())
			fill.depth.Take();
		else
			fill.gate->OpenDispatch(kNoDepth, 1);
	}

	void ColourDrawn()
	{
		auto& fill = Fill();
		FrameAnchors::StageInputs(fill.client, [&] { fill.gate->OpenDispatch(kNoColour, 1); });
	}
}
