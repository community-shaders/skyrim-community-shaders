
#include "FxRuntime.h"
#include "Snapshot/EngineReads.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/FileTexture.h"

#include <cstring>

#include <DirectXTex.h>
#include <ORGModuleServices/Fx/FxLower.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Pipeline/StateConversion.h"
#include "EnginePorts/Targets/DisplayFill.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/TonemapAnchor.h"
#include "Features/Effects11.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/Effects11/SettingManager.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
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
#include <Render/LatchBlock.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace FxServices = org::services::fx;

namespace
{
	constexpr const char* kClientId = "cs.effects11";
	constexpr std::int32_t kFirstOrder = 100;
	constexpr std::uint32_t kRegionAlignment = 16;

	static_assert(FxServices::kMaxPushWords == ShaderBindings::kMaxPushWords, "FxServices::kMaxPushWords must match ShaderBindings::kMaxPushWords");

	using Res = FrameAnchors::Texture;
	using Lifetime = GraphResources::Lifetime;
	namespace AP = RenderGraph::AnchorPasses;
	namespace RF = RenderGraph::Frame;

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

	/** @brief A texture the chain draws into or keeps. Size 0 means the screen's. */
	struct TextureSpec
	{
		std::string_view name;
		std::uint32_t size;
		DXGI_FORMAT format;
		Lifetime lifetime;
		bool uav = false;
		float birth = 0.0f;   // what a kept row holds before its first write
		bool blends = false;  // holds last frame's result for this frame's: a reload starts it again, and it always exists
	};

	// Each exists only while the plan uses it. History: a later effect reads it even when its chain did not run, since presets then read
	// last frame's. The others are written before every read and may alias.
	constexpr TextureSpec kTextures[] = {
		// The scene, colour corrected in place. Engine targets need not have a UAV, so it is our own, in kMAIN's format (UNKNOWN here, see FormatOf).
		{ "Original", 0, DXGI_FORMAT_UNKNOWN, Lifetime::Transient, true },
		{ "SDRTemp", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "SDRTemp2", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "Scratch", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "HDRTemp", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "HDRTemp2", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "Lens", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "Bloom", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		{ "BloomTemp", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::History },
		// Every pass reads one level alone, so the levels are three textures.
		{ "Downsampled", 1024, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "Downsampled512", 512, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "Downsampled256", 256, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "SunMasked", ENBAdaptation::kSunMaskSize, DXGI_FORMAT_R11G11B10_FLOAT, Lifetime::Transient },
		{ "AdaptationCurrent", 16, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "Adaptation", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::Transient },
		// Born 1, since presets multiply or divide by the previous adaptation.
		{ "AdaptationHistory", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History, false, 1.0f, true },
		// All kept, since a technique the effect lacks leaves its texture as it was.
		{ "DofAperture", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofApertureHistory", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History, false, 0.0f, true },
		{ "DofReadFocus", 16, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofFocus", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History },
		{ "DofFocusHistory", 1, DXGI_FORMAT_R32_FLOAT, Lifetime::History, false, 0.0f, true },
		// A pass's input when its RenderTarget annotation names that input, one per chain texture shape.
		{ "PassInput", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::Transient },
		{ "PassInputSDR", 0, DXGI_FORMAT_R10G10B10A2_UNORM, Lifetime::Transient },
		{ "PassInput1024", 1024, DXGI_FORMAT_R16G16B16A16_FLOAT, Lifetime::Transient },
		// What a name with no texture reads.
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
		const auto it = std::ranges::find(kTextures, a_name, &TextureSpec::name);
		return it != std::end(kTextures) ? it : nullptr;
	}

	/** @brief kMAIN's RTV format, fixed for the session. */
	DXGI_FORMAT MainFormat()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		const auto format = Targets::ViewFormat(Targets::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN), Targets::View::Rtv));
		return format != DXGI_FORMAT_UNKNOWN ? format : DXGI_FORMAT_R16G16B16A16_FLOAT;
	}

	DXGI_FORMAT FormatOf(const TextureSpec& a_spec)
	{
		return a_spec.format != DXGI_FORMAT_UNKNOWN ? a_spec.format : MainFormat();
	}

	/** @brief A preset's name of a texture, and its row's in kTextures. */
	using NamedRow = std::pair<std::string_view, std::string_view>;

	bool IsRenderTargetName(std::string_view a_name)
	{
		return a_name.starts_with("RenderTarget") && FindSpec(a_name);
	}

	/** @brief The texture a RenderTarget annotation names. Empty when there is none by that name: the technique then draws to the chain's output. */
	std::string_view RenderTargetOf(std::string_view a_name, std::span<const NamedRow> a_own)
	{
		if (IsRenderTargetName(a_name))
			return a_name;
		// Which of a pair holds the result is fixed when the chain is planned, so a write lands where the plan names first.
		static constexpr NamedRow kCommon[] = {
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
		for (const auto table : { a_own, std::span<const NamedRow>(kCommon) })
			for (const auto& [name, row] : table)
				if (name == a_name)
					return row;
		return {};
	}

	/** @brief The display size of a revision's values. Before the first display size, the engine's screen. */
	RF::Vars::Extent2D DisplayOf(const RF::Inputs& a_in)
	{
		auto display = a_in.Get(RF::Vars::DisplaySize());
		if (!display.width || !display.height) {
			const auto* graphics = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState);
			display = { static_cast<std::uint32_t>(graphics->screenWidth), static_cast<std::uint32_t>(graphics->screenHeight) };
		}
		return display;
	}

	std::uint32_t RowOf(const TextureSpec& a_spec)
	{
		return static_cast<std::uint32_t>(&a_spec - kTextures);
	}

	constexpr std::uint32_t kTextureRows = static_cast<std::uint32_t>(std::size(kTextures));

	D3D11_TEXTURE2D_DESC DescOf(const TextureSpec& a_spec, RF::Vars::Extent2D a_display)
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

	/**
	* @brief Render thread. A row of kTextures, which follows the display size. It exists while a_exists says so. One that blends gets a
	* new version, which holds its birth value, when a_generation changes: another preset must not blend with this one's history.
	*/
	RF::DeclaredTexture2D DeclareRow(const TextureSpec& a_spec, RF::Existence a_exists, RF::Dependencies a_dependencies, RF::RenewFn a_generation)
	{
		GraphResources::Options options{ .lifetime = a_spec.lifetime };
		// An effect may read a kept row before anything wrote it.
		if (a_spec.lifetime != Lifetime::Transient)
			options.birth = a_spec.birth ? RF::Birth::Value({ a_spec.birth, a_spec.birth, a_spec.birth, a_spec.birth }) : RF::Birth::Zero();
		const auto name = fmt::format("Effects11::{}", a_spec.name);
		if (a_spec.blends)
			return RF::DeclareTexture2D(name, std::move(a_dependencies), [&a_spec](const RF::Inputs& a_in) { return DescOf(a_spec, DisplayOf(a_in)); }, options, std::move(a_generation));
		return RF::DeclareTexture2D(name,
			RF::SizedDesc2D{ RF::DependsOn(RF::Vars::DisplaySize()), [&a_spec](const RF::Inputs& a_in) { return DescOf(a_spec, DisplayOf(a_in)); } }, options,
			std::move(a_exists));
	}

	/**
	* @brief A pass sets only the states it names, so one that names none keeps the last one set (as D3D11's effects framework).
	* Depth-stencil state does nothing, since Effects11 binds no depth view.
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

	/** @brief One .fx file as it loaded. Never written after it is made, so the programs lane reads it too. Its values are the render thread's. */
	struct FxEffect
	{
		/** @brief One technique of a chain, and the RenderTarget annotation it draws into (empty for the chain's own). */
		struct Link
		{
			std::uint32_t technique = 0;  // in desc
			std::string target;
		};

		EffectBase* owner = nullptr;  // EffectManager's, whose values the commit updates
		std::string name;
		std::shared_ptr<const FxServices::EffectDesc> desc;
		FxServices::LoweredEffect lowered;
		std::unordered_map<std::string, std::vector<Link>> chains;  // by the technique the UI selects
		std::vector<std::string> indexVariables;                    // the uniforms its passes index shader and state arrays with
		std::shared_ptr<FxServices::Values> values;                 // as loaded; a reload makes new ones
		std::int32_t screenSize = -1;
		std::uint32_t screenSizeBytes = 0;
		std::vector<org::OwnedDescriptorBinding> samplers;                   // per resource slot, empty for textures
		std::vector<std::shared_ptr<const GraphResources::Resource>> files;  // per resource slot, its ResourceName texture or null
	};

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
	constexpr const char* kColorCorrectionKey = "cs|color-correction";
	constexpr const char* kDownsampleKey = "cs|downsample";
	constexpr const char* kSunMaskKey = "cs|sun-mask";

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

	struct RegionWrite
	{
		enum class Kind : std::uint8_t
		{
			FxValues,  // with the pass's ScreenSize
			ColorCorrection,
			SunMask,
			Dither,
		};
		Kind kind = Kind::FxValues;
		Fx effect = Fx::Effect;
		std::uint32_t offset = 0;
		std::uint32_t size = 0;  // FxValues: as TextureSpec::size
		float amplitude = 0.0f;
	};

	// The parser's state enums are D3D11's, counted from 0.
	static_assert(static_cast<int>(FxServices::AddressMode::MirrorOnce) + 1 == D3D11_TEXTURE_ADDRESS_MIRROR_ONCE &&
				  static_cast<int>(FxServices::CompareFunc::Always) + 1 == D3D11_COMPARISON_ALWAYS &&
				  static_cast<int>(FxServices::FilterReduction::Maximum) == D3D11_FILTER_REDUCTION_TYPE_MAXIMUM &&
				  static_cast<int>(FxServices::BlendFactor::InvSrc1Alpha) + 1 == D3D11_BLEND_INV_SRC1_ALPHA &&
				  static_cast<int>(FxServices::BlendOp::Max) + 1 == D3D11_BLEND_OP_MAX);

	D3D11_SAMPLER_DESC D3D11SamplerOf(const FxServices::SamplerDesc& a_sampler)
	{
		const auto type = [](FxServices::FilterMode a_mode) { return static_cast<D3D11_FILTER_TYPE>(a_mode); };
		const auto address = [](FxServices::AddressMode a_mode) { return static_cast<D3D11_TEXTURE_ADDRESS_MODE>(static_cast<int>(a_mode) + 1); };
		const auto reduction = static_cast<D3D11_FILTER_REDUCTION_TYPE>(a_sampler.reduction);
		D3D11_SAMPLER_DESC desc{};
		desc.Filter = a_sampler.anisotropic ? D3D11_ENCODE_ANISOTROPIC_FILTER(reduction) :
		                                      D3D11_ENCODE_BASIC_FILTER(type(a_sampler.minFilter), type(a_sampler.magFilter), type(a_sampler.mipFilter), reduction);
		desc.AddressU = address(a_sampler.addressU);
		desc.AddressV = address(a_sampler.addressV);
		desc.AddressW = address(a_sampler.addressW);
		desc.MipLODBias = a_sampler.mipLodBias;
		desc.MaxAnisotropy = a_sampler.maxAnisotropy;
		desc.ComparisonFunc = static_cast<D3D11_COMPARISON_FUNC>(static_cast<int>(a_sampler.compare) + 1);
		std::copy(a_sampler.borderColor.begin(), a_sampler.borderColor.end(), desc.BorderColor);
		desc.MinLOD = a_sampler.minLod;
		desc.MaxLOD = a_sampler.maxLod;
		return desc;
	}

	rhi::SamplerDesc SamplerOf(const FxServices::SamplerDesc& a_sampler)
	{
		auto desc = RenderGraph::Engine::Pipeline::SamplerFromD3D11(D3D11SamplerOf(a_sampler));
		// D3D11's default minimum is -FLT_MAX, but there is nothing below mip 0.
		desc.minLod = (std::max)(desc.minLod, 0.0f);
		desc.maxLod = (std::max)(desc.maxLod, desc.minLod);
		return desc;
	}

	/** @brief The nearest description every backend can make: no min/max reduction, and a border from the three built-in colours. */
	rhi::SamplerDesc PortableSampler(rhi::SamplerDesc a_desc)
	{
		if (a_desc.reduction == rhi::ReductionMode::Min || a_desc.reduction == rhi::ReductionMode::Max)
			a_desc.reduction = rhi::ReductionMode::Standard;
		if (a_desc.borderPreset != rhi::BorderPreset::Custom)
			return a_desc;
		struct Preset
		{
			rhi::BorderPreset preset;
			float color[4];
		};
		constexpr Preset presets[] = {
			{ rhi::BorderPreset::TransparentBlack, { 0.0f, 0.0f, 0.0f, 0.0f } },
			{ rhi::BorderPreset::OpaqueBlack, { 0.0f, 0.0f, 0.0f, 1.0f } },
			{ rhi::BorderPreset::OpaqueWhite, { 1.0f, 1.0f, 1.0f, 1.0f } },
		};
		const auto distance = [&](const Preset& a_preset) {
			float sum = 0.0f;
			for (int i = 0; i < 4; ++i)
				sum += (a_desc.borderColor[i] - a_preset.color[i]) * (a_desc.borderColor[i] - a_preset.color[i]);
			return sum;
		};
		const auto* nearest = std::ranges::min_element(presets, {}, distance);
		a_desc.borderPreset = nearest->preset;
		std::copy(std::begin(nearest->color), std::end(nearest->color), a_desc.borderColor);
		return a_desc;
	}

	/** @brief Render thread. An effect file's sampler, or the nearest one the backend can make. */
	org::OwnedDescriptorBinding EffectSampler(const rhi::SamplerDesc& a_desc, const std::string& a_effect, const std::string& a_name)
	{
		std::string why;
		auto binding = ShaderBindings::TryCreateSampler(a_desc, why);
		if (binding)
			return binding;
		binding = ShaderBindings::TryCreateSampler(PortableSampler(a_desc), why);
		if (binding)
			logger::warn("[ORG] Effects11: {}: sampler '{}' has a min/max filter or border colour that this graphics API can't make, the nearest one is used",
				a_effect, a_name);
		else
			logger::error("[ORG] Effects11: {}: sampler '{}': {}", a_effect, a_name, why);
		return binding;
	}

	rhi::BlendAttachment BlendOf(const FxServices::BlendTarget& a_target)
	{
		const auto factor = [](FxServices::BlendFactor a_factor) { return static_cast<D3D11_BLEND>(static_cast<int>(a_factor) + 1); };
		const auto op = [](FxServices::BlendOp a_op) { return static_cast<D3D11_BLEND_OP>(static_cast<int>(a_op) + 1); };
		D3D11_BLEND_DESC desc{};
		desc.RenderTarget[0] = { a_target.enable, factor(a_target.src), factor(a_target.dest), op(a_target.op), factor(a_target.srcAlpha),
			factor(a_target.destAlpha), op(a_target.opAlpha), a_target.writeMask };
		rhi::BlendState state;
		std::string error;  // stays empty, since the parser only gives D3D11's values
		RenderGraph::Engine::Pipeline::BlendFromD3D11(desc, state, error);
		return state.attachments[0];
	}

	/** @brief NULL means D3D11's default state. */
	bool IsNullState(std::string_view a_name)
	{
		return a_name == "NULL" || a_name == "0" || a_name == "nullptr";
	}

	/** @brief Applies a pass's named states on top of a_state. False when a state is missing or the pass sets FX9-style render states. */
	bool ApplyPassStates(const FxServices::EffectDesc& a_desc, const FxServices::Pass& a_pass, PassState& a_state, std::string& a_reason)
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
				if (!state || state->kind != FxServices::StateKind::Blend || state->arraySize) {
					a_reason = fmt::format("pass '{}' sets blend state '{}', which is not a blend state block", a_pass.name, a_pass.blendState);
					return false;
				}
				// With independent blending off D3D11 uses target 0's state anyway.
				a_state.blend = BlendOf(state->blend.targets[0]);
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
				if (!state || state->kind != FxServices::StateKind::Rasterizer || state->arraySize) {
					a_reason = fmt::format("pass '{}' sets rasterizer state '{}', which is not a rasterizer state block", a_pass.name, a_pass.rasterizerState);
					return false;
				}
				const auto& r = state->rasterizer;
				a_state.raster.fill = r.fill == FxServices::FillMode::Wireframe ? rhi::FillMode::Wireframe : rhi::FillMode::Solid;
				a_state.raster.cull = static_cast<rhi::CullMode>(r.cull);
				a_state.raster.frontCCW = r.frontCounterClockwise;
				a_state.raster.depthClip = r.depthClip;
				// Depth bias needs a depth target. Effects11 sets no scissor, and the render area covers the target.
			}
		}
		return true;
	}

	/** @brief Every .fx file but enbeffect.fx can be left out of the chain. */
	void LogSkipped(Fx a_fx, std::string_view a_file, std::string_view a_reason)
	{
		logger::warn("[ORG] Effects11: {} does not run ({}); {}", a_file, a_reason,
			a_fx == Fx::Effect ? "without it the preset is off" : "the preset runs without it");
	}

	/** @brief $Globals when a_cbuffer is empty. Null when the pass has none. */
	const FxServices::ValueRegion* RegionOf(const FxServices::LoweredEffect& a_lowered, std::string_view a_cbuffer)
	{
		for (const auto& region : a_lowered.regions)
			if (region.cbuffer == a_cbuffer)
				return &region;
		return nullptr;
	}

	std::string FirstError(const std::vector<FxServices::Diagnostic>& a_diagnostics)
	{
		for (const auto& d : a_diagnostics)
			if (d.severity == FxServices::Severity::Error)
				return fmt::format("line {}: {}", d.line, d.message);
		return "unknown error";
	}

	EffectBase& EffectOf(Fx a_fx)
	{
		// AllEffects is in Fx's order.
		return *EffectManager::GetSingleton().AllEffects()[static_cast<std::size_t>(a_fx)];
	}

	bool Runs(Fx a_fx)
	{
		auto& manager = EffectManager::GetSingleton();
		const auto& ids = manager.ids;
		// In Fx's order. enbeffect.fx has no switch.
		const std::array<std::uint32_t, kEffects> switches{ ids.useDepthOfField, ids.useBloom, ids.useLens, ids.useAdaptation, 0xFFFFFFFF, ids.usePostPass };
		return manager.WillEffectRun(EffectOf(a_fx), switches[static_cast<std::size_t>(a_fx)]);
	}

	/** @brief The selected technique, or DoF's fallback when it has none. */
	std::string ChainOf(Fx a_fx)
	{
		return a_fx == Fx::DepthOfField ? EffectManager::GetSingleton().enbDepthOfField.GetChainTechnique() : EffectOf(a_fx).GetSelectedTechnique();
	}

	/** @brief One effect of the chain's shape. A null effect does not run. */
	struct EffectShape
	{
		std::shared_ptr<const FxEffect> effect;
		std::string chain;
		std::string enabled;              // per technique of that chain, '1' when its UIBindings let it run
		FxServices::IndexValues indices;  // FxEffect::indexVariables' values: which shaders and states the passes take

		bool operator==(const EffectShape&) const = default;
	};

	/**
	* @brief What the tonemap sees each frame that is no variable of its own. The settings, the UI variables, the overlays and the weather all decide
	* which techniques run, so it is read after them and no writer has to announce a change.
	*/
	struct FxObserved
	{
		bool ready = false;            // Effects11 is on with a preset loaded; the rest but the generation is empty without
		std::uint64_t generation = 0;  // Invalidate's count: a reload builds every program again
		Res input, output;
		rhi::Format inputFormat = rhi::Format::Unknown;
		rhi::Format outputFormat = rhi::Format::Unknown;
		std::array<EffectShape, kEffects> effects{};

		bool operator==(const FxObserved&) const = default;
	};

	/** @brief What a chain's passes bind besides an effect's own files and samplers. Each texture is a slot, so a resize changes none. */
	struct ChainImages
	{
		std::array<Res, kTextureRows> rows;  // kTextures
		Res input, output;                   // the tonemap's
		Res main;                            // kMAIN, at the display size
		Res depth;                           // the main depth, at the display size
		std::array<Res, 2> adapted;          // CS's adapted luminance pair
		std::uint32_t linearSampler = 0;

		bool operator==(const ChainImages&) const = default;
	};

	/** @brief All that the planner gets, so equal shapes are one plan. Default: no chain runs. */
	struct FxShape
	{
		std::uint64_t generation = 0;
		rhi::Format originalFormat = rhi::Format::Unknown;  // kMAIN's view format, Original's
		rhi::Format mainFormat = rhi::Format::Unknown;      // kMAIN's when it can be drawn to, else Unknown
		rhi::Format outputFormat = rhi::Format::Unknown;
		rhi::Format adaptedFormat = rhi::Format::Unknown;  // the adapted pair's, Unknown when CS does not own it
		bool inputCopies = false;                          // same format and size as Original, so a plain copy
		bool mainCopies = false;
		std::array<EffectShape, kEffects> effects{};
		ChainImages images;

		bool operator==(const FxShape&) const = default;
	};

	using ProgramDefines = std::vector<std::pair<std::wstring, std::wstring>>;

	/** @brief The defines CS's own programs share. They read State, so the render thread resolves them, never the lane. */
	struct CommonDefines
	{
		ProgramDefines vertex, pixel, compute;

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

	/** @brief The defines are refreshed as each program builds, so they are not compared. */
	struct FxPlanKey
	{
		FxShape shape;
		std::shared_ptr<const CommonDefines> common;

		bool operator==(const FxPlanKey& a_other) const { return shape == a_other.shape; }
	};

	/** @brief The null texture for a .fx slot declared as a_type. None for a type that reads the black 2D texture. */
	std::optional<org::runtime::NullViewKind> NullKindOf(std::string_view a_type)
	{
		using Kind = org::runtime::NullViewKind;
		constexpr std::array<std::pair<std::string_view, Kind>, 4> kKinds{ { { "Texture3D", Kind::Texture3D }, { "TextureCube", Kind::TextureCube },
			{ "TextureCubeArray", Kind::TextureCubeArray }, { "Texture2DArray", Kind::Texture2DArray } } };
		const auto it = std::ranges::find(kKinds, a_type, &std::pair<std::string_view, Kind>::first);
		return it != kKinds.end() ? std::optional(it->second) : std::nullopt;
	}

	/** @brief A file's texture as NullKindOf names a declared type. None for a flat 2D texture. */
	std::optional<org::runtime::NullViewKind> FileKindOf(const GraphResources::Resource& a_texture)
	{
		using Kind = org::runtime::NullViewKind;
		const auto* flat = dynamic_cast<const GraphResources::Texture2D*>(&a_texture);
		if (!flat)
			return Kind::Texture3D;
		const auto& desc = flat->Desc();
		if (desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)
			return desc.ArraySize > 6 ? Kind::TextureCubeArray : Kind::TextureCube;
		return desc.ArraySize > 1 ? std::optional(Kind::Texture2DArray) : std::nullopt;
	}

	/** @brief A pass of the chain. program is the Planner's number of a draw's or dispatch's program, which the pass gets once it is built. */
	struct PlanStep
	{
		std::variant<AP::Draw, AP::Dispatch, AP::Copy> pass;
		std::uint32_t program = 0;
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

	struct PlannedProgram
	{
		std::string key;
		std::variant<FxPassProgram, RasterProgram::Desc, ComputeProgram::Desc> what;
		// One of them, once it is built.
		std::shared_ptr<const RasterProgram> raster;
		std::shared_ptr<const ComputeProgram> compute;
	};

	struct SkippedFile
	{
		Fx effect = Fx::Effect;
		std::string file;
		std::string reason;
	};

	/** @brief A shape's chain: the client's key, and all that its passes and its commit need. Made whole on the programs lane. */
	struct FxPlan
	{
		std::uint64_t generation = 0;
		bool draws = false;  // false: no preset runs, or enbeffect.fx did not build
		std::vector<PlanStep> steps;
		std::vector<RegionWrite> writes;
		std::uint32_t latchBytes = 0;
		// The effects that run, null for the others. A reload resets the runtime's, but an older plan still reads what it was planned for.
		std::array<std::shared_ptr<const FxEffect>, kEffects> effects{};
		Res input, output;
		std::bitset<kTextureRows> rows;  // the rows of kTextures that a step reads or writes
		bool adapts = false;             // it writes ImageSpace's adapted pair
		// The helper techniques that draw. The next frame blends with what they wrote.
		bool drawsAperture = false, drawsFocus = false, drawsAdaptation = false;
		std::uint32_t fxPasses = 0;
		std::size_t programs = 0;
		std::vector<SkippedFile> skipped;
	};

	/**
	* @brief Every program built since the last reload, and why each pass that did not build failed. A plan of an older generation neither
	* reads nor writes it. Any thread.
	*/
	class ProgramStore
	{
	public:
		/** @brief One member is set, or none for a key without an entry. */
		struct Entry
		{
			std::shared_ptr<const RasterProgram> raster;
			std::shared_ptr<const ComputeProgram> compute;
			std::string failure;
		};

		void Reset(std::uint64_t a_generation)
		{
			const std::lock_guard lock(mutex);
			generation = a_generation;
			entries.clear();
		}

		Entry Find(std::uint64_t a_generation, const std::string& a_key)
		{
			const std::lock_guard lock(mutex);
			const auto found = entries.find(a_key);
			return a_generation == generation && found != entries.end() ? found->second : Entry{};
		}

		void Keep(std::uint64_t a_generation, const std::string& a_key, Entry a_entry)
		{
			const std::lock_guard lock(mutex);
			if (a_generation == generation)
				entries.insert_or_assign(a_key, std::move(a_entry));
		}

	private:
		std::mutex mutex;
		std::uint64_t generation = 0;
		std::unordered_map<std::string, Entry> entries;
	};

	/** @brief Plans one chain from a shape, without the effects a_runs leaves out. It names images and programs only, so it runs on the programs lane. */
	class Planner
	{
	public:
		Planner(const FxShape& a_shape, const std::array<bool, kEffects>& a_runs) :
			shape(a_shape), runs(a_runs)
		{
			plan.generation = shape.generation;
			plan.input = shape.images.input;
			plan.output = shape.images.output;
			for (std::size_t i = 0; i < kEffects; ++i)
				if (runs[i])
					plan.effects[i] = shape.effects[i].effect;
		}

		FxPlan plan;                           // its passes have no programs yet
		std::vector<PlannedProgram> programs;  // PlanStep::program counts these
		std::optional<SkippedFile> failure;    // the first file whose technique cannot be planned

		/** @brief False, with failure set, when a file cannot be planned. */
		bool Build()
		{
			auto run = [&](Fx a_fx) { return runs[static_cast<std::size_t>(a_fx)]; };

			const Res original = Tex("Original");
			CopyScreen("copy-input", shape.images.input, original, shape.originalFormat, shape.inputCopies);

			// 1. Colour correction in place.
			{
				const std::uint32_t region = Region(sizeof(ColorCorrectionConstants));
				plan.writes.push_back({ .kind = RegionWrite::Kind::ColorCorrection, .offset = region });
				// The commit opens it with the display's group counts.
				AddStep(AP::Dispatch{ .name = "color-correction", .bindings = { AP::Bind::Uav(Used(original)), AP::Bind::Latch(region) }, .gate = 0 },
					Request(kColorCorrectionKey, ColorCorrectionDesc));
			}
			// 2. Depth of field. Each technique reads what the ones before it wrote.
			if (run(Fx::DepthOfField)) {
				const Res apertureHistory = Tex("DofApertureHistory");
				const Res focusHistory = Tex("DofFocusHistory");
				// DoF runs before adaptation and reads its last completed output, when its Draw writes one.
				const Res adaptationHistory = run(Fx::Adaptation) && EffectFor(Fx::Adaptation).desc->FindTechnique("Draw") ? Tex("AdaptationHistory") : Black();
				Names names{ { "TexturePrevious", apertureHistory }, { "TextureAperture", Black() }, { "TextureCurrent", Black() },
					{ "TextureFocus", Black() }, { "TextureOriginal", original }, { "TextureAdaptation", adaptationHistory } };
				// Each helper can be missing. One that does not draw leaves its texture black.
				const bool hasAperture = plan.drawsAperture = Technique(Fx::DepthOfField, "Aperture", "DofAperture", names);
				if (hasAperture)
					names[1].second = Tex("DofAperture");
				if (Technique(Fx::DepthOfField, "ReadFocus", "DofReadFocus", names))
					names[2].second = Tex("DofReadFocus");
				names[0].second = focusHistory;
				const bool hasFocus = plan.drawsFocus = Technique(Fx::DepthOfField, "Focus", "DofFocus", names);
				if (hasFocus)
					names[3].second = Tex("DofFocus");
				// The later effects read the result as the scene.
				if (const auto result = Sequence(Fx::DepthOfField, original, "HDRTemp", "HDRTemp2", names); !result.empty())
					CopyScreen("dof-to-original", Tex(result), original, shape.originalFormat, shape.originalFormat == rhi::Format::R16G16B16A16_Float);
				// ENBDepthOfField's flags (MarkHistoryValid) blend fully until there is a history.
				if (hasAperture)
					CopyTexture("dof-aperture-history", Tex("DofAperture"), apertureHistory);
				if (hasFocus)
					CopyTexture("dof-focus-history", Tex("DofFocus"), focusHistory);
				aperture = hasAperture ? Tex("DofAperture") : Black();
			}

			// What reads kMAIN after the tonemap gets the corrected image. Before the output copy, which may be kMAIN.
			if (shape.mainFormat != rhi::Format::Unknown)
				CopyScreen("copy-to-main", original, shape.images.main, shape.mainFormat, shape.mainCopies);

			// 3. The 1024 downsample and its two mips.
			if (run(Fx::Bloom) || run(Fx::Lens) || run(Fx::Adaptation)) {
				const std::pair<std::string_view, std::uint32_t> levels[] = { { "Downsampled", 1024 }, { "Downsampled512", 512 }, { "Downsampled256", 256 } };
				Res source = original;
				for (const auto& [name, size] : levels) {
					const Res target = Tex(name);
					CsDraw(fmt::format("downsample-{}", size), Request(kDownsampleKey, DownsampleDesc), target, { Srv(source), LinearSampler() });
					source = target;
				}
			}

			const Res downsampled = Tex("Downsampled");
			Res bloom = Black();
			Res lens = Black();
			Res adaptation = Black();

			// 4. Bloom and 5. lens, from the 1024 downsample.
			// enbeffect.fx reads black unless the chain wrote this frame.
			const Names names{ { "TextureDownsampled", downsampled }, { "TextureOriginal", original } };
			if (run(Fx::Bloom))
				if (const auto result = Sequence(Fx::Bloom, downsampled, "Bloom", "BloomTemp", names); !result.empty())
					bloom = Tex(result);
			if (run(Fx::Lens))
				if (const auto result = Sequence(Fx::Lens, downsampled, "Lens", "HDRTemp", names); !result.empty())
					lens = Tex(result);

			// 6. Adaptation: sun-masked mip, down to 16x16, then blended with last frame's value.
			if (run(Fx::Adaptation)) {
				const std::uint32_t region = Region(sizeof(ENBAdaptation::SunMaskCB));
				plan.writes.push_back({ .kind = RegionWrite::Kind::SunMask, .offset = region });
				const Res masked = Tex("SunMasked");
				CsDraw("adaptation-sun-mask", Request(kSunMaskKey, SunMaskDesc), masked, { Srv(Tex("Downsampled256")), LinearSampler(), AP::Bind::Latch(region) });
				// Without Downsample, Draw samples the masked image directly.
				const bool downsampled16 = Technique(Fx::Adaptation, "Downsample", "AdaptationCurrent", { { "TextureCurrent", masked } });
				if (Technique(Fx::Adaptation, "Draw", "Adaptation",
						{ { "TextureCurrent", downsampled16 ? Tex("AdaptationCurrent") : masked }, { "TexturePrevious", Tex("AdaptationHistory") } })) {
					CopyTexture("adaptation-history", Tex("Adaptation"), Tex("AdaptationHistory"));
					adaptation = Tex("Adaptation");
					plan.drawsAdaptation = true;
				}
			}

			// 7. enbeffect.fx into the SDR pair.
			std::string_view sdr = Sequence(Fx::Effect, original, "SDRTemp", "SDRTemp2",
				{ { "TextureOriginal", original }, { "TextureBloom", bloom }, { "TextureLens", lens }, { "TextureAdaptation", adaptation } });
			if (sdr.empty()) {
				// Side-target-only sequences leave the SDR texture unwritten.
				sdr = "SDRTemp";
				Copy("copy-original", original, Tex(sdr), rhi::Format::R10G10B10A2_UNorm);
			}

			// 8. The post pass, with Scratch as its temp.
			if (run(Fx::PostPass)) {
				const std::string_view other = sdr == "SDRTemp" ? "SDRTemp2" : "SDRTemp";
				const Res postPassInput = Tex(sdr);
				if (const auto result = Sequence(Fx::PostPass, postPassInput, other, "Scratch", { { "TextureOriginal", postPassInput } }); !result.empty())
					sdr = result;
			}

			// Publish the adaptation, or a neutral 1.0 when its Draw does not run, into CS's adapted pair. The HDR effect does not run
			// while Effects11 owns the tonemap, so its next adaptation and every reader of the pair (DCLF's character light) see this value.
			// Both parities get it, so a reader finds it in whichever one the parity names.
			if (shape.adaptedFormat != rhi::Format::Unknown) {
				const auto define = adaptation == Black() ? "NEUTRAL_LUMINANCE" : "BROADCAST_FIRST_TEXEL";
				const auto program = Request(fmt::format("cs|publish-adaptation|{}|{}", define, static_cast<int>(shape.adaptedFormat)), [&] {
					auto desc = CopyDesc(shape.adaptedFormat);
					desc.defines = AP::Defines({ { define, "" } });
					return desc;
				});
				const std::uint32_t region = Region(sizeof(DitherConstants));
				plan.writes.push_back({ .kind = RegionWrite::Kind::Dither, .offset = region });
				for (std::uint32_t parity = 0; parity < 2; ++parity)
					CsDraw(fmt::format("publish-adaptation.p{}", parity), program, shape.images.adapted[parity], { Srv(adaptation), AP::Bind::Latch(region) });
				plan.adapts = true;
			}

			// 9. Dithered copy into the tonemap's output.
			Copy("copy-to-output", Tex(sdr), shape.images.output, shape.outputFormat, 1.0f / 255.0f);
			plan.draws = !failure;
			return plan.draws;
		}

	private:
		using Names = std::vector<std::pair<std::string_view, Res>>;

		const FxEffect& EffectFor(Fx a_fx) const { return *shape.effects[static_cast<std::size_t>(a_fx)].effect; }

		const Res& Tex(std::string_view a_name) const { return shape.images.rows[RowOf(*FindSpec(a_name))]; }
		const Res& Black() const { return Tex("Black"); }

		/** @brief For every image a step reads or writes, since a row of kTextures exists only while the plan uses it. */
		const Res& Used(const Res& a_image)
		{
			if (const auto row = std::ranges::find(shape.images.rows, a_image); row != shape.images.rows.end())
				plan.rows.set(static_cast<std::size_t>(row - shape.images.rows.begin()));
			return a_image;
		}

		AP::Bind Srv(const Res& a_image) { return AP::Bind::Srv(Used(a_image)); }
		AP::Bind LinearSampler() const { return AP::Bind::Handle(shape.images.linearSampler); }

		void Fail(Fx a_fx, std::string a_reason)
		{
			if (!failure)
				failure = SkippedFile{ a_fx, EffectFor(a_fx).name, std::move(a_reason) };
		}

		/** @brief The number of the program under a_key, described at its first use. */
		template <class Describe>
		std::uint32_t Request(const std::string& a_key, Describe&& a_describe)
		{
			const auto found = std::ranges::find(programs, a_key, &PlannedProgram::key);
			const auto number = static_cast<std::uint32_t>(found - programs.begin());
			if (found == programs.end())
				programs.push_back({ .key = a_key, .what = a_describe() });
			return number;
		}

		std::uint32_t Region(std::uint32_t a_bytes)
		{
			const std::uint32_t offset = plan.latchBytes;
			plan.latchBytes += (std::max)(Util::DivideRoundUp(a_bytes, kRegionAlignment) * kRegionAlignment, kRegionAlignment);
			return offset;
		}

		/** @brief One for all of an effect's passes into targets of one size, since a pass's ScreenSize is its target's. */
		std::uint32_t ValuesRegion(Fx a_fx, std::uint32_t a_size)
		{
			for (const auto& write : plan.writes)
				if (write.kind == RegionWrite::Kind::FxValues && write.effect == a_fx && write.size == a_size)
					return write.offset;
			const std::uint32_t offset = Region(EffectFor(a_fx).lowered.valuesSize);
			plan.writes.push_back({ .kind = RegionWrite::Kind::FxValues, .effect = a_fx, .offset = offset, .size = a_size });
			return offset;
		}

		template <class Pass>
		void AddStep(Pass a_pass, std::uint32_t a_program = 0)
		{
			// The number keeps names unique and in plan order.
			a_pass.name = fmt::format("{:03}.{}", plan.steps.size(), a_pass.name);
			plan.steps.push_back({ std::move(a_pass), a_program });
		}

		/** @brief A draw over the whole target of the version each preparation binds. */
		void CsDraw(std::string a_step, std::uint32_t a_program, const Res& a_target, std::vector<AP::Bind> a_bindings)
		{
			// The .fx passes after one of CS's own draws start from the default states.
			state = {};
			AddStep(AP::Draw{ .name = std::move(a_step), .bindings = std::move(a_bindings), .target = Used(a_target) }, a_program);
		}

		/** @brief Between display-sized images, over the whole version it is recorded for. a_amplitude is the dither's, 0 for none. */
		void Copy(std::string a_step, const Res& a_source, const Res& a_target, rhi::Format a_format, float a_amplitude = 0.0f)
		{
			const std::uint32_t region = Region(sizeof(DitherConstants));
			plan.writes.push_back({ .kind = RegionWrite::Kind::Dither, .offset = region, .amplitude = a_amplitude });
			CsDraw(std::move(a_step), Request(CopyKey(a_format), [&] { return CopyDesc(a_format); }), a_target, { Srv(a_source), AP::Bind::Latch(region) });
		}

		void CopyTexture(std::string a_step, const Res& a_source, const Res& a_target)
		{
			AddStep(AP::Copy{ .name = std::move(a_step), .source = Used(a_source), .target = Used(a_target) });
		}

		/** @brief Copies a display-sized image: plainly when a_plain, else with a draw that converts the format. */
		void CopyScreen(std::string a_step, const Res& a_source, const Res& a_target, rhi::Format a_format, bool a_plain)
		{
			if (a_plain)
				CopyTexture(std::move(a_step), a_source, a_target);
			else
				Copy(std::move(a_step), a_source, a_target, a_format);
		}

		/** @brief What a .fx pass that draws into a_target reads in a texture slot. */
		AP::Bind Resolve(Fx a_fx, std::size_t a_slot, const Names& a_names, const Res& a_color, const Res& a_target)
		{
			const auto& effect = EffectFor(a_fx);
			const auto& slot = effect.lowered.resources[a_slot];
			Res image;
			if (slot.name == "TextureColor")
				image = a_color;
			else if (slot.name == "TextureDepth")
				image = shape.images.depth;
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
				image = aperture ? aperture : Black();
			// The chain's textures come before a file that the variable names, as the D3D11 runtime set them last.
			if (!image)
				if (const auto& file = effect.files[a_slot])
					return Srv(AP::TextureOf(*file));
			// The chain's textures are flat. A view of another dimension than the shader's reads anything on Vulkan; D3D11 read zero.
			if (const auto null = slot.variable >= 0 ? NullKindOf(effect.desc->variables[slot.variable].type.name) : std::nullopt)
				return AP::Bind::Handle(DCLF::GpuTextures::Get().NullIndex(*null));
			// A pass cannot read its own target. Presets rely on D3D11's answer, zero.
			if (!image || image == a_target)
				image = Black();
			return Srv(image);
		}

		/** @brief @return Whether a pass draws. */
		bool FxTechnique(Fx a_fx, std::uint32_t a_technique, std::string_view a_targetName, const Res& a_color, const Names& a_names)
		{
			const auto& e = EffectFor(a_fx);
			const auto& spec = *FindSpec(a_targetName);
			const Res& target = Tex(a_targetName);
			bool drawn = false;
			const rhi::Format format = rhi::helpers::ToRHI(spec.format);
			const auto& technique = e.desc->techniques[a_technique];
			const auto& indices = shape.effects[static_cast<std::size_t>(a_fx)].indices;
			// Every pass of the file builds again when an index changes. Those that don't use it are found in the shader store.
			std::string indexKey;
			for (const auto& [name, value] : indices)
				indexKey += fmt::format("|{}={}", name, value);
			for (std::uint32_t p = 0; p < technique.passes.size(); ++p) {
				std::string reason;
				const auto pass = FxServices::SelectPass(*e.desc, technique.passes[p], indices);
				if (!ApplyPassStates(*e.desc, pass, state, reason)) {
					Fail(a_fx, fmt::format("technique '{}': {}", technique.name, reason));
					return false;
				}
				const auto sets = [&](FxServices::Stage a_stage) {
					const auto& binding = pass.shaders[static_cast<std::size_t>(a_stage)];
					return binding.set && !binding.null;
				};
				// Tessellation needs a patch list and the quad is a triangle list. The target has one sample, so a mask without sample 0 writes nothing.
				const bool tessellates = sets(FxServices::Stage::Hull) || sets(FxServices::Stage::Domain);
				if (tessellates || !(state.sampleMask & 1u)) {
					logger::info("[ORG] Effects11: {} technique '{}' pass {} {}", e.name, technique.name, p,
						tessellates ? "sets tessellation shaders on a quad and draws nothing, as on D3D11" : "has a sample mask without sample 0 and draws nothing");
					// D3D11 applies the pass and draws, so the technique counts as rendered.
					drawn = true;
					continue;
				}
				// Entries past the pass's words read black or any sampler.
				const auto layout = FxServices::LayoutPass(e.lowered, *e.desc, a_technique, p, indices);
				if (!layout.ok) {
					Fail(a_fx, fmt::format("technique '{}' pass {}: {}", technique.name, p, layout.error));
					return false;
				}
				const std::uint32_t region = ValuesRegion(a_fx, spec.size);
				// The values' entry fills the block's two header words, and every other entry one.
				std::vector<AP::Bind> bindings(layout.pushWords - FxServices::kPushHeaderWords + 1, AP::Bind::Unused());
				const auto entry = [&](std::uint32_t a_word) -> AP::Bind& { return bindings[a_word - FxServices::kPushHeaderWords + 1]; };
				bindings[0] = AP::Bind::Latch(region);
				if (layout.shared) {
					entry(FxServices::kUnusedTextureWord) = Srv(Black());
					entry(FxServices::kUnusedSamplerWord) = LinearSampler();
				}
				for (std::size_t i = 0; i < e.lowered.resources.size(); ++i) {
					const auto word = layout.words[i];
					if (layout.shared && (word == FxServices::kUnusedTextureWord || word == FxServices::kUnusedSamplerWord))
						continue;
					entry(word) = e.lowered.resources[i].kind == FxServices::ResourceSlot::Kind::Sampler ? AP::Bind::Handle(e.samplers[i].Index()) :
					                                                                                       Resolve(a_fx, i, a_names, a_color, target);
				}
				++plan.fxPasses;
				const auto program = Request(fmt::format("fx|{}|{}|{}|{}|{}{}", e.name, a_technique, p, static_cast<int>(format), state.Key(), indexKey),
					[&] { return FxPassProgram{ a_fx, a_technique, p, format, state }; });
				// FxLower.h's quad, not the triangle: a preset's vertex shader may compute with its corners.
				AddStep(AP::Draw{ .name = fmt::format("{}.{}.p{}", e.name, technique.name, p),
							.bindings = std::move(bindings),
							.target = Used(target),
							.vertexCount = FxServices::kQuadVertexCount,
							.blendFactor = state.ReadsFactor() ? std::optional(state.blendFactor) : std::nullopt },
					program);
				drawn = true;
			}
			return drawn;
		}

		/**
		* @brief Plans the shape's selected chain: each technique reads the chain's last write (a_input at first) and writes the other of
		* a_output and a_temp, or the target its RenderTarget annotation names. A technique that draws nothing is skipped.
		* @return Which of the two has the result, empty when nothing wrote either.
		*/
		std::string_view Sequence(Fx a_fx, const Res& a_input, std::string_view a_output, std::string_view a_temp, const Names& a_names)
		{
			std::string_view result;
			const auto& chains = EffectFor(a_fx).chains;
			const auto& selected = shape.effects[static_cast<std::size_t>(a_fx)];
			const auto chain = chains.find(selected.chain);
			if (selected.chain.empty() || chain == chains.end())
				return result;
			Res input = a_input;
			for (std::size_t i = 0; i < chain->second.size(); ++i) {
				if (i >= selected.enabled.size() || selected.enabled[i] != '1')
					continue;
				const auto& link = chain->second[i];
				std::string_view output = result == a_output ? a_temp : a_output;
				if (!link.target.empty())
					if (const auto target = RenderTargetOf(link.target, OwnTargets(a_fx)); !target.empty())
						output = target;
				// A named target can select the previous write again. The pass reads a copy.
				Res color = input;
				if (color == Tex(output))
					color = PassInput(output, color);
				if (!FxTechnique(a_fx, link.technique, output, color, a_names))
					continue;
				if (output == a_output || output == a_temp) {
					result = output;
					input = Tex(output);
				}
			}
			return result;
		}

		/**
		* @brief Copies a_source, the texture a_target names, into the PassInput row of its shape. Without such a row it returns a_source, for which
		* Resolve reads black, as D3D11 reads a view of the bound target.
		*/
		Res PassInput(std::string_view a_target, const Res& a_source)
		{
			const auto* spec = FindSpec(a_target);
			for (const std::string_view row : { "PassInput", "PassInputSDR", "PassInput1024" }) {
				const auto* copy = FindSpec(row);
				if (copy->size != spec->size || copy->format != spec->format)
					continue;
				CopyTexture(fmt::format("pass-input-{}", a_target), a_source, Tex(row));
				return Tex(row);
			}
			logger::warn("[ORG] Effects11: no pass input copy has {}'s shape; the pass reads black", a_target);
			return a_source;
		}

		/** @brief The names an effect's own targets have in presets. */
		static std::span<const NamedRow> OwnTargets(Fx a_fx)
		{
			static constexpr NamedRow kPostPass[] = { { "TextureScratch", "Scratch" } };
			// This frame's write is the first of each pair.
			static constexpr NamedRow kDepthOfField[] = { { "TextureAperture", "DofAperture" },
				{ "TextureApertureSwap", "DofApertureHistory" }, { "TextureReadFocus", "DofReadFocus" }, { "TextureFocus", "DofFocus" },
				{ "TextureFocusSwap", "DofFocusHistory" } };
			if (a_fx == Fx::PostPass)
				return kPostPass;
			if (a_fx == Fx::DepthOfField)
				return kDepthOfField;
			return {};
		}

		/** @brief Plans the technique when the effect has it. @return Whether it draws. */
		bool Technique(Fx a_fx, const char* a_name, std::string_view a_target, const Names& a_names)
		{
			const auto& desc = *EffectFor(a_fx).desc;
			const auto* technique = desc.FindTechnique(a_name);
			return technique && FxTechnique(a_fx, static_cast<std::uint32_t>(technique - desc.techniques.data()), a_target, Black(), a_names);
		}

		const FxShape& shape;
		const std::array<bool, kEffects> runs;
		PassState state;  // what the passes so far left set for the next .fx pass
		Res aperture;     // none means black, when DoF wrote none
	};

	/** @brief Lowers and compiles a pass. Null, with a_reason, when either fails. Any thread. */
	std::shared_ptr<const RasterProgram> BuildFxPass(rhi::Device a_device, const FxShape& a_shape, const FxPassProgram& a_pass, std::string& a_reason)
	{
		const auto& effect = a_shape.effects[static_cast<std::size_t>(a_pass.effect)];
		const auto& e = *effect.effect;
		const auto& technique = e.desc->techniques[a_pass.technique];
		const auto lowered = FxServices::LowerPass(e.lowered, *e.desc, a_pass.technique, a_pass.pass, effect.indices);
		if (!lowered.ok) {
			a_reason = fmt::format("technique '{}' pass {} could not be lowered, {}", technique.name, a_pass.pass, FirstError(lowered.diagnostics));
			return nullptr;
		}
		RasterProgram::Desc desc{};
		desc.pixelSource = fmt::format("Effects11/ORG/{}/{}.{}.hlsl", e.name, technique.name, a_pass.pass);
		desc.vertexSource = desc.pixelSource;
		desc.pixelEntry = std::wstring(FxServices::kPixelEntry, FxServices::kPixelEntry + std::strlen(FxServices::kPixelEntry));
		desc.vertexEntry = std::wstring(FxServices::kVertexEntry, FxServices::kVertexEntry + std::strlen(FxServices::kVertexEntry));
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

	/** @brief A preset pass that does not build adds its file to a_failed. False, logged, when one of CS's own programs does not build. Any thread. */
	bool BuildPrograms(ProgramStore& a_store, rhi::Device a_device, const FxPlanKey& a_key, std::vector<PlannedProgram>& a_programs,
		std::vector<SkippedFile>& a_failed, std::uint32_t& a_compiled)
	{
		const auto generation = a_key.shape.generation;
		for (auto& planned : a_programs) {
			auto entry = a_store.Find(generation, planned.key);
			if (!entry.raster && !entry.compute) {
				if (const auto* pass = std::get_if<FxPassProgram>(&planned.what)) {
					if (entry.failure.empty()) {
						entry.raster = BuildFxPass(a_device, a_key.shape, *pass, entry.failure);
						if (!entry.raster)
							a_store.Keep(generation, planned.key, entry);
					}
					if (!entry.raster) {
						if (std::ranges::none_of(a_failed, [&](const SkippedFile& a_file) { return a_file.effect == pass->effect; }))
							a_failed.push_back({ pass->effect, a_key.shape.effects[static_cast<std::size_t>(pass->effect)].effect->name, std::move(entry.failure) });
						continue;
					}
				} else if (const auto* compute = std::get_if<ComputeProgram::Desc>(&planned.what)) {
					auto desc = *compute;
					a_key.common->Apply(desc);
					entry.compute = ComputeProgram::Load(a_device, desc);
					if (!entry.compute) {
						logger::critical("[ORG] Effects11: {} ({}) did not build on the programs lane", desc.source, planned.key);
						return false;
					}
				} else {
					auto desc = std::get<RasterProgram::Desc>(planned.what);
					a_key.common->Apply(desc);
					entry.raster = RasterProgram::Load(a_device, desc);
					if (!entry.raster) {
						logger::critical("[ORG] Effects11: {} ({}) did not build on the programs lane (the [ORG] error above gives DXC's messages or the pipeline's failure)",
							desc.pixelSource, planned.key);
						return false;
					}
				}
				++a_compiled;
				a_store.Keep(generation, planned.key, entry);
			}
			planned.raster = std::move(entry.raster);
			planned.compute = std::move(entry.compute);
		}
		return true;
	}

	/**
	* @brief The declared program's build, on the programs lane. A preset file that cannot be planned, lowered or compiled is left out and the chain
	* planned again without it. Null, logged, when one of CS's own programs does not build: that is fatal.
	*/
	std::shared_ptr<const FxPlan> BuildPlan(ProgramStore& a_store, rhi::Device a_device, const FxPlanKey& a_key)
	{
		std::array<bool, kEffects> runs{};
		for (std::size_t i = 0; i < kEffects; ++i)
			runs[i] = a_key.shape.effects[i].effect != nullptr;
		std::vector<SkippedFile> skipped;
		std::uint32_t compiled = 0;
		while (runs[static_cast<std::size_t>(Fx::Effect)]) {
			Planner planner(a_key.shape, runs);
			std::vector<SkippedFile> failed;
			if (!planner.Build())
				failed.push_back(*planner.failure);
			else if (!BuildPrograms(a_store, a_device, a_key, planner.programs, failed, compiled))
				return nullptr;
			if (failed.empty()) {
				for (auto& step : planner.plan.steps) {
					if (auto* draw = std::get_if<AP::Draw>(&step.pass))
						draw->program = planner.programs[step.program].raster;
					else if (auto* dispatch = std::get_if<AP::Dispatch>(&step.pass))
						dispatch->program = planner.programs[step.program].compute;
				}
				planner.plan.programs = planner.programs.size();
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

struct FxRuntime::Impl
{
	// Made when an effect first runs after a reload. Null until then, and for one with an Effect::graphError.
	std::array<std::shared_ptr<const FxEffect>, kEffects> effects{};
	org::OwnedDescriptorBinding linearSampler;
	std::array<RF::DeclaredTexture2D, kTextureRows> textures;
	RF::Observed<FxObserved> observed{ "Effects11.FxRuntime.Chain" };
	// Declared at the first tonemap the graph can take.
	RF::DeclaredClientOf<void> client;
	RF::DeclaredProgram<FxPlan> programs;
	std::shared_ptr<ProgramStore> store = std::make_shared<ProgramStore>();
	std::uint64_t generation = 0;                // Invalidate's count
	std::shared_ptr<RenderGraph::RunGate> gate;  // the colour correction's group counts, which follow the display's size
	// Why a frame drew no chain.
	Util::ReasonLog noChainFrames{ "[ORG] Effects11 draws no chain this frame" };
	bool activeNow = false;
	bool declaredOwner = false;  // what the client's declared gave at the last Begin
	std::uint32_t ranFrame = UINT32_MAX;
	Res frameInput;
	Res frameOutput;
	std::array<std::vector<std::uint8_t>, kEffects> valueBytes;  // this run's, per effect
	std::array<std::optional<std::uint32_t>, kEffects> updatedFrame;

	/** @brief A ResourceName picture or volume as a graph texture. Null when it is 1D or has no format the graph can use. */
	static std::shared_ptr<const GraphResources::Resource> FileTexture(const DirectX::ScratchImage& a_image, std::string a_name)
	{
		const auto make = [&](const DirectX::ScratchImage& a_source) -> std::shared_ptr<const GraphResources::Resource> {
			if (a_source.GetMetadata().dimension == DirectX::TEX_DIMENSION_TEXTURE3D)
				return RenderGraph::MakeVolumeTexture(a_source, std::move(a_name));
			return RenderGraph::MakeImageTexture(a_source, std::move(a_name));
		};
		const auto& metadata = a_image.GetMetadata();
		if (rhi::helpers::ToRHI(metadata.format) != rhi::Format::Unknown)
			return make(a_image);
		// Packed formats such as B5G6R5 and R9G9B9E5. Half floats are precise enough for them.
		DirectX::ScratchImage converted;
		if (FAILED(DirectX::Convert(a_image.GetImages(), a_image.GetImageCount(), metadata, DXGI_FORMAT_R16G16B16A16_FLOAT, DirectX::TEX_FILTER_DEFAULT,
				DirectX::TEX_THRESHOLD_DEFAULT, converted)))
			return nullptr;
		return make(converted);
	}

	/** @brief Leaves out an effect that the graph cannot run, until it is loaded again. Logs the reason. */
	static std::shared_ptr<const FxEffect> SkipEffect(Fx a_fx, std::string a_reason)
	{
		auto& owner = EffectOf(a_fx);
		LogSkipped(a_fx, owner.GetName(), a_reason);
		owner.graphError = std::move(a_reason);
		return nullptr;
	}

	/** @brief Render thread. A compiled effect. Null (SkipEffect) when the graph cannot run it. */
	static std::shared_ptr<const FxEffect> LoadEffect(Fx a_fx)
	{
		auto effect = std::make_shared<FxEffect>();
		auto& e = *effect;
		auto* owner = e.owner = &EffectOf(a_fx);
		auto fail = [&](std::string a_reason) { return SkipEffect(a_fx, std::move(a_reason)); };
		const auto& name = e.name = owner->GetName();
		e.desc = owner->desc;
		e.values = owner->values;
		const auto& desc = *e.desc;
		e.lowered = FxServices::LowerEffect(owner->preprocessedSource, desc);
		const auto& lowered = e.lowered;
		if (!lowered.ok)
			return fail("lowering failed, " + FirstError(lowered.diagnostics));
		for (const auto& region : lowered.regions)
			if (e.values->Bytes(region.cbuffer).size() < region.size)
				return fail(fmt::format("cbuffer '{}' has {} bytes of values, the lowering {}", region.cbuffer, e.values->Bytes(region.cbuffer).size(), region.size));
		if (const auto* screenSize = desc.FindVariable("ScreenSize"); screenSize && screenSize->bufferOffset >= 0 && RegionOf(lowered, screenSize->cbuffer)) {
			e.screenSize = static_cast<std::int32_t>(RegionOf(lowered, screenSize->cbuffer)->offset) + screenSize->bufferOffset;
			e.screenSizeBytes = (std::min)(screenSize->bufferSize, 16u);
		}

		const auto& slots = lowered.resources;
		e.samplers.resize(slots.size());
		e.files.resize(slots.size());
		std::unordered_map<std::string, std::shared_ptr<const GraphResources::Resource>> textures;  // by file, which slots can share
		for (std::size_t i = 0; i < slots.size(); ++i) {
			const auto& slot = slots[i];
			if (slot.kind == FxServices::ResourceSlot::Kind::Sampler) {
				const FxServices::SamplerDesc parsed = slot.state >= 0 ? desc.states[slot.state].sampler : FxServices::SamplerDesc{};
				e.samplers[i] = EffectSampler(SamplerOf(parsed), name, slot.name);
				if (!e.samplers[i])
					return fail(fmt::format("sampler '{}' could not be created", slot.name));
				continue;
			}
			if (slot.variable < 0)
				continue;
			const auto file = FxServices::AnnotationText(desc.variables[slot.variable].annotations, "ResourceName");
			if (file.empty())
				continue;
			auto [texture, isNew] = textures.try_emplace(file);
			if (isNew) {
				const auto image = owner->textureFiles.find(file);
				if (image == owner->textureFiles.end())
					continue;  // the file could not be read, so black
				texture->second = FileTexture(*image->second, fmt::format("Effects11::{} {}", name, file));
				if (!texture->second)
					logger::error("[EFFECTS11] {}: texture file '{}' is 1D or has a format the graph cannot make, so it reads as black", name, file);
			}
			if (!texture->second)
				continue;
			// A view of another dimension than the shader's reads anything on Vulkan. D3D11 read zero.
			const auto& type = desc.variables[slot.variable].type.name;
			if (FileKindOf(*texture->second) != NullKindOf(type)) {
				logger::warn("[EFFECTS11] {}: texture file '{}' is not a {}, as '{}' declares it, so it reads as black", name, file, type, slot.name);
				continue;
			}
			e.files[i] = texture->second;
		}
		// The graph textures hold the pictures now.
		owner->textureFiles.clear();

		for (const auto& [key, links] : owner->techniques) {
			auto& chain = e.chains[key];
			for (const auto& link : links)
				chain.push_back({ link.index, link.renderTargetName });
		}
		e.indexVariables = FxServices::IndexVariables(desc);
		logger::info("[ORG] Effects11: {} parsed and lowered ({} techniques, {} resources, {} value bytes)", name,
			desc.techniques.size(), slots.size(), lowered.valuesSize);
		return effect;
	}

	/** @brief kMAIN at the display size, since the tonemap is after the upscale. At the adoption point. */
	static Res MainTarget()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		const auto main = FrameAnchors::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN));
		const auto twin = Targets::DisplayTwinOf(main);
		return twin ? twin : FrameAnchors::EngineTexture(main);
	}

	/** @brief What was observed of a preset that runs, else null. */
	const FxObserved* RunningAt(const RF::Inputs& a_in) const
	{
		const auto* now = observed.Get(a_in);
		return now && now->ready && now->effects[static_cast<std::size_t>(Fx::Effect)].effect ? now : nullptr;
	}

	/** @brief The default shape while no preset runs. An input the graph cannot take is fatal. Render thread. */
	FxShape ShapeOf(const RF::Inputs& a_in) const
	{
		const auto* now = RunningAt(a_in);
		if (!now)
			return {};
		const auto& seen = *now;
		if (!seen.input || !seen.output)
			Fatal("the tonemap's input or output has no slot");
		if (seen.outputFormat == rhi::Format::Unknown)
			Fatal("the tonemap output's format is not known");
		FxShape shape{ .generation = seen.generation, .outputFormat = seen.outputFormat, .effects = seen.effects };
		namespace Targets = RenderGraph::Engine::Targets;
		// kMAIN's slot and format are fixed for the session.
		const auto mainIndex = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN);
		shape.originalFormat = rhi::helpers::ToRHI(MainFormat());
		// Where CopyResource would apply: same format and size as Original, mip 0 of one slice.
		shape.inputCopies = seen.inputFormat == shape.originalFormat;
		for (std::uint32_t row = 0; row < kTextureRows; ++row)
			shape.images.rows[row] = AP::TextureOf(*textures[row]);
		shape.images.input = seen.input;
		shape.images.output = seen.output;
		shape.images.depth = Targets::DisplayFill::SceneDepth(Targets::DisplayFill::WorldAtDisplaySize(a_in));
		if (!shape.images.depth)
			Fatal("the scene has no depth texture");
		shape.images.linearSampler = linearSampler.Index();
		// kMAIN also gets the corrected image when it can be drawn to.
		if ((shape.images.main = MainTarget()))
			shape.mainFormat = rhi::helpers::ToRHI(Targets::ViewFormat(Targets::Colour(mainIndex, Targets::View::Rtv)));
		if (shape.mainFormat != rhi::Format::Unknown) {
			const auto desc = Targets::Desc(Targets::Colour(mainIndex));
			shape.mainCopies = desc.Format == MainFormat() && desc.SampleDesc.Count == 1;
		}
		// Fixed for the session once ImageSpace is set up, which is before the first tonemap.
		if (const auto pair = RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets(); pair.twins[0] && pair.twins[1]) {
			shape.adaptedFormat = pair.format;
			shape.images.adapted = { AP::TextureOf(*pair.twins[0]), AP::TextureOf(*pair.twins[1]) };
		}
		return shape;
	}

	/** @brief What ShapeOf reads. A resize or a new render size asks it again, and mostly gets the same shape and so the same plan. */
	RF::Dependencies ShapeDependencies() const { return RF::DependsOn(RF::Vars::DisplaySize(), RF::Vars::RenderSize(), observed.Var()); }

	/** @brief Null while no chain runs. The revision started once its plan was built, so the plan is there. */
	std::shared_ptr<const FxPlan> PlanAt(const RF::Inputs& a_in) const
	{
		// Declaring the textures asks before the programs' first build, when no preset runs yet.
		if (!RunningAt(a_in))
			return nullptr;
		auto plan = programs.For(a_in);
		return plan && plan->draws ? plan : nullptr;
	}

	/** @brief The adopted plan. Null for one made before a reload, which says nothing about the reloaded files. */
	std::shared_ptr<const FxPlan> CurrentPlan() const
	{
		auto plan = RF::Revision::Adopted().Program(programs);
		return plan && plan->generation == generation ? plan : nullptr;
	}

	/** @brief False is fatal (Frame/Declare.h), so the reason is logged first. */
	bool MakeClient(const std::shared_ptr<const FxPlan>& a_plan, FrameAnchors::ClientDesc& a_client)
	{
		const std::shared_ptr<const org::LatchBlock> latch = RenderGraph::MakeLatch("cs.effects11.latch", (std::max)(a_plan->latchBytes, kRegionAlignment));
		AP::Builder builder(FrameAnchors::Anchor::Tonemap, kClientId, kFirstOrder, latch, gate);
		for (const auto& step : a_plan->steps)
			std::visit([&](const auto& a_pass) { builder.Add(a_pass); }, step.pass);
		if (builder.Failed()) {
			logger::critical("[ORG] Effects11: the FX chain could not be built: {}", builder.Failure());
			return false;
		}
		a_client.id = kClientId;
		a_client.passes = builder.Take();
		a_client.registerResources = [this, a_plan](org::RenderGraph& a_graph) {
			for (std::uint32_t row = 0; row < kTextureRows; ++row)
				if (a_plan->rows[row])
					textures[row]->Register(a_graph);
			if (a_plan->adapts)
				for (const auto* twin : RenderGraph::Engine::ImageSpace::AdaptedLuminanceTargets().twins)
					twin->Register(a_graph);
		};
		// Read at each Begin: while Post Processing or the game owns the tonemap, the passes record only their barriers.
		a_client.declared = [this] { return declaredOwner = globals::state && globals::state->PeekTonemapOwner() == State::TonemapOwner::kEffects11; };
		a_client.active = [this] { return activeNow; };
		// Nothing may escape the epoch's callback.
		a_client.commit = [this, a_plan, latch](const FrameAnchors::Point&) {
			try {
				Commit(*a_plan, *latch);
			} catch (const std::exception& e) {
				Fatal(fmt::format("the commit failed: {}", e.what()));
			}
		};

		std::string effectsList;
		for (const auto& effect : a_plan->effects)
			if (effect)
				effectsList += fmt::format("{}{}", effectsList.empty() ? "" : ", ", effect->name);
		logger::info("[ORG] Effects11: FX chain built for the next revision: {} passes ({} from .fx: {}), {} programs, {} latch bytes{}",
			a_plan->steps.size(), a_plan->fxPasses, effectsList, a_plan->programs, a_plan->latchBytes,
			!a_plan->adapts                                           ? "" :
			a_plan->effects[static_cast<std::size_t>(Fx::Adaptation)] ? "; its adaptation goes into ImageSpace's adapted pair" :
																		"; ImageSpace's adapted pair gets a neutral 1.0");
		return true;
	}

	/** @brief This tonemap's targets and the running effects, with the technique bindings as the last frame's values left them. */
	FxObserved Observe(const RenderGraph::Engine::TonemapTargets& a_targets)
	{
		// Also while no preset runs, so that switching Effects11 off and on keeps the history.
		FxObserved now{ .generation = generation };
		auto& manager = EffectManager::GetSingleton();
		if (!globals::features::effects11.IsActive() || !manager.IsInitialized() || !manager.IsPresetLoaded())
			return now;
		now.ready = true;
		now.input = a_targets.input;
		now.output = a_targets.output;
		now.inputFormat = a_targets.inputFormat;
		now.outputFormat = a_targets.outputFormat;
		for (std::size_t i = 0; i < kEffects; ++i) {
			const auto fx = static_cast<Fx>(i);
			if (!Runs(fx))
				continue;
			auto& effect = effects[i];
			if (!effect && EffectOf(fx).graphError.empty()) {
				// A preset's file must not end the game: one that throws on the way in is skipped like one that doesn't lower.
				try {
					effect = LoadEffect(fx);
				} catch (const std::exception& error) {
					effect = SkipEffect(fx, fmt::format("loading it failed, {}", error.what()));
				}
			}
			if (!effect)
				continue;
			auto& shape = now.effects[i];
			shape.effect = effect;
			shape.chain = ChainOf(fx);
			if (const auto it = effect->owner->techniques.find(shape.chain); it != effect->owner->techniques.end())
				for (auto& info : it->second)
					shape.enabled += effect->owner->IsTechniqueEnabled(info) ? '1' : '0';
			for (const auto& name : effect->indexVariables) {
				std::uint32_t value = 0;
				if (effect->values->Find(name).GetRawValue(&value, 0, sizeof(value)))
					shape.indices.emplace(name, value);
			}
		}
		return now;
	}

	void Declare()
	{
		linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		if (!linearSampler)
			Fatal("its linear sampler could not be made");
		gate = RenderGraph::RunGate::Create("cs.effects11.gate");
		// The first plan is empty (nothing is observed yet). Later plans build on the lane.
		programs = RF::DeclareProgram(
			"Effects11::FxChain", ShapeDependencies(), [this](const RF::Inputs& a_in) { return FxPlanKey{ ShapeOf(a_in), CommonDefines::Resolve() }; },
			[store = store, device = org::host::Device(*RenderGraphRuntime::Get().Host())](const FxPlanKey& a_key) { return BuildPlan(*store, device, a_key); },
			// The store keeps the pipelines, and a reload replaces them all.
			RF::KeepPrograms::Used);
		for (std::uint32_t row = 0; row < kTextureRows; ++row)
			textures[row] = DeclareRow(kTextures[row], RF::ExistsWhen(ShapeDependencies(), [this, row](const RF::Inputs& a_in) {
				const auto plan = PlanAt(a_in);
				return plan && plan->rows[row];
			}),
				ShapeDependencies(), [this](const RF::Inputs& a_in) {
					const auto* now = observed.Get(a_in);
					return now ? now->generation : std::uint64_t{ 0 };
				});
		client = RF::DeclareClient<std::shared_ptr<const FxPlan>>(
			kClientId, ShapeDependencies(),
			[this](const RF::Inputs& a_in) {
				auto plan = PlanAt(a_in);
				return plan ? std::optional(std::move(plan)) : std::nullopt;
			},
			[this](const std::shared_ptr<const FxPlan>& a_plan, FrameAnchors::ClientDesc& a_client) { return MakeClient(a_plan, a_client); });
		logger::info("[ORG] Effects11: the FX chain's programs and client follow the frame revisions");
	}

	void PrepareFrame(const RenderGraph::Engine::TonemapTargets& a_targets);

	/** @brief The run's values, for the plan and latch of the registration that the run's graph holds. */
	void Commit(const FxPlan& a_plan, const org::LatchBlock& a_latch)
	{
		auto& manager = EffectManager::GetSingleton();
		for (std::size_t i = 0; i < kEffects; ++i) {
			if (!a_plan.effects[i])
				continue;
			const auto& e = *a_plan.effects[i];
			// After a reload the plan runs on with the values it was planned for, until the next plan is adopted.
			const bool reloaded = e.owner->values != e.values;
			// Once a run, whichever shapes it writes.
			if (!reloaded && updatedFrame[i] != globals::state->frameCount) {
				manager.UpdateEffectValues(*e.owner);
				updatedFrame[i] = globals::state->frameCount;
				// DoF and adaptation blend with their history from the next frame on, each helper once it has one.
				if (static_cast<Fx>(i) == Fx::DepthOfField)
					FrameAnchors::AfterSubmit([&manager, aperture = a_plan.drawsAperture, focus = a_plan.drawsFocus] { manager.enbDepthOfField.MarkHistoryValid(aperture, focus); });
				else if (static_cast<Fx>(i) == Fx::Adaptation)
					FrameAnchors::AfterSubmit([&manager, draws = a_plan.drawsAdaptation] { manager.enbAdaptation.MarkHistoryValid(draws); });
			}
			auto& image = valueBytes[i];
			image.assign(e.lowered.valuesSize, 0);
			for (const auto& region : e.lowered.regions) {
				const auto bytes = e.values->Bytes(region.cbuffer);
				// LoadEffect refuses a buffer smaller than its region, and valuesSize holds every region.
				std::memcpy(image.data() + region.offset, bytes.data(), region.size);
			}
		}
		const org::RunRef run = RenderGraph::RunGate::Current();
		// The passes draw into the versions that this revision binds.
		const auto display = DisplayOf(RF::Revision::Adopted().Values());
		gate->OpenDispatch(0, (display.width + 7) / 8, (display.height + 7) / 8);
		const std::uint32_t frameCount = manager.frameCount;
		for (const auto& write : a_plan.writes) {
			switch (write.kind) {
			case RegionWrite::Kind::FxValues:
				{
					const auto index = static_cast<std::size_t>(write.effect);
					auto& image = valueBytes[index];
					const auto& e = *a_plan.effects[index];
					const auto width = static_cast<float>(write.size ? write.size : display.width);
					const auto height = static_cast<float>(write.size ? write.size : display.height);
					const std::array screenSize{ width, 1.0f / width, width / height, height / width };
					if (e.screenSize >= 0 && static_cast<std::size_t>(e.screenSize) + e.screenSizeBytes <= image.size())
						std::memcpy(image.data() + e.screenSize, screenSize.data(), e.screenSizeBytes);
					a_latch.Write(run, write.offset, std::as_bytes(std::span<const std::uint8_t>(image)));
					break;
				}
			case RegionWrite::Kind::ColorCorrection:
				{
					auto& settings = SettingManager::GetSingleton();
					const ColorCorrectionConstants constants{ settings.GetValue<float>(manager.ids.brightness), settings.GetValue<float>(manager.ids.gammaCurve), frameCount, 0 };
					a_latch.WriteValue(run, write.offset, constants);
					break;
				}
			case RegionWrite::Kind::SunMask:
				a_latch.WriteValue(run, write.offset, manager.enbAdaptation.SunMaskConstants());
				break;
			case RegionWrite::Kind::Dither:
				a_latch.WriteValue(run, write.offset, DitherConstants{ frameCount, write.amplitude, { 0, 0 } });
				break;
			}
		}
		if (a_plan.adapts)
			FrameAnchors::AfterSubmit([] { RenderGraph::Engine::ImageSpace::NoteAdaptedLuminanceWritten(); });
		// Only a plan for this frame's targets replaces the game's tonemap.
		if (a_plan.input == frameInput && a_plan.output == frameOutput)
			ranFrame = globals::state->frameCount;
	}
};

FxRuntime::FxRuntime() = default;
FxRuntime::~FxRuntime() = default;

void FxRuntime::Invalidate()
{
	if (!impl)
		return;
	// Each file gets another try, and every program is built again.
	impl->effects = {};
	impl->store->Reset(++impl->generation);
}

void FxRuntime::Prepare(const RenderGraph::Engine::TonemapTargets& a_targets)
{
	if (!impl)
		impl = std::make_unique<Impl>();
	impl->activeNow = false;
	// Nothing may escape the engine's tonemap call.
	try {
		impl->PrepareFrame(a_targets);
	} catch (const std::exception& e) {
		Fatal(e.what());
	} catch (...) {
		Fatal("an unknown exception");
	}
}

void FxRuntime::Impl::PrepareFrame(const RenderGraph::Engine::TonemapTargets& a_targets)
{
	if (!RenderGraphRuntime::Get().Host())
		Fatal("the render graph is not available");
	if (!client)
		Declare();
	// A menu scene's tonemap comes after this frame's stage. No chain runs for it, and it leaves the observed state alone.
	if (FrameAnchors::Place(kClientId, FrameAnchors::Anchor::Tonemap).reason == FrameAnchors::Reason::Passed) {
		noChainFrames.Report("a tonemap after this frame's stage, such as a menu scene's");
		return;
	}
	const auto now = Observe(a_targets);
	observed.Observe(now);
	frameInput = a_targets.input;
	frameOutput = a_targets.output;
	// A frame whose Begin left the passes off has no commit either.
	if (globals::state->GetTonemapOwner() != State::TonemapOwner::kEffects11 || !now.ready || !declaredOwner)
		return;
	// The registration the frame's schedule holds commits, which may be older than the newest one.
	const auto held = client.Held(FrameAnchors::Anchor::Tonemap);
	activeNow = held.Draws();
	if (!activeNow) {
		// The chain lags behind a revision, or this frame kind has no stage for it. A stage that never will is fatal.
		const bool unregistered = held.Reason() == FrameAnchors::Reason::Unregistered;
		if (!unregistered && held.Lagging() && !held.Placement().MayLag())
			Fatal(fmt::format("the tonemap's stage will never hold the chain ({})", FrameAnchors::ReasonName(held.Reason())));
		noChainFrames.Report(unregistered   ? "the chain has no plan before its first observed tonemap" :
							 held.Lagging() ? "the tonemap's stage has no schedule that holds the chain yet" :
											  "this frame has no stage that holds the chain");
	}
}

bool FxRuntime::RanThisFrame() const
{
	return impl && impl->ranFrame == globals::state->frameCount;
}

std::vector<std::pair<std::string, std::string>> FxRuntime::GraphSkips() const
{
	std::vector<std::pair<std::string, std::string>> skips;
	if (!impl)
		return skips;
	for (std::size_t i = 0; i < kEffects; ++i)
		if (const auto& effect = EffectOf(static_cast<Fx>(i)); static_cast<Fx>(i) != Fx::Effect && !effect.graphError.empty() && Runs(static_cast<Fx>(i)))
			skips.emplace_back(effect.GetName(), effect.graphError);
	if (const auto plan = impl->CurrentPlan())
		for (const auto& file : plan->skipped)
			if (file.effect != Fx::Effect)
				skips.emplace_back(file.file, file.reason);
	return skips;
}

std::optional<std::string> FxRuntime::PresetFailure() const
{
	if (!impl)
		return std::nullopt;
	if (const auto& effect = EffectOf(Fx::Effect); !effect.graphError.empty())
		return effect.graphError;
	if (const auto plan = impl->CurrentPlan())
		for (const auto& file : plan->skipped)
			if (file.effect == Fx::Effect)
				return file.reason;
	return std::nullopt;
}
