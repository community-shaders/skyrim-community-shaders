
#include "DynamicCubemapsPasses.h"
#include "Snapshot/EngineReads.h"

#include "Features/DynamicCubemaps.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/FileTexture.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Utils/D3D.h"
#include <ORGModuleServices/Passes/GenerateMipsPass.h>

#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>
#include <Render/OwnedDescriptorBinding.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/GloballyIndexedResource.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.dyncubemaps";
	constexpr const char* kDetectShader = "DynamicCubemaps/DetectCaptureLightingCS.hlsl";
	constexpr const char* kUpdateShader = "DynamicCubemaps/UpdateCubemapCS.hlsl";
	constexpr const char* kInferShader = "DynamicCubemaps/InferCubemapCS.hlsl";
	constexpr const char* kIrradianceShader = "DynamicCubemaps/SpecularIrradianceCS.hlsl";
	constexpr const char* kEncodeShader = "DynamicCubemaps/BC6HEncodeCS.hlsl";
	constexpr std::string_view kDefaultCubemapId = "DynamicCubemaps::DefaultCubemap";

	// 256 x 256 down to 1 x 1.
	constexpr std::uint32_t kMips = 9;
	constexpr std::uint32_t kSize = 1u << (kMips - 1);
	constexpr std::uint32_t kFaces = 6;
	// After Subsurface Scattering's passes (199-202) at DeferredPasses.
	constexpr std::int32_t kOrder = 300;

	using Groups = org::services::GenerateMipsGroups;

	// The environment's, the reflections', and the reflections' with the sky hidden.
	enum Variant : std::uint32_t
	{
		kBase,
		kReflections,
		kFake,
		kVariants,
	};

	/** @brief The capture constants, then the group counts of the mip chains, which GenerateMipsPass reads from a latch. */
	struct FrameLatch
	{
		DynamicCubemaps::UpdateCubemapCB capture;
		Groups captureMips[2][kMips - 1];
		Groups inferredMips[kMips - 1];
	};
	static_assert(sizeof(DynamicCubemaps::UpdateCubemapCB) == 32 && sizeof(Groups) == 16 && offsetof(FrameLatch, captureMips) == 32);

	/** @brief The run gate's entries. A frame opens those of one cubemap and, of the variants, one. */
	enum : std::uint32_t
	{
		kDetectEntry = 0,                        // + the cubemap
		kUpdateEntry = kDetectEntry + 2,         // + the variant
		kInferEntry = kUpdateEntry + kVariants,  // + the variant
		kFilteredMipZeroEntry = kInferEntry + kVariants,
		kIrradianceEntry = kFilteredMipZeroEntry + 1,  // + the mip - 1
		kEncodeEntry = kIrradianceEntry + kMips - 1,   // + the mip
		kPublishEntry = kEncodeEntry + kMips,          // + the cubemap: both of its copies
		kGateEntries = kPublishEntry + 2,
	};

	/** @brief The BC6H blocks along a mip's edge. Mips under 4x4 still take one block. */
	constexpr std::uint32_t BlocksOf(std::uint32_t a_mip) { return (std::max)((kSize >> a_mip) / 4, 1u); }

	using Program = RenderGraph::Programs::Fixed<ComputeProgram>;

	struct Programs
	{
		Program detect;
		std::array<Program, kVariants> update, infer;
		Program irradiance, encode, mips;
	};

	Program QueueProgram(const char* a_source, std::uint32_t a_words, const wchar_t* a_define = nullptr)
	{
		ComputeProgram::Desc desc{ .source = a_source, .constantWords = a_words };
		if (a_define)
			desc.defines.push_back({ a_define, L"" });
		return RenderGraph::Programs::Queue("DynamicCubemaps", std::move(desc));
	}

	Programs QueuePrograms()
	{
		// The words of the entries the passes bind (MakeClient).
		constexpr std::uint32_t kCaptureWords = 11, kInferWords = 8, kIrradianceWords = 9, kEncodeWords = 8;
		Programs programs;
		programs.detect = QueueProgram(kDetectShader, kCaptureWords);
		constexpr std::array<const wchar_t*, kVariants> defines{ nullptr, L"REFLECTIONS", L"FAKEREFLECTIONS" };
		for (std::uint32_t variant = 0; variant < kVariants; ++variant) {
			programs.update[variant] = QueueProgram(kUpdateShader, kCaptureWords, defines[variant]);
			programs.infer[variant] = QueueProgram(kInferShader, kInferWords, defines[variant]);
		}
		programs.irradiance = QueueProgram(kIrradianceShader, kIrradianceWords);
		programs.encode = QueueProgram(kEncodeShader, kEncodeWords);
		programs.mips = RenderGraph::Programs::Queue("DynamicCubemaps", ComputeProgram::GenerateMips(true));
		return programs;
	}

	struct BlockCopyBindings
	{
		std::array<org::ResourceBindingToken, kMips> sources;
		org::ResourceBindingToken target;
	};

	struct BlockCopyFrame
	{
		std::array<std::shared_ptr<org::Resource>, kMips> sources;
		std::shared_ptr<org::Resource> target;
		std::shared_ptr<const RenderGraph::RunGate> gate;
		std::uint32_t entry = 0;
	};

	/** @brief Copies the encoder's textures, whose texels are the BC6H blocks, into the mips of a cubemap. */
	class BlockCopyPass final : public org::TypedRenderGraphPass<BlockCopyPass, BlockCopyFrame, BlockCopyBindings>
	{
	public:
		explicit BlockCopyPass(BlockCopyFrame a_frame) :
			frame(std::move(a_frame)) {}

		BlockCopyBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			BlockCopyBindings bindings;
			for (std::uint32_t mip = 0; mip < kMips; ++mip)
				bindings.sources[mip] = a_builder.CopySource(frame.sources[mip]);
			bindings.target = a_builder.CopyDestination(frame.target);
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			FrameAnchors::RevisionOf(a_out, frame.target.get(), frame.gate.get());
			a_out.push_back(frame.entry);
		}

		BlockCopyFrame Prepare(const BlockCopyBindings&, const org::PassPrepareContext&) const { return frame; }

		// A kept late batch keeps its list while SkipsAtExecution's answer holds.
		static constexpr bool kRecordKeyedBySkip = true;
		// A late recording worker may record it: Record reads only its run, bindings and frame data.
		static constexpr bool kRecordOnWorker = true;

		static bool SkipsAtExecution(const BlockCopyBindings&, const BlockCopyFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.gate->IsOpen(a_recording.Run(), a_frame.entry);
		}

		static void Record(const BlockCopyBindings& a_bindings, const BlockCopyFrame&, org::PassRecordContext& a_recording)
		{
			// The size stays 0, so each copy takes its whole source.
			for (std::uint32_t mip = 0; mip < kMips; ++mip)
				for (std::uint32_t face = 0; face < kFaces; ++face)
					a_recording.Commands().CopyTextureRegion(
						{ .texture = a_recording.Resolve(a_bindings.target).GetHandle(), .mip = mip, .arraySlice = face },
						{ .texture = a_recording.Resolve(a_bindings.sources[mip]).GetHandle(), .mip = 0, .arraySlice = face });
		}

	private:
		BlockCopyFrame frame;
	};

	D3D11_TEXTURE2D_DESC TextureDesc(UINT a_size, UINT a_mips, DXGI_FORMAT a_format, UINT a_bindFlags, bool a_cube)
	{
		return CD3D11_TEXTURE2D_DESC(a_format, a_size, a_size, kFaces, a_mips, a_bindFlags, D3D11_USAGE_DEFAULT, 0, 1, 0, a_cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0u);
	}
}

struct DynamicCubemapsPasses::Impl
{
	Programs programs;
	org::OwnedDescriptorBinding sampler;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;
	RenderGraph::Frame::DeclaredClient client;

	// Graph-only and read in later frames. The filtered one is a plain array, read through array views.
	std::array<std::unique_ptr<GraphResources::Texture2D>, 2> capture, raw, position;
	std::unique_ptr<GraphResources::StructuredBuffer> lightingState;
	std::unique_ptr<GraphResources::Texture2D> inferred, filtered;
	// What the inference takes where neither the capture nor the engine's cubemap has anything. Loaded from its file at setup.
	std::unique_ptr<GraphResources::Texture2D> defaultCubemap;
	// The encoder's output, one for each mip. It is copied to a BC6H texture in the same frame, since those can't have a UAV.
	std::array<std::unique_ptr<GraphResources::Texture2D>, kMips> scratch;
	// Uploaded as zeros, so they are black until the first publish.
	std::array<std::unique_ptr<GraphResources::Texture2D>, 2> env, bc6h;

	// The last commit's step, until its stage is submitted.
	std::optional<DynamicCubemaps::UpdateStep> committed;

	void MakeClient(FrameAnchors::ClientDesc& a_client);

	void Register(org::RenderGraph& a_graph) const
	{
		for (const auto* textures : { &capture, &raw, &position, &env, &bc6h })
			for (const auto& texture : *textures)
				texture->Register(a_graph);
		for (const auto& texture : scratch)
			texture->Register(a_graph);
		lightingState->Register(a_graph);
		inferred->Register(a_graph);
		filtered->Register(a_graph);
	}

	/** @brief Writes the state machine's next step. The executed callback advances past it, so a stage that is dropped leaves the step due. */
	void Commit()
	{
		auto& feature = globals::features::dynamicCubemaps;
		FrameLatch data{};
		feature.BeginUpdate();
		auto step = feature.NextUpdateStep();
		const std::uint32_t cubemap = step.reflections ? 1 : 0;
		// 8x8 texels a group, on every face.
		const auto open = [&](std::uint32_t a_entry, std::uint32_t a_size) {
			const auto groups = Util::DivideRoundUp(a_size, 8u);
			gate->OpenDispatch(a_entry, groups, groups, kFaces);
		};
		if (step.capture) {
			const std::uint32_t variant = !step.reflections ? kBase : (feature.fakeReflections ? kFake : kReflections);
			data.capture = feature.CaptureConstants(step);
			gate->OpenDispatch(kDetectEntry + cubemap, 1);
			open(kUpdateEntry + variant, kSize);
			open(kInferEntry + variant, kSize);
			gate->OpenDispatch(kFilteredMipZeroEntry, 1);
			const auto mips = org::services::PlanGenerateMipsGroups(kSize, kSize, kMips, kFaces);
			std::ranges::copy(mips, std::begin(data.captureMips[cubemap]));
			std::ranges::copy(mips, std::begin(data.inferredMips));
		}
		for (std::uint32_t mip = step.irradianceStart; mip < step.irradianceEnd; ++mip)
			open(kIrradianceEntry + mip - 1, kSize >> mip);
		if (step.publish) {
			for (std::uint32_t mip = 0; mip < kMips; ++mip)
				open(kEncodeEntry + mip, BlocksOf(mip));
			gate->OpenDispatch(kPublishEntry + cubemap, 1);
		}
		committed = step;
		latch->WriteValue(RenderGraph::RunGate::Current(), 0, data);
	}
};

DynamicCubemapsPasses::DynamicCubemapsPasses() = default;
DynamicCubemapsPasses::~DynamicCubemapsPasses() = default;

void DynamicCubemapsPasses::Setup()
try {
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	auto& cubemap = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	if (!cubemap.texture)
		Fatal("the engine has no reflections cubemap");
	D3D11_TEXTURE2D_DESC engine{};
	REX::W32::AsReal(cubemap.texture)->GetDesc(&engine);
	if (engine.Width != engine.Height || engine.Width != kSize)
		Fatal(fmt::format("the engine's reflections cubemap is {}x{}, not the {} mips the passes are made for", engine.Width, engine.Height, kMips));

	state->programs = QueuePrograms();
	state->sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearWrap);

	constexpr UINT kReadWrite = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	const GraphResources::Options history{ .lifetime = GraphResources::Lifetime::History };
	const GraphResources::Options published{ .lifetime = GraphResources::Lifetime::Persistent };
	const auto make = [](std::string a_name, const D3D11_TEXTURE2D_DESC& a_desc, const GraphResources::Options& a_options) {
		return std::make_unique<GraphResources::Texture2D>(a_desc, std::move(a_name), a_options);
	};
	for (std::uint32_t i = 0; i < 2; ++i) {
		const std::string suffix = i ? "Reflections" : "";
		state->capture[i] = make("DynamicCubemaps::EnvCapture" + suffix, TextureDesc(kSize, kMips, DXGI_FORMAT_R16G16B16A16_FLOAT, kReadWrite, true), history);
		// Only mip 0, since nothing reads the others.
		const auto single = TextureDesc(kSize, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, kReadWrite, false);
		state->raw[i] = make("DynamicCubemaps::EnvCaptureRaw" + suffix, single, history);
		state->position[i] = make("DynamicCubemaps::EnvCapturePosition" + suffix, single, history);
		state->env[i] = make(std::string(i ? kEnvReflectionsId : kEnvId), TextureDesc(kSize, kMips, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE, true), published);
		state->bc6h[i] = make(std::string(i ? kEnvReflectionsBC6HId : kEnvBC6HId),
			TextureDesc(kSize, kMips, DXGI_FORMAT_BC6H_UF16, D3D11_BIND_SHADER_RESOURCE, true), published);
		state->env[i]->UploadZeros();
		state->bc6h[i]->UploadZeros();
	}
	// One uint4 per block.
	for (std::uint32_t mip = 0; mip < kMips; ++mip)
		state->scratch[mip] = make(fmt::format("DynamicCubemaps::BC6HScratch mip{}", mip),
			TextureDesc(BlocksOf(mip), 1, DXGI_FORMAT_R32G32B32A32_UINT, kReadWrite, false), history);
	state->inferred = make("DynamicCubemaps::EnvInferred", TextureDesc(kSize, kMips, DXGI_FORMAT_R11G11B10_FLOAT, kReadWrite, true), history);
	state->filtered = make("DynamicCubemaps::EnvFiltered", TextureDesc(kSize, kMips, DXGI_FORMAT_R11G11B10_FLOAT, kReadWrite, false), history);
	// Needs no first clear, since each cubemap's first capture resets and writes every field the shaders read.
	CD3D11_BUFFER_DESC stateDesc(sizeof(DynamicCubemaps::CaptureLightingState), kReadWrite, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(DynamicCubemaps::CaptureLightingState));
	state->lightingState = std::make_unique<GraphResources::StructuredBuffer>(stateDesc, 1, "DynamicCubemaps::CaptureLightingState", history);
	state->latch = RenderGraph::MakeLatch("cs.dyncubemaps.latch", static_cast<std::uint32_t>(sizeof(FrameLatch)));
	state->defaultCubemap = RenderGraph::PublishFileTexture("Data\\Shaders\\DynamicCubemaps\\defaultcubemap.dds", kDefaultCubemapId);
	state->gate = RenderGraph::RunGate::Create("cs.dyncubemaps.gate", kGateEntries);
	impl = std::move(state);
	impl->client = RenderGraph::Frame::DeclareClient(kClientId, [made = impl.get()](FrameAnchors::ClientDesc& a_client) {
		made->MakeClient(a_client);
		return true;
	});
	for (std::uint32_t i = 0; i < 2; ++i) {
		PublishedResources::Publish(*impl->env[i]);
		PublishedResources::Publish(*impl->bc6h[i]);
	}
	logger::info("[ORG] Dynamic Cubemaps: the cubemaps update on the render graph at DeferredPasses ({0}x{0}, {1} mips)",
		kSize, kMips);
} catch (const std::exception& e) {
	Fatal(fmt::format("setup threw: {}", e.what()));
}

void DynamicCubemapsPasses::Impl::MakeClient(FrameAnchors::ClientDesc& a_client)
{
	using namespace RenderGraph::AnchorPasses;
	const auto depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
	const auto main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
	const auto reflections = FrameAnchors::EngineTexture(FrameAnchors::Cubemap(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS));
	if (!depth || !main || !reflections)
		Fatal(fmt::format("its inputs cannot be imported (depth {}, kMAIN {}, reflections {})", static_cast<bool>(depth), static_cast<bool>(main),
			static_cast<bool>(reflections)));

	Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, kOrder, latch, gate);
	const auto mips = [&builder, this](std::string_view a_name, const GraphResources::Texture2D& a_texture, std::size_t a_offset) {
		builder.Add(a_name, FrameAnchors::PassKind::Compute, [this, texture = a_texture.Graph(), offset = static_cast<std::uint32_t>(a_offset)] {
			return org::services::MakeGenerateMipsPass({ programs.mips.Get(), true }, texture, { latch, offset });
		});
	};
	// The entries are in the order of each shader's resource list.
	const auto captureBindings = [&](Bind a_capture, Bind a_raw, Bind a_position) {
		return std::vector<Bind>{ Bind::Shared(), std::move(a_capture), std::move(a_raw), std::move(a_position), Bind::Uav(*lightingState), Bind::Srv(depth),
			Bind::Srv(main), Bind::Latch(offsetof(FrameLatch, capture)) };
	};
	const auto written = [](const auto& a_texture) { return Bind::UavArray(TextureOf(*a_texture), 0); };

	// Detection writes the lighting state the capture reads. The capture writes what its cubemap's next detection reads. The two steps
	// share the lighting state, but a frame opens only one.
	builder.Add(Dispatch{ .name = "detect",
		.program = programs.detect.Get(),
		.bindings = captureBindings(Bind::PerStep({ written(capture[0]), written(capture[1]) }), Bind::PerStep({ written(raw[0]), written(raw[1]) }),
			Bind::PerStep({ written(position[0]), written(position[1]) })),
		.gate = kDetectEntry,
		.steps = 2 });
	constexpr std::array<std::string_view, kVariants> kUpdateNames{ "update", "update-reflections", "update-fake" };
	constexpr std::array<std::string_view, kVariants> kInferNames{ "infer", "infer-reflections", "infer-fake" };
	for (std::uint32_t variant = 0; variant < kVariants; ++variant) {
		const std::uint32_t cubemap = variant == kBase ? 0 : 1;
		builder.Add(Dispatch{ .name = std::string(kUpdateNames[variant]),
			.program = programs.update[variant].Get(),
			.bindings = captureBindings(written(capture[cubemap]), written(raw[cubemap]), written(position[cubemap])),
			.gate = kUpdateEntry + variant });
	}
	mips("capture-mips", *capture[0], offsetof(FrameLatch, captureMips));
	mips("capture-mips-reflections", *capture[1], offsetof(FrameLatch, captureMips) + sizeof(FrameLatch::captureMips[0]));
	for (std::uint32_t variant = 0; variant < kVariants; ++variant)
		builder.Add(Dispatch{ .name = std::string(kInferNames[variant]),
			.program = programs.infer[variant].Get(),
			.bindings = { Bind::Shared(), Bind::Srv(*capture[variant == kBase ? 0 : 1]), Bind::Srv(reflections), Bind::Srv(*defaultCubemap), written(inferred),
				Bind::Handle(sampler.Index()) },
			.gate = kInferEntry + variant });
	builder.Add(Copy{ .name = "filtered-mip0", .source = TextureOf(*inferred), .target = TextureOf(*filtered), .width = kSize, .height = kSize, .gate = kFilteredMipZeroEntry, .slices = kFaces });
	mips("inferred-mips", *inferred, offsetof(FrameLatch, inferredMips));

	std::vector<Bind> filteredMips, roughnesses;
	for (std::uint32_t mip = 1; mip < kMips; ++mip) {
		filteredMips.push_back(Bind::UavArray(TextureOf(*filtered), mip));
		roughnesses.push_back(Bind::Handle(std::bit_cast<std::uint32_t>(static_cast<float>(mip) / static_cast<float>(kMips - 1))));
	}
	builder.Add(Dispatch{ .name = "irradiance",
		.program = programs.irradiance.Get(),
		.bindings = { Bind::Shared(), Bind::Srv(*inferred), Bind::PerStep(std::move(filteredMips)), Bind::Handle(sampler.Index()),
			Bind::Unused(), Bind::Unused(),  // the constants start on a 16-byte boundary
			Bind::PerStep(std::move(roughnesses)) },
		.gate = kIrradianceEntry,
		.steps = kMips - 1 });

	std::vector<Bind> encoded, blocks;
	for (std::uint32_t mip = 0; mip < kMips; ++mip) {
		encoded.push_back(written(scratch[mip]));
		blocks.push_back(Bind::Handle(BlocksOf(mip)));
	}
	builder.Add(Dispatch{ .name = "encode",
		.program = programs.encode.Get(),
		// The shader loads from the mip of its step, so the source view has them all.
		.bindings = { Bind::SrvArray(TextureOf(*filtered)), Bind::PerStep(std::move(encoded)), Bind::Unused(), Bind::Unused(), Bind::PerStep(blocks),
			Bind::PerStep(blocks), Bind::Step(), Bind::Unused() },
		.gate = kEncodeEntry,
		.steps = kMips });
	for (std::uint32_t i = 0; i < 2; ++i) {
		const std::string suffix = i ? "-reflections" : "";
		BlockCopyFrame frame{ .target = bc6h[i]->Graph(), .gate = gate, .entry = kPublishEntry + i };
		for (std::uint32_t mip = 0; mip < kMips; ++mip)
			frame.sources[mip] = scratch[mip]->Graph();
		builder.Add("bc6h" + suffix, FrameAnchors::PassKind::Copy, [frame] { return std::make_shared<BlockCopyPass>(frame); }, true);
		builder.Add(Copy{ .name = "publish" + suffix, .source = TextureOf(*filtered), .target = TextureOf(*env[i]), .width = kSize, .height = kSize, .gate = kPublishEntry + i, .slices = kFaces, .mips = kMips });
	}
	a_client.id = kClientId;
	a_client.passes = builder.TakeOrFatal(kName);
	a_client.sharedConstants = true;
	a_client.registerResources = [this](org::RenderGraph& a_graph) { Register(a_graph); };
	a_client.commit = [this](const FrameAnchors::Point&) { Commit(); };
	a_client.executed = [this](const FrameAnchors::Point&) {
		if (const auto done = std::exchange(committed, std::nullopt))
			globals::features::dynamicCubemaps.StepDone(*done);
	};
}

void DynamicCubemapsPasses::ClearShaderCache()
{
	if (impl)
		impl->committed.reset();
}
