#include "Features/HDRDisplay/HDRDisplayPasses.h"

#include <winrt/base.h>

#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/SegmentId.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"
#include "Util.h"
#include "Utils/Logging.h"

#include <array>
#include <optional>
#include <utility>

namespace
{
	namespace Vars = RenderGraph::Frame::Vars;

	/** @brief Null before the declaration. */
	RenderGraph::Frame::DeclaredTexture2D& Twin(HDRDisplayPasses::Texture a_texture)
	{
		static std::array<RenderGraph::Frame::DeclaredTexture2D, static_cast<std::size_t>(HDRDisplayPasses::Texture::Count)> s_twins;
		return s_twins[static_cast<std::size_t>(a_texture)];
	}

	constexpr const char* kClientId = "cs.hdr";
	constexpr const char* kShader = "HDRDisplay/HDROutputCS.hlsl";
	// The shader's numthreads.
	constexpr std::uint32_t kGroupSize = 8;
	constexpr std::int32_t kOrderBase = 100;

	using ShaderBindings::Handle;

	// In HDR_OUTPUT_RESOURCES order.
	struct OutputBlock
	{
		SharedConstants::Handles shared;
		Handle scene, ui, output;
		ShaderBindings::Latch perFrame;
	};
	static_assert(sizeof(OutputBlock) == 32, "matches the shader's push block (validate-shaders.py reports 32 bytes)");

	struct CompositeKey
	{
		Vars::Extent2D display{};
		FrameAnchors::Texture backBuffer;  // empty before the target set took the back buffer
		bool operator==(const CompositeKey&) const = default;
	};
}

struct HDRDisplayPasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	RenderGraph::Frame::DeclaredClientOf<const CompositeKey> client;
	HDRDisplay::HDROutputConstants constants{};  // the next run's
	Util::ReasonLog lagReasons{ "[ORG] HDR Display" };
};

HDRDisplayPasses::HDRDisplayPasses() = default;
HDRDisplayPasses::~HDRDisplayPasses() = default;

namespace
{
	void MakeComposite(HDRDisplayPasses::Impl& a_state, const CompositeKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		using Texture = HDRDisplayPasses::Texture;
		using namespace RenderGraph::AnchorPasses;
		const auto& self = HDRDisplayPasses::Get();
		const auto scene = self.Slot(Texture::Scene), output = self.Slot(Texture::Output), ui = self.Slot(Texture::Ui);
		// Each pass has a prepare, since the UI stage runs the ungated ones on every frame.
		Builder builder(FrameAnchors::Anchor::HDROutput, kClientId, kOrderBase);
		builder.Add(Dispatch{ .name = "output",
			.program = a_state.program.Get(),
			.bindings = { Bind::Shared(), Bind::Srv(scene), Bind::Srv(ui), Bind::Uav(output), Bind::Latch<HDRDisplay::HDROutputConstants>() },
			.prepare = [&a_state](Run<HDRDisplay::HDROutputConstants>& a_run) {
				const auto& display = Vars::Adopted(Vars::DisplaySize());
				a_run.Dispatch(a_state.constants, { HDRDisplayPasses::Groups(display.width), HDRDisplayPasses::Groups(display.height) });
			} });
		if (a_key.backBuffer)
			builder.Add(Copy{ .name = "back-buffer", .source = output, .target = a_key.backBuffer, .prepare = [](CopyRun& a_run) { a_run.Copy(); } });
		builder.Add(Clear{ .name = "ui-clear", .target = ui, .prepare = [](ClearRun& a_run) { a_run.Clear(); } });
		builder.Finish(a_client);
		logger::info("[ORG] HDR Display: the composite is registered for the next revision ({}x{}, back buffer copy {})", a_key.display.width,
			a_key.display.height, a_key.backBuffer ? "on the graph" : "not on the graph");
	}
}

namespace
{
	/** @brief The persistent, published textures. Their readers run only on HDR frames, so with HDR off each is one texel. */
	void DeclareTextures()
	{
		using Texture = HDRDisplayPasses::Texture;
		using GraphResources::Export;
		struct Row
		{
			Texture texture;
			const char* name;
			DXGI_FORMAT format;
			Export d3d11 = Export::None;
			RenderGraph::Frame::Birth birth = {};
		};
		// The composite is copied into the back buffer, and a copy needs equal formats. The UI is SDR, and 8 bits round its near-black edges to zero.
		// It is drawn over what the last composite cleared, so a new version is born clear.
		const Row rows[] = {
			{ Texture::Scene, "HDR::HdrTexture", DXGI_FORMAT_R16G16B16A16_FLOAT },
			{ Texture::Output, "HDR::OutputTexture", RenderGraph::Engine::Targets::FramebufferFormat() },
			{ Texture::Ui, "HDR::UiTexture", DXGI_FORMAT_R8G8B8A8_UNORM, Export::RTV, RenderGraph::Frame::Birth::Zero() },
		};
		for (const auto& row : rows) {
			const D3D11_TEXTURE2D_DESC desc{ .Width = 1,
				.Height = 1,
				.MipLevels = 1,
				.ArraySize = 1,
				.Format = row.format,
				.SampleDesc = { .Count = 1 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS };
			auto& twin = Twin(row.texture);
			twin = RenderGraph::Frame::DeclareTexture2D(row.name, RenderGraph::Frame::DisplaySized(desc),
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = row.d3d11, .birth = row.birth }, RenderGraph::Frame::ExistsWhen(Vars::HdrEnabled()));
			if (!twin->Versioned())
				RenderGraph::Fatal(HDRDisplayPasses::kName, fmt::format("{} could not be declared on the render graph", row.name));
			PublishedResources::Publish(*twin);
		}
	}
}

void HDRDisplayPasses::Setup()
{
	if (!BeginSetup())
		return;
	DeclareTextures();
	auto state = std::make_unique<Impl>();
	state->program = RenderGraph::Programs::Queue("HDRDisplay", ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<OutputBlock>() });
	impl = std::move(state);

	using RenderGraph::Frame::DependsOn;
	impl->client = RenderGraph::Frame::DeclareClient<CompositeKey, const CompositeKey>(
		kClientId, DependsOn(Vars::DisplaySize(), Vars::HdrEnabled()),
		[](const RenderGraph::Frame::Inputs& a_in) -> std::optional<CompositeKey> {
			// Registered whatever the HDR state, so an HDR switch never leaves a frame without its registration.
			return CompositeKey{ a_in.Get(Vars::DisplaySize()), RenderGraph::Engine::UiTargets::Current(a_in).backBuffer };
		},
		[](const CompositeKey& a_key, FrameAnchors::ClientDesc& a_client) {
			MakeComposite(*Get().impl, a_key, a_client);
			return std::make_shared<const CompositeKey>(a_key);
		},
		[](const CompositeKey& a_key, const CompositeKey&) {
			logger::info("[ORG] HDR Display composes on the render graph from this frame ({}x{}, back buffer copy {})", a_key.display.width,
				a_key.display.height, a_key.backBuffer ? "on the graph" : "not on the graph");
		});
}

ID3D11Texture2D* HDRDisplayPasses::UiTexture() const
{
	const auto& twin = Twin(Texture::Ui);
	return twin ? twin->D3D11() : nullptr;
}

FrameAnchors::Texture HDRDisplayPasses::Slot(Texture a_texture) const
{
	const auto& twin = Twin(a_texture);
	return twin ? FrameAnchors::Texture(twin->Name(), twin->Versioned()) : FrameAnchors::Texture();
}

void HDRDisplayPasses::Compose(const HDRDisplay::HDROutputConstants& a_constants)
{
	if (!IsActive())
		return;

	auto& state = *impl;
	// The setup build holds the registration, so every frame has one.
	const auto held = state.client.Adopted();
	if (!held)
		Fatal("an HDR frame has no adopted composite");
	if (!held->backBuffer)
		Fatal("the composite has no kFRAMEBUFFER slot to copy into");
	// A stage that runs an older schedule than the client lags: this frame composes nothing. One that never will is fatal.
	const auto place = FrameAnchors::Place(kClientId, FrameAnchors::Anchor::HDROutput);
	if (!place.draws) {
		if (!place.MayLag())
			Fatal(fmt::format("the UI stage will never hold the composite ({})", FrameAnchors::ReasonName(place.reason)));
		state.lagReasons.Report(fmt::format("this frame composes nothing (the UI stage lags: {})", FrameAnchors::ReasonName(place.reason)));
		return;
	}
	state.constants = a_constants;
	const auto ran = FrameAnchors::Run(FrameAnchors::Anchor::HDROutput);
	if (!ran)
		Fatal(fmt::format("the HDROutput anchor did not run its scheduled composite (status {})", static_cast<int>(ran.status)));
}

RenderGraph::AnchorPasses::Dispatch HDRDisplayPasses::CleanComposite(std::string a_name, FrameAnchors::Texture a_target, std::uint32_t a_latchOffset,
	std::uint32_t a_gate) const
{
	using RenderGraph::AnchorPasses::Bind;
	if (!impl)
		Fatal("a composite without the UI is asked for before setup");
	// The shader skips the UI texture with omitUI set, but its binding still needs a handle.
	return { .name = std::move(a_name),
		.program = impl->program.Get(),
		.bindings = { Bind::Shared(), Bind::Srv(Slot(Texture::Scene)), Bind::Srv(Slot(Texture::Ui)), Bind::Uav(std::move(a_target)), Bind::Latch(a_latchOffset) },
		.gate = a_gate };
}

HDRDisplay::HDROutputConstants HDRDisplayPasses::CleanConstants()
{
	auto constants = globals::features::hdrDisplay.FrameHDRData();
	constants.omitUI = 1.0f;
	return constants;
}

std::uint32_t HDRDisplayPasses::Groups(std::uint32_t a_extent)
{
	return Util::DivideRoundUp(a_extent, kGroupSize);
}
