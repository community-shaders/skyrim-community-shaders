// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/Publication.h"
#include "UpscalingPasses.h"

#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/Targets/DisplayFill.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "Features/HDRDisplay/HDRDisplayPasses.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "Utils/Switches.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace
{
	using RenderGraph::AnchorPasses::Bind;

	constexpr const char* kPassPrefix = "cs.upscaling";
	// The hudless colour, then frame generation's inputs, which take it.
	constexpr const char* kFrameGenerationClientId = "cs.upscaling.frame-generation";
	// On only while an SDK upscaler is the method, so the post stage's build leaves the pass out with TAA or no upscaler.
	constexpr const char* kEvaluateClientId = "cs.upscaling.evaluate";
	// The fill of the display pair from kMAIN and main depth, where the upscaler did not write it.
	constexpr const char* kDisplayClientId = "cs.upscaling.display";
	constexpr const char* kHudlessName = "Upscaling::HudlessTexture";
	constexpr const char* kDepthShader = "Upscaling/DepthRefractionUpscalePS.hlsl";
	constexpr const char* kCopyShader = "Common/CopyHudlessPS.hlsl";
	// The masks the SDK upscalers take, from the TAA mask and the frame's normals target.
	constexpr const char* kEncodeShader = "Upscaling/EncodeTexturesCS.hlsl";
	// The sharpening DLSS can have after it. FSR sharpens inside its own dispatch.
	constexpr const char* kSharpenShader = "Upscaling/RCASCS.hlsl";
	constexpr std::int32_t kOrderBase = 100;
	constexpr std::int32_t kEvaluateOrder = kOrderBase - 10;

	// The display pair's gated fill: colour, opened on runs the upscaler did not write it, and the sampled depth.
	constexpr std::uint32_t kDisplayColourEntry = 0;
	constexpr std::uint32_t kDisplayDepthEntry = 1;
	constexpr std::uint32_t kDisplayEntries = 2;

	constexpr std::uint32_t kEncodeEntry = 0;
	constexpr std::uint32_t kSharpenEntry = 1;
	constexpr std::uint32_t kEvaluateEntries = 2;
	constexpr std::uint32_t kGroupSize = 8;  // the shaders' numthreads

	// Push blocks in list order.
	struct CopyBlock
	{
		ShaderBindings::Handle colorInput;
	};

	struct SampledCopyBlock
	{
		ShaderBindings::Handle colorInput, linearSampler;
	};

	struct EncodeBlock
	{
		ShaderBindings::Handle taaMask, normals, normalsSwap, reactive, transparency;
		ShaderBindings::Latch evaluate;
	};

	struct SharpenBlock
	{
		ShaderBindings::Handle source, target;
		ShaderBindings::Latch evaluate;
	};

	// The evaluate client's latch. Must match EvaluateConstants in its shaders.
	struct EvaluateConstants
	{
		std::uint32_t normalsSwap = 0;
		float sharpness = 0.0f;
		float2 pad0{};
	};
	static_assert(sizeof(EvaluateConstants) == 16, "the latch struct is one 16-byte row");

	struct DepthOnlyBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle depth, linearSampler;
		ShaderBindings::Latch jitter;
	};

	static_assert(sizeof(Upscaling::JitterCB) == 16, "the latch struct is one 16-byte row, as the shaders' JitterConstants");

	namespace Targets = RenderGraph::Engine::Targets;

	/** @brief One SDK call to record into a pass's list. */
	struct SdkWork
	{
		std::string label;
		UpscalingPasses::EvaluateRecord record;
	};
	using SdkRuns = RenderGraph::RunSlots<SdkWork>;

	// The SDK refused the upscale recorded last. Any thread.
	std::atomic<bool> g_evaluateRefused{ false };
}

struct UpscalingPasses::Impl
{
	// Queued at setup on the programs queue: the formats are the session's. A revision starts only once they are built.
	RenderGraph::Programs::Fixed<RasterProgram> copyProgram;
	RenderGraph::Programs::Fixed<RasterProgram> sampledCopyProgram;
	RenderGraph::Programs::Fixed<RasterProgram> depthOnlyProgram;
	org::OwnedDescriptorBinding linearSampler;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> hudlessGate, displayGate;
	RenderGraph::Programs::Fixed<ComputeProgram> encodeProgram, sharpenProgram;
	std::shared_ptr<org::LatchBlock> evaluateLatch, hudlessLatch;
	std::shared_ptr<RenderGraph::RunGate> evaluateGate;
	// Render-sized under an SDK upscaler, one texel otherwise.
	RenderGraph::Frame::DeclaredTexture2D reactiveMask, transparencyMask;
	// What DLSS writes while its sharpening is on, at the display size. One texel otherwise.
	RenderGraph::Frame::DeclaredTexture2D sharpenSource;

	// What the evaluate writes: the display pair's colour. Fixed at setup.
	FrameAnchors::Texture output;
	// The hudless colour, in the back buffer's format. At the display size while frames are generated, one texel otherwise.
	RenderGraph::Frame::DeclaredTexture2D hudless;
	RenderGraph::Frame::DeclaredClient evaluateClient;
	RenderGraph::Frame::DeclaredClient displayClient;
	RenderGraph::Frame::DeclaredClient generationClient;

	// The engine targets the passes read, found once at setup: their slots never change in a session.
	FrameAnchors::Texture main, depth, motion;
	FrameAnchors::Texture taaMask, normals, normalsSwap;

	// Render thread.
	// The frame's SDK calls, which the clients' commits store for their runs. Set only until their anchor has run.
	std::shared_ptr<const SdkWork> evaluate, generation;
};

namespace
{
	using Impl = UpscalingPasses::Impl;

	/** @brief What an SDK call's pass is made for. */
	struct SdkPassSpec
	{
		std::shared_ptr<const SdkRuns> runs;
		std::vector<FrameAnchors::Texture> images;  // in the order the call tags them
		FrameAnchors::Texture output;               // the upscaler's
		FrameAnchors::Texture hudless;              // frame generation's, the last of its images
	};

	struct SdkBindings
	{
		std::vector<org::ResourceBindingToken> images;
	};

	struct SdkFrame
	{
		std::shared_ptr<const SdkPassSpec> spec;
		VkImageLayout hudlessRests = VK_IMAGE_LAYOUT_GENERAL;
	};

	/**
	* @brief Records an SDK's tags and call on this pass's command list, at execution from the run's stored work, so a replayed
	* recording records it again: the upscaler's evaluate, or FSR-FG's prepare. Its images are legacy interop uses in the common state,
	* which the tags name, except frame generation's hudless: the present reads it, so its tag names the layout it rests in after the
	* epoch.
	*/
	class SdkPass final : public org::TypedRenderGraphPass<SdkPass, SdkFrame, SdkBindings>
	{
	public:
		explicit SdkPass(std::shared_ptr<const SdkPassSpec> a_spec) :
			spec(std::move(a_spec)) {}

		SdkBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			SdkBindings bindings{};
			for (const auto& image : spec->images)
				bindings.images.push_back(a_builder.LegacyInteropUse(image).Resource());
			// The output is declared through its slot, so a new version needs no build.
			if (RenderGraph::Backend::IsD3D12() && spec->output.Slot())
				a_builder.InternalTransition(org::ResourceResolverAndRange(*spec->output.Slot()),
					org::ResourceState{ rhi::ResourceAccessType::Common, rhi::ResourceLayout::Common, rhi::ResourceSyncState::All });
			return bindings;
		}

		// Recorded at execution from the run's work, so nothing here prevents reuse.
		void Revision(std::vector<std::uint64_t>&) const {}

		SdkFrame Prepare(const SdkBindings&, const org::PassPrepareContext&) const
		{
			SdkFrame frame{ spec };
			if (const auto& slot = spec->hudless.Slot())
				if (const auto texture = std::dynamic_pointer_cast<org::ExternalTextureResource>(slot->CurrentResource()))
					frame.hudlessRests = RenderGraph::RestingLayoutOf(texture->GetDescription().initialLayout);
			return frame;
		}

		// A late recording worker may record it: Record reads only its run's work, whose SDK call captured the frame's values when
		// the commit queued it. The calls hold SdkRecordMutex.
		static constexpr bool kRecordOnWorker = true;

		static bool SkipsAtExecution(const SdkBindings&, const SdkFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.spec->runs->Holds(a_recording.Run());
		}

		static void Record(const SdkBindings& a_bindings, const SdkFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto work = a_frame.spec->runs->Take(a_recording.Run());
			if (!work)
				return;
			std::vector<rhi::Resource> images;
			for (const auto& image : a_bindings.images)
				images.push_back(a_recording.Resolve(image));
			void* nativeList = nullptr;
			std::vector<RenderGraph::Engine::Native::ExternalImageInfo> infos;
			std::shared_ptr<const void> views;
			std::string why;
			const bool described = [&] {
				ZoneScopedN("CS.Upscaling.DescribeForCommands");
				return RenderGraph::Engine::Native::DescribeForCommands(a_recording.Commands(), work->label, images, nativeList, infos, views, why);
			}();
			if (views)
				a_recording.Retain(std::move(views));
			if (!described)
				RenderGraph::Fatal(UpscalingPasses::kName, fmt::format("{} cannot be recorded ({})", work->label, why));
			const bool generation = static_cast<bool>(a_frame.spec->hudless);
			if (generation && !RenderGraph::Backend::IsD3D12())
				infos.back().state = static_cast<std::uint64_t>(a_frame.hudlessRests);
			const bool accepted = [&] {
				ZoneScopedN("CS.Upscaling.SdkEvaluate");
				const std::scoped_lock lock(UpscalingPasses::SdkRecordMutex());
				return work->record(nativeList, infos);
			}();
			// Streamline may bind its own descriptor heaps, so restore the frame's.
			a_recording.RestoreDescriptorHeaps();
			if (!generation)
				g_evaluateRefused.store(!accepted, std::memory_order_release);
			if (!accepted) {
				static Util::ReasonLog s_evaluate("[ORG] Upscaling: the SDK refused, so frames show the world without it while this lasts", spdlog::level::err);
				static Util::ReasonLog s_generation("[ORG] Upscaling: the SDK refused, so the frame is presented without generation", spdlog::level::err);
				(generation ? s_generation : s_evaluate).Report(work->label);
			}
		}

	private:
		std::shared_ptr<const SdkPassSpec> spec;
	};

	namespace Vars = RenderGraph::Frame::Vars;

	bool SdkMethod(Vars::Upscaler a_method)
	{
		return a_method == Vars::Upscaler::FSR || a_method == Vars::Upscaler::DLSS || a_method == Vars::Upscaler::XeSS;
	}

	/** @brief Whether a revision's values (Inputs or the adopted ones) sharpen after the evaluate. */
	template <class Values>
	bool SharpensIn(const Values& a_values)
	{
		return a_values.Get(Vars::UpscaleMethod()) == Vars::Upscaler::DLSS && a_values.Get(globals::features::upscaling.settings.sharpnessEnabledDLSS);
	}

	/** @brief RCAS's strength for the slider, as FSR maps its own: exp2(2 * slider - 2). Zero leaves the image as it is. */
	float SharpenStrength(float a_slider)
	{
		return a_slider > 0.0f ? std::exp2(2.0f * (std::min)(a_slider, 1.0f) - 2.0f) : 0.0f;
	}

	/** @brief Whether a revision's swap chain generates frames, which takes the hudless colour. Inputs or the adopted revision. */
	template <class Values>
	bool GeneratesIn(const Values& a_values)
	{
		return a_values.Get(Vars::PresentationConfig()).method != FrameGen::Method::kNone;
	}

	struct HudlessKey
	{
		Vars::Extent2D display{};
		FrameAnchors::Texture source;  // imported by the key
		bool hdr = false;              // composed from HDR's scene, not copied
		bool operator==(const HudlessKey&) const = default;
	};

	/**
	* @brief What the hudless colour is made from: with HDR, the scene, since HDR's composite, UI and all, is drawn later in the frame.
	* Else the back buffer. The declaration depends on Vars::HdrEnabled().
	*/
	FrameAnchors::Texture HudlessSourceIn(const RenderGraph::Frame::Inputs& a_in)
	{
		if (a_in.Get(Vars::HdrEnabled()))
			return HDRDisplayPasses::Get().Slot(HDRDisplayPasses::Texture::Scene);
		return RenderGraph::Engine::UiTargets::Current(a_in).backBuffer;
	}

	/** @brief A declared twin as passes declare it: its slot. */
	FrameAnchors::Texture SlotOf(const RenderGraph::Frame::DeclaredTexture2D& a_texture)
	{
		return a_texture ? FrameAnchors::Texture(a_texture->Name(), a_texture->Versioned()) : FrameAnchors::Texture();
	}

	/**
	* @brief The evaluate's registration, first at the Upscale anchor: the masks, then the evaluate. With a_sharpen the evaluate writes a
	* texture of its own, and the sharpening pass writes the display colour from it.
	*/
	void MakeEvaluateClient(Impl& a_impl, bool a_sharpen, FrameAnchors::ClientDesc& a_evaluate)
	{
		// The registration's own, so an evaluate stored for a run that never recorded goes with it.
		const auto runs = std::make_shared<const SdkRuns>();
		const auto output = a_sharpen ? SlotOf(a_impl.sharpenSource) : a_impl.output;
		const auto reactive = SlotOf(a_impl.reactiveMask);
		const auto transparency = SlotOf(a_impl.transparencyMask);
		// In the order cs_Evaluate tags them.
		const auto spec = std::make_shared<const SdkPassSpec>(SdkPassSpec{ .runs = runs,
			.images = { a_impl.main, output, a_impl.depth, a_impl.motion, reactive, transparency },
			.output = output });
		RenderGraph::AnchorPasses::Builder builder(FrameAnchors::Anchor::Upscale, kPassPrefix, kEvaluateOrder, a_impl.evaluateLatch, a_impl.evaluateGate);
		builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "encode-masks",
			.program = a_impl.encodeProgram.Get(),
			.bindings = { Bind::Srv(a_impl.taaMask), Bind::Srv(a_impl.normals), Bind::Srv(a_impl.normalsSwap), Bind::Uav(reactive), Bind::Uav(transparency),
				Bind::Latch(0) },
			.gate = kEncodeEntry });
		builder.Add("evaluate", FrameAnchors::PassKind::Compute, [spec]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<SdkPass>(spec); }, true);
		if (a_sharpen)
			builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "sharpen",
				.program = a_impl.sharpenProgram.Get(),
				.bindings = { Bind::Srv(output), Bind::Uav(a_impl.output), Bind::Latch(0) },
				.gate = kSharpenEntry });
		a_evaluate.passes = builder.TakeOrFatal("Upscaling");
		a_evaluate.registerResources = [&a_impl](org::RenderGraph& a_graph) {
			a_impl.reactiveMask->Register(a_graph);
			a_impl.transparencyMask->Register(a_graph);
			a_impl.sharpenSource->Register(a_graph);
		};
		a_evaluate.declared = [] { return RenderGraph::Engine::PostChain::Current().upscaler; };
		a_evaluate.active = [&a_impl] { return a_impl.evaluate != nullptr; };
		a_evaluate.commit = [&a_impl, runs, a_sharpen](const FrameAnchors::Point&) {
			const auto run = RenderGraph::RunGate::Current();
			runs->Store(run, a_impl.evaluate);
			a_impl.evaluateLatch->WriteValue(run, 0,
				EvaluateConstants{ .normalsSwap = RenderGraph::Engine::ImageSpace::EngineNormalsParity(),
					.sharpness = SharpenStrength(globals::features::upscaling.settings.sharpnessDLSS) });
			const auto& adopted = RenderGraph::Frame::Revision::Adopted();
			const auto render = adopted.Get(Vars::RenderSize());
			a_impl.evaluateGate->OpenDispatch(kEncodeEntry, Util::DivideRoundUp(render.width, kGroupSize), Util::DivideRoundUp(render.height, kGroupSize));
			if (a_sharpen) {
				const auto display = adopted.Get(Vars::DisplaySize());
				a_impl.evaluateGate->OpenDispatch(kSharpenEntry, Util::DivideRoundUp(display.width, kGroupSize), Util::DivideRoundUp(display.height, kGroupSize));
			}
		};
	}

	/**
	* @brief Render thread, at the Upscale anchor's commit: whether the run's evaluate writes the display pair's colour. The evaluate
	* is in the post stage's build only once the build made for an SDK upscaler has switched in; until then its output is not written.
	* While the SDK refuses, it writes nothing either. A refusal is known only after the commit, so the first refused frame keeps the last
	* picture, and the first accepted one is still covered by the display client, which draws after it.
	*/
	bool Upscales(const Impl& a_impl)
	{
		return a_impl.evaluate && !g_evaluateRefused.load(std::memory_order_acquire) && FrameAnchors::Place(kEvaluateClientId, FrameAnchors::Anchor::Upscale).draws;
	}

	/** @brief How the display client fills the display pair, which everything after the upscale reads. */
	enum class DisplayFill : std::uint8_t
	{
		Copy,      // the world is the display's size and no SDK upscaler runs: Targets::DisplayFill's copies
		CopyMain,  // the world is the display's size and an SDK upscaler evaluates into DisplayColour: its depth copy, and kMAIN on runs it did not
		Sample,    // the world is smaller: kMAIN sampled on runs nothing upscaled, main depth sampled on every run
	};

	template <class Values>
	DisplayFill DisplayFillOf(const Values& a_values)
	{
		if (!Targets::DisplayFill::WorldAtDisplaySize(a_values))
			return DisplayFill::Sample;
		return SdkMethod(a_values.Get(Vars::UpscaleMethod())) ? DisplayFill::CopyMain : DisplayFill::Copy;
	}

	/** @brief kMAIN and main depth into DisplayColour and DisplayDepth, wherever the evaluate did not write them. */
	void MakeDisplayClient(Impl& a_impl, DisplayFill a_fill, FrameAnchors::ClientDesc& a_client)
	{
		if (a_fill == DisplayFill::Copy) {
			Targets::DisplayFill::Add(a_client, kDisplayClientId, kOrderBase + 10, true);
			a_client.commit = [](const FrameAnchors::Point&) { Targets::DisplayFill::Commit(); };
			return;
		}
		const bool copyDepth = a_fill == DisplayFill::CopyMain;
		RenderGraph::AnchorPasses::Builder builder(FrameAnchors::Anchor::Upscale, kDisplayClientId, kOrderBase + 10, a_impl.latch, a_impl.displayGate);
		if (copyDepth) {
			builder.Add(RenderGraph::AnchorPasses::Copy{ .name = "colour", .source = a_impl.main, .target = a_impl.output, .gate = kDisplayColourEntry });
		} else {
			builder.Add(RenderGraph::AnchorPasses::Draw{ .name = "colour",
				.program = a_impl.sampledCopyProgram.Get(),
				.bindings = { Bind::Srv(a_impl.main), Bind::Handle(a_impl.linearSampler.Index()) },
				.target = a_impl.output,
				.gate = kDisplayColourEntry });
			// The draw writes every depth texel. The stencil is cleared, since the display depth holds nothing from an earlier frame.
			builder.Add(RenderGraph::AnchorPasses::Draw{ .name = "depth",
				.program = a_impl.depthOnlyProgram.Get(),
				.bindings = { Bind::Shared(), Bind::Srv(a_impl.depth), Bind::Handle(a_impl.linearSampler.Index()), Bind::Latch(0) },
				.gate = kDisplayDepthEntry,
				.depth = Targets::DisplayDepth(),
				.depthReadOnly = false,
				.depthLoad = rhi::LoadOp::Clear,
				.clearStencil = true });
			a_client.sharedConstants = true;
		}
		for (auto& pass : builder.TakeOrFatal("Upscaling"))
			a_client.passes.push_back(std::move(pass));
		if (copyDepth)
			Targets::DisplayFill::Add(a_client, kDisplayClientId, kOrderBase + 11, false);
		a_client.commit = [&a_impl, copyDepth](const FrameAnchors::Point&) {
			a_impl.latch->WriteValue(RenderGraph::RunGate::Current(), 0, Upscaling::JitterCB{ .jitter = globals::features::upscaling.jitter, .pad0 = {} });
			// The evaluate wrote DisplayColour itself.
			if (!Upscales(a_impl))
				a_impl.displayGate->OpenDraw(kDisplayColourEntry);
			if (copyDepth)
				Targets::DisplayFill::Commit();
			else
				a_impl.displayGate->OpenDraw(kDisplayDepthEntry);
		};
	}

	/**
	* @brief Frame generation's client for a_key: the hudless colour, which is the copy of the back buffer, or with HDR the composite
	* without the UI, in the encoding the back buffer gets. Then the inputs pass, which hands it to the SDK with the depth and the motion
	* vectors.
	*/
	void MakeGenerationClient(Impl& a_impl, const HudlessKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		// The registration's own, as the evaluate's are.
		const auto runs = std::make_shared<const SdkRuns>();
		const auto hudless = SlotOf(a_impl.hudless);
		const auto spec = std::make_shared<const SdkPassSpec>(SdkPassSpec{ .runs = runs, .images = { a_impl.depth, a_impl.motion, hudless }, .hudless = hudless });
		RenderGraph::AnchorPasses::Builder builder(FrameAnchors::Anchor::FrameGeneration, kPassPrefix, kOrderBase, a_key.hdr ? a_impl.hudlessLatch : nullptr, a_impl.hudlessGate);
		if (a_key.hdr)
			builder.Add(HDRDisplayPasses::Get().CleanComposite("hudless-composite", hudless, 0, 0));
		else
			builder.Add(RenderGraph::AnchorPasses::Draw{ .name = "hudless-copy",
				.program = a_impl.copyProgram.Get(),
				.bindings = { Bind::Srv(a_key.source) },
				.target = hudless,
				.viewport = { .width = a_key.display.width, .height = a_key.display.height },
				.gate = 0 });
		builder.Add("generation-inputs", FrameAnchors::PassKind::Compute, [spec]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<SdkPass>(spec); }, true);
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal("Upscaling");
		a_client.registerResources = [&a_impl](org::RenderGraph& a_graph) { a_impl.hudless->Register(a_graph); };
		a_client.active = [&a_impl] { return a_impl.generation != nullptr; };
		a_client.commit = [&a_impl, runs, hdr = a_key.hdr, display = a_key.display](const FrameAnchors::Point&) {
			const auto run = RenderGraph::RunGate::Current();
			runs->Store(run, a_impl.generation);
			if (!hdr) {
				a_impl.hudlessGate->OpenDraw(0);
				return;
			}
			a_impl.hudlessLatch->WriteValue(run, 0, HDRDisplayPasses::CleanConstants());
			a_impl.hudlessGate->OpenDispatch(0, HDRDisplayPasses::Groups(display.width), HDRDisplayPasses::Groups(display.height), 1);
		};
		// The UI stage's frame generation step also takes the clean scene's tap in the same frame.
		a_client.repeats = true;
	}

	/** @brief The textures, declared on the variables they follow. Persistent, since the SDKs' images are legacy interop uses. */
	void DeclareTextures(Impl& a_impl)
	{
		using namespace RenderGraph::Frame;
		const auto& settings = globals::features::upscaling.settings;
		a_impl.output = Targets::DisplayColour();
		if (!a_impl.output || !Targets::DisplayColourTexture() || !Targets::DisplayDepth())
			RenderGraph::Fatal(UpscalingPasses::kName, "the display pair is not declared");
		const GraphResources::Options persistent{ .lifetime = GraphResources::Lifetime::Persistent };
		// The declaration's size replaces the one texel.
		const auto descOf = [](DXGI_FORMAT a_format, UINT a_written) {
			return D3D11_TEXTURE2D_DESC{ .Width = 1,
				.Height = 1,
				.MipLevels = 1,
				.ArraySize = 1,
				.Format = a_format,
				.SampleDesc = { .Count = 1 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | a_written };
		};

		// NVIDIA's sl.common has no R8_UNORM in its Vulkan formats and logs an error for it several times a frame.
		const auto mask = [&](const char* a_name) {
			return DeclareTexture2D(a_name, RenderSized(descOf(DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS)), persistent,
				ExistsWhen(DependsOn(Vars::UpscaleMethod()), [](const Inputs& a_in) { return SdkMethod(a_in.Get(Vars::UpscaleMethod())); }));
		};
		a_impl.reactiveMask = mask("Upscaling::ReactiveMask");
		a_impl.transparencyMask = mask("Upscaling::TransparencyCompositionMask");

		D3D11_TEXTURE2D_DESC display{};
		Targets::DisplayColourTexture()->GetDesc(&display);
		// Born black: a first evaluate that the SDK refuses writes nothing, and the sharpening still reads it.
		a_impl.sharpenSource = DeclareTexture2D("Upscaling::SharpenSource", DisplaySized(descOf(display.Format, D3D11_BIND_UNORDERED_ACCESS)),
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Zero() },
			ExistsWhen(DependsOn(Vars::UpscaleMethod(), settings.sharpnessEnabledDLSS), [](const Inputs& a_in) { return SharpensIn(a_in); }));

		// FFX derives the UI as the back buffer minus the hudless colour, so the two agree in format. The back buffer keeps its format for
		// the session. HDR is only on with 10 bits, and its composite writes them from a compute shader.
		const auto format = Targets::FramebufferFormat();
		const UINT written = D3D11_BIND_RENDER_TARGET | (format == DXGI_FORMAT_R10G10B10A2_UNORM ? UINT(D3D11_BIND_UNORDERED_ACCESS) : 0u);
		a_impl.hudless = DeclareTexture2D(kHudlessName, DisplaySized(descOf(format, written)), persistent,
			ExistsWhen(DependsOn(Vars::PresentationConfig()), [](const Inputs& a_in) { return GeneratesIn(a_in); }));
	}

	void DeclareClients(Impl& a_impl)
	{
		using namespace RenderGraph::Frame;
		const auto& settings = globals::features::upscaling.settings;
		a_impl.evaluateClient = DeclareClient<bool>(
			kEvaluateClientId, DependsOn(Vars::UpscaleMethod(), settings.sharpnessEnabledDLSS),
			[](const Inputs& a_in) -> std::optional<bool> {
				// Only the SDK upscalers evaluate. The evaluate's images are legacy interop uses, which would keep TAA's display colour out
				// of the frame placement if the pass were in its build.
				if (!SdkMethod(a_in.Get(Vars::UpscaleMethod())))
					return std::nullopt;
				return SharpensIn(a_in);
			},
			[&a_impl](const bool& a_sharpen, FrameAnchors::ClientDesc& a_client) {
				MakeEvaluateClient(a_impl, a_sharpen, a_client);
				return true;
			});
		a_impl.displayClient = DeclareClient<DisplayFill>(
			kDisplayClientId, DependsOn(Vars::DisplaySize(), Vars::RenderSize(), Vars::UpscaleMethod()),
			[](const Inputs& a_in) -> std::optional<DisplayFill> { return DisplayFillOf(a_in); },
			[&a_impl](const DisplayFill& a_fill, FrameAnchors::ClientDesc& a_client) {
				MakeDisplayClient(a_impl, a_fill, a_client);
				return true;
			});
		a_impl.generationClient = DeclareClient<HudlessKey>(
			kFrameGenerationClientId, DependsOn(Vars::DisplaySize(), Vars::HdrEnabled(), Vars::PresentationConfig()),
			[](const Inputs& a_in) -> std::optional<HudlessKey> {
				auto source = HudlessSourceIn(a_in);
				if (!GeneratesIn(a_in) || !source)
					return std::nullopt;
				return HudlessKey{ a_in.Get(Vars::DisplaySize()), std::move(source), a_in.Get(Vars::HdrEnabled()) };
			},
			[&a_impl](const HudlessKey& a_key, FrameAnchors::ClientDesc& a_client) {
				MakeGenerationClient(a_impl, a_key, a_client);
				return true;
			});
	}
}

UpscalingPasses::UpscalingPasses() = default;
UpscalingPasses::~UpscalingPasses() = default;

void UpscalingPasses::Setup()
{
	if (!BeginSetup())
		return;
	try {
		impl = std::make_unique<Impl>();
		impl->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		impl->latch = RenderGraph::MakeLatch("cs.upscaling.jitter", static_cast<std::uint32_t>(sizeof(Upscaling::JitterCB)));
		impl->hudlessGate = RenderGraph::RunGate::Create("cs.upscaling.hudless.gate");
		impl->hudlessLatch = RenderGraph::MakeLatch("cs.upscaling.hudless.latch", static_cast<std::uint32_t>(sizeof(HDRDisplay::HDROutputConstants)));
		impl->displayGate = RenderGraph::RunGate::Create("cs.upscaling.display.gate", kDisplayEntries);
		impl->evaluateLatch = RenderGraph::MakeLatch("cs.upscaling.evaluate.latch", static_cast<std::uint32_t>(sizeof(EvaluateConstants)));
		impl->evaluateGate = RenderGraph::RunGate::Create("cs.upscaling.evaluate.gate", kEvaluateEntries);
		const auto colour = [](auto a_target) { return FrameAnchors::EngineTexture(FrameAnchors::Colour(a_target)); };
		impl->main = colour(RE::RENDER_TARGETS::kMAIN);
		impl->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN));
		impl->motion = colour(RE::RENDER_TARGETS::kMOTION_VECTOR);
		impl->taaMask = colour(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK);
		impl->normals = colour(RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK);
		impl->normalsSwap = colour(RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK_SWAP);
		if (!impl->main || !impl->depth || !impl->motion || !impl->taaMask || !impl->normals || !impl->normalsSwap)
			Fatal("its engine targets could not be imported");

		// Built on the programs queue while the game loads. The first revision start after this waits for them.
		using RenderGraph::Programs::Queue;
		const auto formatOf = [](Targets::TargetRef a_target) { return rhi::helpers::ToRHI(Targets::ViewFormat(a_target)); };
		impl->sampledCopyProgram = Queue("Upscaling display colour",
			RasterProgram::Desc{ .pixelSource = kCopyShader,
				.constantWords = ShaderBindings::Words<SampledCopyBlock>(),
				.defines = { { L"SAMPLED_COPY", L"" } },
				.targets = { { .format = formatOf(Targets::Colour(RE::RENDER_TARGETS::kMAIN, Targets::View::Rtv)) } } });
		impl->depthOnlyProgram = Queue("Upscaling display depth",
			RasterProgram::Desc{ .pixelSource = kDepthShader,
				.constantWords = ShaderBindings::Words<DepthOnlyBlock>(),
				.depthFormat = formatOf(Targets::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, Targets::View::Dsv)),
				.depth = { .depthEnable = true, .depthWrite = true, .depthFunc = rhi::CompareOp::Always } });
		impl->encodeProgram = Queue("Upscaling masks",
			ComputeProgram::Desc{ .source = kEncodeShader, .constantWords = ShaderBindings::Words<EncodeBlock>(), .commonDefines = false });
		impl->sharpenProgram = Queue("Upscaling sharpening",
			ComputeProgram::Desc{ .source = kSharpenShader, .constantWords = ShaderBindings::Words<SharpenBlock>(), .commonDefines = false });
		impl->copyProgram = Queue("Upscaling copy",
			RasterProgram::Desc{ .pixelSource = kCopyShader,
				.constantWords = ShaderBindings::Words<CopyBlock>(),
				.targets = { { .format = rhi::helpers::ToRHI(Targets::FramebufferFormat()) } } });
		if (!impl->linearSampler)
			Fatal("its sampler could not be made");
		DeclareTextures(*impl);
		DeclareClients(*impl);
		logger::info("[ORG] Upscaling's own passes run on the render graph; the upscaler's evaluate is the post stage's pass");
	} catch (const std::exception& e) {
		Fatal(fmt::format("its setup threw ({})", e.what()));
	}
}

std::mutex& UpscalingPasses::SdkRecordMutex()
{
	static std::mutex s_mutex;
	return s_mutex;
}

bool UpscalingPasses::EvaluateScheduled() const
{
	return FrameAnchors::Place(kEvaluateClientId, FrameAnchors::Anchor::Upscale).draws;
}

void UpscalingPasses::QueueEvaluate(std::string a_label, EvaluateRecord a_record)
{
	impl->evaluate = std::make_shared<const SdkWork>(SdkWork{ std::move(a_label), std::move(a_record) });
}

bool UpscalingPasses::QueueFrameGenInputs(std::string a_label, EvaluateRecord a_record)
{
	// Without the client in the stage's build the frame is presented without generation. A new registration draws only once it switched in.
	if (!IsActive() || !GeneratesIn(RenderGraph::Frame::Revision::Adopted()) || !FrameAnchors::Place(kFrameGenerationClientId, FrameAnchors::Anchor::FrameGeneration).draws)
		return false;
	impl->generation = std::make_shared<const SdkWork>(SdkWork{ std::move(a_label), std::move(a_record) });
	const bool ran = FrameAnchors::Run(FrameAnchors::Anchor::FrameGeneration);
	impl->generation.reset();
	return ran;
}

namespace
{
	/** @brief The last render frames' outcomes: the frame plus one, then eight bits of outcome. The render thread writes, a diagnostic reads. */
	std::array<std::atomic<std::uint64_t>, 256> g_outcomes{};
}

std::string UpscalingPasses::DescribeFrame(std::uint64_t a_frame)
{
	constexpr std::array<const char*, 6> kNames{ "upscaled", "no SDK upscaler", "suspended", "not in the schedule yet", "the evaluate was skipped", "the anchor did not run" };
	const auto packed = g_outcomes[a_frame % g_outcomes.size()].load(std::memory_order_relaxed);
	return fmt::format("render frame {}: {}", a_frame, packed >> 8 == a_frame + 1 ? kNames[packed & 0xFF] : "not traced");
}

bool UpscalingPasses::Run(Outcome a_outcome)
{
	const auto result = FrameAnchors::Run(FrameAnchors::Anchor::Upscale);
	impl->evaluate.reset();
	const auto outcome = a_outcome == Outcome::Upscaled && !result ? Outcome::NotRun : a_outcome;
	const auto frame = Snapshot::Render().frame;
	g_outcomes[frame % g_outcomes.size()].store((frame + 1) << 8 | std::to_underlying(outcome), std::memory_order_relaxed);
	return DisplayFillOf(RenderGraph::Frame::Revision::Adopted()) != DisplayFill::Copy;
}
