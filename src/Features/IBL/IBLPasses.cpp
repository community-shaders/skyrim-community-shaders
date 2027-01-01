
#include "IBLPasses.h"

#include "Features/DynamicCubemaps.h"
#include "Features/DynamicCubemaps/DynamicCubemapsPasses.h"
#include "Features/IBL.h"
#include "Globals.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"

#include <Render/OwnedDescriptorBinding.h>
#include <Resources/ExternalTextureResource.h>

#include <optional>

namespace
{
	constexpr const char* kClientId = "cs.ibl";
	constexpr const char* kShader = "IBL/DiffuseIBLCS.hlsl";

	// R, G, B texels, each an sh2 in RGBA16F, then the DALC-to-IBL ratio.
	constexpr UINT kShTexels = 4;

	D3D11_TEXTURE2D_DESC ShTextureDesc()
	{
		return CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R16G16B16A16_FLOAT, kShTexels, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	}

	// In DIFFUSE_IBL_RESOURCES order.
	struct DiffuseIBLBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle envTexture, iblTexture, linearSampler;
	};

	struct ClientKey
	{
		bool sky = false;           // the engine made its reflection cubemap
		bool environment = false;   // the DALC mode reads the environment SH (modes 0 and 1)
		bool envPublished = false;  // Dynamic Cubemaps' cubemap is a published graph texture

		bool operator==(const ClientKey&) const = default;
	};
}

struct IBLPasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	org::OwnedDescriptorBinding sampler;
	std::unique_ptr<GraphResources::Texture2D> env;
	std::unique_ptr<GraphResources::Texture2D> sky;
	RenderGraph::Frame::DeclaredClient client;

	bool MakeClient(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) const
	{
		using namespace RenderGraph::AnchorPasses;
		std::optional<Bind> skySource, envSource;
		if (a_key.sky) {
			if (const auto reflections = FrameAnchors::EngineTexture(FrameAnchors::Cubemap(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS)))
				skySource = Bind::Srv(reflections);
			else
				logger::warn("[ORG] IBL: the engine's reflection cubemap cannot be imported; the sky SH is zero");
		}
		// Only the published twin is read, since an import is not ordered after its producer.
		if (a_key.envPublished)
			envSource = Bind::Published(DynamicCubemapsPasses::kEnvId, static_cast<std::uint32_t>(org::SRVViewType::TextureCube));
		// The environment is projected only while the DALC mode reads it, and the last values stay otherwise.
		Builder builder(FrameAnchors::Anchor::Prepass, kClientId, a_key.environment ? 0 : 1);
		const auto add = [&](const char* a_name, const std::optional<Bind>& a_source, const GraphResources::Texture2D& a_target) {
			if (a_source)
				builder.Add(Dispatch{ .name = a_name,
					.program = program.Get(),
					.bindings = { Bind::Shared(), *a_source, Bind::Uav(a_target), Bind::Handle(sampler.Index()) },
					.groups = { 1, 1, 1 } });
			else
				builder.Add(Clear{ .name = a_name, .target = TextureOf(a_target), .prepare = [](ClearRun& a_run) { a_run.Clear(); } });
		};
		if (a_key.environment)
			add("env-sh", envSource, *env);
		add("sky-sh", skySource, *sky);
		a_client.active = [] { return !globals::features::ibl.IsDisabledForCurrentScene(); };
		builder.Finish(a_client);
		logger::info("[ORG] IBL: a client for the next revision (sky SH from {}, environment SH {})", skySource ? "the reflection cubemap" : "nothing",
			!a_key.environment ? "not projected" : (envSource ? "from Dynamic Cubemaps' published cubemap" : "zero (Dynamic Cubemaps' cubemap is not published)"));
		return true;
	}
};

void IBLPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	ComputeProgram::Desc desc{ .source = kShader, .constantWords = ShaderBindings::Words<DiffuseIBLBlock>() };
	if (globals::features::dynamicCubemaps.loaded)
		desc.defines.push_back({ L"DYNAMIC_CUBEMAPS", L"" });
	state->program = RenderGraph::Programs::Queue("IBL", std::move(desc));
	state->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::History };
	state->env = std::make_unique<GraphResources::Texture2D>(ShTextureDesc(), std::string(kEnvId), options);
	state->sky = std::make_unique<GraphResources::Texture2D>(ShTextureDesc(), std::string(kSkyId), options);
	// The draws read them before the first projection, and the environment's for as long as the DALC mode skips it.
	state->env->UploadZeros();
	state->sky->UploadZeros();
	PublishedResources::Publish(*state->env);
	PublishedResources::Publish(*state->sky);
	// Dynamic Cubemaps publishes its cubemap at its own setup, before the first revision, so its being loaded says the id exists.
	using namespace RenderGraph::Frame;
	auto* made = state.get();
	state->client = DeclareClient<ClientKey>(
		kClientId, DependsOn(Vars::ReflectionCubemap(), globals::features::ibl.settings.DALCMode),
		[](const Inputs& a_in) -> std::optional<ClientKey> {
			return ClientKey{ .sky = a_in.Get(Vars::ReflectionCubemap()).size != 0,
				.environment = a_in.Get(globals::features::ibl.settings.DALCMode) < 2,
				.envPublished = globals::features::dynamicCubemaps.loaded };
		},
		[made](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) { return made->MakeClient(a_key, a_client); });
	impl = std::move(state);
	logger::info("[ORG] IBL: SH projection runs on the render graph (Prepass anchor); its client follows the frame revisions");
}

// After Impl's definition: Clang instantiates unique_ptr<Impl>'s deleter where these are defined.
IBLPasses::IBLPasses() = default;
IBLPasses::~IBLPasses() = default;
