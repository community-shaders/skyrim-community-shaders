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

	/** @brief One pass's lowered source, kept with the effect so a plan lowers each pass once. */
	struct LoweredText
	{
		std::string source;
		std::size_t hash = 0;  // of source, for the program's key
		std::uint32_t pushWords = 0;
		bool ok = false;
		std::string error;
	};

	struct FxEffect
	{
		EffectBase* fx11 = nullptr;
		std::shared_ptr<OrgFx::Values> compiled;  // the effect's values as loaded; a reload makes new ones
		std::string text;                         // the effect's text after the DXC rewrites: what desc and lowered are made from
		bool built = false;
		bool ok = false;
		std::string reason;
		OrgFx::EffectDesc desc;
		OrgFx::LoweredEffect lowered;
		std::int32_t screenSize = -1;
		std::uint32_t screenSizeBytes = 0;
		std::vector<org::OwnedDescriptorBinding> samplers;  // per resource slot, empty for textures
		std::vector<Res> files;                             // per resource slot, its ResourceName texture or null
		std::unordered_map<std::string, std::uint32_t> techniques;
		std::map<std::pair<std::uint32_t, std::uint32_t>, LoweredText> passes;  // by technique and pass

		std::string Name() const { return fx11 ? fx11->GetName() : std::string("?"); }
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
		float screenSize[4]{};
		float amplitude = 0.0f;
	};

	/** @brief Taken at plan time, because a reload may reset the runtime's effects while an older shape still runs. */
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

	/**
	* @brief What the last tonemap found that is not a variable yet: which targets it reads and writes, and the loaded effects. Both keys read it from the revision. The engine's slots are stable, so the targets change only when the tonemap
	* names other ones, and their formats with them.
	*/
	struct FxSeen
	{
		Res input, output;
		rhi::Format inputFormat = rhi::Format::Unknown;
		rhi::Format outputFormat = rhi::Format::Unknown;
		std::array<const void*, kEffects> compiled{};  // each effect's values, null while it is not loaded
		bool ready = false;                            // the manager is initialized with a preset loaded

		bool operator==(const FxSeen&) const = default;
	};

	struct ChainInputs
	{
		Res input, main, depth, output;  // main is kMAIN, when it has an RTV for FX11's result
		rhi::Format originalFormat = rhi::Format::Unknown;  // kMAIN's view format, Original's
		bool inputCopies = false;        // same format and size as Original, so a plain copy
		bool mainCopies = false;
		rhi::Format mainFormat = rhi::Format::Unknown;
		std::uint32_t mainWidth = 0;
		std::uint32_t mainHeight = 0;
		rhi::Format outputFormat = rhi::Format::Unknown;
		std::uint32_t outputWidth = 0;
		std::uint32_t outputHeight = 0;
		std::array<bool, kEffects> runs{};
		// CS's adapted luminance pair (ImageSpace::AdaptedLuminanceTargets), by parity. Nulls when CS does not own it.
		std::array<const GraphResources::Resource*, 2> adapted{};
		rhi::Format adaptedFormat = rhi::Format::Unknown;
	};

	/** @brief One program of a plan: its key and its desc, with the defines resolved on the render thread. */
	struct PlannedProgram
	{
		std::string key;
		std::variant<RasterProgram::Desc, ComputeProgram::Desc> desc;
	};

	/** @brief The chain's declared program: every program one plan of the chain asks for. Equal keys are one plan. */
	struct FxPlanKey
	{
		std::uint64_t generation = 0;
		std::vector<std::string> keys;  // sorted
		std::shared_ptr<const std::vector<PlannedProgram>> programs;

		bool operator==(const FxPlanKey& a_other) const { return generation == a_other.generation && keys == a_other.keys; }
	};

	/** @brief The programs one plan lists, by key. Built on the programs lane, read by the chain's build. */
	struct FxPrograms
	{
		std::unordered_map<std::string, std::shared_ptr<const RasterProgram>> raster;
		std::unordered_map<std::string, std::shared_ptr<const ComputeProgram>> compute;
	};

	/**
	* @brief Every program built this session, by generation and key, so a plan builds only what is new, and the .fx files whose
	* passes did not build (file name to DXC's reason). Any thread.
	*/
	struct ProgramStore
	{
		std::mutex mutex;
		std::unordered_map<std::string, std::shared_ptr<const RasterProgram>> raster;
		std::unordered_map<std::string, std::shared_ptr<const ComputeProgram>> compute;
		std::unordered_map<std::string, std::string> failedEffects;
	};

	/** @brief The .fx file a program key names ("fx|<file>|..."); empty for CS's own programs. */
	std::string_view EffectOfKey(std::string_view a_key)
	{
		if (!a_key.starts_with("fx|"))
			return {};
		const auto end = a_key.find('|', 3);
		return end == std::string_view::npos ? std::string_view{} : a_key.substr(3, end - 3);
	}

	/**
	* @brief The client's key: the chain's shape as text, what the build plans from, and the plan's programs. Equal when the text
	* and the generation are. The programs follow from those, so they are not compared.
	*/
	struct Shape
	{
		std::string text;
		std::uint64_t generation = 0;
		ChainInputs inputs;
		RF::Vars::Extent2D display{};
		std::shared_ptr<const FxPrograms> programs;

		bool operator==(const Shape& a_other) const { return text == a_other.text && generation == a_other.generation; }
	};
}

struct ORGFxRuntime::Impl
{
	std::array<FxEffect, kEffects> effects{};
	// TextureManager's linear clamp sampler.
	org::OwnedDescriptorBinding linearSampler;
	Textures textures;
	// What the last tonemap found, and Invalidate's count: a reload lists and builds every program again. Both keys read them.
	RF::Observed<FxSeen> observed{ "Effects11.FxRuntime.Targets" };
	RF::Observed<std::uint64_t> reloads{ "Effects11.FxRuntime.Reloads" };
	// Declared at the first tonemap the graph can take, on the display size, Effects11's shape writes and what is observed.
	RF::DeclaredClientOf<Frame> client;
	RF::DeclaredProgram<FxPrograms> programs;
	std::shared_ptr<ProgramStore> store = std::make_shared<ProgramStore>();
	std::uint64_t generation = 0;  // Invalidate's count, written to reloads
	// The plan this frame's schedule holds. Every registration's commit runs it, since the client taps by id.
	std::shared_ptr<Frame> heldFrame;
	// The last plan and the shape text it was made for, so an equal text does not plan again.
	std::optional<std::pair<std::string, FxPlanKey>> lastPlan;
	// Why each .fx file does not run on the render graph, empty while it does: it has no text (encrypted), does not parse or lower,
	// or a pass did not build. The chain runs without it; without enbeffect.fx no chain runs. Cleared by a reload. The editor
	// reads it, so it is guarded.
	mutable std::mutex skipLock;
	std::array<std::string, kEffects> skipped;
	std::array<std::string, kEffects> skippedNames;  // the file each reason is for
	// Why a frame ran on FX11, each reason logged once.
	// Why a frame drew no chain. FX11 never draws it in graph mode, so the game's own tonemap does.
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

	FxEffect& EffectOf(Fx a_fx) { return effects[static_cast<std::size_t>(a_fx)]; }

	/** @brief Whether a_fx is skipped. */
	bool Skipped(Fx a_fx) const
	{
		const std::lock_guard lock(skipLock);
		return !skipped[static_cast<std::size_t>(a_fx)].empty();
	}

	/** @brief Stops a_fx running on the render graph, logged once per reload. The chain plans without it from the next revision. */
	void Skip(Fx a_fx, const std::string& a_reason)
	{
		const std::lock_guard lock(skipLock);
		auto& reason = skipped[static_cast<std::size_t>(a_fx)];
		if (!reason.empty())
			return;
		// BuildEffect's and FailEffect's reasons start with the file's name.
		const auto name = EffectOf(a_fx).Name();
		reason = a_reason.starts_with(name + ": ") ? a_reason.substr(name.size() + 2) : a_reason;
		skippedNames[static_cast<std::size_t>(a_fx)] = name;
		if (a_fx == Fx::Effect)
			logger::warn("[ORG] Effects11: {} does not run on the render graph ({}); without it the preset does not run, and the game's own tonemap draws", name, reason);
		else
			logger::warn("[ORG] Effects11: {} does not run on the render graph ({}); the preset runs without it", name, reason);
	}

	/** @brief False, with the reason kept, on failure. */
	bool BuildEffect(Fx a_fx)
	{
		auto& e = EffectOf(a_fx);
		e = FxEffect{};
		e.fx11 = Fx11Of(a_fx);
		e.built = true;
		auto fail = [&](std::string a_reason) {
			e.reason = fmt::format("{}: {}", e.Name(), a_reason);
			logger::warn("[ORG] Effects11: {} cannot run on the render graph: {}", e.Name(), a_reason);
			return false;
		};
		auto* fx11 = e.fx11;
		if (!fx11 || !fx11->IsCompiled() || !fx11->desc || !fx11->values)
			return fail("it did not load");
		// Effect::LoadFXFile parsed the rewritten text for the UI, and its values are laid out by the same parse.
		e.text = fx11->preprocessedSource;
		e.desc = *fx11->desc;
		e.compiled = fx11->values;
		e.lowered = OrgFx::LowerEffect(e.text, e.desc);
		if (!e.lowered.ok)
			return fail("lowering failed, " + FirstError(e.lowered.diagnostics));
		for (const auto& region : e.lowered.regions)
			if (e.compiled->Bytes(region.cbuffer).size() < region.size)
				return fail(fmt::format("cbuffer '{}' has {} bytes of values, the lowering {}", region.cbuffer, e.compiled->Bytes(region.cbuffer).size(), region.size));
		if (const auto* screenSize = e.desc.FindVariable("ScreenSize"); screenSize && screenSize->bufferOffset >= 0 && RegionOf(e.lowered, screenSize->cbuffer)) {
			e.screenSize = static_cast<std::int32_t>(RegionOf(e.lowered, screenSize->cbuffer)->offset) + screenSize->bufferOffset;
			e.screenSizeBytes = (std::min)(screenSize->bufferSize, 16u);
		}

		const auto& slots = e.lowered.resources;
		e.samplers.resize(slots.size());
		e.files.resize(slots.size());
		for (std::size_t i = 0; i < slots.size(); ++i) {
			const auto& slot = slots[i];
			if (slot.kind == OrgFx::ResourceSlot::Kind::Sampler) {
				const OrgFx::SamplerDesc parsed = slot.state >= 0 ? e.desc.states[slot.state].sampler : OrgFx::SamplerDesc{};
				e.samplers[i] = ShaderBindings::CreateSampler(SamplerOf(parsed));
				if (!e.samplers[i])
					return fail(fmt::format("sampler '{}' could not be created", slot.name));
				continue;
			}
			if (slot.variable < 0)
				continue;
			const auto file = OrgFx::AnnotationText(e.desc.variables[slot.variable].annotations, "ResourceName");
			if (file.empty())
				continue;
			const auto cached = fx11->customTextureCache.find(file);
			if (cached == fx11->customTextureCache.end() || !cached->second)
				continue;  // FX11 could not load it either and binds nothing, so black
			winrt::com_ptr<ID3D11Resource> resource;
			cached->second->GetResource(resource.put());
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (!resource || !resource.try_as(texture) || !texture)
				return fail(fmt::format("texture file '{}' is not a 2D texture", file));
			e.files[i] = FrameAnchors::ImportTexture(fmt::format("cs.d3d11.effects11.{}.{}", e.Name(), slot.name), { .texture = texture.get(), .srv = cached->second.get(), .immutable = true });
			if (!e.files[i])
				return fail(fmt::format("texture file '{}' could not be imported", file));
		}

		for (std::uint32_t t = 0; t < e.desc.techniques.size(); ++t)
			e.techniques.emplace(e.desc.techniques[t].name, t);
		e.ok = true;
		logger::info("[ORG] Effects11: {} parsed and lowered for the render graph ({} techniques, {} resources, {} value bytes)", e.Name(),
			e.desc.techniques.size(), slots.size(), e.lowered.valuesSize);
		return true;
	}

	/** @brief A pass's lowered source, made once per effect build. CPU work only: the plan lists it and the lane compiles it. */
	const LoweredText& LoweredPassOf(FxEffect& a_effect, std::uint32_t a_technique, std::uint32_t a_pass)
	{
		const std::pair<std::uint32_t, std::uint32_t> key{ a_technique, a_pass };
		if (const auto found = a_effect.passes.find(key); found != a_effect.passes.end())
			return found->second;
		auto lowered = OrgFx::LowerPass(a_effect.lowered, a_effect.desc, a_technique, a_pass);
		LoweredText text;
		text.ok = lowered.ok;
		if (lowered.ok) {
			text.hash = std::hash<std::string>{}(lowered.source);
			text.pushWords = lowered.layout.pushWords;
			text.source = std::move(lowered.source);
		} else
			text.error = FirstError(lowered.diagnostics);
		return a_effect.passes.emplace(key, std::move(text)).first->second;
	}

	/**
	* @brief Builds one frame's steps. FX11's ping-pong becomes fixed textures. It runs twice for a plan, on the render thread:
	* listing (a_listing set), where each program is only described for the programs lane, then building (a_programs set), in the
	* client's make, where each program is looked up. Both runs take the same path, so the build finds every program it asks for.
	*/
	class Planner
	{
	public:
		Planner(Impl& a_impl, const ChainInputs& a_inputs, RF::Vars::Extent2D a_display, const FxPrograms* a_programs, std::vector<PlannedProgram>* a_listing) :
			impl(a_impl), inputs(a_inputs), frame(std::make_shared<Frame>()), programs(a_programs), listing(a_listing)
		{
			frame->width = a_display.width;
			frame->height = a_display.height;
			frame->runs = inputs.runs;
			frame->input = inputs.input;
			frame->output = inputs.output;
			for (std::size_t i = 0; i < kEffects; ++i) {
				if (!inputs.runs[i])
					continue;
				const auto& e = impl.effects[i];
				frame->effects[i] = { e.fx11, e.compiled, e.lowered.regions, e.lowered.valuesSize, e.screenSize, e.screenSizeBytes };
			}
		}

		std::string error;
		int failedEffect = -1;  // the effect whose pass made error, when one did (FailEffect)

		Res Tex(std::string_view a_name)
		{
			const auto* spec = FindSpec(a_name);
			if (spec && spec->lifetime == Lifetime::Transient) {
				const auto row = RowOf(*spec);
				for (const auto& [used, texture] : frame->transients)
					if (used == row)
						return AP::TextureOf(*texture);
				auto texture = impl.textures.Make(*spec, { frame->width, frame->height });
				frame->transients.emplace_back(row, texture);
				return AP::TextureOf(*texture);
			}
			auto* texture = spec ? impl.textures.Get(*spec) : nullptr;
			if (!texture) {
				Fail(fmt::format("the texture Effects11::{} could not be created", a_name));
				return nullptr;
			}
			const std::pair<std::uint32_t, GraphResources::Texture2D*> used{ RowOf(*spec), texture };
			if (std::ranges::find(frame->textures, used) == frame->textures.end())
				frame->textures.push_back(used);
			// Passes declare the slot, so a new version needs no build.
			return AP::TextureOf(*texture);
		}

		Res Black() { return Tex("Black"); }

		void Fail(std::string a_reason)
		{
			if (error.empty())
				error = std::move(a_reason);
		}

		/** @brief The effect keeps the reason, and failedEffect names it, so the plan is made again without that file. */
		void FailEffect(FxEffect& a_effect, std::string a_reason)
		{
			a_effect.ok = false;
			a_effect.reason = a_reason;
			if (error.empty())
				failedEffect = static_cast<int>(&a_effect - impl.effects.data());
			Fail(std::move(a_reason));
		}

		/** @brief Listing: describes the program and returns null. Building: the plan's program, or null with the build failed. */
		template <class Describe>
		std::shared_ptr<const RasterProgram> Raster(const std::string& a_key, Describe&& a_describe)
		{
			if (listing) {
				if (listed.insert(a_key).second) {
					RasterProgram::Desc desc = a_describe();
					RenderGraph::Programs::ResolveDefines(desc);
					listing->push_back({ a_key, std::move(desc) });
				}
				return nullptr;
			}
			if (const auto found = programs->raster.find(a_key); found != programs->raster.end() && found->second)
				return found->second;
			Fail(fmt::format("the program {} is not among the plan's programs", a_key));
			return nullptr;
		}

		template <class Describe>
		std::shared_ptr<const ComputeProgram> Compute(const std::string& a_key, Describe&& a_describe)
		{
			if (listing) {
				if (listed.insert(a_key).second) {
					ComputeProgram::Desc desc = a_describe();
					RenderGraph::Programs::ResolveDefines(desc);
					listing->push_back({ a_key, std::move(desc) });
				}
				return nullptr;
			}
			if (const auto found = programs->compute.find(a_key); found != programs->compute.end() && found->second)
				return found->second;
			Fail(fmt::format("the program {} is not among the plan's programs", a_key));
			return nullptr;
		}

		/** @brief A .fx pass's program. False, with a_reason, when the pass cannot be lowered. */
		bool FxPass(FxEffect& a_effect, std::uint32_t a_technique, std::uint32_t a_pass, rhi::Format a_format, const PassState& a_state,
			std::shared_ptr<const RasterProgram>& a_program, std::string& a_reason)
		{
			const auto& technique = a_effect.desc.techniques[a_technique];
			const auto& lowered = impl.LoweredPassOf(a_effect, a_technique, a_pass);
			if (!lowered.ok) {
				a_reason = fmt::format("{}: technique '{}' pass {} could not be lowered, {}", a_effect.Name(), technique.name, a_pass, lowered.error);
				return false;
			}
			const auto key = fmt::format("fx|{}|{}|{}|{:016x}|{}|{}", a_effect.Name(), technique.name, a_pass, static_cast<std::uint64_t>(lowered.hash),
				static_cast<int>(a_format), a_state.Key());
			a_program = Raster(key, [&] {
				RasterProgram::Desc desc{};
				desc.pixelSource = fmt::format("Effects11/ORG/{}/{}.{}.hlsl", a_effect.Name(), technique.name, a_pass);
				desc.vertexSource = desc.pixelSource;
				desc.pixelEntry = std::wstring(OrgFx::kPixelEntry, OrgFx::kPixelEntry + std::strlen(OrgFx::kPixelEntry));
				desc.vertexEntry = std::wstring(OrgFx::kVertexEntry, OrgFx::kVertexEntry + std::strlen(OrgFx::kVertexEntry));
				desc.pixelText = lowered.source;
				desc.vertexText = lowered.source;
				// Effects11 builds this code without CS's shader defines.
				desc.commonDefines = false;
				desc.languageVersion = L"2018";
				desc.constantWords = lowered.pushWords;
				desc.targets = { { .format = a_format, .blend = a_state.blend } };
				desc.alphaToCoverage = a_state.alphaToCoverage;
				desc.raster = a_state.raster;
				return desc;
			});
			return true;
		}

		std::uint32_t Region(std::uint32_t a_bytes)
		{
			const std::uint32_t offset = frame->latchBytes;
			frame->latchBytes += (std::max)(Util::DivideRoundUp(a_bytes, kRegionAlignment) * kRegionAlignment, kRegionAlignment);
			return offset;
		}

		void AddStep(Step a_step, std::string a_name)
		{
			frame->steps.push_back(std::move(a_step));
			frame->stepNames.push_back(std::move(a_name));
		}

		void CsDraw(std::string a_step, std::shared_ptr<const RasterProgram> a_program, Res a_target, std::uint32_t a_width, std::uint32_t a_height,
			std::vector<AP::Bind> a_bindings)
		{
			// CS's own draws reset EffectManager's states, so the .fx passes after them start from those.
			state = {};
			AddStep(AP::Draw{ .name = a_step,
						.program = std::move(a_program),
						.bindings = std::move(a_bindings),
						.target = std::move(a_target),
						.viewport = { .width = a_width, .height = a_height } },
				a_step);
		}

		/** @brief With dither for the output copy, without for EffectManager::CopyTexture's false. */
		void Copy(std::string a_step, Res a_source, Res a_target, rhi::Format a_format, std::uint32_t a_width, std::uint32_t a_height, float a_amplitude)
		{
			const std::uint32_t region = Region(sizeof(DitherConstants));
			frame->writes.push_back({ .kind = RegionWrite::Kind::Dither, .offset = region, .amplitude = a_amplitude });
			CsDraw(std::move(a_step), Raster(CopyKey(a_format), [&] { return CopyDesc(a_format); }), std::move(a_target), a_width, a_height,
				{ AP::Bind::Srv(std::move(a_source)), AP::Bind::Latch(region) });
		}

		/** @brief As CopyResource. */
		void CopyTexture(std::string a_step, Res a_source, Res a_target, std::uint32_t a_width = 1, std::uint32_t a_height = 1)
		{
			AddStep(AP::Copy{ .name = a_step, .source = std::move(a_source), .target = std::move(a_target), .width = a_width, .height = a_height }, a_step);
		}

		Res Resolve(const FxEffect& a_effect, std::size_t a_slot, const std::vector<std::pair<std::string_view, Res>>& a_names, const Res& a_color, const Res& a_target)
		{
			const auto& slot = a_effect.lowered.resources[a_slot];
			Res resource;
			if (a_effect.files[a_slot])
				resource = a_effect.files[a_slot];
			else if (slot.name == "TextureColor")
				resource = a_color;
			else if (slot.name == "TextureDepth")
				resource = inputs.depth;
			else if (IsRenderTargetName(slot.name))
				resource = Tex(slot.name);
			else
				for (const auto& [name, named] : a_names)
					if (name == slot.name) {
						resource = named;
						break;
					}
			// The aperture DoF wrote this frame, unless the effect names its own.
			if (!resource && slot.name == "TextureAperture")
				resource = aperture;
			// D3D11 unbinds a view of the bound target, so FX11 reads zero there.
			if (!resource || resource == a_target)
				resource = Black();
			return resource;
		}

		/** @brief As Effect::RenderPasses. @return Whether a pass draws. */
		bool FxTechnique(Fx a_fx, std::uint32_t a_technique, std::string_view a_targetName, const Res& a_color, const std::vector<std::pair<std::string_view, Res>>& a_names)
		{
			auto& e = impl.EffectOf(a_fx);
			const auto* spec = FindSpec(a_targetName);
			const Res target = Tex(a_targetName);
			if (!spec || !target)
				return false;
			bool drawn = false;
			const std::uint32_t width = spec->size ? spec->size : frame->width;
			const std::uint32_t height = spec->size ? spec->size : frame->height;
			const rhi::Format format = rhi::helpers::ToRHI(FormatOf(*spec));
			const auto& technique = e.desc.techniques[a_technique];
			for (std::uint32_t p = 0; p < technique.passes.size(); ++p) {
				std::string reason;
				if (!ApplyPassStates(e.desc, technique.passes[p], state, reason)) {
					FailEffect(e, fmt::format("{}: technique '{}': {}", e.Name(), technique.name, reason));
					return false;
				}
				// Tessellation needs a patch list and the quad is a triangle list, so D3D11 draws nothing.
				const auto sets = [&](OrgFx::Stage a_stage) {
					const auto& binding = technique.passes[p].shaders[static_cast<std::size_t>(a_stage)];
					return binding.set && !binding.null;
				};
				if (sets(OrgFx::Stage::Hull) || sets(OrgFx::Stage::Domain)) {
					logger::info("[ORG] Effects11: {} technique '{}' pass {} sets tessellation shaders on a quad and draws nothing, as on D3D11", e.Name(), technique.name, p);
					// D3D11 applies the pass and draws, so the technique counts as rendered.
					drawn = true;
					continue;
				}
				// The target has one sample, so a mask without sample 0 writes nothing.
				if (!(state.sampleMask & 1u)) {
					logger::info("[ORG] Effects11: {} technique '{}' pass {} has a sample mask without sample 0 and draws nothing", e.Name(), technique.name, p);
					// D3D11 applies the pass and draws, so the technique counts as rendered.
					drawn = true;
					continue;
				}
				std::shared_ptr<const RasterProgram> program;
				if (!FxPass(e, a_technique, p, format, state, program, reason)) {
					FailEffect(e, std::move(reason));
					return false;
				}
				auto draw = std::make_shared<DrawSpec>();
				draw->name = fmt::format("Effects11::{} {} pass {}", e.Name(), technique.name, p);
				draw->program = std::move(program);
				draw->target = target;
				draw->width = width;
				draw->height = height;
				draw->vertexCount = OrgFx::kQuadVertexCount;
				if (state.ReadsFactor())
					draw->blendFactor = state.blendFactor;
				const std::uint32_t region = Region(e.lowered.valuesSize);
				RegionWrite write{ .kind = RegionWrite::Kind::FxValues, .effect = a_fx, .offset = region };
				const float aspect = static_cast<float>(width) / static_cast<float>(height);
				write.screenSize[0] = static_cast<float>(width);
				write.screenSize[1] = 1.0f / static_cast<float>(width);
				write.screenSize[2] = aspect;
				write.screenSize[3] = 1.0f / aspect;
				frame->writes.push_back(write);
				// Entries past the pass's words read black or any sampler.
				const auto layout = OrgFx::LayoutPass(e.lowered, e.desc, a_technique, p);
				if (!layout.ok) {
					FailEffect(e, fmt::format("{}: technique '{}' pass {}: {}", e.Name(), technique.name, p, layout.error));
					return false;
				}
				draw->push.assign(layout.pushWords, PushWord{});
				draw->push[0] = { PushWord::Kind::LatchHandle, 0 };
				draw->push[1] = { PushWord::Kind::LatchOffset, region };
				if (layout.shared) {
					draw->push[OrgFx::kUnusedTextureWord] = { PushWord::Kind::Input, draw->Input(Black()) };
					draw->push[OrgFx::kUnusedSamplerWord] = { PushWord::Kind::Literal, impl.linearSampler.Index() };
					draw->samplers.push_back(impl.linearSampler);
				}
				for (std::size_t i = 0; i < e.lowered.resources.size(); ++i) {
					const auto word = layout.words[i];
					if (layout.shared && (word == OrgFx::kUnusedTextureWord || word == OrgFx::kUnusedSamplerWord))
						continue;
					if (e.lowered.resources[i].kind == OrgFx::ResourceSlot::Kind::Sampler) {
						draw->push[word] = { PushWord::Kind::Literal, e.samplers[i].Index() };
						draw->samplers.push_back(e.samplers[i]);
					} else
						draw->push[word] = { PushWord::Kind::Input, draw->Input(Resolve(e, i, a_names, a_color, target)) };
				}
				++frame->fxPasses;
				AddStep(std::shared_ptr<const DrawSpec>(std::move(draw)), fmt::format("{}.{}.p{}", e.Name(), technique.name, p));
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
		* @brief Effect::ExecuteTechniqueSequence: each technique reads the chain's last write (a_input at first) and writes the
		* other of a_output and a_temp, or the target its RenderTarget annotation names. A technique that draws nothing is skipped.
		*/
		ChainResult Sequence(Fx a_fx, const std::string& a_chain, const Res& a_input, std::string_view a_output, std::string_view a_temp,
			const std::vector<std::pair<std::string_view, Res>>& a_names)
		{
			ChainResult result;
			auto& e = impl.EffectOf(a_fx);
			auto& fx11 = *e.fx11;
			const auto it = fx11.techniques.find(a_chain);
			if (a_chain.empty() || it == fx11.techniques.end() || it->second.empty())
				return result;
			auto& sequence = it->second;
			Res input = a_input;
			for (auto& info : sequence) {
				if (!fx11.IsTechniqueEnabled(info))
					continue;
				const auto& name = info.name;
				const auto technique = e.techniques.find(name);
				if (technique == e.techniques.end()) {
					FailEffect(e, fmt::format("{}: technique '{}' was not parsed", e.Name(), name));
					return result;
				}
				std::string_view output = result.inOutput ? a_temp : a_output;
				// A name FX11 cannot find leaves the output at the chain's, as there.
				if (!info.renderTargetName.empty())
					if (const auto target = RenderTargetOf(info.renderTargetName, OwnTargets(a_fx)); !target.empty())
						output = target;
				// A named target can select the previous write again. The pass reads a copy, as FX11's.
				Res color = input;
				if (color && color == Tex(output))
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
		Res PassInput(std::string_view a_target, const Res& a_source)
		{
			const auto* spec = FindSpec(a_target);
			if (!spec)
				return a_source;
			for (const std::string_view row : { "PassInput", "PassInputSDR", "PassInput1024" }) {
				const auto* copy = FindSpec(row);
				if (copy->size != spec->size || FormatOf(*copy) != FormatOf(*spec))
					continue;
				const Res target = Tex(row);
				CopyTexture(fmt::format("pass-input-{}", a_target), a_source, target, spec->size ? spec->size : frame->width,
					spec->size ? spec->size : frame->height);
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

		/** @brief Whether the effect has the technique. Whether it draws is known only once Technique has built it. */
		bool HasTechnique(Fx a_fx, const char* a_name) { return impl.EffectOf(a_fx).techniques.contains(a_name); }

		/** @brief ExecuteTechnique, when the effect has it. @return Whether it draws, so a_target holds this frame's result. */
		bool Technique(Fx a_fx, const char* a_name, std::string_view a_target, const std::vector<std::pair<std::string_view, Res>>& a_names)
		{
			auto& e = impl.EffectOf(a_fx);
			const auto it = e.techniques.find(a_name);
			return it != e.techniques.end() && FxTechnique(a_fx, it->second, a_target, Black(), a_names);
		}

		/** @brief In ExecuteEffects' order. Null with error set on failure. */
		std::shared_ptr<Frame> Build()
		{
			const auto& runs = inputs.runs;
			auto run = [&](Fx a_fx) { return runs[static_cast<std::size_t>(a_fx)]; };
			const std::uint32_t width = frame->width;
			const std::uint32_t height = frame->height;

			Black();

			// FX11 copies the input into kMAIN first. Here that is Original, which has a UAV.
			const Res original = Tex("Original");
			if (inputs.inputCopies)
				CopyTexture("copy-input", inputs.input, original, width, height);
			else
				Copy("copy-input", inputs.input, original, inputs.originalFormat, width, height, 0.0f);

			// 1. Colour correction in place.
			{
				const std::uint32_t region = Region(sizeof(ColorCorrectionConstants));
				frame->writes.push_back({ .kind = RegionWrite::Kind::ColorCorrection, .offset = region });
				AddStep(AP::Dispatch{ .name = "color-correction",
							.program = Compute(std::string(kColorCorrectionKey), ColorCorrectionDesc),
							.bindings = { AP::Bind::Uav(original), AP::Bind::Latch(region) },
							.groups = { (width + 7) / 8, (height + 7) / 8, 1 } },
					"color-correction");
			}
			// 2. Depth of field. Each technique reads what FX11's variables hold at that point. EffectManager skips DoF's TextureAperture.
			if (run(Fx::DepthOfField)) {
				const Res apertureHistory = Tex("DofApertureHistory");
				const Res focusHistory = Tex("DofFocusHistory");
				// DoF runs before adaptation and reads its last completed output, when its Draw writes one.
				const Res adaptationHistory = run(Fx::Adaptation) && HasTechnique(Fx::Adaptation, "Draw") ? Tex("AdaptationHistory") : Black();
				std::vector<std::pair<std::string_view, Res>> names{ { "TexturePrevious", apertureHistory }, { "TextureAperture", Black() },
					{ "TextureCurrent", Black() }, { "TextureFocus", Black() }, { "TextureOriginal", original }, { "TextureAdaptation", adaptationHistory } };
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
				const auto chain = Sequence(Fx::DepthOfField, ChainOf(Fx::DepthOfField), original, "HDRTemp", "HDRTemp2", names);
				// FX11 draws the result into kMAIN (CopyToTarget): a plain copy only when Original shares HDRTemp's format.
				if (chain.executed && (chain.inOutput || chain.inTemp)) {
					const Res result = Tex(chain.inOutput ? "HDRTemp" : "HDRTemp2");
					if (inputs.originalFormat == rhi::Format::R16G16B16A16_Float)
						CopyTexture("dof-to-original", result, original, width, height);
					else
						Copy("dof-to-original", result, original, inputs.originalFormat, width, height, 0.0f);
				}
				// Only a written result becomes history. ENBDepthOfField's flags (MarkHistoryValid) blend fully until it has one.
				if (hasAperture)
					CopyTexture("dof-aperture-history", Tex("DofAperture"), apertureHistory);
				if (hasFocus)
					CopyTexture("dof-focus-history", Tex("DofFocus"), focusHistory);
				// Later effects read this frame's aperture only when the Aperture technique wrote it.
				aperture = hasAperture ? Tex("DofAperture") : Black();
			}

			// FX11 leaves the corrected image in kMAIN. Do it before the output copy, which may be kMAIN.
			if (inputs.main) {
				if (inputs.mainCopies)
					CopyTexture("copy-to-main", original, inputs.main, width, height);
				else
					Copy("copy-to-main", original, inputs.main, inputs.mainFormat, inputs.mainWidth, inputs.mainHeight, 0.0f);
			}

			// 3. The 1024 downsample and its two mips.
			if (run(Fx::Bloom) || run(Fx::Lens) || run(Fx::Adaptation)) {
				const std::pair<std::string_view, std::uint32_t> levels[] = { { "Downsampled", 1024 }, { "Downsampled512", 512 }, { "Downsampled256", 256 } };
				Res source = original;
				for (const auto& [name, size] : levels) {
					const Res target = Tex(name);
					CsDraw(fmt::format("downsample-{}", size), Raster(std::string(kDownsampleKey), DownsampleDesc), target, size, size,
						{ AP::Bind::Srv(source), AP::Bind::Handle(impl.linearSampler.Index()) });
					source = target;
				}
			}

			const Res downsampled = Tex("Downsampled");
			Res bloom = Black();
			Res lens = Black();
			Res adaptation = Black();

			// 4. Bloom and 5. lens, from the 1024 downsample.
			if (run(Fx::Bloom)) {
				const auto chain = Sequence(Fx::Bloom, ChainOf(Fx::Bloom), downsampled, "Bloom", "BloomTemp",
					{ { "TextureDownsampled", downsampled }, { "TextureOriginal", original } });
				// enbeffect.fx reads black unless the chain wrote this frame (ENBBloom::HasOutput).
				if (chain.executed)
					bloom = Tex(chain.inOutput ? "Bloom" : "BloomTemp");
			}
			if (run(Fx::Lens)) {
				const auto chain = Sequence(Fx::Lens, ChainOf(Fx::Lens), downsampled, "Lens", "HDRTemp",
					{ { "TextureDownsampled", downsampled }, { "TextureOriginal", original } });
				if (chain.executed)
					lens = Tex(chain.inOutput ? "Lens" : "HDRTemp");
			}

			// 6. Adaptation: sun-masked mip, down to 16x16, then blended with last frame's value.
			if (run(Fx::Adaptation)) {
				constexpr std::uint32_t kSize = ENBAdaptation::kSunMaskSize;
				const std::uint32_t region = Region(sizeof(ENBAdaptation::SunMaskCB));
				frame->writes.push_back({ .kind = RegionWrite::Kind::SunMask, .offset = region });
				const Res masked = Tex("SunMasked");
				CsDraw("adaptation-sun-mask", Raster(std::string(kSunMaskKey), SunMaskDesc), masked, kSize, kSize,
					{ AP::Bind::Srv(Tex("Downsampled256")), AP::Bind::Handle(impl.linearSampler.Index()), AP::Bind::Latch(region) });
				// Without Downsample, Draw samples the masked image directly, as ENBAdaptation::Execute.
				const bool downsampled16 = Technique(Fx::Adaptation, "Downsample", "AdaptationCurrent", { { "TextureCurrent", masked } });
				if (Technique(Fx::Adaptation, "Draw", "Adaptation",
						{ { "TextureCurrent", downsampled16 ? Tex("AdaptationCurrent") : masked }, { "TexturePrevious", Tex("AdaptationHistory") } })) {
					CopyTexture("adaptation-history", Tex("Adaptation"), Tex("AdaptationHistory"));
					adaptation = Tex("Adaptation");
				}
			}

			// 7. enbeffect.fx into the SDR pair.
			std::string_view sdr = "SDRTemp";
			{
				const auto chain = Sequence(Fx::Effect, ChainOf(Fx::Effect), original, "SDRTemp", "SDRTemp2",
					{ { "TextureOriginal", original }, { "TextureBloom", bloom }, { "TextureLens", lens }, { "TextureAdaptation", adaptation } });
				if (chain.executed && !chain.inOutput)
					sdr = "SDRTemp2";
				else if (!chain.executed)
					// Side-target-only sequences leave the SDR texture unwritten, as ENBEffect::Execute.
					Copy("copy-original", original, Tex("SDRTemp"), rhi::Format::R10G10B10A2_UNorm, width, height, 0.0f);
			}

			// 8. The post pass, with Scratch as its temp.
			if (run(Fx::PostPass)) {
				const std::string_view other = sdr == "SDRTemp" ? "SDRTemp2" : "SDRTemp";
				const Res postPassInput = Tex(sdr);
				const auto chain = Sequence(Fx::PostPass, ChainOf(Fx::PostPass), postPassInput, other, "Scratch",
					{ { "TextureOriginal", postPassInput } });
				if (chain.executed && chain.inOutput)
					sdr = other;
				else if (chain.executed && chain.inTemp)
					sdr = "Scratch";
			}

			// As EffectManager::PublishAdaptedLuminance: ENB's adaptation, or a neutral 1.0 when its Draw does not run, into CS's adapted pair,
			// which stands in for the engine's last luminance level. The HDR effect does not run while Effects11 owns the tonemap,
			// so the engine's next adaptation and every reader of the pair (DCLF's character light) see ENB's value. Both parities
			// get it, so the history reads it whichever one it names.
			if (inputs.adapted[0] && inputs.adapted[1]) {
				const bool adapted = !(adaptation == Black());
				const auto define = adapted ? "BROADCAST_FIRST_TEXEL" : "NEUTRAL_LUMINANCE";
				auto program = Raster(fmt::format("cs|publish-adaptation|{}|{}", define, static_cast<int>(inputs.adaptedFormat)), [&] {
					auto desc = CopyDesc(inputs.adaptedFormat);
					desc.defines = AP::Defines({ { define, "" } });
					return desc;
				});
				const std::uint32_t region = Region(sizeof(DitherConstants));
				frame->writes.push_back({ .kind = RegionWrite::Kind::Dither, .offset = region });
				state = {};
				for (std::uint32_t parity = 0; parity < 2; ++parity) {
					const auto step = fmt::format("publish-adaptation.p{}", parity);
					// A zero viewport is the whole target of the version each preparation binds.
					AddStep(AP::Draw{ .name = step,
								.program = program,
								.bindings = { AP::Bind::Srv(adapted ? adaptation : Black()), AP::Bind::Latch(region) },
								.target = AP::TextureOf(*inputs.adapted[parity]) },
						step);
				}
				frame->adapted = inputs.adapted;
			}

			// 9. Dithered copy into the tonemap's output.
			Copy("copy-to-output", Tex(sdr), inputs.output, inputs.outputFormat, inputs.outputWidth, inputs.outputHeight, 1.0f / 255.0f);

			if (!error.empty())
				return nullptr;
			// A listing needs only the programs.
			if (listing)
				return frame;
			frame->latch = RenderGraph::MakeLatch("cs.effects11.latch", (std::max)(frame->latchBytes, kRegionAlignment));
			return frame;
		}

	private:
		Impl& impl;
		const ChainInputs& inputs;
		std::shared_ptr<Frame> frame;
		const FxPrograms* programs = nullptr;            // building
		std::vector<PlannedProgram>* listing = nullptr;  // listing
		std::set<std::string, std::less<>> listed;
		PassState state;  // what FX11's context holds for the next .fx pass
		Res aperture;     // null means black, when DoF wrote none
	};

	/** @brief The client's key: a change registers a new plan. */
	std::string ShapeKey(const ChainInputs& a_inputs, RF::Vars::Extent2D a_display)
	{
		// The engine's slots are stable, so a target is named by its id. kMAIN and its depth are fixed, so only whether kMAIN is drawn to counts.
		std::string key = fmt::format("{}x{} {} {}{} {}", a_display.width, a_display.height, a_inputs.input.Id(), a_inputs.inputCopies ? 'c' : 'd',
			a_inputs.main ? 'm' : '-', a_inputs.mainCopies ? 'c' : 'd');
		key += fmt::format(" {} {}", a_inputs.output.Id(), static_cast<std::uint32_t>(a_inputs.outputFormat));
		key += a_inputs.adapted[0] ? fmt::format(" a{}", static_cast<std::uint32_t>(a_inputs.adaptedFormat)) : std::string(" -");
		for (std::size_t i = 0; i < kEffects; ++i) {
			if (!a_inputs.runs[i]) {
				key += " -";
				continue;
			}
			auto& fx11 = *effects[i].fx11;
			const auto chain = ChainOf(static_cast<Fx>(i));
			// A reloaded effect is a new plan even with the same techniques, since the plan reads its variables.
			key += fmt::format(" {:x} ", reinterpret_cast<std::uintptr_t>(effects[i].compiled.get())) + chain + ":";
			if (const auto it = fx11.techniques.find(chain); it != fx11.techniques.end())
				for (auto& info : it->second)
					key += fx11.IsTechniqueEnabled(info) ? '1' : '0';
		}
		return key;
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
	* @brief What a revision's chain plans from, and its display size in a_display. Nullopt while no preset runs. An input the
	* graph cannot take, or an effect it cannot parse or lower, is fatal: FX11 never takes over. Render thread, no compile.
	*/
	std::optional<ChainInputs> ChainInputsFor(const RF::Inputs& a_in, RF::Vars::Extent2D& a_display)
	{
		// Same conditions as Effects11::RenderTonemap and ExecuteEffects. The tonemap owner is the client's declared.
		auto& manager = EffectManager::GetSingleton();
		const auto* seen = observed.Get(a_in);
		if (!seen || !seen->ready || !manager.IsInitialized() || !manager.IsPresetLoaded())
			return std::nullopt;
		if (!seen->input || !seen->output)
			Fatal("the tonemap's input or output has no slot");
		// kMAIN and its depth: slots stable for the session, formats fixed.
		namespace Targets = RenderGraph::Engine::Targets;
		const auto mainIndex = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN);
		// The tonemap is after the upscale, so in native mode kMAIN and its depth are the display pair's.
		const auto depthRef = FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
		auto depth = Targets::DisplayTwinOf(depthRef);
		if (!depth)
			depth = FrameAnchors::EngineTexture(depthRef);
		if (!depth)
			Fatal("kMAIN's depth has no slot");
		if (seen->outputFormat == rhi::Format::Unknown)
			Fatal("the tonemap output's format is not known");

		// A file the graph cannot run is skipped (Skip): the rest of the chain has a fallback for each one but enbeffect.fx.
		std::unordered_map<std::string, std::string> failedBuilds;
		{
			const std::lock_guard lock(store->mutex);
			failedBuilds = store->failedEffects;
		}
		ChainInputs inputs{};
		for (std::size_t i = 0; i < kEffects; ++i) {
			const auto fx = static_cast<Fx>(i);
			inputs.runs[i] = Runs(fx);
			if (!inputs.runs[i])
				continue;
			auto& effect = EffectOf(fx);
			if (!effect.built)
				BuildEffect(fx);
			if (effect.ok)
				if (const auto failed = failedBuilds.find(effect.Name()); failed != failedBuilds.end())
					Skip(fx, failed->second);
			if (!effect.ok)
				Skip(fx, effect.reason);
			if (Skipped(fx))
				inputs.runs[i] = false;
		}
		if (!inputs.runs[static_cast<std::size_t>(Fx::Effect)])
			return std::nullopt;

		// The textures follow the display size, as TextureManager's follow the screen. So do the tonemap's targets and kMAIN.
		const auto display = DisplayOf(a_in);
		a_display = display;
		inputs.input = seen->input;
		inputs.depth = depth;
		inputs.output = seen->output;
		// kMAIN also gets FX11's corrected image when it can be drawn to.
		auto mainTarget = Targets::DisplayTwinOf(FrameAnchors::Colour(mainIndex));
		if (!mainTarget)
			mainTarget = FrameAnchors::EngineTexture(FrameAnchors::Colour(mainIndex));
		const auto mainFormat = rhi::helpers::ToRHI(Targets::ViewFormat(Targets::Colour(mainIndex, Targets::View::Rtv)));
		if (mainTarget && mainFormat != rhi::Format::Unknown) {
			inputs.main = mainTarget;
			inputs.mainFormat = mainFormat;
			inputs.mainWidth = display.width;
			inputs.mainHeight = display.height;
		}
		inputs.outputFormat = seen->outputFormat;
		inputs.outputWidth = display.width;
		inputs.outputHeight = display.height;
		inputs.originalFormat = rhi::helpers::ToRHI(MainFormat());
		// Where CopyResource would apply: same format and size as Original, mip 0 of one slice.
		inputs.inputCopies = seen->inputFormat == inputs.originalFormat;
		// Original has kMAIN's view format, so it copies into kMAIN when the texture has that format and one sample.
		const auto mainDesc = Targets::Desc(Targets::Colour(mainIndex));
		inputs.mainCopies = inputs.main && mainDesc.Format == MainFormat() && mainDesc.SampleDesc.Count == 1;
		// Fixed for the session once ImageSpace is set up, which is before the first tonemap.
		const auto pair = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets();
		inputs.adapted = pair.twins;
		inputs.adaptedFormat = pair.format;
		return inputs;
	}

	/** @brief Invalidate's count as a_in carries it. */
	std::uint64_t ReloadsOf(const RF::Inputs& a_in) const
	{
		const auto* count = reloads.Get(a_in);
		return count ? *count : 0;
	}

	/**
	* @brief The declared program's key: every program the chain of a_in's values asks for. A listing run of the planner on the
	* render thread, CPU only. An equal shape text gives the last plan without planning again.
	*/
	FxPlanKey PlanFor(const RF::Inputs& a_in)
	{
		// Nothing may escape a revision's start. A pass of one .fx file that cannot be lowered skips that file (Skip), and the chain
		// is planned again without it; any other error is fatal.
		try {
			FxPlanKey plan{ .generation = ReloadsOf(a_in) };
			RF::Vars::Extent2D display{};
			std::string text;
			std::vector<PlannedProgram> listed;
			for (std::size_t attempt = 0;; ++attempt) {
				const auto inputs = ChainInputsFor(a_in, display);
				if (!inputs)
					return plan;
				text = ShapeKey(*inputs, display);
				if (lastPlan && lastPlan->first == text && lastPlan->second.generation == plan.generation)
					return lastPlan->second;
				listed.clear();
				Planner planner(*this, *inputs, display, nullptr, &listed);
				planner.Build();
				if (planner.error.empty())
					break;
				if (planner.failedEffect < 0 || attempt >= kEffects)
					Fatal(fmt::format("the chain could not be planned: {}", planner.error));
				Skip(static_cast<Fx>(planner.failedEffect), planner.error);
			}
			for (const auto& program : listed)
				plan.keys.push_back(program.key);
			std::ranges::sort(plan.keys);
			plan.programs = std::make_shared<const std::vector<PlannedProgram>>(std::move(listed));
			lastPlan.emplace(std::move(text), plan);
			return plan;
		} catch (const std::exception& e) {
			Fatal(fmt::format("planning threw: {}", e.what()));
		}
	}

	/**
	* @brief The declared program's build, on the programs lane. A preset pass that does not build is left out and its file noted
	* in a_store.failedEffects, so the chain runs without that file. Null, logged, when one of CS's own programs does not build:
	* that is fatal.
	*/
	static std::shared_ptr<const FxPrograms> BuildPlan(ProgramStore& a_store, rhi::Device a_device, const FxPlanKey& a_plan)
	{
		auto built = std::make_shared<FxPrograms>();
		if (!a_plan.programs)
			return built;
		std::uint32_t compiled = 0;
		for (const auto& planned : *a_plan.programs) {
			const auto stored = fmt::format("{}|{}", a_plan.generation, planned.key);
			if (const auto* raster = std::get_if<RasterProgram::Desc>(&planned.desc)) {
				std::shared_ptr<const RasterProgram> program;
				{
					const std::lock_guard lock(a_store.mutex);
					if (const auto found = a_store.raster.find(stored); found != a_store.raster.end())
						program = found->second;
				}
				if (!program) {
					program = RasterProgram::Load(a_device, *raster);
					if (!program) {
						// A preset pass: its file stops running on the render graph and the chain plans again without it. CS's own: fatal.
						if (const auto effect = EffectOfKey(planned.key); !effect.empty()) {
							logger::error("[ORG] Effects11: {} did not build on the programs lane (the [ORG] error above gives DXC's messages or the pipeline's failure)", raster->pixelSource);
							const std::lock_guard lock(a_store.mutex);
							a_store.failedEffects.try_emplace(std::string(effect), fmt::format("{} did not build (DXC's messages or the pipeline's failure are in the log)", raster->pixelSource));
							continue;
						}
						logger::critical("[ORG] Effects11: {} ({}) did not build on the programs lane (the [ORG] error above gives DXC's messages or the pipeline's failure)", raster->pixelSource,
							planned.key);
						return nullptr;
					}
					++compiled;
					const std::lock_guard lock(a_store.mutex);
					a_store.raster.emplace(stored, program);
				}
				built->raster.emplace(planned.key, std::move(program));
			} else {
				const auto& compute = std::get<ComputeProgram::Desc>(planned.desc);
				std::shared_ptr<const ComputeProgram> program;
				{
					const std::lock_guard lock(a_store.mutex);
					if (const auto found = a_store.compute.find(stored); found != a_store.compute.end())
						program = found->second;
				}
				if (!program) {
					program = ComputeProgram::Load(a_device, compute);
					if (!program) {
						logger::critical("[ORG] Effects11: {} ({}) did not build on the programs lane", compute.source, planned.key);
						return nullptr;
					}
					++compiled;
					const std::lock_guard lock(a_store.mutex);
					a_store.compute.emplace(stored, program);
				}
				built->compute.emplace(planned.key, std::move(program));
			}
		}
		logger::info("[ORG] Effects11: the FX chain's {} programs are built on the programs lane ({} new)", a_plan.programs->size(), compiled);
		return built;
	}

	/**
	* @brief The client's key for a revision's values: the shape text, what the build plans from and the plan's programs. Reads
	* values and programs only. The revision started once the programs of its values were built, so they are there.
	*/
	std::optional<Shape> KeyFor(const RF::Inputs& a_in)
	{
		// Nothing may escape a revision's start, and an error is fatal.
		try {
			Shape shape;
			const auto inputs = ChainInputsFor(a_in, shape.display);
			if (!inputs)
				return std::nullopt;
			shape.inputs = *inputs;
			shape.text = ShapeKey(*inputs, shape.display);
			shape.generation = ReloadsOf(a_in);
			shape.programs = programs.For(a_in);
			return shape;
		} catch (const std::exception& e) {
			Fatal(fmt::format("the client's key threw: {}", e.what()));
		}
	}

	/** @brief The make function: builds the chain for a_shape. Null is fatal (Frame/Declare.h), so the reason is logged first. */
	std::shared_ptr<Frame> Make(const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		std::string failure;
		try {
			if (!a_shape.programs)
				failure = "its programs are not built";
			else {
				const auto started = std::chrono::steady_clock::now();
				Planner planner(*this, a_shape.inputs, a_shape.display, a_shape.programs.get(), nullptr);
				const auto frame = planner.Build();
				if (!frame)
					failure = planner.error;
				else if (MakeClient(frame, a_client, failure)) {
					std::string effectsList;
					for (std::size_t i = 0; i < kEffects; ++i)
						if (frame->runs[i])
							effectsList += fmt::format("{}{}", effectsList.empty() ? "" : ", ", effects[i].Name());
					const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
					logger::info("[ORG] Effects11: FX chain built for the next revision: {} passes ({} from .fx: {}), {} programs, {} latch bytes, {}x{}, in {:.0f} ms{}",
						frame->steps.size(), frame->fxPasses, effectsList, a_shape.programs->raster.size() + a_shape.programs->compute.size(),
						frame->latchBytes, frame->width, frame->height, ms,
						!frame->adapted[0]                                      ? "" :
						frame->runs[static_cast<std::size_t>(Fx::Adaptation)] ? "; its adaptation goes into ImageSpace's adapted pair" :
						                                                          "; ImageSpace's adapted pair gets a neutral 1.0");
					return frame;
				}
			}
		} catch (const std::exception& e) {
			failure = e.what();
		}
		logger::critical("[ORG] Effects11: the FX chain could not be built: {}", failure);
		return nullptr;
	}

	/** @brief What this tonemap's targets and the loaded effects are. */
	static FxSeen Observe(const RenderGraph::Engine::TonemapTargets& a_targets)
	{
		FxSeen now;
		auto& manager = EffectManager::GetSingleton();
		now.ready = manager.IsInitialized() && manager.IsPresetLoaded();
		for (std::size_t i = 0; i < kEffects; ++i) {
			auto* fx11 = Fx11Of(static_cast<Fx>(i));
			now.compiled[i] = fx11 && fx11->IsCompiled() ? static_cast<const void*>(fx11->values.get()) : nullptr;
		}
		now.input = a_targets.input;
		now.output = a_targets.output;
		now.inputFormat = a_targets.inputFormat;
		now.outputFormat = a_targets.outputFormat;
		return now;
	}

	/** @brief At the first tonemap the graph can take. A part that cannot be made is fatal. */
	void Declare()
	{
		linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		if (!linearSampler)
			Fatal("its linear sampler could not be made");
		// Both keys read Effects11's settings, its effects' techniques and the observed targets. Effects11's writers raise
		// fxShapeWrites, PrepareFrame and Invalidate write the observed values, and a new display size is in the values.
		const auto dependencies = RF::DependsOn(RF::Vars::DisplaySize(), globals::features::effects11.fxShapeWrites, observed.Var(), reloads.Var());
		// The first plan is empty (nothing is observed yet), so the declaration builds nothing. Later plans build on the lane.
		programs = RF::DeclareProgram(
			"Effects11::FxChain", dependencies, [this](const RF::Inputs& a_in) { return PlanFor(a_in); },
			[store = store, device = org::host::Device(*RenderGraphRuntime::Get().Host())](const FxPlanKey& a_plan) { return BuildPlan(*store, device, a_plan); });
		client = RF::DeclareClient<Shape, Frame>(
			kClientId, dependencies, [this](const RF::Inputs& a_in) { return KeyFor(a_in); },
			[this](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<Frame> { return Make(a_shape, a_client); });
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
	// The current registration keeps its compiled effects, and its commit writes their last values until a new plan is adopted.
	for (auto& effect : impl->effects)
		effect = FxEffect{};
	// A reload lists and builds every program again. Registrations and kept plans hold their own programs.
	{
		const std::lock_guard lock(impl->store->mutex);
		impl->store->raster.clear();
		impl->store->compute.clear();
		impl->store->failedEffects.clear();
	}
	// The reloaded files get another try.
	{
		const std::lock_guard lock(impl->skipLock);
		impl->skipped = {};
		impl->skippedNames = {};
	}
	impl->lastPlan.reset();
	impl->reloads.Observe(++impl->generation);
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
	// Not frame variables: a change of the targets or a reloaded effect plans again at the next revision.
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
	const std::lock_guard lock(impl->skipLock);
	for (std::size_t i = 0; i < kEffects; ++i)
		if (!impl->skipped[i].empty())
			skips.emplace_back(impl->skippedNames[i], impl->skipped[i]);
	return skips;
}

