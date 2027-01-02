#pragma once

/**
* The framework each Post Processing sub-effect's passes plug into.
*
* At the Tonemap anchor the chain runs each enabled sub-effect in ChainOrder over transient images and leaves the result in kMAIN. It is
* one declared client (Frame/Declare.h). A changed key builds it at the next revision, and until that is adopted frames keep the build
* they have, so what one build's commits need lives in its Run, never in the effect. Never put a per-frame value in the key.
*/
#include "Features/PostProcessing.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/ShaderBindings.h"
#include <Render/ConstantViews.h>
#include <Render/RunReadback.h>

#include <Render/RunRef.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace org
{
	class LatchBlock;
	class RenderGraph;
	class RenderPass;
	class Resource;
	class VersionedBuffer;
}

namespace GraphResources
{
	class Resource;
}

namespace RenderGraph
{
	class RunGate;
}

namespace PostChain
{
	/** @brief The scene the chain works on: kMAIN, which after the upscale is the display pair's colour. */
	FrameAnchors::Texture SceneMain();

	/** @brief For every effect together, per run. */
	inline constexpr std::uint32_t kLatchBytes = 16384;

	/** @brief Covers every mip of its texture. */
	inline constexpr std::uint32_t kAllMips = RenderGraph::AnchorPasses::kAllMips;

	/** @brief Converts a texel (PostProcessing::CopyCB). */
	inline constexpr const char* kCopyShader = "PostProcessing/copy.ps.hlsl";

	/** @brief One per condition and size, and one per Builder::Gate. */
	inline constexpr std::uint32_t kGateEntries = 128;

	struct Image
	{
		FrameAnchors::Texture graph;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t mip = kAllMips;  // kAllMips for the whole texture

		explicit operator bool() const { return static_cast<bool>(graph); }

		/** @brief A draw targets that mip, and a Bind::Srv reads a view of that mip alone. */
		Image Mip(std::uint32_t a_mip) const
		{
			Image image = *this;
			image.mip = a_mip;
			return image;
		}
	};

	/** @brief kMAIN's size and the main targets' formats. */
	struct Shape
	{
		UINT width = 0, height = 0;  // every chain image has kMAIN's size
		DXGI_FORMAT mainFormat = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT mainCopyFormat = DXGI_FORMAT_UNKNOWN;  // the format most sub-effects give their output

		bool operator==(const Shape&) const = default;
	};

	template <class T>
	struct LatchRegion
	{
		std::uint32_t offset = 0;
	};

	/** @brief Side outputs Composite reads by name. Composite treats a group with a missing entry as that contributor being off. */
	namespace Published
	{
		// Mip 1 of the bloom chain, which Composite upsamples.
		inline constexpr std::string_view kBloomOutput = "PostProcessing::CODBloom::Bloom";
		// RGBA16F at half the chain's size, at least 1x1.
		inline constexpr std::string_view kLensFlareOutput = "PostProcessing::LensFlare::GhostHalo";
		inline constexpr std::string_view kGlare = "PostProcessing::PhysicalGlare::Output";
		// A structured buffer of one float, plus a HistogramAutoExposure::AutoExposureCB.
		inline constexpr std::string_view kAdaptation = "PostProcessing::AutoExposure::Adaptation";
		inline constexpr std::string_view kAutoExposureConstants = "PostProcessing::AutoExposure::Constants";
		// Mip 0 log luminance, the 3D luminance grid, the blurred base and a LocalExposure::LocalExposureCB.
		inline constexpr std::string_view kLogLuminance = "PostProcessing::LocalExposure::LogLuminance";
		inline constexpr std::string_view kLuminanceGrid = "PostProcessing::LocalExposure::LuminanceGrid";
		inline constexpr std::string_view kBlurredLuminance = "PostProcessing::LocalExposure::BlurredLuminance";
		inline constexpr std::string_view kLocalExposureConstants = "PostProcessing::LocalExposure::Constants";
		// DoF's smoothed focus distance in km, R32F 1x1, written before Physical Lens runs.
		inline constexpr std::string_view kDoFFocus = "PostProcessing::DoF::Focus";
		// Physical Lens's image mapping (RGBA32F array of 3) and its PhysicalLensImaging::DiffractionParameters region.
		inline constexpr std::string_view kPhysicalLensMapping = "PostProcessing::PhysicalLens::ChromaticMapping";
		inline constexpr std::string_view kPhysicalLensDiffraction = "PostProcessing::PhysicalLens::DiffractionParameters";
		// Physical Lens's ghosts (R32F array of 3, half the chain's size) and its diffraction outputs (Composite's TexWave inputs).
		inline constexpr std::string_view kPhysicalLensGhosts = "PostProcessing::PhysicalLens::Ghosts";
		inline constexpr std::string_view kPhysicalLensWaveKernel = "PostProcessing::PhysicalLens::DiffractionCore";
		inline constexpr std::string_view kPhysicalLensWaveRegions = "PostProcessing::PhysicalLens::Regions";
		inline constexpr std::string_view kPhysicalLensWaveSources = "PostProcessing::PhysicalLens::DiffractionSources";
		inline constexpr std::string_view kPhysicalLensWaveTiles = "PostProcessing::PhysicalLens::DiffractionTiles";
		inline constexpr std::string_view kPhysicalLensWaveTail = "PostProcessing::PhysicalLens::DiffractionRadiance";
		// Color Grading's LUT (RGBA16F, ColorGrading::LUTDim cubed) and its ColorGrading::ColorCB region, which Composite reads when
		// it applies the grading itself (Fusion::Graded).
		inline constexpr std::string_view kColorGradingLUT = "PostProcessing::ColorGrading::LUT";
		inline constexpr std::string_view kColorGradingConstants = "PostProcessing::ColorGrading::Constants";
		// While ColorGradingSave wants the graded image: the texture SaveGraded copies it into, and the copy's PostProcessing::CopyCB.
		inline constexpr std::string_view kSavedGrading = "PostProcessing::ColorGrading::Saved";
		inline constexpr std::string_view kSavedGradingConstants = "PostProcessing::ColorGrading::SavedConstants";
	}

	/**
	* @brief How the chain ends Composite's draw, with linear lighting only. Graded: it applies Color Grading's LUT, so Color Grading builds
	* before it and only bakes. GradedLast: the same with nothing after it. Converted: no grading and nothing after it, so it applies the
	* output conversion. The last two write Builder::Posted, else kMAIN, and need no output copy, except a GradedLast that reads kMAIN.
	*/
	enum class Fusion : std::uint8_t
	{
		None,
		Graded,
		GradedLast,
		Converted
	};

	constexpr bool Grades(Fusion a_fusion) { return a_fusion == Fusion::Graded || a_fusion == Fusion::GradedLast; }

	/** @brief Draws and dispatches under it run only on frames Commit opens it, each with its own size. The default one is always open. */
	struct Condition
	{
		std::uint32_t index = 0;
	};

	/** @brief For a dispatch whose size only the frame knows: it runs on frames Commit opens it, with the group counts given there. */
	struct GateEntry
	{
		std::uint32_t index = 0;
	};

	/**
	* @brief Adds the chain's Image and LatchRegion forms. Unused is a handle the shader never reads on this pass.
	* Shared makes the client upload CS's shared constants at the anchor.
	*/
	struct Bind : RenderGraph::AnchorPasses::Bind
	{
		using Base = RenderGraph::AnchorPasses::Bind;
		using Base::Srv;
		using Base::Uav;

		Bind() = default;
		Bind(Base a_bind) :
			Base(std::move(a_bind)) {}

		static Base Srv(const Image& a_image) { return Base::Srv(a_image.graph, a_image.mip); }
		static Base SrvArray(const Image& a_image) { return Base::SrvArray(a_image.graph, a_image.mip); }
		static Base Uav(const Image& a_image) { return Base::Uav(a_image.graph, a_image.mip); }
		static Base UavArray(const Image& a_image) { return Base::UavArray(a_image.graph, a_image.mip); }
		/** @brief The shared sampler of the preset, which lives for the session. Render thread. */
		static Base Sampler(ShaderBindings::SamplerPreset a_preset) { return Base::Handle(ShaderBindings::Sampler(a_preset).Index()); }
		template <class T>
		static Base Latch(const LatchRegion<T>& a_region)
		{
			return Base::Latch(a_region.offset);
		}
		/** @brief A region of Builder::ConstantLatch, for a CBUFFER entry. */
		template <class T>
		static Base Constants(const LatchRegion<T>& a_region)
		{
			return Base::Constants(a_region.offset);
		}
	};

	using Defines = std::vector<std::pair<std::string, std::string>>;

	/** @brief A file under Shaders/ and its entry point. */
	struct Shader
	{
		std::string source;
		std::wstring entry = L"main";
		Defines defines{};  // besides the common and stage ones
	};

	struct FullscreenDraw
	{
		std::string name;  // the pass is "cs.pp.<effect>.<name>"
		Shader shader;
		std::wstring vertexEntry{};          // of the same file and defines, in place of the fullscreen triangle
		rhi::BlendAttachment blend{};        // off by default
		std::vector<Bind> bindings;          // in the order of the shader's resource list
		Image target;                        // or one mip of it
		std::optional<std::uint32_t> slice;  // the one slice of an array target
		rhi::LoadOp load = rhi::LoadOp::Load;
		Condition when;
		// The draw's counts, from a buffer a GPU pass wrote. A kept recording draws them on closed frames too, so they are zero then.
		std::shared_ptr<org::Resource> arguments;
		std::uint32_t argumentsOffset = 0;
	};

	struct ComputeDispatch
	{
		std::string name;
		Shader shader;
		std::vector<Bind> bindings;
		std::array<std::uint32_t, 3> groups{ 1, 1, 1 };
		Condition when;
		std::optional<GateEntry> gate;             // in place of groups and when
		std::shared_ptr<org::Resource> arguments;  // the counts, as FullscreenDraw::arguments
		std::uint32_t argumentsOffset = 0;
	};

	struct BuildState;

	/**
	* @brief Render thread, during one run of the effects' BuildRun. There are two for each build. The first is a listing, which only notes the
	* programs, so that they are compiled before the revision starts: images and names are made as in a build, but no pass is.
	*/
	class Builder final
	{
	public:
		Builder(BuildState& a_state, const Shape& a_shape, bool a_linear, Fusion a_fusion, std::string_view a_effect);

		const Shape& GetShape() const { return shape; }

		/** @brief Whether linear lighting is on for this chain: the scene is stored pre-exposed. */
		bool Linear() const { return linear; }

		/** @brief Composite's fused output for this chain. */
		Fusion GetFusion() const { return fusion; }

		/** @brief The last image an earlier stage wrote. */
		const Image& Current() const;

		/** @brief kMAIN, which the output copy writes, or Composite itself (Fusion). */
		const Image& Main() const;

		/** @brief Whether Current is kMAIN: no earlier stage made an image of its own. */
		bool ReadsMain() const { return Current().graph == Main().graph; }

		/**
		* @brief Where a Composite that ends the chain writes the result (ImageSpace::PostedScene). Null when no step of the revision's tonemap
		* reads it there (PostProcessingPasses::PostsScene).
		*/
		const Image& Posted() const;

		/** @brief For an effect that writes the main image. */
		void SetCurrent(const Image& a_image);

		/** @brief A transient kMAIN-sized image. The SRV is always there. */
		Image CreateImage(std::string_view a_name, DXGI_FORMAT a_format, UINT a_bindFlags);

		Image CreateImage(std::string_view a_name, DXGI_FORMAT a_format, UINT a_bindFlags, UINT a_width, UINT a_height, UINT a_mips = 1,
			UINT a_slices = 1);

		/** @brief Each mip is read and written through Image::Mip. */
		Image CreateMipChain(std::string_view a_name, DXGI_FORMAT a_format, UINT a_bindFlags, UINT a_mips);

		/**
		* @brief An effect-owned history or persistent twin, at every build. A declared twin is bound with Bind::Srv(twin) or ImageOf, never
		* through Graph().
		*/
		void Register(const GraphResources::Resource& a_resource);
		/** @brief The same for a graph resource that is not a twin, such as a constant buffer. */
		void Register(std::shared_ptr<org::Resource> a_resource);

		/** @brief Find returns it, or a null image. */
		void Publish(std::string_view a_name, const Image& a_image);
		Image Find(std::string_view a_name) const;

		/** @brief Whether an earlier effect of this chain published an image or a latch region under a_name. */
		bool Published(std::string_view a_name) const;

		/** @brief FindLatch returns it. A region published for another type fails the build. */
		template <class T>
		void PublishLatch(std::string_view a_name, const LatchRegion<T>& a_region)
		{
			PublishLatchBytes(a_name, a_region.offset, static_cast<std::uint32_t>(sizeof(T)));
		}
		template <class T>
		std::optional<LatchRegion<T>> FindLatch(std::string_view a_name)
		{
			const auto offset = FindLatchBytes(a_name, static_cast<std::uint32_t>(sizeof(T)));
			return offset ? std::optional<LatchRegion<T>>(LatchRegion<T>{ *offset }) : std::nullopt;
		}

		Condition When();
		GateEntry Gate();

		/** @brief The chain's gate and a_when's entry in it, for an effect's own passes (Add) that skip closed runs. */
		std::pair<std::shared_ptr<const RenderGraph::RunGate>, std::uint32_t> RunGate(Condition a_when);

		/** @brief 16-byte aligned, at most kLatchBytes for the whole build. */
		template <class T>
		LatchRegion<T> Latch()
		{
			static_assert(sizeof(T) % 4 == 0, "a latch region is whole 32-bit words");
			return { Reserve(static_cast<std::uint32_t>(sizeof(T))) };
		}

		/** @brief A region a pass may also read as a constant buffer (Bind::Constants), which needs a coarser alignment. */
		template <class T>
		LatchRegion<T> ConstantLatch()
		{
			static_assert(sizeof(T) % 4 == 0, "a latch region is whole 32-bit words");
			return { Reserve(static_cast<std::uint32_t>(sizeof(T)), org::ConstantViews::kAlignment) };
		}

		/** @brief The regions are offsets into a run's region of it. Null in a listing. */
		std::shared_ptr<const org::LatchBlock> LatchBlock() const;

		void Draw(FullscreenDraw a_draw);
		void Dispatch(ComputeDispatch a_dispatch);

		/** @brief For an effect's own pass (Add). Null in a listing. */
		std::shared_ptr<const ComputeProgram> Program(ComputeProgram::Desc a_desc);

		/** @brief make is called at each graph build. The pass has no gate, so its Prepare decides whether it has work. */
		void Add(std::string_view a_name, FrameAnchors::PassKind a_kind, std::function<std::shared_ptr<org::RenderPass>()> a_make);

		/** @brief A pass that copies the first bytes of buffer a_source into part a_part. */
		void AddReadback(std::string_view a_name, const org::RunReadback& a_readback, std::uint32_t a_part, std::shared_ptr<org::Resource> a_source);
		/** @brief The same for mip 0 of a small 2D texture. Rows are 256 bytes apart. */
		void AddReadback(std::string_view a_name, const org::RunReadback& a_readback, std::uint32_t a_part, std::shared_ptr<org::Resource> a_source,
			std::uint32_t a_width, std::uint32_t a_height);

		/** @brief The reason is logged and the build fails, which is fatal. */
		void Fail(std::string_view a_reason);

		bool Failed() const;

	private:
		std::uint32_t Reserve(std::uint32_t a_bytes, std::uint32_t a_alignment = 16);
		std::string Step(std::string_view a_step) const;
		std::uint32_t EntryFor(Condition a_when, const std::optional<std::array<std::uint32_t, 3>>& a_groups);
		void PublishLatchBytes(std::string_view a_name, std::uint32_t a_offset, std::uint32_t a_size);
		std::optional<std::uint32_t> FindLatchBytes(std::string_view a_name, std::uint32_t a_size);

		BuildState& state;
		Shape shape;
		bool linear = false;
		Fusion fusion = Fusion::None;
		std::string effect;
	};

	/** @brief An image of a kept twin, its slot when it is declared. */
	Image ImageOf(const GraphResources::Resource& a_twin, DXGI_FORMAT a_format);

	class CommitContext
	{
	public:
		CommitContext(const BuildState& a_state, const org::RunRef& a_run, float2 a_displaySize) :
			state(a_state), run(a_run), displaySize(a_displaySize) {}

		template <class T>
		void Write(const LatchRegion<T>& a_region, const T& a_value) const
		{
			WriteBytes(a_region.offset, &a_value, sizeof(T));
		}

		/** @brief They stay closed on every other frame. */
		void Open(Condition a_when) const;
		void Open(GateEntry a_entry, std::uint32_t a_x, std::uint32_t a_y = 1, std::uint32_t a_z = 1) const;

		/** @brief The run being committed, for an effect's own latch block. */
		const org::RunRef& Run() const { return run; }

		/** @brief The display size in pixels: the chain runs after the upscale. */
		float2 DisplaySize() const { return displaySize; }

	private:
		void WriteBytes(std::uint32_t a_offset, const void* a_data, std::size_t a_size) const;

		const BuildState& state;
		org::RunRef run;
		float2 displaySize;
	};

	/** @brief The values' bytes, for a RenderGraph::Frame::KeyedBake whose key is a whole constant block. */
	template <class... T>
	std::array<std::byte, (sizeof(T) + ...)> BytesOf(const T&... a_values)
	{
		std::array<std::byte, (sizeof(T) + ...)> bytes;
		std::size_t at = 0;
		((std::memcpy(bytes.data() + at, &a_values, sizeof(T)), at += sizeof(T)), ...);
		return bytes;
	}

	/** @brief Called by the effect that drew the graded image: copies it into Published::kSavedGrading, if Color Grading published that. */
	void SaveGraded(Builder& a_builder, const Image& a_graded);

	/** @brief A readback of an effect, kept across its builds, with one part per copy. Its errors are fatal. */
	std::shared_ptr<org::RunReadback> MakeReadback(std::string_view a_name, std::vector<std::uint32_t> a_parts);

	/**
	* @brief What one build's commits use: its latch regions, gate entries and what it was built for. A frame that still runs an older
	* build commits that build's Run.
	*/
	class Run
	{
	public:
		virtual ~Run() = default;

		/** @brief In the epoch, each frame this build runs. */
		virtual void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) = 0;

		/** @brief After a frame whose commit reached the GPU with this build. Render thread. */
		virtual void Executed() {}
	};

	/** @brief A Run from a_commit(const CommitContext&, PostProcessFeature&) and a_executed(). */
	template <class CommitFn, class ExecutedFn>
	std::shared_ptr<Run> MakeRun(CommitFn a_commit, ExecutedFn a_executed)
	{
		struct FunctionRun final : Run
		{
			FunctionRun(CommitFn a_onCommit, ExecutedFn a_onExecuted) :
				onCommit(std::move(a_onCommit)), onExecuted(std::move(a_onExecuted)) {}
			void Commit(const CommitContext& a_context, PostProcessFeature& a_feature) override { onCommit(a_context, a_feature); }
			void Executed() override { onExecuted(); }
			CommitFn onCommit;
			ExecutedFn onExecuted;
		};
		return std::make_shared<FunctionRun>(std::move(a_commit), std::move(a_executed));
	}
	template <class CommitFn>
	std::shared_ptr<Run> MakeRun(CommitFn a_commit)
	{
		return MakeRun(std::move(a_commit), [] {});
	}

	/**
	* @brief All that BuildRun gets of the revision: the words Key and Update appended for it. The sub-feature's settings may
	* be newer.
	*/
	struct EffectInputs
	{
		std::span<const std::uint64_t> key;       // from Key
		std::span<const std::uint64_t> observed;  // from Update, as the revision carries them
		// The scene's depth after the upscale, and the motion vectors at the world's size.
		FrameAnchors::Texture depth, motion;
		std::uint64_t shaderGeneration = 0;  // raised when the shaders are compiled again, so what an effect keeps across builds is made again
	};

	/** @brief One per pipeline slot for the session. Never keep the sub-feature, since PostProcessing::SetupResources makes new ones. */
	class Effect
	{
	public:
		virtual ~Effect() = default;

		/** @brief Render thread, once, with the settings bound. Adds what Key reads to a_dependencies and declares the effect's kept textures. */
		virtual void Declare([[maybe_unused]] PostProcessFeature& a_feature, [[maybe_unused]] RenderGraph::Frame::Dependencies& a_dependencies) {}

		/**
		* @brief Render thread, when a revision starts. Appends what the passes depend on among a_values to a_key. a_feature is for its
		* settings' variables, never their live values.
		*/
		virtual void Key([[maybe_unused]] const RenderGraph::Frame::Inputs& a_values, [[maybe_unused]] const PostProcessFeature& a_feature,
			[[maybe_unused]] std::vector<std::uint64_t>& a_key)
		{}

		/**
		* @brief Render thread, each frame the effect is in the chain. Appends to a_observed what the passes depend on that is no variable yet
		* (an import's identity, a loaded file, a debug switch). A build's words may be older than what the effect holds from the last Update,
		* so passes are chosen from the words.
		*/
		virtual void Update([[maybe_unused]] PostProcessFeature& a_feature, [[maybe_unused]] std::vector<std::uint64_t>& a_observed) {}

		/**
		* @brief Render thread, for a listing and then for the build itself (Builder). Its passes and names follow from a_builder and a_inputs
		* alone. A listing's Run is dropped, so what is kept across builds is made once and changed only by a Run.
		* @return The build's Run. Null only after failing the builder, which is fatal.
		*/
		virtual std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) = 0;
	};

	// Add an effect's factory here and in kChainSlots.
	std::unique_ptr<Effect> MakeVignette();
	std::unique_ptr<Effect> MakeColorGrading();
	std::unique_ptr<Effect> MakeBorder();
	std::unique_ptr<Effect> MakeLensFlare();
	std::unique_ptr<Effect> MakeCODBloom();
	std::unique_ptr<Effect> MakePhysicalGlare();
	std::unique_ptr<Effect> MakeDoF();
	std::unique_ptr<Effect> MakeCamera();
	std::unique_ptr<Effect> MakeComposite();
	std::unique_ptr<Effect> MakeMotionBlur();
	std::unique_ptr<Effect> MakeLocalExposure();
	std::unique_ptr<Effect> MakeHistogramAutoExposure();
	std::unique_ptr<Effect> MakePhysicalLens();
}
