#include "DeferredClears.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"

#include <Render/PassBuilders.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.deferred.clears";

	// CS's G-buffer: slots 2-7 of Deferred::kTargets.
	constexpr std::array<RE::RENDER_TARGET, 6> kTargets{ NORMALROUGHNESS, ALBEDO, SPECULAR, REFLECTANCE, MASKS, MASKS2 };

	constexpr std::int32_t kOrder = std::numeric_limits<std::int32_t>::max();

	/** @brief Draws nothing. The composite reads zero as no surface: no reflection, no vertex AO. */
	bool MakeClient(FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		std::vector<PassResource> targets;
		for (const auto target : kTargets) {
			targets.emplace_back(FrameAnchors::EngineTexture(FrameAnchors::Colour(target)));
			if (!targets.back())
				RenderGraph::Fatal(DeferredClears::kName, fmt::format("GBuffer target {} cannot be imported", static_cast<std::uint32_t>(target)));
		}
		using Views = std::array<org::DeclaredViewToken, kTargets.size()>;
		Builder builder(FrameAnchors::Anchor::Prepass, kClientId, kOrder);
		builder.Add(Custom{ .name = "gbuffer",
			.kind = FrameAnchors::PassKind::Render,
			.declare = [targets](org::PassBuilder& a_pass) {
				Views views{};
				for (std::size_t i = 0; i < views.size(); ++i)
					views[i] = a_pass.RenderTarget(targets[i]).View();
				return views; },
			.prepare = [](RecordRun<>& a_run) { a_run.Record(); },
			.record = [](const Views& a_targets, const FrameAnchors::Texture::Size& a_size, org::PassRecordContext& a_recording) {
				std::array<rhi::ColorAttachment, kTargets.size()> colours{};
				for (std::size_t i = 0; i < colours.size(); ++i) {
					auto& attachment = colours[i];
					attachment.rtv = a_recording.View(a_targets[i]);
					attachment.resource = a_recording.Resolve(a_targets[i]).GetHandle();
					attachment.loadOp = rhi::LoadOp::Clear;
					attachment.storeOp = rhi::StoreOp::Store;
					attachment.clear.type = rhi::ClearValueType::Color;
					std::ranges::fill(attachment.clear.rgba, 0.0f);
				}
				rhi::PassBeginInfo begin{};
				begin.colors = { colours.data(), static_cast<std::uint32_t>(colours.size()) };
				begin.width = a_size.width;
				begin.height = a_size.height;
				begin.debugName = "Deferred GBuffer clears";
				auto& commands = a_recording.Commands();
				commands.BeginPass(begin);
				commands.EndPass(); },
			.kept = true,
			.sized = targets });
		builder.Finish(a_client);
		return true;
	}
}

struct DeferredClears::Impl
{
	RenderGraph::Frame::DeclaredClient client;
};

DeferredClears::DeferredClears() = default;
DeferredClears::~DeferredClears() = default;

void DeferredClears::Setup()
{
	if (!BeginSetup())
		return;
	auto next = std::make_unique<Impl>();
	next->client = RenderGraph::Frame::DeclareClient(kClientId, &MakeClient);
	impl = std::move(next);

	logger::info("[ORG] Deferred clears: the GBuffer targets are cleared at the Prepass anchor");
}
