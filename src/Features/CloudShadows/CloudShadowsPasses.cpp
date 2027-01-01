#include "Features/CloudShadows/CloudShadowsPasses.h"

#include "Features/CloudShadows.h"
#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"

#include <Render/PassBuilders.h>

#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.cloud-shadows";
	constexpr std::uint32_t kFaces = 6;
}

struct CloudShadowsPasses::Impl
{
	RenderGraph::Frame::DeclaredTexture2D total, occlusion;
	UINT width = 0;

	// Until a run that does them was submitted.
	bool clearPending = false;
	bool copyPending = false;
};

namespace
{
	/** @brief Not in Impl, since its functions hold the Impl. */
	RenderGraph::Frame::DeclaredClient& CopyClient()
	{
		static RenderGraph::Frame::DeclaredClient s_client;
		return s_client;
	}

	std::array<RenderGraph::Frame::DeclaredTexture2D, CloudShadows::kMaxCloudLayers>& Layers()
	{
		static std::array<RenderGraph::Frame::DeclaredTexture2D, CloudShadows::kMaxCloudLayers> s_layers;
		return s_layers;
	}

	/** @brief A face keeps its clouds until a later frame draws it, so the cubemap is kept across frames. */
	RenderGraph::Frame::DeclaredTexture2D MakeCube(std::string a_name, const D3D11_TEXTURE2D_DESC& a_desc)
	{
		auto cube = RenderGraph::Frame::DeclareTexture2D(std::move(a_name), RenderGraph::Frame::Dependencies{}, [a_desc](const RenderGraph::Frame::Inputs&) { return a_desc; }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .birth = RenderGraph::Frame::Birth::Zero() });
		PublishedResources::Publish(*cube);
		return cube;
	}
}

bool CloudShadowsPasses::HasLayers()
{
	return static_cast<bool>(Layers()[0]);
}

std::string CloudShadowsPasses::PublishedLayerId(int a_layer)
{
	if (a_layer < 0 || a_layer >= CloudShadows::kMaxCloudLayers || !Layers()[a_layer])
		return {};
	return Layers()[a_layer]->Name();
}

FrameAnchors::Texture CloudShadowsPasses::ImportTotal() const
{
	return impl ? RenderGraph::AnchorPasses::TextureOf(*impl->total) : FrameAnchors::Texture{};
}

FrameAnchors::Texture CloudShadowsPasses::ImportLayer(int a_layer)
{
	if (a_layer < 0 || a_layer >= CloudShadows::kMaxCloudLayers || !Layers()[a_layer])
		return nullptr;
	return RenderGraph::AnchorPasses::TextureOf(*Layers()[a_layer]);
}

void CloudShadowsPasses::Setup(const D3D11_TEXTURE2D_DESC& a_reflections)
{
	if (!BeginSetup())
		return;
	D3D11_TEXTURE2D_DESC desc{ .Width = a_reflections.Width,
		.Height = a_reflections.Height,
		.MipLevels = 1,
		.ArraySize = a_reflections.ArraySize,
		.Format = DXGI_FORMAT_R8_UNORM,
		.SampleDesc = { .Count = 1 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE,
		.MiscFlags = a_reflections.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE };
	auto next = std::make_shared<Impl>();
	next->width = desc.Width;
	next->occlusion = MakeCube(std::string(kOcclusionId), desc);
	desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
	next->total = MakeCube(std::string(kTotalId), desc);
	// Only Physical Sky's relighting of a cloud reads one layer's shadow.
	const bool layers = globals::features::physicalSky.loaded;
	for (int layer = 0; layers && layer < CloudShadows::kMaxCloudLayers; ++layer)
		Layers()[layer] = MakeCube(fmt::format("CloudShadows::Layer[{}]", layer), desc);

	// The engine makes its reflection cubemap once a session.
	const UINT layerEdge = next->width;
	CopyClient() = RenderGraph::Frame::DeclareClient<std::uint32_t>(
		kClientId, RenderGraph::Frame::DependsOn(RenderGraph::Frame::Vars::ReflectionCubemap()),
		[layerEdge](const RenderGraph::Frame::Inputs& a_in) -> std::optional<std::uint32_t> {
			// Zero before the engine's targets raised it.
			const std::uint32_t edge = a_in.Get(RenderGraph::Frame::Vars::ReflectionCubemap()).size;
			return edge ? edge : layerEdge;
		},
		[next](const std::uint32_t& a_edge, FrameAnchors::ClientDesc& a_client) {
			if (a_edge != next->width)
				RenderGraph::Fatal(kName, fmt::format("the reflection cubemap is {} wide, but the cloud occlusion was made {} wide", a_edge, next->width));
			using namespace RenderGraph::AnchorPasses;
			const auto total = TextureOf(*next->total);
			Builder builder(FrameAnchors::Anchor::ReflectionsPrepass, kClientId);
			// Empties every face of the cubemap of all clouds. The builder's Clear needs a UAV.
			builder.Add(Custom{ .name = "clear",
				.kind = FrameAnchors::PassKind::Render,
				.declare = [total](org::PassBuilder& a_pass) {
					std::array<org::DeclaredViewToken, kFaces> faces{};
					for (std::uint32_t face = 0; face < kFaces; ++face)
						faces[face] = a_pass.RenderTarget(total, org::RtvView{ UINT32_MAX, 0, face }).View();
					return faces; },
				.prepare = [next](RecordRun<>& a_run) {
					if (!next->clearPending)
						return;
					a_run.Record();
					FrameAnchors::AfterSubmit([next] { next->clearPending = false; }); },
				.record = [edge = next->width](const std::array<org::DeclaredViewToken, kFaces>& a_faces, org::PassRecordContext& a_recording) {
					std::array<rhi::ColorAttachment, kFaces> colours{};
					for (std::uint32_t face = 0; face < kFaces; ++face) {
						colours[face].rtv = a_recording.View(a_faces[face]);
						colours[face].resource = a_recording.Resolve(a_faces[face]).GetHandle();
						colours[face].loadOp = rhi::LoadOp::Clear;
						colours[face].storeOp = rhi::StoreOp::Store;
						colours[face].clear.type = rhi::ClearValueType::Color;
					}
					rhi::PassBeginInfo begin{};
					begin.colors = { colours.data(), kFaces };
					begin.width = begin.height = edge;
					begin.debugName = "Cloud Shadows clear";
					auto& commands = a_recording.Commands();
					commands.BeginPass(begin);
					commands.EndPass(); },
				.kept = true });
			builder.Add(Copy{ .name = "occlusion-copy",
				.source = total,
				.target = TextureOf(*next->occlusion),
				.slices = kFaces,
				.prepare = [next](CopyRun& a_run) {
					if (!next->copyPending)
						return;
					a_run.Copy();
					FrameAnchors::AfterSubmit([next] { next->copyPending = false; });
				} });
			// The anchor runs at every cubemap render.
			a_client.active = [next] { return next->clearPending || next->copyPending; };
			builder.Finish(a_client);
			return true;
		});
	impl = next;
	logger::info("[ORG] Cloud Shadows: the occlusion is copied on the render graph ({}x{}, {} layers)", desc.Width, desc.Height,
		layers ? CloudShadows::kMaxCloudLayers : 0);
}

void CloudShadowsPasses::QueueClear()
{
	if (!IsActive())
		Fatal("a clear was asked for before setup");
	impl->clearPending = true;
}

void CloudShadowsPasses::CancelClear()
{
	if (impl)
		impl->clearPending = false;
}

void CloudShadowsPasses::QueueOcclusionCopy()
{
	if (!IsActive())
		Fatal("an occlusion copy was asked for before setup");
	impl->copyPending = true;
}

CloudShadowsPasses::CloudShadowsPasses() = default;
CloudShadowsPasses::~CloudShadowsPasses() = default;
