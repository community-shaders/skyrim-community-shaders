// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGIBL.h"

#include "Features/DynamicCubemaps.h"
#include "Features/DynamicCubemaps/ORGDynamicCubemaps.h"
#include "Features/IBL.h"
#include "Globals.h"
#include "Utils/Switches.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "RenderGraph/AnchorPasses.h"

#include <Render/OwnedDescriptorBinding.h>
#include <Resources/ExternalTextureResource.h>

namespace
{
	constexpr const char* kClientId = "cs.ibl";
	constexpr const char* kShader = "IBL/DiffuseIBLCS.hlsl";

	// R, G, B texels, each an sh2 in RGBA16F, then the DALC-to-IBL ratio.
	constexpr UINT kShTexels = 4;

	D3D11_TEXTURE2D_DESC ShTextureDesc()
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kShTexels;
		desc.Height = 1;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return desc;
	}

	// In DIFFUSE_IBL_RESOURCES order.
	struct DiffuseIBLBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle envTexture, iblTexture, linearSampler;
	};

	// The environment's projection or clear, then the sky's. Every commit opens both.
	constexpr std::uint32_t kEnvEntry = 0;
	constexpr std::uint32_t kSkyEntry = 1;

	/** @brief An import, or another feature's published texture by id. */
	struct Source
	{
		FrameAnchors::Texture resource;
		std::string_view published;

		explicit operator bool() const { return resource || !published.empty(); }
		bool operator==(const Source&) const = default;
	};

	/** @brief The client's key. A change registers the client again with the next revision. */
	struct ClientKey
	{
		bool sky = false;           // the engine made its reflection cubemap
		bool environment = false;   // the DALC mode reads the environment SH (modes 0 and 1)
		bool envPublished = false;  // Dynamic Cubemaps' cubemap is a published graph texture

		bool operator==(const ClientKey&) const = default;
	};
}

struct ORGIBL::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	org::OwnedDescriptorBinding sampler;
	std::unique_ptr<GraphResources::Texture2D> env;
	std::unique_ptr<GraphResources::Texture2D> sky;
	std::shared_ptr<RenderGraph::RunGate> gate;  // opened by every commit
	RenderGraph::Frame::DeclaredClient client;


	/** @brief The registration for a_key. The passes take their sources from it when they are made. */
	bool MakeClient(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) const
	{
		// The D3D11 path projects a null view, which samples zero, when a source is missing.
		const Source skySource{ a_key.sky ? FrameAnchors::EngineTexture(FrameAnchors::Cubemap(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS)) : FrameAnchors::Texture{}, {} };
		// Only the published twin is read, since an import is not ordered after its producer. Without it the SH is zero.
		const Source envSource{ {}, a_key.envPublished ? ORGDynamicCubemaps::kEnvId : std::string_view{} };
		if (a_key.sky && !skySource.resource)
			logger::warn("[ORG] IBL: the engine's reflection cubemap cannot be imported; the sky SH is zero");
		a_client.id = kClientId;
		// Each projects a cubemap into a 4x1 SH texture, one 16x16 group through its entry, or clears it without a source (recorded
		// at execution, skipping a closed run). The D3D11 path also skips the environment unless the DALC mode reads it, and the
		// last values stay.
		using namespace RenderGraph::AnchorPasses;
		Builder builder(FrameAnchors::Anchor::Prepass, kClientId, a_key.environment ? 0 : 1, {}, gate);
		const auto add = [&](const char* a_name, std::uint32_t a_entry, const Source& a_source, const GraphResources::Texture2D& a_target) {
			if (!a_source) {
				builder.Add(ClearOf(a_name, a_target, {}, a_entry));
				return;
			}
			// A cube view of mip 0, as the D3D11 path samples it.
			builder.Add(Dispatch{ .name = a_name,
				.program = program.Get(),
				.bindings = { Bind::Shared(), a_source.resource ? Bind::Srv(a_source.resource) :
				                                  Bind::Published(a_source.published, static_cast<std::uint32_t>(org::SRVViewType::TextureCube)),
					Bind::Uav(a_target), Bind::Handle(sampler.Index()) },
				.gate = a_entry });
		};
		if (a_key.environment)
			add("env-sh", kEnvEntry, envSource, *env);
		add("sky-sh", kSkyEntry, skySource, *sky);
		a_client.passes = builder.TakeOrFatal(ORGIBL::kName);
		a_client.sharedConstants = true;
		a_client.gates = { gate };
		a_client.commit = [gate = gate](const FrameAnchors::Point&) {
			gate->OpenDispatch(kEnvEntry, 1);
			gate->OpenDispatch(kSkyEntry, 1);
		};
		a_client.registerResources = [envTarget = env.get(), skyTarget = sky.get()](org::RenderGraph& a_graph) {
			envTarget->Register(a_graph);
			skyTarget->Register(a_graph);
		};
		// IBL::Prepass computes nothing while the scene disables IBL. The passes stay in the graph and their gate stays shut.
		a_client.active = [] { return !globals::features::ibl.IsDisabledForCurrentScene(); };
		logger::info("[ORG] IBL: a client for the next revision (sky SH from {}, environment SH {})", skySource ? "the reflection cubemap" : "nothing",
			!a_key.environment ? "not projected" : (envSource ? "from Dynamic Cubemaps' published cubemap" : "zero (Dynamic Cubemaps' cubemap is not published)"));
		return true;
	}
};

bool ORGIBL::Setup()
{
	// Once a session. The SH textures are published, so they are never torn down.
	if (!BeginSetup())
		return IsActive();
	auto state = std::make_unique<Impl>();
	ComputeProgram::Desc desc{ .source = kShader, .constantWords = ShaderBindings::Words<DiffuseIBLBlock>() };
	// IBL::GetDiffuseIBLCS's defines. ComputeProgram adds the common ones.
	if (globals::features::dynamicCubemaps.loaded)
		desc.defines.push_back({ L"DYNAMIC_CUBEMAPS", L"" });
	state->program = RenderGraph::Programs::Queue("IBL", std::move(desc));
	// Deferred::linearSampler.
	state->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	// Read in the next frame. The D3D11 export is the view IBL::Prepass binds, which DCLF's frame textures name by its published id.
	const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History, .d3d11 = GraphResources::Export::SRV };
	state->env = std::make_unique<GraphResources::Texture2D>(ShTextureDesc(), std::string(kEnvId), options);
	state->sky = std::make_unique<GraphResources::Texture2D>(ShTextureDesc(), std::string(kSkyId), options);
	state->gate = RenderGraph::RunGate::Create(kClientId, 2);
	if (!state->sampler || !state->env->SRV() || !state->sky->SRV())
		Fatal("its sampler or the SH textures' D3D11 views could not be made");
	// DCLF's colour passes read them by name, ordered after the projection. Published once, for the session.
	PublishedResources::Publish(*state->env);
	PublishedResources::Publish(*state->sky);
	// The client follows the reflection cubemap and the DALC mode from the first revision. Dynamic Cubemaps publishes its
	// cubemap at its own setup, before the first revision starts, for the session, so its being loaded says the id exists.
	using namespace RenderGraph::Frame;
	auto* made = state.get();
	state->client = DeclareClient<ClientKey>(
		kClientId, DependsOn(Vars::ReflectionCubemap(), globals::features::ibl.settings.DALCMode),
		[](const Inputs& a_in) -> std::optional<ClientKey> {
			const auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			return ClientKey{ .sky = a_in.Get(Vars::ReflectionCubemap()).size != 0,
				.environment = a_in.Get(globals::features::ibl.settings.DALCMode) < 2,
				.envPublished = dynamicCubemaps.loaded };
		},
		[made](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) { return made->MakeClient(a_key, a_client); });
	impl = std::move(state);
	logger::info("[ORG] IBL: SH projection runs on the render graph (Prepass anchor); its client follows the frame revisions");
	return true;
}


ID3D11ShaderResourceView* ORGIBL::EnvSRV() const
{
	return impl ? impl->env->SRV() : nullptr;
}

ID3D11ShaderResourceView* ORGIBL::SkySRV() const
{
	return impl ? impl->sky->SRV() : nullptr;
}

// After Impl's definition: Clang instantiates unique_ptr<Impl>'s deleter where these are defined.
ORGIBL::ORGIBL() = default;
ORGIBL::~ORGIBL() = default;
