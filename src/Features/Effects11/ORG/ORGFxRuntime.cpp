// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGFxRuntime.h"
#include "Snapshot/EngineReads.h"

#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"
#include <winrt/base.h>

#include <cstring>

#include <ORGModuleServices/Fx/FxLower.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include "Features/Effects11.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/Effects11/SettingManager.h"
#include "Features/Effects11/TextureManager.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/TonemapAnchor.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

namespace OrgFx = org::services::fx;

namespace
{
	constexpr const char* kClientId = "cs.effects11";
	constexpr std::int32_t kFirstOrder = 100;
	constexpr std::uint32_t kRegionAlignment = 16;

	static_assert(OrgFx::kMaxPushWords == ShaderBindings::kMaxPushWords, "OrgFx::kMaxPushWords must match ShaderBindings::kMaxPushWords");

	using Res = FrameAnchors::Texture;
	using Lifetime = GraphResources::Lifetime;
	namespace AP = RenderGraph::AnchorPasses;
	namespace RF = RenderGraph::Frame;

	/** @brief In the order ExecuteEffects runs them. */
	enum class Fx : std::uint8_t
	{
		DepthOfField,
		Bloom,
		Lens,
		Adaptation,
		Effect,
		PostPass,
		Count
	};
	constexpr std::size_t kEffects = static_cast<std::size_t>(Fx::Count);

	/** @brief Graph textures standing in for TextureManager's and the effects' own. Size 0 means the screen's. */
	struct TextureSpec
	{
		std::string_view name;
		std::uint32_t size;
		DXGI_FORMAT format;
		Lifetime lifetime;
		bool uav = false;
	};

	// Textures a later effect reads even when their chain did not run are History, since FX11 then reads last frame's.
	// The others are written before every read and may alias.
	constexpr TextureSpec kTextures[] = {
		// FX11's kMAIN, colour corrected in place. Engine targets need not have a UAV, so use our own, in kMAIN's format
		// (UNKNOWN here, see FormatOf): its copy, correction and the effects' reads round as FX11's do in kMAIN.
		{ "Original", 0, DXGI_FORMAT_UNKNOWN, Lifetime::Transient, true },
		{ "SDRTemp", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "SDRTemp2", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "Scratch", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "HDRTemp", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "HDRTemp2", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "Lens", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "Bloom", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "BloomTemp", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		// FX11 binds TextureManager's 1024 texture and its mips only as single-mip views, so they are three textures.
		{ "Downsampled", 1024, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "Downsampled512", 512, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "Downsampled256", 256, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "SunMasked", ENBAdaptation::kSunMaskSize, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "AdaptationCurrent", 16, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "Adaptation", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::Transient },
		{ "AdaptationHistory", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		// FX11 swaps each pair by frame parity. Here the history copies are made after the frame's write.
		// All kept, since a technique the effect lacks leaves its texture as it was.
		{ "DofAperture", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofApertureHistory", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofReadFocus", 16, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofFocus", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofFocusHistory", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		// A pass's input when its RenderTarget annotation names that input (Effect::CopyPassInput), one per chain texture shape.
		{ "PassInput", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::Transient },
		{ "PassInputSDR", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "PassInput1024", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::Transient },
		// What FX11 reads through a null view.
		{ "Black", 1, DXGI_FORMAT_R8G8B8A8_UNORM, Lifetime::Persistent },
		{ "RenderTargetRGBA32", 0, DXGI_FORMAT_R8G8B8A8_UNORM, Lifetime::History },
		{ "RenderTargetRGBA64", 0, DXGI_FORMAT_R16G16B16A16_UNORM, Lifetime::History },
		{ "RenderTargetRGBA64F", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTargetR16F", 0, DXGI_FORMAT_R16_FLOAT, Lifetime::History },
		{ "RenderTargetR32F", 0, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "RenderTargetRGB32F", 0, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::History },
		{ "RenderTarget1024", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTarget512", 512, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTarget256", 256, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTarget128", 128, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTarget64", 64, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTarget32", 32, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "RenderTarget16", 16, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
	};

	const TextureSpec* FindSpec(std::string_view a_name)
	{
		for (const auto& spec : kTextures)
			if (spec.name == a_name)
				return &spec;
		return nullptr;
	}

	/** @brief kMAIN's RTV format, fixed for the session. R16G16B16A16_FLOAT when the target is unknown. */
	DXGI_FORMAT MainFormat()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		const auto format = Targets::ViewFormat(Targets::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN), Targets::View::Rtv));
		return format != DXGI_FORMAT_UNKNOWN ? format : DXGI_FORMAT_R16G16B16A16_FLOAT;
	}

	/** @brief A row's format: its own, or kMAIN's for a row that names none (Original). */
	DXGI_FORMAT FormatOf(const TextureSpec& a_spec)
	{
		return a_spec.format != DXGI_FORMAT_UNKNOWN ? a_spec.format : MainFormat();
	}

	bool IsRenderTargetName(std::string_view a_name)
	{
		return a_name.starts_with("RenderTarget") && FindSpec(a_name);
	}

	/**
	* @brief Resolves a RenderTarget annotation as Effect::GetRenderTargetView does.
	* Empty when FX11 finds no texture by that name and so draws to the chain's output.
	*/
	std::string_view RenderTargetOf(std::string_view a_name, std::span<const std::pair<std::string_view, std::string_view>> a_own)
	{
		if (IsRenderTargetName(a_name))
			return a_name;
		for (const auto& [fx11, graph] : a_own)
			if (fx11 == a_name)
				return graph;
		// FX11's swaps between these, such as bloom and adaptation, are fixed textures here, so a write lands where the plan names first.
		static constexpr std::pair<std::string_view, std::string_view> kCommon[] = {
			{ "TextureHDRTemp", "HDRTemp" },
			{ "TextureHDRTemp2", "HDRTemp2" },
			{ "TextureSDRTemp", "SDRTemp" },
			{ "TextureSDRTemp2", "SDRTemp2" },
			{ "TextureBloom", "Bloom" },
			{ "TextureBloomTemp", "BloomTemp" },
			{ "TextureLens", "Lens" },
			{ "TextureAdaptation", "Adaptation" },
			{ "TextureAdaptationSwap", "AdaptationHistory" },
		};
		for (const auto& [fx11, graph] : kCommon)
			if (fx11 == a_name)
				return graph;
		return {};
	}

	/** @brief The display size of a revision's values. Before the first display size, the engine's screen. */
	RF::Vars::Extent2D DisplayOf(const RF::Inputs& a_in)
	{
		auto display = a_in.Get(RF::Vars::DisplaySize());
		if (!display.width || !display.height) {
			const auto* graphics = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
			display = { static_cast<std::uint32_t>(graphics->screenWidth), static_cast<std::uint32_t>(graphics->screenHeight) };
		}
		return display;
	}

	/** @brief A texture's row in kTextures. */
	std::uint32_t RowOf(const TextureSpec& a_spec)
	{
		return static_cast<std::uint32_t>(&a_spec - kTextures);
	}

	constexpr std::uint32_t kTextureRows = static_cast<std::uint32_t>(std::size(kTextures));

	/**
	* @brief The graph textures, declared on first use and kept for the session.
	* A kept row is declared on DisplaySize: a new display size is a new version of it, adopted with a frame revision.
	* A Transient row is a declared transient: each plan makes its own at the plan's display size, aliased in its builds' pool.
	*/
	struct Textures
	{
		std::array<RF::DeclaredTexture2D, kTextureRows> declared{};
		std::array<RF::DeclaredTransient2D, kTextureRows> transients{};

		/** @brief A row's description at a_display. */
		static D3D11_TEXTURE2D_DESC DescOf(const TextureSpec& a_spec, RF::Vars::Extent2D a_display)
		{
			const UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | (a_spec.uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
			return { .Width = a_spec.size ? a_spec.size : a_display.width,
				.Height = a_spec.size ? a_spec.size : a_display.height,
				.MipLevels = 1,
				.ArraySize = 1,
				.Format = FormatOf(a_spec),
				.SampleDesc = { .Count = 1 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = bind };
		}

		/** @brief Render thread. A kept row. Null when the texture cannot be made. */
		GraphResources::Texture2D* Get(const TextureSpec& a_spec)
		{
			auto& texture = declared[RowOf(a_spec)];
			if (texture)
				return texture.Get();
			texture = RF::DeclareTexture2D(
				fmt::format("Effects11::{}", a_spec.name), RF::DependsOn(RF::Vars::DisplaySize()),
				[&a_spec](const RF::Inputs& a_in) { return DescOf(a_spec, DisplayOf(a_in)); },
				// A kept row is born zero, as DXVK's D3D11 textures start at zero.
				GraphResources::Options{ .lifetime = a_spec.lifetime, .birth = RF::Birth::Zero() });
			if (!texture || !*texture) {
				texture = {};
				return nullptr;
			}
			return texture.Get();
		}

		/**
		* @brief Render thread. A Transient row's new transient for one plan at a_display. It is written before it is read in the
		* tonemap's run, so it starts Undefined.
		*/
		std::shared_ptr<GraphResources::Texture2D> Make(const TextureSpec& a_spec, RF::Vars::Extent2D a_display)
		{
			auto& transient = transients[RowOf(a_spec)];
			if (!transient)
				transient = RF::DeclareTransient2D(fmt::format("Effects11::{}", a_spec.name),
					RF::SizedDesc2D{ RF::DependsOn(RF::Vars::DisplaySize()), [&a_spec](const RF::Inputs& a_in) { return DescOf(a_spec, DisplayOf(a_in)); } },
					GraphResources::Options{ .lifetime = Lifetime::Transient });
			const auto desc = DescOf(a_spec, a_display);
			return transient.Make({ desc.Width, desc.Height, 1 });
		}
	};

	/**
	* @brief FX11's Apply sets only the states a pass names, so a pass that names none keeps the last one set.
	* Depth-stencil state does nothing here because Effects11 binds no depth view.
	*/
	struct PassState
	{
		rhi::BlendAttachment blend{};
		bool alphaToCoverage = false;
		std::array<float, 4> blendFactor{ 1.0f, 1.0f, 1.0f, 1.0f };
		std::uint32_t sampleMask = 0xFFFFFFFF;
		rhi::RasterState raster{ .cull = rhi::CullMode::None };

		bool ReadsFactor() const
		{
			const auto reads = [](rhi::BlendFactor a_factor) { return a_factor == rhi::BlendFactor::BlendFactor || a_factor == rhi::BlendFactor::InvBlendFactor; };
			return blend.enable && (reads(blend.srcColor) || reads(blend.dstColor) || reads(blend.srcAlpha) || reads(blend.dstAlpha));
		}

		std::string Key() const
		{
			return fmt::format("{} {} {} {} {} {} {} {} {}|{} {} {} {}", blend.enable, static_cast<int>(blend.srcColor), static_cast<int>(blend.dstColor),
				static_cast<int>(blend.colorOp), static_cast<int>(blend.srcAlpha), static_cast<int>(blend.dstAlpha), static_cast<int>(blend.alphaOp),
				static_cast<int>(blend.writeMask), alphaToCoverage, static_cast<int>(raster.fill), static_cast<int>(raster.cull), raster.frontCCW, raster.depthClip);
		}
	};

	/** @brief One .fx file as it loaded: what the chain is planned from. Never written after it is made, so the programs lane reads it too. */
	struct FxSource
	{
		/** @brief One technique of a chain, and the RenderTarget annotation it draws into (empty for the chain's own). */
		struct Link
		{
			std::string technique;
			std::string target;
		};

		std::string name;  // the file's
		std::shared_ptr<const OrgFx::EffectDesc> desc;
		OrgFx::LoweredEffect lowered;
		std::vector<bool> files;  // per resource slot: a ResourceName texture is bound
		std::unordered_map<std::string, std::uint32_t> techniques;
		std::unordered_map<std::string, std::vector<Link>> chains;  // by the technique the UI selects
	};

	/** @brief A loaded effect: its source, and what a build binds and a commit writes. Never written after it is made. */
	struct FxEffect
	{
		struct File
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
		};

		EffectBase* fx11 = nullptr;
		std::string name;
		std::string reason;                       // why it cannot run on the graph, else empty
		std::shared_ptr<const FxSource> source;   // null with a reason
		std::shared_ptr<OrgFx::Values> compiled;  // the effect's values as loaded; a reload makes new ones
		std::int32_t screenSize = -1;
		std::uint32_t screenSizeBytes = 0;
		std::vector<org::OwnedDescriptorBinding> samplers;  // per resource slot, empty for textures
		std::vector<File> files;                            // per resource slot, its ResourceName texture or null
	};

	// The UAV, then the latch.
	struct ColorCorrectionBlock
	{
		ShaderBindings::Handle outputTexture;
		ShaderBindings::Latch colorCorrection;
	};

	struct ColorCorrectionConstants
	{
		float brightness;
		float gammaCurve;
		std::uint32_t frameCount;
		std::uint32_t pad;
	};

	struct DitherConstants
	{
		std::uint32_t frameCount;
		float amplitude;
		std::uint32_t pad[2];
	};

	constexpr std::uint32_t kDownsampleWords = 2;
	constexpr std::uint32_t kSunMaskWords = 4;
	constexpr std::uint32_t kCopyWords = 3;

	// CS's own programs in a plan, by key. The .fx passes' keys start with "fx|".
	constexpr std::string_view kColorCorrectionKey = "cs|color-correction";
	constexpr std::string_view kDownsampleKey = "cs|downsample";
	constexpr std::string_view kSunMaskKey = "cs|sun-mask";

	ComputeProgram::Desc ColorCorrectionDesc()
	{
		return { .source = "Effects11/ColorCorrectionCS.hlsl", .constantWords = ShaderBindings::Words<ColorCorrectionBlock>() };
	}

	RasterProgram::Desc CsRasterDesc(const char* a_source, std::uint32_t a_words, rhi::Format a_format)
	{
		RasterProgram::Desc desc{};
		desc.pixelSource = a_source;
		desc.constantWords = a_words;
		desc.targets = { { .format = a_format } };
		return desc;
	}

	RasterProgram::Desc DownsampleDesc() { return CsRasterDesc("Effects11/DownsamplePS.hlsl", kDownsampleWords, rhi::Format::R11G11B10_Float); }
	RasterProgram::Desc SunMaskDesc() { return CsRasterDesc("Effects11/AdaptationSunMaskPS.hlsl", kSunMaskWords, rhi::Format::R11G11B10_Float); }
	RasterProgram::Desc CopyDesc(rhi::Format a_format) { return CsRasterDesc("Effects11/CopyPS.hlsl", kCopyWords, a_format); }
	std::string CopyKey(rhi::Format a_format) { return fmt::format("cs|copy|{}", static_cast<int>(a_format)); }

	/** @brief Resolved at record time. */
	struct PushWord
	{
		enum class Kind : std::uint8_t
		{
			Literal,
			Input,        // heap index of the pass's input number value
			LatchHandle,
			LatchOffset,  // the run's region offset plus value
			Sampler,      // in a plan: its sampler number value. A frame's is a Literal
		};
		Kind kind = Kind::Literal;
		std::uint32_t value = 0;
	};

	/** @brief Its own pass because it draws Effects11's six-vertex quad, and one texture may fill several slots as one declared use. */
	struct DrawSpec
	{
		std::string name;
		std::shared_ptr<const RasterProgram> program;
		Res target;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::vector<Res> inputs;
		std::vector<PushWord> push;
		std::uint32_t vertexCount = 3;
		std::vector<org::OwnedDescriptorBinding> samplers;  // kept while the pass lives
		std::optional<std::array<float, 4>> blendFactor;    // set before the draw when the blend reads it

		std::uint32_t Input(const Res& a_resource)
		{
			const auto it = std::ranges::find(inputs, a_resource);
			if (it != inputs.end())
				return static_cast<std::uint32_t>(it - inputs.begin());
			inputs.push_back(a_resource);
			return static_cast<std::uint32_t>(inputs.size() - 1);
		}
	};

	using Step = std::variant<std::shared_ptr<const DrawSpec>, AP::Draw, AP::Dispatch, AP::Copy>;

	struct RegionWrite
	{
		enum class Kind : std::uint8_t
		{
			FxValues,         // with the pass's ScreenSize
			ColorCorrection,
			SunMask,
			Dither,
		};
		Kind kind = Kind::FxValues;
		Fx effect = Fx::Effect;
		std::uint32_t offset = 0;
		std::uint32_t size = 0;   // FxValues: the pass's target, as TextureSpec::size
		float screenSize[4]{};    // FxValues: from the size and the display's, in a frame
		float amplitude = 0.0f;
	};

	/** @brief Taken when the frame is made, because a reload may reset the runtime's effects while an older shape still runs. */
	struct EffectValues
	{
		EffectBase* fx11 = nullptr;
		std::shared_ptr<OrgFx::Values> compiled;  // kept, so a shape planned before a reload still reads the values it was planned for
		std::vector<OrgFx::ValueRegion> regions;  // each constant buffer's place in a pass's region
		std::uint32_t valuesSize = 0;
		std::int32_t screenSize = -1;
		std::uint32_t screenSizeBytes = 0;
	};

	struct Frame
	{
		std::vector<Step> steps;
		std::vector<std::string> stepNames;
		std::vector<RegionWrite> writes;
		std::shared_ptr<org::LatchBlock> latch;
		std::uint32_t latchBytes = 0;
		std::array<bool, kEffects> runs{};
		std::array<EffectValues, kEffects> effects{};
		Res input;
		Res output;
		std::uint32_t width = 0;   // the display size planned for
		std::uint32_t height = 0;
		// Every kept texture the steps use, by kTextures row. They are born zero on the revision lane.
		std::vector<std::pair<std::uint32_t, GraphResources::Texture2D*>> textures;
		// The Transient rows the steps use, by kTextures row: this plan's own, aliased in its builds' pool.
		std::vector<std::pair<std::uint32_t, std::shared_ptr<GraphResources::Texture2D>>> transients;
		// ImageSpace's adapted pair when the plan publishes the adaptation into it. Declared, so alive for the session.
		std::array<const GraphResources::Resource*, 2> adapted{};
		std::uint32_t fxPasses = 0;
	};

	// ---- passes ----

	struct DrawBindings
	{
		org::DeclaredViewToken target;
		std::vector<org::DeclaredViewToken> inputs;
	};

	struct DrawFrame
	{
		std::shared_ptr<const DrawSpec> spec;
		std::shared_ptr<const org::LatchBlock> latch;
	};

	class DrawPass final : public org::TypedRenderGraphPass<DrawPass, DrawFrame, DrawBindings>
	{
	public:
		DrawPass(std::shared_ptr<const DrawSpec> a_spec, std::shared_ptr<const org::LatchBlock> a_latch) :
			spec(std::move(a_spec)), latch(std::move(a_latch)) {}

		DrawBindings Declare(org::PassBuilder& a_builder)
		{
			DrawBindings bindings{};
			bindings.target = a_builder.RenderTarget(spec->target).View();
			bindings.inputs.reserve(spec->inputs.size());
			for (const auto& input : spec->inputs)
				bindings.inputs.push_back(a_builder.ShaderResource(input).View());
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			FrameAnchors::RevisionOf(a_out, spec.get(), spec->program.get(), latch.get());
		}

		DrawFrame Prepare(const DrawBindings&, const org::PassPrepareContext&) const { return { spec, latch }; }

		static void Record(const DrawBindings& a_bindings, const DrawFrame& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.spec || !a_frame.spec->program || !a_frame.latch)
				return;
			const auto& draw = *a_frame.spec;
			std::array<std::uint32_t, ShaderBindings::kMaxPushWords> words{};
			const std::uint32_t count = (std::min)(static_cast<std::uint32_t>(draw.push.size()), ShaderBindings::kMaxPushWords);
			const auto region = a_frame.latch->At(a_recording.Run());
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto& word = draw.push[i];
				switch (word.kind) {
				case PushWord::Kind::Literal:
					words[i] = word.value;
					break;
				case PushWord::Kind::Input:
					words[i] = a_recording.Index(a_bindings.inputs[word.value]);
					break;
				case PushWord::Kind::LatchHandle:
					words[i] = region.srvIndex;
					break;
				case PushWord::Kind::LatchOffset:
					words[i] = static_cast<std::uint32_t>(region.offset) + word.value;
					break;
				case PushWord::Kind::Sampler:
					break;
				}
			}
			if (draw.blendFactor)
				a_recording.Commands().SetBlendFactor(draw.blendFactor->data());
			const RasterProgram::Colour colour{ .view = &a_bindings.target, .load = rhi::LoadOp::Load };
			draw.program->Draw(a_recording, { .colours = { &colour, 1 },
												.viewport = { .width = draw.width, .height = draw.height },
												.constants = { words.data(), count },
												.vertexCount = draw.vertexCount,
												.debugName = draw.name.c_str() });
		}

	private:
		std::shared_ptr<const DrawSpec> spec;
		std::shared_ptr<const org::LatchBlock> latch;
	};

	// ---- helpers ----

	/** @brief The D3D11 description FX11 makes of a parsed sampler. */
	D3D11_SAMPLER_DESC D3D11SamplerOf(const OrgFx::SamplerDesc& a_sampler)
	{
		const auto type = [](OrgFx::FilterMode a_mode) { return a_mode == OrgFx::FilterMode::Point ? D3D11_FILTER_TYPE_POINT : D3D11_FILTER_TYPE_LINEAR; };
		const auto address = [](OrgFx::AddressMode a_mode) {
			switch (a_mode) {
			case OrgFx::AddressMode::Wrap:
				return D3D11_TEXTURE_ADDRESS_WRAP;
			case OrgFx::AddressMode::Mirror:
				return D3D11_TEXTURE_ADDRESS_MIRROR;
			case OrgFx::AddressMode::Border:
				return D3D11_TEXTURE_ADDRESS_BORDER;
			case OrgFx::AddressMode::MirrorOnce:
				return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
			default:
				return D3D11_TEXTURE_ADDRESS_CLAMP;
			}
		};
		D3D11_FILTER_REDUCTION_TYPE reduction = D3D11_FILTER_REDUCTION_TYPE_STANDARD;
		switch (a_sampler.reduction) {
		case OrgFx::FilterReduction::Comparison:
			reduction = D3D11_FILTER_REDUCTION_TYPE_COMPARISON;
			break;
		case OrgFx::FilterReduction::Minimum:
			reduction = D3D11_FILTER_REDUCTION_TYPE_MINIMUM;
			break;
		case OrgFx::FilterReduction::Maximum:
			reduction = D3D11_FILTER_REDUCTION_TYPE_MAXIMUM;
			break;
		default:
			break;
		}
		D3D11_SAMPLER_DESC desc{};
		desc.Filter = a_sampler.anisotropic ? D3D11_ENCODE_ANISOTROPIC_FILTER(reduction) :
		                                      D3D11_ENCODE_BASIC_FILTER(type(a_sampler.minFilter), type(a_sampler.magFilter), type(a_sampler.mipFilter), reduction);
		desc.AddressU = address(a_sampler.addressU);
		desc.AddressV = address(a_sampler.addressV);
		desc.AddressW = address(a_sampler.addressW);
		desc.MipLODBias = a_sampler.mipLodBias;
		desc.MaxAnisotropy = a_sampler.maxAnisotropy;
		// The parser's CompareFunc is D3D11_COMPARISON_FUNC minus one.
		desc.ComparisonFunc = static_cast<D3D11_COMPARISON_FUNC>(static_cast<int>(a_sampler.compare) + 1);
		std::copy(a_sampler.borderColor.begin(), a_sampler.borderColor.end(), desc.BorderColor);
		desc.MinLOD = a_sampler.minLod;
		desc.MaxLOD = a_sampler.maxLod;
		return desc;
	}

	rhi::SamplerDesc SamplerOf(const OrgFx::SamplerDesc& a_sampler)
	{
		auto desc = ShaderBindings::SamplerFromD3D11(D3D11SamplerOf(a_sampler));
		// D3D11's default minimum is -FLT_MAX, but there is nothing below mip 0.
		desc.minLod = (std::max)(desc.minLod, 0.0f);
		desc.maxLod = (std::max)(desc.maxLod, desc.minLod);
		return desc;
	}

	rhi::BlendFactor BlendFactorOf(OrgFx::BlendFactor a_factor)
	{
		using F = OrgFx::BlendFactor;
		switch (a_factor) {
		case F::Zero:
			return rhi::BlendFactor::Zero;
		case F::One:
			return rhi::BlendFactor::One;
		case F::SrcColor:
			return rhi::BlendFactor::SrcColor;
		case F::InvSrcColor:
			return rhi::BlendFactor::InvSrcColor;
		case F::SrcAlpha:
			return rhi::BlendFactor::SrcAlpha;
		case F::InvSrcAlpha:
			return rhi::BlendFactor::InvSrcAlpha;
		case F::DestAlpha:
			return rhi::BlendFactor::DstAlpha;
		case F::InvDestAlpha:
			return rhi::BlendFactor::InvDstAlpha;
		case F::DestColor:
			return rhi::BlendFactor::DstColor;
		case F::InvDestColor:
			return rhi::BlendFactor::InvDstColor;
		case F::SrcAlphaSat:
			return rhi::BlendFactor::SrcAlphaSat;
		case F::Factor:
			return rhi::BlendFactor::BlendFactor;
		case F::InvFactor:
			return rhi::BlendFactor::InvBlendFactor;
		case F::Src1Color:
			return rhi::BlendFactor::Src1Color;
		case F::InvSrc1Color:
			return rhi::BlendFactor::InvSrc1Color;
		case F::Src1Alpha:
			return rhi::BlendFactor::Src1Alpha;
		case F::InvSrc1Alpha:
			return rhi::BlendFactor::InvSrc1Alpha;
		}
		return rhi::BlendFactor::One;
	}

	rhi::BlendOp BlendOpOf(OrgFx::BlendOp a_op)
	{
		switch (a_op) {
		case OrgFx::BlendOp::Subtract:
			return rhi::BlendOp::Sub;
		case OrgFx::BlendOp::RevSubtract:
			return rhi::BlendOp::RevSub;
		case OrgFx::BlendOp::Min:
			return rhi::BlendOp::Min;
		case OrgFx::BlendOp::Max:
			return rhi::BlendOp::Max;
		default:
			return rhi::BlendOp::Add;
		}
	}

	/** @brief NULL means D3D11's default state. */
	bool IsNullState(std::string_view a_name)
	{
		return a_name == "NULL" || a_name == "0" || a_name == "nullptr";
	}

	/** @brief Applies a pass's named states on top of a_state. False when a state is missing or the pass sets FX9-style render states. */
	bool ApplyPassStates(const OrgFx::EffectDesc& a_desc, const OrgFx::Pass& a_pass, PassState& a_state, std::string& a_reason)
	{
		if (!a_pass.otherStates.empty()) {
			a_reason = fmt::format("pass '{}' sets render state '{}' in the FX9 form", a_pass.name, a_pass.otherStates.front().key);
			return false;
		}
		if (!a_pass.blendState.empty()) {
			a_state.blend = {};
			a_state.alphaToCoverage = false;
			if (!IsNullState(a_pass.blendState)) {
				const auto* state = a_desc.FindState(a_pass.blendState);
				if (!state || state->kind != OrgFx::StateKind::Blend || state->arraySize) {
					a_reason = fmt::format("pass '{}' sets blend state '{}', which is not a blend state block", a_pass.name, a_pass.blendState);
					return false;
				}
				// With independent blending off D3D11 uses target 0's state anyway.
				const auto& target = state->blend.targets[0];
				a_state.blend.enable = target.enable;
				a_state.blend.srcColor = BlendFactorOf(target.src);
				a_state.blend.dstColor = BlendFactorOf(target.dest);
				a_state.blend.colorOp = BlendOpOf(target.op);
				a_state.blend.srcAlpha = BlendFactorOf(target.srcAlpha);
				a_state.blend.dstAlpha = BlendFactorOf(target.destAlpha);
				a_state.blend.alphaOp = BlendOpOf(target.opAlpha);
				a_state.blend.writeMask = static_cast<rhi::ColorWriteEnable>(target.writeMask & 0xF);
				a_state.alphaToCoverage = state->blend.alphaToCoverage;
			}
			a_state.blendFactor = a_pass.blendFactor;
			a_state.sampleMask = a_pass.sampleMask;
		}
		if (!a_pass.rasterizerState.empty()) {
			// D3D11's default rasterizer culls back faces, and Effects11's quad faces the front.
			a_state.raster = rhi::RasterState{};
			if (!IsNullState(a_pass.rasterizerState)) {
				const auto* state = a_desc.FindState(a_pass.rasterizerState);
				if (!state || state->kind != OrgFx::StateKind::Rasterizer || state->arraySize) {
					a_reason = fmt::format("pass '{}' sets rasterizer state '{}', which is not a rasterizer state block", a_pass.name, a_pass.rasterizerState);
					return false;
				}
				const auto& r = state->rasterizer;
				a_state.raster.fill = r.fill == OrgFx::FillMode::Wireframe ? rhi::FillMode::Wireframe : rhi::FillMode::Solid;
				a_state.raster.cull = r.cull == OrgFx::CullMode::None ? rhi::CullMode::None : (r.cull == OrgFx::CullMode::Front ? rhi::CullMode::Front : rhi::CullMode::Back);
				a_state.raster.frontCCW = r.frontCounterClockwise;
				a_state.raster.depthClip = r.depthClip;
				// Depth bias needs a depth target. Effects11 sets no scissor, and the render area covers the target.
			}
		}
		return true;
	}

	/** @brief A .fx file the graph cannot run: the rest of the chain has a fallback for each one but enbeffect.fx. */
	void LogSkipped(Fx a_fx, std::string_view a_file, std::string_view a_reason)
	{
		logger::warn("[ORG] Effects11: {} does not run on the render graph ({}); {}", a_file, a_reason,
			a_fx == Fx::Effect ? "without it the preset does not run, and the game's own tonemap draws" : "the preset runs without it");
	}

	/** @brief $Globals when a_cbuffer is empty. Null when the pass has none. */
	const OrgFx::ValueRegion* RegionOf(const OrgFx::LoweredEffect& a_lowered, std::string_view a_cbuffer)
	{
		for (const auto& region : a_lowered.regions)
			if (region.cbuffer == a_cbuffer)
				return &region;
		return nullptr;
	}

	std::string FirstError(const std::vector<OrgFx::Diagnostic>& a_diagnostics)
	{
		for (const auto& d : a_diagnostics)
			if (d.severity == OrgFx::Severity::Error)
				return fmt::format("line {}: {}", d.line, d.message);
		return "unknown error";
	}

	EffectBase* Fx11Of(Fx a_fx)
	{
		auto& manager = EffectManager::GetSingleton();
		switch (a_fx) {
		case Fx::DepthOfField:
			return &manager.enbDepthOfField;
		case Fx::Bloom:
			return &manager.enbBloom;
		case Fx::Lens:
			return &manager.enbLens;
		case Fx::Adaptation:
			return &manager.enbAdaptation;
		case Fx::Effect:
			return &manager.enbEffect;
		case Fx::PostPass:
			return &manager.enbEffectPostPass;
		default:
			return nullptr;
		}
	}

	bool Runs(Fx a_fx)
	{
		auto& manager = EffectManager::GetSingleton();
		switch (a_fx) {
		case Fx::DepthOfField:
			return manager.WillEffectRun(manager.enbDepthOfField, manager.ids.useDepthOfField);
		case Fx::Bloom:
			return manager.WillEffectRun(manager.enbBloom, manager.ids.useBloom);
		case Fx::Lens:
			return manager.WillEffectRun(manager.enbLens, manager.ids.useLens);
		case Fx::Adaptation:
			return manager.WillEffectRun(manager.enbAdaptation, manager.ids.useAdaptation);
		case Fx::Effect:
			return manager.WillEffectRun(manager.enbEffect, 0xFFFFFFFF);
		case Fx::PostPass:
			return manager.WillEffectRun(manager.enbEffectPostPass, manager.ids.usePostPass);
		default:
			return false;
		}
	}

	/** @brief The selected technique, or DoF's fallback when it has none. */
	std::string ChainOf(Fx a_fx)
	{
		if (a_fx == Fx::DepthOfField)
			return EffectManager::GetSingleton().enbDepthOfField.GetChainTechnique();
		auto* fx11 = Fx11Of(a_fx);
		return fx11 ? fx11->GetSelectedTechnique() : std::string();
	}

	/** @brief One effect of the chain's shape. A null source does not run. */
	struct EffectShape
	{
		std::shared_ptr<const FxSource> source;
		std::string chain;    // the selected technique
		std::string enabled;  // per technique of that chain, '1' when its UIBindings let it run

		bool operator==(const EffectShape&) const = default;
	};

	/**
	* @brief What the tonemap sees each frame that is no variable of its own: which targets it reads and writes, and each effect that
	* runs with its selected techniques. The settings, the UI variables, the overlays and the weather all decide the last, so it is read
	* after them and no writer has to announce a change. Both keys read it from the revision.
	*/
	struct FxObserved
	{
		bool ready = false;            // the manager is initialized with a preset loaded; the rest is empty without
		std::uint64_t generation = 0;  // Invalidate's count: a reload builds every program again
		Res input, output;
		rhi::Format inputFormat = rhi::Format::Unknown;
		rhi::Format outputFormat = rhi::Format::Unknown;
		std::array<EffectShape, kEffects> effects{};
		std::array<std::shared_ptr<const FxEffect>, kEffects> loaded{};  // of the effects that run

		bool operator==(const FxObserved&) const = default;
	};

	/**
	* @brief Everything the chain is planned from. The planner gets this and nothing else, so equal shapes are one plan. It holds no GPU
	* resource and no size: a resize or another target of the same format keeps the plan. Default: no chain runs.
	*/
	struct FxShape
	{
		std::uint64_t generation = 0;
		rhi::Format originalFormat = rhi::Format::Unknown;  // kMAIN's view format, Original's
		rhi::Format mainFormat = rhi::Format::Unknown;      // kMAIN's when it has an RTV for FX11's result, else Unknown
		rhi::Format outputFormat = rhi::Format::Unknown;
		rhi::Format adaptedFormat = rhi::Format::Unknown;   // CS's adapted luminance pair's, Unknown when CS does not own it
		bool inputCopies = false;                           // same format and size as Original, so a plain copy
		bool mainCopies = false;
		std::array<EffectShape, kEffects> effects{};

		bool operator==(const FxShape&) const = default;
	};

	using ProgramDefines = std::vector<std::pair<std::wstring, std::wstring>>;

	/** @brief The defines CS's own programs share. They read State, so the render thread resolves them, never the lane. */
	struct CommonDefines
	{
		ProgramDefines vertex, pixel, compute;

		/** @brief Render thread. */
		static std::shared_ptr<const CommonDefines> Resolve()
		{
			RasterProgram::Desc raster{};
			ComputeProgram::Desc compute{};
			RenderGraph::Programs::ResolveDefines(raster);
			RenderGraph::Programs::ResolveDefines(compute);
			return std::make_shared<const CommonDefines>(
				CommonDefines{ std::move(raster.vertexStageDefines), std::move(raster.pixelStageDefines), std::move(compute.defines) });
		}

		/** @brief a_own, then the common ones it does not name, in the order ResolveDefines gives them, so the shader store hits. */
		static ProgramDefines With(ProgramDefines a_own, const ProgramDefines& a_common)
		{
			const auto own = a_own.size();
			for (const auto& define : a_common)
				if (std::ranges::none_of(a_own.begin(), a_own.begin() + own, [&](const auto& a_define) { return a_define.first == define.first; }))
					a_own.push_back(define);
			return a_own;
		}

		void Apply(RasterProgram::Desc& a_desc) const
		{
			a_desc.vertexStageDefines = With(a_desc.defines, vertex);
			a_desc.pixelStageDefines = With(a_desc.defines, pixel);
		}

		void Apply(ComputeProgram::Desc& a_desc) const
		{
			a_desc.defines = With(std::move(a_desc.defines), compute);
			a_desc.commonDefines = false;
		}
	};

	/** @brief The chain's declared program is keyed by the shape. The defines are refreshed as each program builds, so they are not compared. */
	struct FxPlanKey
	{
		FxShape shape;
		std::shared_ptr<const CommonDefines> common;

		bool operator==(const FxPlanKey& a_other) const { return shape == a_other.shape; }
	};

	/** @brief An image a plan names. Assemble finds the texture. */
	struct PlanImage
	{
		enum class Kind : std::uint8_t
		{
			None,
			Row,      // index is its kTextures row
			Input,    // the tonemap's
			Output,   // the tonemap's
			Main,     // kMAIN, at the display size
			Depth,    // the main depth, at the display size
			Adapted,  // CS's adapted luminance pair, index is the parity
			File,     // a ResourceName texture of effect, index is the resource slot
		};
		Kind kind = Kind::None;
		Fx effect = Fx::Count;
		std::uint32_t index = 0;

		explicit operator bool() const { return kind != Kind::None; }
		bool operator==(const PlanImage&) const = default;
	};

	constexpr std::uint32_t kDisplaySize = 0;  // as TextureSpec::size

	/** @brief One .fx pass. */
	struct PlanFxDraw
	{
		struct Sampler
		{
			Fx effect = Fx::Count;  // Count: the linear clamp sampler
			std::uint32_t slot = 0;
		};

		std::string label;
		std::string program;
		PlanImage target;
		std::uint32_t size = kDisplaySize;
		std::vector<PlanImage> inputs;
		std::vector<Sampler> samplers;
		std::vector<PushWord> push;
		std::optional<std::array<float, 4>> blendFactor;

		std::uint32_t Input(const PlanImage& a_image)
		{
			inputs.push_back(a_image);
			return static_cast<std::uint32_t>(inputs.size() - 1);
		}
		std::uint32_t AddSampler(Sampler a_sampler)
		{
			samplers.push_back(a_sampler);
			return static_cast<std::uint32_t>(samplers.size() - 1);
		}
	};

	/** @brief One entry of a CS draw's push block. */
	struct PlanBind
	{
		enum class Kind : std::uint8_t
		{
			Srv,
			LinearSampler,
			Latch,
		};
		Kind kind = Kind::Srv;
		PlanImage image;
		std::uint32_t offset = 0;
	};

	/** @brief A fullscreen draw of CS's own. No size: the whole target of the version each preparation binds. */
	struct PlanDraw
	{
		std::string program;
		PlanImage target;
		std::optional<std::uint32_t> size;
		std::vector<PlanBind> bindings;
	};

	struct PlanCopy
	{
		PlanImage source, target;
		std::uint32_t size = kDisplaySize;
	};

	/** @brief The colour correction of a_target in place. */
	struct PlanCorrection
	{
		PlanImage target;
		std::uint32_t region = 0;
	};

	struct PlanStep
	{
		std::string name;
		std::variant<PlanFxDraw, PlanDraw, PlanCopy, PlanCorrection> work;
	};

	/** @brief A .fx pass's program: lowered and compiled on the lane. */
	struct FxPassProgram
	{
		Fx effect = Fx::Effect;
		std::uint32_t technique = 0;
		std::uint32_t pass = 0;
		rhi::Format format = rhi::Format::Unknown;
		PassState state;
	};

	/** @brief One program a plan's steps name, by key. */
	struct PlannedProgram
	{
		std::string key;
		std::variant<FxPassProgram, RasterProgram::Desc, ComputeProgram::Desc> what;
	};

	/** @brief A .fx file the chain runs without, and why. */
	struct SkippedFile
	{
		Fx effect = Fx::Effect;
		std::string file;
		std::string reason;
	};

	/**
	* @brief A shape's chain: its steps, every program they name, and the files that did not build and are left out of the steps. Made
	* whole on the programs lane, and the client is assembled from it alone.
	*/
	struct FxPlan
	{
		std::uint64_t generation = 0;
		bool draws = false;  // false: no preset runs, or enbeffect.fx did not build
		std::array<bool, kEffects> runs{};
		std::vector<PlanStep> steps;
		std::vector<RegionWrite> writes;
		std::uint32_t latchBytes = 0;
		std::uint32_t fxPasses = 0;
		std::unordered_map<std::string, std::shared_ptr<const RasterProgram>> raster;
		std::unordered_map<std::string, std::shared_ptr<const ComputeProgram>> compute;
		std::vector<SkippedFile> skipped;
	};

	/**
	* @brief Every program built since the last reload, by key, so a plan builds only what is new, and why each pass that did not build
	* failed. A plan of an older generation neither reads nor writes it. Any thread.
	*/
	class ProgramStore
	{
	public:
		using Raster = std::shared_ptr<const RasterProgram>;
		using Compute = std::shared_ptr<const ComputeProgram>;

		void Reset(std::uint64_t a_generation)
		{
			const std::lock_guard lock(mutex);
			generation = a_generation;
			raster.clear();
			compute.clear();
			failed.clear();
		}

		Raster FindRaster(std::uint64_t a_generation, const std::string& a_key) { return Find(raster, a_generation, a_key); }
		Compute FindCompute(std::uint64_t a_generation, const std::string& a_key) { return Find(compute, a_generation, a_key); }
		/** @brief Empty when the pass did not fail. */
		std::string FindFailure(std::uint64_t a_generation, const std::string& a_key) { return Find(failed, a_generation, a_key); }

		void Keep(std::uint64_t a_generation, const std::string& a_key, Raster a_program) { Keep(raster, a_generation, a_key, std::move(a_program)); }
		void Keep(std::uint64_t a_generation, const std::string& a_key, Compute a_program) { Keep(compute, a_generation, a_key, std::move(a_program)); }
		void KeepFailure(std::uint64_t a_generation, const std::string& a_key, std::string a_reason) { Keep(failed, a_generation, a_key, std::move(a_reason)); }

	private:
		template <class T>
		T Find(const std::unordered_map<std::string, T>& a_from, std::uint64_t a_generation, const std::string& a_key)
		{
			const std::lock_guard lock(mutex);
			const auto found = a_generation == generation ? a_from.find(a_key) : a_from.end();
			return found == a_from.end() ? T{} : found->second;
		}

		template <class T>
		void Keep(std::unordered_map<std::string, T>& a_in, std::uint64_t a_generation, const std::string& a_key, T a_value)
		{
			const std::lock_guard lock(mutex);
			if (a_generation == generation)
				a_in.insert_or_assign(a_key, std::move(a_value));
		}

		std::mutex mutex;
		std::uint64_t generation = 0;
		std::unordered_map<std::string, Raster> raster;
		std::unordered_map<std::string, Compute> compute;
		std::unordered_map<std::string, std::string> failed;
	};

	/** @brief The client's key: the plan its programs were built with, and the revision's textures and size it is assembled for. */
	struct ClientKey
	{
		std::shared_ptr<const FxPlan> plan;
		FxObserved observed;
		RF::Vars::Extent2D display{};

		bool operator==(const ClientKey&) const = default;
	};

	/**
	* @brief Plans one chain from a shape, without the effects a_runs leaves out. FX11's ping-pong becomes fixed textures. It names
	* images and programs only, so it runs on the programs lane.
	*/
	class Planner
	{
	public:
		Planner(const FxShape& a_shape, const std::array<bool, kEffects>& a_runs) :
			shape(a_shape), runs(a_runs)
		{
			plan.generation = shape.generation;
			plan.runs = runs;
		}

		FxPlan plan;
		std::vector<PlannedProgram> programs;
		std::optional<SkippedFile> failure;  // the first file whose technique cannot be planned

		/** @brief Plans in ExecuteEffects' order. False, with failure set, when a file cannot be planned. */
		bool Build()
		{
			auto run = [&](Fx a_fx) { return runs[static_cast<std::size_t>(a_fx)]; };

			// FX11 copies the input into kMAIN first. Here that is Original, which has a UAV.
			const PlanImage original = Tex("Original");
			const PlanImage input{ PlanImage::Kind::Input };
			const PlanImage main{ PlanImage::Kind::Main };
			if (shape.inputCopies)
				CopyTexture("copy-input", input, original, kDisplaySize);
			else
				Copy("copy-input", input, original, shape.originalFormat, 0.0f);

			// 1. Colour correction in place.
			{
				const std::uint32_t region = Region(sizeof(ColorCorrectionConstants));
				plan.writes.push_back({ .kind = RegionWrite::Kind::ColorCorrection, .offset = region });
				Request(std::string(kColorCorrectionKey), ColorCorrectionDesc);
				AddStep("color-correction", PlanCorrection{ original, region });
			}
			// 2. Depth of field. Each technique reads what FX11's variables hold at that point. EffectManager skips DoF's TextureAperture.
			if (run(Fx::DepthOfField)) {
				const PlanImage apertureHistory = Tex("DofApertureHistory");
				const PlanImage focusHistory = Tex("DofFocusHistory");
				// DoF runs before adaptation and reads its last completed output, when its Draw writes one.
				const PlanImage adaptationHistory = run(Fx::Adaptation) && HasTechnique(Fx::Adaptation, "Draw") ? Tex("AdaptationHistory") : Black();
				Names names{ { "TexturePrevious", apertureHistory }, { "TextureAperture", Black() }, { "TextureCurrent", Black() },
					{ "TextureFocus", Black() }, { "TextureOriginal", original }, { "TextureAdaptation", adaptationHistory } };
				// Each helper can be missing. One that does not draw leaves its view null, as ENBDepthOfField::Execute.
				const bool hasAperture = Technique(Fx::DepthOfField, "Aperture", "DofAperture", names);
				if (hasAperture)
					names[1].second = Tex("DofAperture");
				if (Technique(Fx::DepthOfField, "ReadFocus", "DofReadFocus", names))
					names[2].second = Tex("DofReadFocus");
				names[0].second = focusHistory;
				const bool hasFocus = Technique(Fx::DepthOfField, "Focus", "DofFocus", names);
				if (hasFocus)
					names[3].second = Tex("DofFocus");
				const auto chain = Sequence(Fx::DepthOfField, original, "HDRTemp", "HDRTemp2", names);
				// FX11 draws the result into kMAIN (CopyToTarget): a plain copy only when Original shares HDRTemp's format.
				if (chain.executed && (chain.inOutput || chain.inTemp)) {
					const PlanImage result = Tex(chain.inOutput ? "HDRTemp" : "HDRTemp2");
					if (shape.originalFormat == rhi::Format::R16G16B16A16_Float)
						CopyTexture("dof-to-original", result, original, kDisplaySize);
					else
						Copy("dof-to-original", result, original, shape.originalFormat, 0.0f);
				}
				// Only a written result becomes history. ENBDepthOfField's flags (MarkHistoryValid) blend fully until it has one.
				if (hasAperture)
					CopyTexture("dof-aperture-history", Tex("DofAperture"), apertureHistory, 1);
				if (hasFocus)
					CopyTexture("dof-focus-history", Tex("DofFocus"), focusHistory, 1);
				// Later effects read this frame's aperture only when the Aperture technique wrote it.
				aperture = hasAperture ? Tex("DofAperture") : Black();
			}

			// FX11 leaves the corrected image in kMAIN. Do it before the output copy, which may be kMAIN.
			if (shape.mainFormat != rhi::Format::Unknown) {
				if (shape.mainCopies)
					CopyTexture("copy-to-main", original, main, kDisplaySize);
				else
					Copy("copy-to-main", original, main, shape.mainFormat, 0.0f);
			}

			// 3. The 1024 downsample and its two mips.
			if (run(Fx::Bloom) || run(Fx::Lens) || run(Fx::Adaptation)) {
				const std::pair<std::string_view, std::uint32_t> levels[] = { { "Downsampled", 1024 }, { "Downsampled512", 512 }, { "Downsampled256", 256 } };
				PlanImage source = original;
				for (const auto& [name, size] : levels) {
					const PlanImage target = Tex(name);
					Request(std::string(kDownsampleKey), DownsampleDesc);
					CsDraw(fmt::format("downsample-{}", size), std::string(kDownsampleKey), target, size,
						{ { PlanBind::Kind::Srv, source }, { PlanBind::Kind::LinearSampler } });
					source = target;
				}
			}

			const PlanImage downsampled = Tex("Downsampled");
			PlanImage bloom = Black();
			PlanImage lens = Black();
			PlanImage adaptation = Black();

			// 4. Bloom and 5. lens, from the 1024 downsample.
			if (run(Fx::Bloom)) {
				const auto chain = Sequence(Fx::Bloom, downsampled, "Bloom", "BloomTemp", { { "TextureDownsampled", downsampled }, { "TextureOriginal", original } });
				// enbeffect.fx reads black unless the chain wrote this frame (ENBBloom::HasOutput).
				if (chain.executed)
					bloom = Tex(chain.inOutput ? "Bloom" : "BloomTemp");
			}
			if (run(Fx::Lens)) {
				const auto chain = Sequence(Fx::Lens, downsampled, "Lens", "HDRTemp", { { "TextureDownsampled", downsampled }, { "TextureOriginal", original } });
				if (chain.executed)
					lens = Tex(chain.inOutput ? "Lens" : "HDRTemp");
			}

			// 6. Adaptation: sun-masked mip, down to 16x16, then blended with last frame's value.
			if (run(Fx::Adaptation)) {
				const std::uint32_t region = Region(sizeof(ENBAdaptation::SunMaskCB));
				plan.writes.push_back({ .kind = RegionWrite::Kind::SunMask, .offset = region });
				const PlanImage masked = Tex("SunMasked");
				Request(std::string(kSunMaskKey), SunMaskDesc);
				CsDraw("adaptation-sun-mask", std::string(kSunMaskKey), masked, ENBAdaptation::kSunMaskSize,
					{ { PlanBind::Kind::Srv, Tex("Downsampled256") }, { PlanBind::Kind::LinearSampler }, { PlanBind::Kind::Latch, {}, region } });
				// Without Downsample, Draw samples the masked image directly, as ENBAdaptation::Execute.
				const bool downsampled16 = Technique(Fx::Adaptation, "Downsample", "AdaptationCurrent", { { "TextureCurrent", masked } });
				if (Technique(Fx::Adaptation, "Draw", "Adaptation",
						{ { "TextureCurrent", downsampled16 ? Tex("AdaptationCurrent") : masked }, { "TexturePrevious", Tex("AdaptationHistory") } })) {
					CopyTexture("adaptation-history", Tex("Adaptation"), Tex("AdaptationHistory"), 1);
					adaptation = Tex("Adaptation");
				}
			}

			// 7. enbeffect.fx into the SDR pair.
			std::string_view sdr = "SDRTemp";
			{
				const auto chain = Sequence(Fx::Effect, original, "SDRTemp", "SDRTemp2",
					{ { "TextureOriginal", original }, { "TextureBloom", bloom }, { "TextureLens", lens }, { "TextureAdaptation", adaptation } });
				if (chain.executed && !chain.inOutput)
					sdr = "SDRTemp2";
				else if (!chain.executed)
					// Side-target-only sequences leave the SDR texture unwritten, as ENBEffect::Execute.
					Copy("copy-original", original, Tex("SDRTemp"), rhi::Format::R10G10B10A2_UNorm, 0.0f);
			}

			// 8. The post pass, with Scratch as its temp.
			if (run(Fx::PostPass)) {
				const std::string_view other = sdr == "SDRTemp" ? "SDRTemp2" : "SDRTemp";
				const PlanImage postPassInput = Tex(sdr);
				const auto chain = Sequence(Fx::PostPass, postPassInput, other, "Scratch", { { "TextureOriginal", postPassInput } });
				if (chain.executed && chain.inOutput)
					sdr = other;
				else if (chain.executed && chain.inTemp)
					sdr = "Scratch";
			}

			// As EffectManager::PublishAdaptedLuminance: ENB's adaptation, or a neutral 1.0 when its Draw does not run, into CS's adapted pair,
			// which stands in for the engine's last luminance level. The HDR effect does not run while Effects11 owns the tonemap,
			// so the engine's next adaptation and every reader of the pair (DCLF's character light) see ENB's value. Both parities
			// get it, so the history reads it whichever one it names.
			if (shape.adaptedFormat != rhi::Format::Unknown) {
				const auto define = adaptation == Black() ? "NEUTRAL_LUMINANCE" : "BROADCAST_FIRST_TEXEL";
				const auto key = fmt::format("cs|publish-adaptation|{}|{}", define, static_cast<int>(shape.adaptedFormat));
				Request(key, [&] {
					auto desc = CopyDesc(shape.adaptedFormat);
					desc.defines = AP::Defines({ { define, "" } });
					return desc;
				});
				const std::uint32_t region = Region(sizeof(DitherConstants));
				plan.writes.push_back({ .kind = RegionWrite::Kind::Dither, .offset = region });
				for (std::uint32_t parity = 0; parity < 2; ++parity)
					CsDraw(fmt::format("publish-adaptation.p{}", parity), key, { PlanImage::Kind::Adapted, Fx::Count, parity }, std::nullopt,
						{ { PlanBind::Kind::Srv, adaptation }, { PlanBind::Kind::Latch, {}, region } });
			}

			// 9. Dithered copy into the tonemap's output.
			Copy("copy-to-output", Tex(sdr), { PlanImage::Kind::Output }, shape.outputFormat, 1.0f / 255.0f);
			plan.draws = !failure;
			return plan.draws;
		}

	private:
		using Names = std::vector<std::pair<std::string_view, PlanImage>>;

		const FxSource& SourceOf(Fx a_fx) const { return *shape.effects[static_cast<std::size_t>(a_fx)].source; }

		/** @brief A kTextures row, by a name the table has. */
		static PlanImage Tex(std::string_view a_name) { return { PlanImage::Kind::Row, Fx::Count, RowOf(*FindSpec(a_name)) }; }
		static PlanImage Black() { return Tex("Black"); }

		void Fail(Fx a_fx, std::string a_reason)
		{
			if (!failure)
				failure = SkippedFile{ a_fx, SourceOf(a_fx).name, std::move(a_reason) };
		}

		/** @brief Lists a program once. */
		template <class Describe>
		void Request(const std::string& a_key, Describe&& a_describe)
		{
			if (requested.insert(a_key).second)
				programs.push_back({ a_key, a_describe() });
		}

		std::uint32_t Region(std::uint32_t a_bytes)
		{
			const std::uint32_t offset = plan.latchBytes;
			plan.latchBytes += (std::max)(Util::DivideRoundUp(a_bytes, kRegionAlignment) * kRegionAlignment, kRegionAlignment);
			return offset;
		}

		template <class Work>
		void AddStep(std::string a_name, Work a_work)
		{
			plan.steps.push_back({ std::move(a_name), std::move(a_work) });
		}

		void CsDraw(std::string a_step, std::string a_program, PlanImage a_target, std::optional<std::uint32_t> a_size, std::vector<PlanBind> a_bindings)
		{
			// CS's own draws reset EffectManager's states, so the .fx passes after them start from those.
			state = {};
			AddStep(std::move(a_step), PlanDraw{ std::move(a_program), a_target, a_size, std::move(a_bindings) });
		}

		/** @brief Between display-sized images, over the whole version it is recorded for. With dither for the output copy, without for EffectManager::CopyTexture's false. */
		void Copy(std::string a_step, PlanImage a_source, PlanImage a_target, rhi::Format a_format, float a_amplitude)
		{
			const std::uint32_t region = Region(sizeof(DitherConstants));
			plan.writes.push_back({ .kind = RegionWrite::Kind::Dither, .offset = region, .amplitude = a_amplitude });
			const auto key = CopyKey(a_format);
			Request(key, [&] { return CopyDesc(a_format); });
			CsDraw(std::move(a_step), key, a_target, std::nullopt, { { PlanBind::Kind::Srv, a_source }, { PlanBind::Kind::Latch, {}, region } });
		}

		/** @brief As CopyResource. */
		void CopyTexture(std::string a_step, PlanImage a_source, PlanImage a_target, std::uint32_t a_size)
		{
			AddStep(std::move(a_step), PlanCopy{ a_source, a_target, a_size });
		}

		PlanImage Resolve(Fx a_fx, std::size_t a_slot, const Names& a_names, const PlanImage& a_color, const PlanImage& a_target)
		{
			const auto& source = SourceOf(a_fx);
			const auto& slot = source.lowered.resources[a_slot];
			PlanImage image;
			if (source.files[a_slot])
				image = { PlanImage::Kind::File, a_fx, static_cast<std::uint32_t>(a_slot) };
			else if (slot.name == "TextureColor")
				image = a_color;
			else if (slot.name == "TextureDepth")
				image = { PlanImage::Kind::Depth };
			else if (IsRenderTargetName(slot.name))
				image = Tex(slot.name);
			else
				for (const auto& [name, named] : a_names)
					if (name == slot.name) {
						image = named;
						break;
					}
			// The aperture DoF wrote this frame, unless the effect names its own.
			if (!image && slot.name == "TextureAperture")
				image = aperture;
			// D3D11 unbinds a view of the bound target, so FX11 reads zero there.
			if (!image || image == a_target)
				image = Black();
			return image;
		}

		/** @brief As Effect::RenderPasses. @return Whether a pass draws. */
		bool FxTechnique(Fx a_fx, std::uint32_t a_technique, std::string_view a_targetName, const PlanImage& a_color, const Names& a_names)
		{
			const auto& e = SourceOf(a_fx);
			const auto* spec = FindSpec(a_targetName);
			if (!spec)
				return false;
			const PlanImage target = Tex(a_targetName);
			bool drawn = false;
			const rhi::Format format = rhi::helpers::ToRHI(spec->format);
			const auto& technique = e.desc->techniques[a_technique];
			for (std::uint32_t p = 0; p < technique.passes.size(); ++p) {
				std::string reason;
				if (!ApplyPassStates(*e.desc, technique.passes[p], state, reason)) {
					Fail(a_fx, fmt::format("technique '{}': {}", technique.name, reason));
					return false;
				}
				// Tessellation needs a patch list and the quad is a triangle list, so D3D11 draws nothing.
				const auto sets = [&](OrgFx::Stage a_stage) {
					const auto& binding = technique.passes[p].shaders[static_cast<std::size_t>(a_stage)];
					return binding.set && !binding.null;
				};
				if (sets(OrgFx::Stage::Hull) || sets(OrgFx::Stage::Domain)) {
					logger::info("[ORG] Effects11: {} technique '{}' pass {} sets tessellation shaders on a quad and draws nothing, as on D3D11", e.name, technique.name, p);
					// D3D11 applies the pass and draws, so the technique counts as rendered.
					drawn = true;
					continue;
				}
				// The target has one sample, so a mask without sample 0 writes nothing.
				if (!(state.sampleMask & 1u)) {
					logger::info("[ORG] Effects11: {} technique '{}' pass {} has a sample mask without sample 0 and draws nothing", e.name, technique.name, p);
					// D3D11 applies the pass and draws, so the technique counts as rendered.
					drawn = true;
					continue;
				}
				// Entries past the pass's words read black or any sampler.
				const auto layout = OrgFx::LayoutPass(e.lowered, *e.desc, a_technique, p);
				if (!layout.ok) {
					Fail(a_fx, fmt::format("technique '{}' pass {}: {}", technique.name, p, layout.error));
					return false;
				}
				PlanFxDraw draw;
				draw.label = fmt::format("Effects11::{} {} pass {}", e.name, technique.name, p);
				draw.program = fmt::format("fx|{}|{}|{}|{}|{}", e.name, a_technique, p, static_cast<int>(format), state.Key());
				Request(draw.program, [&] { return FxPassProgram{ a_fx, a_technique, p, format, state }; });
				draw.target = target;
				draw.size = spec->size;
				if (state.ReadsFactor())
					draw.blendFactor = state.blendFactor;
				const std::uint32_t region = Region(e.lowered.valuesSize);
				plan.writes.push_back({ .kind = RegionWrite::Kind::FxValues, .effect = a_fx, .offset = region, .size = spec->size });
				draw.push.assign(layout.pushWords, PushWord{});
				draw.push[0] = { PushWord::Kind::LatchHandle, 0 };
				draw.push[1] = { PushWord::Kind::LatchOffset, region };
				if (layout.shared) {
					draw.push[OrgFx::kUnusedTextureWord] = { PushWord::Kind::Input, draw.Input(Black()) };
					draw.push[OrgFx::kUnusedSamplerWord] = { PushWord::Kind::Sampler, draw.AddSampler({}) };
				}
				for (std::size_t i = 0; i < e.lowered.resources.size(); ++i) {
					const auto word = layout.words[i];
					if (layout.shared && (word == OrgFx::kUnusedTextureWord || word == OrgFx::kUnusedSamplerWord))
						continue;
					if (e.lowered.resources[i].kind == OrgFx::ResourceSlot::Kind::Sampler)
						draw.push[word] = { PushWord::Kind::Sampler, draw.AddSampler({ a_fx, static_cast<std::uint32_t>(i) }) };
					else
						draw.push[word] = { PushWord::Kind::Input, draw.Input(Resolve(a_fx, i, a_names, a_color, target)) };
				}
				++plan.fxPasses;
				AddStep(fmt::format("{}.{}.p{}", e.name, technique.name, p), std::move(draw));
				drawn = true;
			}
			return drawn;
		}

		struct ChainResult
		{
			bool executed = false;
			bool inOutput = false;
			bool inTemp = false;
		};

		/**
		* @brief Effect::ExecuteTechniqueSequence for the shape's selected chain: each technique reads the chain's last write (a_input at
		* first) and writes the other of a_output and a_temp, or the target its RenderTarget annotation names. A technique that draws
		* nothing is skipped.
		*/
		ChainResult Sequence(Fx a_fx, const PlanImage& a_input, std::string_view a_output, std::string_view a_temp, const Names& a_names)
		{
			ChainResult result;
			const auto& e = SourceOf(a_fx);
			const auto& selected = shape.effects[static_cast<std::size_t>(a_fx)];
			const auto it = e.chains.find(selected.chain);
			if (selected.chain.empty() || it == e.chains.end())
				return result;
			PlanImage input = a_input;
			for (std::size_t i = 0; i < it->second.size(); ++i) {
				if (i >= selected.enabled.size() || selected.enabled[i] != '1')
					continue;
				const auto& link = it->second[i];
				const auto technique = e.techniques.find(link.technique);
				if (technique == e.techniques.end()) {
					Fail(a_fx, fmt::format("technique '{}' was not parsed", link.technique));
					return result;
				}
				std::string_view output = result.inOutput ? a_temp : a_output;
				// A name FX11 cannot find leaves the output at the chain's, as there.
				if (!link.target.empty())
					if (const auto target = RenderTargetOf(link.target, OwnTargets(a_fx)); !target.empty())
						output = target;
				// A named target can select the previous write again. The pass reads a copy, as FX11's.
				PlanImage color = input;
				if (color == Tex(output))
					color = PassInput(output, color);
				if (!FxTechnique(a_fx, technique->second, output, color, a_names))
					continue;
				if (output == a_output || output == a_temp) {
					result.executed = true;
					result.inOutput = output == a_output;
					result.inTemp = !result.inOutput;
					input = Tex(output);
				}
			}
			return result;
		}

		/**
		* @brief Copies a_source, the texture a_target names, into the PassInput row of its shape. @return The copy, or a_source when
		* no row has that shape: Resolve then reads black for it, as D3D11 reads a view of the bound target.
		*/
		PlanImage PassInput(std::string_view a_target, const PlanImage& a_source)
		{
			const auto* spec = FindSpec(a_target);
			for (const std::string_view row : { "PassInput", "PassInputSDR", "PassInput1024" }) {
				const auto* copy = FindSpec(row);
				if (copy->size != spec->size || copy->format != spec->format)
					continue;
				const PlanImage target = Tex(row);
				CopyTexture(fmt::format("pass-input-{}", a_target), a_source, target, spec->size);
				return target;
			}
			logger::warn("[ORG] Effects11: no pass input copy has {}'s shape; the pass reads black", a_target);
			return a_source;
		}

		/** @brief Effect::effectTextureCache names, FX11's then the graph's. */
		static std::span<const std::pair<std::string_view, std::string_view>> OwnTargets(Fx a_fx)
		{
			static constexpr std::pair<std::string_view, std::string_view> kPostPass[] = { { "TextureScratch", "Scratch" } };
			// FX11's swap pairs. This frame's write is the first of each.
			static constexpr std::pair<std::string_view, std::string_view> kDepthOfField[] = { { "TextureAperture", "DofAperture" },
				{ "TextureApertureSwap", "DofApertureHistory" }, { "TextureReadFocus", "DofReadFocus" }, { "TextureFocus", "DofFocus" },
				{ "TextureFocusSwap", "DofFocusHistory" } };
			if (a_fx == Fx::PostPass)
				return kPostPass;
			if (a_fx == Fx::DepthOfField)
				return kDepthOfField;
			return {};
		}

		/** @brief Whether the effect has the technique. Whether it draws is known only once Technique has planned it. */
		bool HasTechnique(Fx a_fx, const char* a_name) const { return SourceOf(a_fx).techniques.contains(a_name); }

		/** @brief ExecuteTechnique, when the effect has it. @return Whether it draws, so a_target holds this frame's result. */
		bool Technique(Fx a_fx, const char* a_name, std::string_view a_target, const Names& a_names)
		{
			const auto& techniques = SourceOf(a_fx).techniques;
			const auto it = techniques.find(a_name);
			return it != techniques.end() && FxTechnique(a_fx, it->second, a_target, Black(), a_names);
		}

		const FxShape& shape;
		const std::array<bool, kEffects> runs;
		std::set<std::string, std::less<>> requested;
		PassState state;     // what FX11's context holds for the next .fx pass
		PlanImage aperture;  // none means black, when DoF wrote none
	};

	/** @brief A .fx pass's program: its text is lowered and compiled here. Null, with a_reason, when either fails. Any thread. */
	std::shared_ptr<const RasterProgram> BuildFxPass(rhi::Device a_device, const FxShape& a_shape, const FxPassProgram& a_pass, std::string& a_reason)
	{
		const auto& e = *a_shape.effects[static_cast<std::size_t>(a_pass.effect)].source;
		const auto& technique = e.desc->techniques[a_pass.technique];
		const auto lowered = OrgFx::LowerPass(e.lowered, *e.desc, a_pass.technique, a_pass.pass);
		if (!lowered.ok) {
			a_reason = fmt::format("technique '{}' pass {} could not be lowered, {}", technique.name, a_pass.pass, FirstError(lowered.diagnostics));
			return nullptr;
		}
		RasterProgram::Desc desc{};
		desc.pixelSource = fmt::format("Effects11/ORG/{}/{}.{}.hlsl", e.name, technique.name, a_pass.pass);
		desc.vertexSource = desc.pixelSource;
		desc.pixelEntry = std::wstring(OrgFx::kPixelEntry, OrgFx::kPixelEntry + std::strlen(OrgFx::kPixelEntry));
		desc.vertexEntry = std::wstring(OrgFx::kVertexEntry, OrgFx::kVertexEntry + std::strlen(OrgFx::kVertexEntry));
		desc.pixelText = lowered.source;
		desc.vertexText = lowered.source;
		// Effects11 builds this code without CS's shader defines.
		desc.commonDefines = false;
		desc.languageVersion = L"2018";
		desc.constantWords = lowered.layout.pushWords;
		desc.targets = { { .format = a_pass.format, .blend = a_pass.state.blend } };
		desc.alphaToCoverage = a_pass.state.alphaToCoverage;
		desc.raster = a_pass.state.raster;
		auto program = RasterProgram::Load(a_device, desc);
		if (!program) {
			logger::error("[ORG] Effects11: {} did not build on the programs lane (the [ORG] error above gives DXC's messages or the pipeline's failure)", desc.pixelSource);
			a_reason = fmt::format("{} did not build (DXC's messages or the pipeline's failure are in the log)", desc.pixelSource);
		}
		return program;
	}

	/**
	* @brief Builds a_programs into a_plan. A preset pass that does not build adds its file to a_failed. False, logged, when one of CS's
	* own programs does not build. Any thread.
	*/
	bool BuildPrograms(ProgramStore& a_store, rhi::Device a_device, const FxPlanKey& a_key, const std::vector<PlannedProgram>& a_programs, FxPlan& a_plan,
		std::vector<SkippedFile>& a_failed, std::uint32_t& a_compiled)
	{
		const auto generation = a_key.shape.generation;
		for (const auto& planned : a_programs) {
			if (const auto* compute = std::get_if<ComputeProgram::Desc>(&planned.what)) {
				auto program = a_store.FindCompute(generation, planned.key);
				if (!program) {
					auto desc = *compute;
					a_key.common->Apply(desc);
					program = ComputeProgram::Load(a_device, desc);
					if (!program) {
						logger::critical("[ORG] Effects11: {} ({}) did not build on the programs lane", desc.source, planned.key);
						return false;
					}
					++a_compiled;
					a_store.Keep(generation, planned.key, program);
				}
				a_plan.compute.emplace(planned.key, std::move(program));
				continue;
			}
			auto program = a_store.FindRaster(generation, planned.key);
			if (!program) {
				if (const auto* pass = std::get_if<FxPassProgram>(&planned.what)) {
					auto reason = a_store.FindFailure(generation, planned.key);
					if (reason.empty()) {
						program = BuildFxPass(a_device, a_key.shape, *pass, reason);
						if (!program)
							a_store.KeepFailure(generation, planned.key, reason);
					}
					if (!program) {
						if (std::ranges::none_of(a_failed, [&](const SkippedFile& a_file) { return a_file.effect == pass->effect; }))
							a_failed.push_back({ pass->effect, a_key.shape.effects[static_cast<std::size_t>(pass->effect)].source->name, std::move(reason) });
						continue;
					}
				} else {
					auto desc = std::get<RasterProgram::Desc>(planned.what);
					a_key.common->Apply(desc);
					program = RasterProgram::Load(a_device, desc);
					if (!program) {
						logger::critical("[ORG] Effects11: {} ({}) did not build on the programs lane (the [ORG] error above gives DXC's messages or the pipeline's failure)",
							desc.pixelSource, planned.key);
						return false;
					}
				}
				++a_compiled;
				a_store.Keep(generation, planned.key, program);
			}
			a_plan.raster.emplace(planned.key, std::move(program));
		}
		return true;
	}

	/**
	* @brief The declared program's build, on the programs lane: the chain planned and its programs built. A preset file that cannot be
	* planned, lowered or compiled is left out and the chain planned again without it, so the plan and its programs always agree.
	* Null, logged, when one of CS's own programs does not build: that is fatal.
	*/
	std::shared_ptr<const FxPlan> BuildPlan(ProgramStore& a_store, rhi::Device a_device, const FxPlanKey& a_key)
	{
		std::array<bool, kEffects> runs{};
		for (std::size_t i = 0; i < kEffects; ++i)
			runs[i] = a_key.shape.effects[i].source != nullptr;
		std::vector<SkippedFile> skipped;
		std::uint32_t compiled = 0;
		// Each round without a plan leaves out one file or more.
		while (runs[static_cast<std::size_t>(Fx::Effect)]) {
			Planner planner(a_key.shape, runs);
			std::vector<SkippedFile> failed;
			if (!planner.Build())
				failed.push_back(*planner.failure);
			else if (!BuildPrograms(a_store, a_device, a_key, planner.programs, planner.plan, failed, compiled))
				return nullptr;
			if (failed.empty()) {
				logger::info("[ORG] Effects11: the FX chain's {} programs are built on the programs lane ({} new)", planner.programs.size(), compiled);
				planner.plan.skipped = std::move(skipped);
				return std::make_shared<const FxPlan>(std::move(planner.plan));
			}
			for (auto& file : failed) {
				LogSkipped(file.effect, file.file, file.reason);
				runs[static_cast<std::size_t>(file.effect)] = false;
				skipped.push_back(std::move(file));
			}
		}
		auto none = std::make_shared<FxPlan>();
		none->generation = a_key.shape.generation;
		none->skipped = std::move(skipped);
		return none;
	}
}

struct ORGFxRuntime::Impl
{
	// Each loaded effect, made when it first runs after a reload. Null until then.
	std::array<std::shared_ptr<const FxEffect>, kEffects> effects{};
	// TextureManager's linear clamp sampler.
	org::OwnedDescriptorBinding linearSampler;
	Textures textures;
	// What the last tonemap found. Both keys read it from the revision.
	RF::Observed<FxObserved> observed{ "Effects11.FxRuntime.Chain" };
	// Declared at the first tonemap the graph can take: the programs on what is observed, the client on the display size too.
	RF::DeclaredClientOf<Frame> client;
	RF::DeclaredProgram<FxPlan> programs;
	std::shared_ptr<ProgramStore> store = std::make_shared<ProgramStore>();
	std::uint64_t generation = 0;  // Invalidate's count
	// The plan this frame's schedule holds. Every registration's commit runs it, since the client taps by id.
	std::shared_ptr<Frame> heldFrame;
	// Why a frame drew no chain, each reason logged once. FX11 never draws it in graph mode, so the game's own tonemap does.
	Util::ReasonLog noChainFrames{ "[ORG] Effects11 draws no chain this frame" };
	bool activeNow = false;
	bool declaredOwner = false;  // what the client's declared gave at the last Begin
	std::uint32_t ranFrame = UINT32_MAX;
	Res frameInput;
	Res frameOutput;
	std::vector<std::vector<std::uint8_t>> images = std::vector<std::vector<std::uint8_t>>(kEffects);
	std::array<std::uint32_t, kEffects> updatedFrame = [] {
		std::array<std::uint32_t, kEffects> frames{};
		frames.fill(UINT32_MAX);
		return frames;
	}();

	/** @brief Render thread. A loaded effect's source and bindings. With a reason, logged, and no source when the graph cannot run it. */
	static std::shared_ptr<const FxEffect> LoadEffect(Fx a_fx)
	{
		auto effect = std::make_shared<FxEffect>();
		auto& e = *effect;
		e.fx11 = Fx11Of(a_fx);
		e.name = e.fx11 ? e.fx11->GetName() : std::string("?");
		auto fail = [&](std::string a_reason) {
			LogSkipped(a_fx, e.name, a_reason);
			e.reason = std::move(a_reason);
			return effect;
		};
		auto* fx11 = e.fx11;
		if (!fx11 || !fx11->IsCompiled() || !fx11->desc || !fx11->values)
			return fail("it did not load");
		auto source = std::make_shared<FxSource>();
		source->name = e.name;
		// Effect::LoadFXFile parsed the rewritten text for the UI, and its values are laid out by the same parse.
		source->desc = fx11->desc;
		e.compiled = fx11->values;
		const auto& desc = *source->desc;
		source->lowered = OrgFx::LowerEffect(fx11->preprocessedSource, desc);
		const auto& lowered = source->lowered;
		if (!lowered.ok)
			return fail("lowering failed, " + FirstError(lowered.diagnostics));
		for (const auto& region : lowered.regions)
			if (e.compiled->Bytes(region.cbuffer).size() < region.size)
				return fail(fmt::format("cbuffer '{}' has {} bytes of values, the lowering {}", region.cbuffer, e.compiled->Bytes(region.cbuffer).size(), region.size));
		if (const auto* screenSize = desc.FindVariable("ScreenSize"); screenSize && screenSize->bufferOffset >= 0 && RegionOf(lowered, screenSize->cbuffer)) {
			e.screenSize = static_cast<std::int32_t>(RegionOf(lowered, screenSize->cbuffer)->offset) + screenSize->bufferOffset;
			e.screenSizeBytes = (std::min)(screenSize->bufferSize, 16u);
		}

		const auto& slots = lowered.resources;
		e.samplers.resize(slots.size());
		e.files.resize(slots.size());
		source->files.resize(slots.size());
		for (std::size_t i = 0; i < slots.size(); ++i) {
			const auto& slot = slots[i];
			if (slot.kind == OrgFx::ResourceSlot::Kind::Sampler) {
				const OrgFx::SamplerDesc parsed = slot.state >= 0 ? desc.states[slot.state].sampler : OrgFx::SamplerDesc{};
				e.samplers[i] = ShaderBindings::CreateSampler(SamplerOf(parsed));
				if (!e.samplers[i])
					return fail(fmt::format("sampler '{}' could not be created", slot.name));
				continue;
			}
			if (slot.variable < 0)
				continue;
			const auto file = OrgFx::AnnotationText(desc.variables[slot.variable].annotations, "ResourceName");
			if (file.empty())
				continue;
			const auto cached = fx11->customTextureCache.find(file);
			if (cached == fx11->customTextureCache.end() || !cached->second)
				continue;  // FX11 could not load it either and binds nothing, so black
			winrt::com_ptr<ID3D11Resource> resource;
			cached->second->GetResource(resource.put());
			if (!resource || !resource.try_as(e.files[i].texture) || !e.files[i].texture)
				return fail(fmt::format("texture file '{}' is not a 2D texture", file));
			e.files[i].view = cached->second;
			source->files[i] = true;
		}

		for (std::uint32_t t = 0; t < desc.techniques.size(); ++t)
			source->techniques.emplace(desc.techniques[t].name, t);
		for (const auto& [name, links] : fx11->techniques) {
			auto& chain = source->chains[name];
			for (const auto& link : links)
				chain.push_back({ link.name, link.renderTargetName });
		}
		logger::info("[ORG] Effects11: {} parsed and lowered for the render graph ({} techniques, {} resources, {} value bytes)", e.name,
			desc.techniques.size(), slots.size(), lowered.valuesSize);
		e.source = std::move(source);
		return effect;
	}

	/** @brief kMAIN at the display size: the tonemap is after the upscale, so in native mode it is the display pair's. At the adoption point. */
	static Res MainTarget()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		const auto main = FrameAnchors::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN));
		const auto twin = Targets::DisplayTwinOf(main);
		return twin ? twin : FrameAnchors::EngineTexture(main);
	}

	/** @brief kMAIN's depth, as MainTarget. */
	static Res MainDepth()
	{
		const auto depth = FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
		const auto twin = RenderGraph::Engine::Targets::DisplayTwinOf(depth);
		return twin ? twin : FrameAnchors::EngineTexture(depth);
	}

	/** @brief The texture an image of a_key's plan names, kept in a_frame when the client registers it. Fatal when there is none. */
	Res TextureFor(const PlanImage& a_image, const ClientKey& a_key, Frame& a_frame)
	{
		switch (a_image.kind) {
		case PlanImage::Kind::Row:
			{
				const auto& spec = kTextures[a_image.index];
				if (spec.lifetime == Lifetime::Transient) {
					for (const auto& [used, texture] : a_frame.transients)
						if (used == a_image.index)
							return AP::TextureOf(*texture);
					auto texture = textures.Make(spec, a_key.display);
					if (!texture)
						break;
					a_frame.transients.emplace_back(a_image.index, texture);
					return AP::TextureOf(*texture);
				}
				auto* texture = textures.Get(spec);
				if (!texture)
					break;
				const std::pair<std::uint32_t, GraphResources::Texture2D*> used{ a_image.index, texture };
				if (std::ranges::find(a_frame.textures, used) == a_frame.textures.end())
					a_frame.textures.push_back(used);
				// Passes declare the slot, so a new version needs no build.
				return AP::TextureOf(*texture);
			}
		case PlanImage::Kind::Input:
			return a_key.observed.input;
		case PlanImage::Kind::Output:
			return a_key.observed.output;
		case PlanImage::Kind::Main:
			if (auto main = MainTarget())
				return main;
			break;
		case PlanImage::Kind::Depth:
			if (auto depth = MainDepth())
				return depth;
			break;
		case PlanImage::Kind::Adapted:
			// Declared, and fixed for the session once ImageSpace is set up, which is before the first tonemap.
			a_frame.adapted = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets().twins;
			if (a_frame.adapted[a_image.index])
				return AP::TextureOf(*a_frame.adapted[a_image.index]);
			break;
		case PlanImage::Kind::File:
			{
				const auto& e = *a_key.observed.loaded[static_cast<std::size_t>(a_image.effect)];
				const auto& file = e.files[a_image.index];
				const auto& slot = e.source->lowered.resources[a_image.index];
				if (auto texture = FrameAnchors::ImportTexture(fmt::format("cs.d3d11.effects11.{}.{}", e.name, slot.name),
						{ .texture = file.texture.get(), .srv = file.view.get(), .immutable = true }))
					return texture;
				logger::error("[ORG] Effects11: {}'s texture '{}' could not be imported; the preset reads black for it", e.name, slot.name);
				return TextureFor({ PlanImage::Kind::Row, Fx::Count, RowOf(*FindSpec("Black")) }, a_key, a_frame);
			}
		case PlanImage::Kind::None:
			break;
		}
		Fatal(fmt::format("an image of the chain has no texture (kind {}, {})", static_cast<int>(a_image.kind),
			a_image.kind == PlanImage::Kind::Row ? kTextures[a_image.index].name : std::string_view("not Effects11's own")));
	}

	/** @brief One frame's steps for a_key: its plan's, with the images, samplers and sizes the revision has. */
	std::shared_ptr<Frame> Assemble(const ClientKey& a_key)
	{
		const auto& plan = *a_key.plan;
		auto frame = std::make_shared<Frame>();
		frame->width = a_key.display.width;
		frame->height = a_key.display.height;
		frame->runs = plan.runs;
		frame->input = a_key.observed.input;
		frame->output = a_key.observed.output;
		frame->fxPasses = plan.fxPasses;
		frame->latchBytes = plan.latchBytes;
		frame->latch = RenderGraph::MakeLatch("cs.effects11.latch", (std::max)(plan.latchBytes, kRegionAlignment));
		for (std::size_t i = 0; i < kEffects; ++i) {
			if (!plan.runs[i])
				continue;
			const auto& e = *a_key.observed.loaded[i];
			frame->effects[i] = { e.fx11, e.compiled, e.source->lowered.regions, e.source->lowered.valuesSize, e.screenSize, e.screenSizeBytes };
		}
		const auto width = [&](std::uint32_t a_size) { return a_size == kDisplaySize ? frame->width : a_size; };
		const auto height = [&](std::uint32_t a_size) { return a_size == kDisplaySize ? frame->height : a_size; };
		const auto texture = [&](const PlanImage& a_image) { return TextureFor(a_image, a_key, *frame); };

		frame->writes = plan.writes;
		for (auto& write : frame->writes) {
			if (write.kind != RegionWrite::Kind::FxValues)
				continue;
			const auto w = static_cast<float>(width(write.size));
			const float aspect = w / static_cast<float>(height(write.size));
			write.screenSize[0] = w;
			write.screenSize[1] = 1.0f / w;
			write.screenSize[2] = aspect;
			write.screenSize[3] = 1.0f / aspect;
		}

		const auto add = [&](const std::string& a_name, Step a_step) {
			frame->steps.push_back(std::move(a_step));
			frame->stepNames.push_back(a_name);
		};
		for (const auto& step : plan.steps) {
			if (const auto* fx = std::get_if<PlanFxDraw>(&step.work)) {
				auto draw = std::make_shared<DrawSpec>();
				draw->name = fx->label;
				draw->program = plan.raster.at(fx->program);
				draw->target = texture(fx->target);
				draw->width = width(fx->size);
				draw->height = height(fx->size);
				draw->vertexCount = OrgFx::kQuadVertexCount;
				draw->blendFactor = fx->blendFactor;
				draw->push = fx->push;
				for (auto& word : draw->push) {
					if (word.kind == PushWord::Kind::Input) {
						word.value = draw->Input(texture(fx->inputs[word.value]));
					} else if (word.kind == PushWord::Kind::Sampler) {
						const auto& planned = fx->samplers[word.value];
						const auto& sampler = planned.effect == Fx::Count ? linearSampler : a_key.observed.loaded[static_cast<std::size_t>(planned.effect)]->samplers[planned.slot];
						draw->samplers.push_back(sampler);
						word = { PushWord::Kind::Literal, sampler.Index() };
					}
				}
				add(step.name, std::shared_ptr<const DrawSpec>(std::move(draw)));
			} else if (const auto* quad = std::get_if<PlanDraw>(&step.work)) {
				AP::Draw draw{ .name = step.name, .program = plan.raster.at(quad->program), .target = texture(quad->target) };
				if (quad->size)
					draw.viewport = { .width = width(*quad->size), .height = height(*quad->size) };
				for (const auto& bind : quad->bindings)
					switch (bind.kind) {
					case PlanBind::Kind::Srv:
						draw.bindings.push_back(AP::Bind::Srv(texture(bind.image)));
						break;
					case PlanBind::Kind::LinearSampler:
						draw.bindings.push_back(AP::Bind::Handle(linearSampler.Index()));
						break;
					case PlanBind::Kind::Latch:
						draw.bindings.push_back(AP::Bind::Latch(bind.offset));
						break;
					}
				add(step.name, std::move(draw));
			} else if (const auto* copy = std::get_if<PlanCopy>(&step.work)) {
				// A whole copy takes the size of the versions it is recorded for. A resize can record this chain once more for the new ones,
				// before the chain made for them switches in.
				const bool whole = copy->size == kDisplaySize;
				add(step.name, AP::Copy{ .name = step.name, .source = texture(copy->source), .target = texture(copy->target),
								   .width = whole ? 0 : width(copy->size), .height = whole ? 0 : height(copy->size) });
			} else if (const auto* correction = std::get_if<PlanCorrection>(&step.work)) {
				add(step.name, AP::Dispatch{ .name = step.name,
								   .program = plan.compute.at(std::string(kColorCorrectionKey)),
								   .bindings = { AP::Bind::Uav(texture(correction->target)), AP::Bind::Latch(correction->region) },
								   .groups = { (frame->width + 7) / 8, (frame->height + 7) / 8, 1 } });
			}
		}
		return frame;
	}

	/** @brief The registration for a plan, in a_client. False, with a_failure, when the builder refuses a step. */
	bool MakeClient(const std::shared_ptr<Frame>& a_frame, FrameAnchors::ClientDesc& a_client, std::string& a_failure)
	{
		FrameAnchors::ClientDesc desc{};
		desc.id = kClientId;
		const auto latch = std::shared_ptr<const org::LatchBlock>(a_frame->latch);
		AP::Builder builder(FrameAnchors::Anchor::Tonemap, kClientId, kFirstOrder, latch);
		for (std::size_t i = 0; i < a_frame->steps.size(); ++i) {
			// The number keeps names unique and in plan order.
			const auto name = fmt::format("{:03}.{}", i, a_frame->stepNames[i]);
			std::visit(
				[&](const auto& a_step) {
					using T = std::decay_t<decltype(a_step)>;
					if constexpr (std::is_same_v<T, std::shared_ptr<const DrawSpec>>) {
						builder.Add(name, FrameAnchors::PassKind::Render,
							[a_step, latch]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<DrawPass>(a_step, latch); });
					} else {
						auto step = a_step;
						step.name = name;
						builder.Add(std::move(step));
					}
				},
				a_frame->steps[i]);
		}
		if (builder.Failed()) {
			a_failure = builder.Failure();
			return false;
		}
		desc.passes = builder.Take();
		desc.registerResources = [a_frame](org::RenderGraph& a_graph) {
			for (const auto& [row, texture] : a_frame->textures)
				texture->Register(a_graph);
			std::vector<const GraphResources::Resource*> transients;
			for (const auto& [row, texture] : a_frame->transients)
				transients.push_back(texture.get());
			RF::RegisterTransients(a_graph, transients);
			for (const auto* twin : a_frame->adapted)
				if (twin)
					twin->Register(a_graph);
		};
		// Read at each Begin: while Post Processing or the game owns the tonemap, the passes record only their barriers.
		desc.declared = [] {
			const bool owner = globals::state && globals::state->PeekTonemapOwner() == State::TonemapOwner::kEffects11;
			if (auto& self = ORGFxRuntime::Get(); self.impl)
				self.impl->declaredOwner = owner;
			return owner;
		};
		desc.active = [] {
			const auto& self = ORGFxRuntime::Get();
			return self.impl && self.impl->activeNow;
		};
		// The newest registration's commit runs for the one the schedule holds (it taps by id), so it writes the held plan.
		desc.commit = [](const FrameAnchors::Point&) {
			if (auto& self = ORGFxRuntime::Get(); self.impl && self.impl->heldFrame)
				self.impl->SafeCommit(*self.impl->heldFrame);
		};
		// A schedule that still holds an older plan taps as it, and that plan is committed, so a new plan never drops a frame to FX11.
		a_client = std::move(desc);
		return true;
	}

	/**
	* @brief What the chain is planned from for a_seen. The default shape while no preset runs. An input the graph cannot take is fatal:
	* FX11 never takes over. Render thread.
	*/
	static FxShape ShapeOf(const FxObserved& a_seen)
	{
		if (!a_seen.ready || !a_seen.effects[static_cast<std::size_t>(Fx::Effect)].source)
			return {};
		if (!a_seen.input || !a_seen.output)
			Fatal("the tonemap's input or output has no slot");
		if (a_seen.outputFormat == rhi::Format::Unknown)
			Fatal("the tonemap output's format is not known");
		FxShape shape{ .generation = a_seen.generation, .outputFormat = a_seen.outputFormat, .effects = a_seen.effects };
		namespace Targets = RenderGraph::Engine::Targets;
		// kMAIN's slot and format are fixed for the session.
		const auto mainIndex = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN);
		shape.originalFormat = rhi::helpers::ToRHI(MainFormat());
		// Where CopyResource would apply: same format and size as Original, mip 0 of one slice.
		shape.inputCopies = a_seen.inputFormat == shape.originalFormat;
		// kMAIN also gets FX11's corrected image when it can be drawn to. Original has kMAIN's view format, so it copies into kMAIN
		// when the texture has that format and one sample.
		if (MainTarget())
			shape.mainFormat = rhi::helpers::ToRHI(Targets::ViewFormat(Targets::Colour(mainIndex, Targets::View::Rtv)));
		if (shape.mainFormat != rhi::Format::Unknown) {
			const auto desc = Targets::Desc(Targets::Colour(mainIndex));
			shape.mainCopies = desc.Format == MainFormat() && desc.SampleDesc.Count == 1;
		}
		// Fixed for the session once ImageSpace is set up, which is before the first tonemap.
		if (const auto pair = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets(); pair.twins[0] && pair.twins[1])
			shape.adaptedFormat = pair.format;
		return shape;
	}

	/** @brief The declared program's key for a revision's values: the chain's shape. The lane plans and builds it. */
	FxPlanKey PlanFor(const RF::Inputs& a_in) const
	{
		const auto* seen = observed.Get(a_in);
		return { seen ? ShapeOf(*seen) : FxShape{}, CommonDefines::Resolve() };
	}

	/**
	* @brief The client's key for a revision's values: the plan built for them. Nullopt while no chain runs. The revision started once
	* the plan was built, so it is there.
	*/
	std::optional<ClientKey> KeyFor(const RF::Inputs& a_in) const
	{
		const auto* seen = observed.Get(a_in);
		if (!seen || !seen->ready || !seen->effects[static_cast<std::size_t>(Fx::Effect)].source)
			return std::nullopt;
		auto plan = programs.For(a_in);
		if (!plan || !plan->draws)
			return std::nullopt;
		return ClientKey{ std::move(plan), *seen, DisplayOf(a_in) };
	}

	/** @brief The make function: builds the chain for a_key. Null is fatal (Frame/Declare.h), so the reason is logged first. */
	std::shared_ptr<Frame> Make(const ClientKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		std::string failure;
		try {
			const auto started = std::chrono::steady_clock::now();
			const auto frame = Assemble(a_key);
			if (MakeClient(frame, a_client, failure)) {
				std::string effectsList;
				for (std::size_t i = 0; i < kEffects; ++i)
					if (frame->runs[i])
						effectsList += fmt::format("{}{}", effectsList.empty() ? "" : ", ", a_key.observed.loaded[i]->name);
				const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
				logger::info("[ORG] Effects11: FX chain built for the next revision: {} passes ({} from .fx: {}), {} programs, {} latch bytes, {}x{}, in {:.0f} ms{}",
					frame->steps.size(), frame->fxPasses, effectsList, a_key.plan->raster.size() + a_key.plan->compute.size(),
					frame->latchBytes, frame->width, frame->height, ms,
					!frame->adapted[0]                                      ? "" :
					frame->runs[static_cast<std::size_t>(Fx::Adaptation)] ? "; its adaptation goes into ImageSpace's adapted pair" :
					                                                          "; ImageSpace's adapted pair gets a neutral 1.0");
				return frame;
			}
		} catch (const std::exception& e) {
			failure = e.what();
		}
		logger::critical("[ORG] Effects11: the FX chain could not be built: {}", failure);
		return nullptr;
	}

	/** @brief What this tonemap's targets and the running effects are, with the technique bindings as the last frame's values left them. */
	FxObserved Observe(const RenderGraph::Engine::TonemapTargets& a_targets)
	{
		FxObserved now;
		auto& manager = EffectManager::GetSingleton();
		if (!manager.IsInitialized() || !manager.IsPresetLoaded())
			return now;
		now.ready = true;
		now.generation = generation;
		now.input = a_targets.input;
		now.output = a_targets.output;
		now.inputFormat = a_targets.inputFormat;
		now.outputFormat = a_targets.outputFormat;
		for (std::size_t i = 0; i < kEffects; ++i) {
			const auto fx = static_cast<Fx>(i);
			if (!Runs(fx))
				continue;
			auto& effect = effects[i];
			if (!effect)
				effect = LoadEffect(fx);
			if (!effect->source)
				continue;
			now.loaded[i] = effect;
			auto& shape = now.effects[i];
			shape.source = effect->source;
			shape.chain = ChainOf(fx);
			if (const auto it = effect->fx11->techniques.find(shape.chain); it != effect->fx11->techniques.end())
				for (auto& info : it->second)
					shape.enabled += effect->fx11->IsTechniqueEnabled(info) ? '1' : '0';
		}
		return now;
	}

	/** @brief At the first tonemap the graph can take. A part that cannot be made is fatal. */
	void Declare()
	{
		linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		if (!linearSampler)
			Fatal("its linear sampler could not be made");
		// The first plan is empty (nothing is observed yet), so the declaration builds nothing. Later plans build on the lane.
		programs = RF::DeclareProgram(
			"Effects11::FxChain", RF::DependsOn(observed.Var()), [this](const RF::Inputs& a_in) { return PlanFor(a_in); },
			[store = store, device = org::host::Device(*RenderGraphRuntime::Get().Host())](const FxPlanKey& a_key) { return BuildPlan(*store, device, a_key); });
		client = RF::DeclareClient<ClientKey, Frame>(
			kClientId, RF::DependsOn(RF::Vars::DisplaySize(), observed.Var()), [this](const RF::Inputs& a_in) { return KeyFor(a_in); },
			[this](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<Frame> { return Make(a_key, a_client); });
		logger::info("[ORG] Effects11: the FX chain's programs and client follow the frame revisions");
	}

	/** @brief Prepare catches what it throws. */
	void PrepareFrame(const RenderGraph::Engine::TonemapTargets& a_targets);

	/**
	* @brief As EffectManager::PublishAdaptedLuminance: the engine's luminance history names the target this frame's parity of the
	* adapted pair stands in for, so its readers find the pair the plan writes. The fields the engine sets when it acquires a target.
	*/
	static void PointLuminanceHistory()
	{
		static REL::Relocation<RE::ImageSpaceTexture*> luminanceHistory{ RELOCATION_ID(513464, 391302) };
		const auto target = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets().engineTarget;
		auto* history = CS_ENGINE_READ(ImageSpace, Other, luminanceHistory.get());
		if (target < 0 || !history || static_cast<std::int32_t>(history->renderTarget) == target)
			return;
		history->texture.reset();
		history->renderTarget = static_cast<RE::RENDER_TARGET>(target);
		history->unk0C = UINT32_MAX;
	}

	/** @brief Keeps what Commit throws inside the epoch's callback. It is fatal. */
	void SafeCommit(Frame& a_frame)
	{
		try {
			Commit(a_frame);
		} catch (const std::exception& e) {
			Fatal(fmt::format("the commit failed: {}", e.what()));
		}
	}

	/** @brief The run's values for a_frame, the plan the run's graph holds. */
	void Commit(Frame& a_frame)
	{
		const bool wrote = a_frame.latch && Write(a_frame);
		// Only a plan for this frame's targets replaces FX11.
		if (wrote && a_frame.input == frameInput && a_frame.output == frameOutput)
			ranFrame = globals::state->frameCount;
	}

	/** @brief Runs EffectManager::UpdateEffectValues on each effect's values, as before FX11's Execute, and copies them into the regions. */
	bool Write(const Frame& a_shape)
	{
		auto& manager = EffectManager::GetSingleton();
		for (std::size_t i = 0; i < kEffects; ++i) {
			if (!a_shape.runs[i])
				continue;
			const auto& e = a_shape.effects[i];
			if (!e.compiled)
				Fatal("a plan runs an effect it holds no values for");
			// The effect reloaded after the plan. The plan keeps the values it was planned for, so until the next plan is adopted the
			// run writes the values that effect last had.
			const bool reloaded = !e.fx11 || e.fx11->values != e.compiled;
			// Once a run, whichever shapes it writes.
			if (!reloaded && updatedFrame[i] != globals::state->frameCount) {
				manager.UpdateEffectValues(*e.fx11);
				updatedFrame[i] = globals::state->frameCount;
				// DoF and adaptation blend with their history from the next frame on, as after FX11's Execute: each helper once it has one.
				const auto has = [&](const char* a_technique) { return e.fx11->techniques.contains(a_technique); };
				if (static_cast<Fx>(i) == Fx::DepthOfField)
					manager.enbDepthOfField.MarkHistoryValid(has("Aperture"), has("Focus"));
				else if (static_cast<Fx>(i) == Fx::Adaptation)
					manager.enbAdaptation.MarkHistoryValid(has("Draw"));
			}
			auto& image = images[i];
			image.assign(e.valuesSize, 0);
			for (const auto& region : e.regions) {
				const auto bytes = e.compiled->Bytes(region.cbuffer);
				if (region.offset < image.size())
					std::memcpy(image.data() + region.offset, bytes.data(), (std::min)({ bytes.size(), std::size_t{ region.size }, image.size() - region.offset }));
			}
		}
		const org::RunRef run = RenderGraph::RunGate::Current();
		const auto& latch = *a_shape.latch;
		const std::uint32_t frameCount = manager.frameCount;
		for (const auto& write : a_shape.writes) {
			switch (write.kind) {
			case RegionWrite::Kind::FxValues:
				{
					const auto index = static_cast<std::size_t>(write.effect);
					auto& image = images[index];
					const auto& e = a_shape.effects[index];
					if (e.screenSize >= 0 && static_cast<std::size_t>(e.screenSize) + e.screenSizeBytes <= image.size())
						std::memcpy(image.data() + e.screenSize, write.screenSize, e.screenSizeBytes);
					latch.Write(run, write.offset, std::as_bytes(std::span<const std::uint8_t>(image)));
					break;
				}
			case RegionWrite::Kind::ColorCorrection:
				{
					auto& settings = SettingManager::GetSingleton();
					const ColorCorrectionConstants constants{ settings.GetValue<float>(manager.ids.brightness), settings.GetValue<float>(manager.ids.gammaCurve), frameCount, 0 };
					latch.WriteValue(run, write.offset, constants);
					break;
				}
			case RegionWrite::Kind::SunMask:
				{
					ENBAdaptation::SunMaskCB constants{};
					manager.enbAdaptation.SunMaskConstants(constants);
					latch.WriteValue(run, write.offset, constants);
					break;
				}
			case RegionWrite::Kind::Dither:
				latch.WriteValue(run, write.offset, DitherConstants{ frameCount, write.amplitude, { 0, 0 } });
				break;
			}
		}
		return true;
	}
};

ORGFxRuntime::ORGFxRuntime() = default;
ORGFxRuntime::~ORGFxRuntime() = default;

void ORGFxRuntime::Invalidate()
{
	if (!impl)
		return;
	// The current registration keeps the effects it was made from, and its commit writes their last values until a new plan is adopted.
	// The next tonemap observes the reloaded ones. Each file gets another try, and every program is built again.
	impl->effects = {};
	impl->store->Reset(++impl->generation);
}

void ORGFxRuntime::Prepare(const RenderGraph::Engine::TonemapTargets& a_targets)
{
	if (!On())
		return;
	if (!impl)
		impl = std::make_unique<Impl>();
	impl->activeNow = false;
	// Nothing may escape the engine's tonemap call, and an error is fatal.
	try {
		impl->PrepareFrame(a_targets);
	} catch (const std::exception& e) {
		Fatal(e.what());
	} catch (...) {
		Fatal("an unknown exception");
	}
}

void ORGFxRuntime::Impl::PrepareFrame(const RenderGraph::Engine::TonemapTargets& a_targets)
{
	if (!RenderGraphRuntime::Get().Host())
		Fatal("the render graph is not available");
	if (!client)
		Declare();
	// A tonemap after this frame's stage, such as a menu scene's, is not the world's. No stage takes it, so no chain runs for it,
	// and it leaves the observed state alone.
	if (FrameAnchors::Place(kClientId, FrameAnchors::Anchor::Tonemap).reason == FrameAnchors::Reason::Passed) {
		noChainFrames.Report("a tonemap after this frame's stage, such as a menu scene's");
		return;
	}
	// A change plans again at the next revision.
	const auto now = Observe(a_targets);
	observed.Observe(now);
	frameInput = a_targets.input;
	frameOutput = a_targets.output;
	// Same conditions as Effects11::RenderTonemap and ExecuteEffects. A frame whose Begin left the passes off has no commit either.
	if (globals::state->GetTonemapOwner() != State::TonemapOwner::kEffects11 || !now.ready || !declaredOwner)
		return;
	// The registration the frame's schedule holds commits, which may be older than the newest one.
	const auto held = client.Held(FrameAnchors::Anchor::Tonemap);
	heldFrame = held.Shared();
	activeNow = static_cast<bool>(heldFrame);
	if (activeNow && heldFrame->adapted[0])
		PointLuminanceHistory();
	if (!activeNow) {
		// The chain lags behind a revision, or this frame kind has no stage for it. A stage that never will is fatal.
		const bool unregistered = held.Reason() == FrameAnchors::Reason::Unregistered;
		if (!unregistered && held.Lagging() && !held.Placement().MayLag())
			Fatal(fmt::format("the tonemap's stage will never hold the chain ({})", FrameAnchors::ReasonName(held.Reason())));
		noChainFrames.Report(unregistered      ? "the chain has no plan before its first observed tonemap" :
		                     held.Lagging()    ? "the tonemap's stage has no schedule that holds the chain yet" :
		                                         "this frame has no stage that holds the chain");
	}
}

bool ORGFxRuntime::RanThisFrame() const
{
	return impl && impl->ranFrame == globals::state->frameCount;
}

std::vector<std::pair<std::string, std::string>> ORGFxRuntime::GraphSkips() const
{
	std::vector<std::pair<std::string, std::string>> skips;
	if (!impl)
		return skips;
	for (const auto& effect : impl->effects)
		if (effect && !effect->reason.empty())
			skips.emplace_back(effect->name, effect->reason);
	// The files the running plan was made without. One planned before a reload says nothing about the reloaded files.
	if (const auto plan = RF::Revision::Adopted().Program(impl->programs); plan && plan->generation == impl->generation)
		for (const auto& file : plan->skipped)
			skips.emplace_back(file.file, file.reason);
	return skips;
}

