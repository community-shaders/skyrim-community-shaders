// The effects CS covers, a step's pass, its programs and states, and the batches that open the passes a frame drew.

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Pipeline/StateConversion.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/UiTargets.h"
#include "Features/HDRDisplay.h"
#include "Features/IBL/IBLPasses.h"
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/CommonDefines.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/ProgramSet.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		constexpr std::uint32_t kFeatureWords = 2;

		/** @brief This source lists Physical Sky's transmittance LUT after its samplers in every form. */
		bool ListsSkyTransmittance(const EffectInfo& a_effect)
		{
			return std::string_view(a_effect.source) == "ISCompositeLensFlareVolumetricLighting.hlsl";
		}

		ID3D11BlendState* BlendStateOf(std::uint32_t a_blend)
		{
			if (a_blend == kNoBlend)
				return nullptr;
			return Pipeline::EngineBlendState(a_blend & 0xFF, (a_blend >> 8) & 0xFF, (a_blend >> 16) & 0xFF, (a_blend >> 24) & 0xFF);
		}

		static_assert(sizeof(ConstantsAt) == 64);
		static_assert(sizeof(SourcesAt) == 64);

		/** @brief Empty for anything but an engine target. */
		std::optional<Targets::TargetRef> IdentifyField(const ID3D11View* a_view)
		{
			if (!a_view || !Tripwire::IsHandle(a_view))
				return std::nullopt;
			return Targets::Identify(a_view);
		}

		constexpr std::uint32_t kDefaultTextures = 4;

		RE::BSGraphics::Texture* DefaultTextureOf(std::uint32_t a_index)
		{
			auto* state = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState);
			if (!state)
				return nullptr;
			const auto& data = state->GetRuntimeData();
			const std::array<const RE::NiPointer<RE::NiSourceTexture>*, kDefaultTextures> textures{ &data.defaultTextureBlack, &data.defaultTextureWhite,
				&data.defaultTextureGrey, &data.defaultTextureNormalMap };
			auto* texture = a_index < textures.size() ? textures[a_index]->get() : nullptr;
			return texture ? texture->rendererTexture : nullptr;
		}

		/** @brief The engine's sampler table: 6 address modes by 5 filter modes. */
		constexpr std::uint32_t kSamplerAddressModes = 6;
		constexpr std::uint32_t kSamplerFilterModes = 5;

		/**
		* @brief Effect, output formats (Unknown for none), packed blend, Spec::permutation, and whether the vertex stage takes its viewport from the
		* latch.
		*/
		using ProgramKey = std::tuple<std::size_t, rhi::Format, rhi::Format, rhi::Format, std::uint32_t, std::uint32_t, bool>;

		/** @brief Draws a quad in the viewport its latch holds (ConstantsAt::viewport). */
		constexpr const char* kLatchViewportVertexShader = "RenderGraph/FullscreenLatchViewportVS.hlsl";

		/**
		* @brief Built as the renderer builds its sampler table (SE 75831 / AE 77653), so a pass has its sampler before the engine fills the table.
		*/
		bool EngineSamplerDesc(std::uint32_t a_address, std::uint32_t a_filter, D3D11_SAMPLER_DESC& a_out)
		{
			if (a_address >= kSamplerAddressModes || a_filter >= kSamplerFilterModes)
				return false;
			constexpr std::array<std::array<D3D11_TEXTURE_ADDRESS_MODE, 2>, kSamplerAddressModes> kAddress{ {
				{ D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP },
				{ D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_WRAP },
				{ D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_CLAMP },
				{ D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP },
				{ D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_BORDER },
				{ D3D11_TEXTURE_ADDRESS_MIRROR, D3D11_TEXTURE_ADDRESS_MIRROR },
			} };
			constexpr std::array<D3D11_FILTER, kSamplerFilterModes> kFilter{ D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT,
				D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_FILTER_ANISOTROPIC, D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT };
			// As the device handle's CreateSamplerState caps it. The engine asks for 16.
			constexpr UINT kAnisotropy = 8;
			a_out = {};
			a_out.Filter = kFilter[a_filter];
			a_out.AddressU = a_out.AddressW = kAddress[a_address][0];
			a_out.AddressV = kAddress[a_address][1];
			a_out.MipLODBias = 0.0f;
			a_out.MaxAnisotropy = a_filter >= 3 ? kAnisotropy : 1;
			// The engine leaves LESS set after the comparison sampler, and only that filter reads it.
			a_out.ComparisonFunc = a_filter == 4 ? D3D11_COMPARISON_LESS : D3D11_COMPARISON_NEVER;
			a_out.MinLOD = -FLT_MAX;
			a_out.MaxLOD = a_filter <= 1 ? 0.0f : FLT_MAX;
			return true;
		}

		/** @brief UINT32_MAX for modes the engine does not have. */
		std::uint32_t SamplerFor(std::uint32_t a_address, std::uint32_t a_filter)
		{
			D3D11_SAMPLER_DESC desc{};
			return EngineSamplerDesc(a_address, a_filter, desc) ? ShaderBindings::CreateSamplerFromD3D11(desc).Index() : UINT32_MAX;
		}

		bool BlendFor(std::uint32_t a_blend, std::uint32_t a_targets, std::array<rhi::BlendAttachment, kMaxTargets>& a_out, std::string& a_error)
		{
			D3D11_BLEND_DESC desc{};
			if (!BlendDescOf(a_blend, desc)) {
				a_error = "no engine blend state";
				return false;
			}
			rhi::BlendState blend{};
			if (!Pipeline::BlendFromD3D11(desc, blend, a_error) || Pipeline::ReadsBlendFactor(desc) || Pipeline::UsesDualSource(desc)) {
				if (a_error.empty())
					a_error = "a blend factor or dual-source blending";
				return false;
			}
			a_out[0] = blend.attachments[0];
			// D3D11 blends every target as the first unless IndependentBlendEnable.
			for (std::uint32_t target = 1; target < kMaxTargets; ++target)
				a_out[target] = target < a_targets && desc.IndependentBlendEnable ? blend.attachments[target] : blend.attachments[0];
			return true;
		}

		/** @brief The engine's own macros for the effect, without the stage define. */
		std::vector<std::pair<std::string, std::string>> EngineDefinesOf(std::size_t a_effect)
		{
			std::vector<std::pair<std::string, std::string>> defines;
			const auto* shader = ShaderOf(a_effect);
			if (!shader)
				return defines;
			std::array<RE::BSImagespaceShader::ShaderMacro, 128> macros{};
			const_cast<RE::BSImagespaceShader*>(shader)->GetShaderMacros(macros.data());
			for (const auto& macro : macros) {
				if (!macro.name)
					break;
				const std::string_view name(macro.name);
				if (name != "VSHADER" && name != "PSHADER" && name != "CSHADER")
					defines.emplace_back(name, macro.definition ? macro.definition : "");
			}
			return defines;
		}

		/** @brief Those of the engine and the features. None for an effect of CS's own. */
		std::vector<std::pair<std::string, std::string>> LiveDefinesOf(std::size_t a_effect)
		{
			auto defines = EngineDefinesOf(a_effect);
			if (!ShaderOf(a_effect))
				return defines;
			const auto features = globals::state->GetImageSpaceDefines();
			defines.insert(defines.end(), features->begin(), features->end());
			return defines;
		}

		bool Defined(const std::vector<std::pair<std::string, std::string>>& a_defines, std::string_view a_name)
		{
			return std::ranges::any_of(a_defines, [&](const auto& a_define) { return a_define.first == a_name; });
		}

		/** @brief The engine's, those of a_permutation, and the features' as they are at each build. */
		std::vector<std::pair<std::wstring, std::wstring>> DefinesOf(std::size_t a_effect, std::uint32_t a_permutation = 0)
		{
			auto defines = EngineDefinesOf(a_effect);
			if (a_permutation & kSsrPermutation)
				defines.emplace_back("ENABLESSR", "");
			if (a_permutation & kLoadedSourcePermutation)
				defines.emplace_back("ORG_LOADED_SOURCE", "");
			if (a_permutation & kHdrUiPermutation)
				defines.emplace_back("ORG_HDR_UI", "");
			auto wide = AnchorPasses::Defines(defines);
			if (ShaderOf(a_effect))
				wide.emplace_back(CommonDefines::kImageSpaceFeatures, L"");
			return wide;
		}

		/** @brief IBL's header reads its published outputs, which order the pass after IBL. */
		void FeatureBinds(std::size_t a_effect, std::vector<AnchorPasses::Bind>& a_out)
		{
			const bool ibl = Defined(LiveDefinesOf(a_effect), "IBL");
			for (const std::string_view id : { IBLPasses::kEnvId, IBLPasses::kSkyId })
				a_out.push_back(ibl ? AnchorPasses::Bind::Published(id) : AnchorPasses::Bind::Unused());
		}

		/** @brief Only a form that draws the rays with Physical Sky reads the LUT. */
		void SkyTransmittanceBind(std::size_t a_effect, std::vector<AnchorPasses::Bind>& a_out)
		{
			const auto has = [defines = LiveDefinesOf(a_effect)](std::string_view a_name) { return Defined(defines, a_name); };
			a_out.push_back(has("VOLUMETRIC_LIGHTING") && has("PHYSICAL_SKY") ? AnchorPasses::Bind::Published(PhysicalSkyPasses::kTransmittanceLutId) : AnchorPasses::Bind::Unused());
		}

		/** @brief The effect object must exist, and StatesKnown must hold. */
		RasterProgram::Desc DescribeRaster(const ProgramKey& a_key)
		{
			const auto& [effectIndex, format, format1, format2, blendBits, permutation, latchViewport] = a_key;
			const auto& effect = kEffects[effectIndex];
			std::array<rhi::BlendAttachment, kMaxTargets> blend{};
			std::string error;
			BlendFor(blendBits, effect.targets, blend, error);
			RasterProgram::Desc desc{};
			desc.pixelSource = effect.source;
			if (effect.geometry || effect.vertexStage)
				desc.vertexSource = effect.source;
			// The sources use vector conditions in ?:.
			desc.languageVersion = L"2018";
			const auto latched = LatchedSlots(effectIndex, permutation);
			// The shared handles, SRVs, samplers, the sky's transmittance, feature handles, latch (2), sources' latch (2).
			desc.constantWords = SharedConstants::kWords + effect.slots - static_cast<std::uint32_t>(std::popcount(latched)) + effect.samplers + (ListsSkyTransmittance(effect) ? 1 : 0) +
			                     (effect.features ? kFeatureWords : 0) + 2 + (latched ? 2 : 0);
			desc.defines = DefinesOf(effectIndex, permutation);
			if (latchViewport && !effect.geometry && !effect.vertexStage) {
				// The latch's handle and offset are the push words before the sources' latch, as MakePass binds them.
				const auto word = desc.constantWords - 2 - (latched ? 2 : 0);
				desc.vertexSource = kLatchViewportVertexShader;
				desc.defines.emplace_back(L"ORG_VIEWPORT_LATCH_WORD", std::to_wstring(word));
			}
			desc.targets = { { .format = format, .blend = blend[0] } };
			if (format1 != rhi::Format::Unknown)
				desc.targets.push_back({ .format = format1, .blend = blend[1] });
			if (format2 != rhi::Format::Unknown)
				desc.targets.push_back({ .format = format2, .blend = blend[2] });
			return desc;
		}

		/** @brief DispatchComputeShader dispatches technique 0 (100952 / 107734). */
		ComputeProgram::Desc DescribeCompute(std::size_t a_effect)
		{
			const auto& effect = kEffects[a_effect];
			ComputeProgram::Desc desc{};
			desc.source = effect.source;
			// The shared handles, SRVs, samplers, UAVs, latch (2).
			desc.constantWords = SharedConstants::kWords + effect.slots + effect.samplers + effect.targets + 2;
			desc.defines = DefinesOf(a_effect);
			return desc;
		}

		ProgramKey KeyOf(const Spec& a_spec)
		{
			return { a_spec.key.effect, a_spec.format, a_spec.format1, a_spec.format2, a_spec.key.blend, a_spec.permutation, a_spec.latchViewport };
		}

		bool StatesKnown(const Spec& a_spec, std::string& a_error)
		{
			std::array<rhi::BlendAttachment, kMaxTargets> blend{};
			return BlendFor(a_spec.key.blend, kEffects[a_spec.key.effect].targets, blend, a_error);
		}

		/** @brief Made at the first step group's setup, on the render owner. */
		Frame::ProgramSet<ProgramKey, RasterProgram>& RasterPrograms()
		{
			static Frame::ProgramSet<ProgramKey, RasterProgram> programs{ "ImageSpace.Programs", [](const ProgramKey& a_key) { return DescribeRaster(a_key); } };
			return programs;
		}

		Frame::ProgramSet<std::size_t, ComputeProgram>& ComputePrograms()
		{
			static Frame::ProgramSet<std::size_t, ComputeProgram> programs{ "ImageSpace.ComputePrograms",
				[](const std::size_t& a_effect) { return DescribeCompute(a_effect); } };
			return programs;
		}

		/** @brief Runs the anchor for a_count staged draws. */
		void RunAnchor(std::size_t a_count)
		{
			auto& state = IS();
			state.flushing = true;
			const auto result = FrameAnchors::Run(Anchor::ImageSpace);
			state.flushing = false;
			if (!result || !result.committed) {
				static Util::ReasonLog s_lost("[ORG] ImageSpace: a batch the anchor could run did not draw", spdlog::level::err);
				s_lost.Report(result ? "its graph did not hold the client" : "no stage took the anchor's run", fmt::format("{} draws missed this frame", a_count));
				return;
			}
			state.taken += a_count;
			if (++state.batches == 1)
				logger::info("[ORG] ImageSpace: the first batch ({} draws) ran on the graph", a_count);
		}
		static_assert(sizeof(IS().post) / sizeof(PostClient) == static_cast<std::size_t>(PostPart::Count), "a post client per part");
	}

	ImageSpaceState& IS()
	{
		static ImageSpaceState state;
		return state;
	}

	std::string NameForLog(std::int32_t a_name)
	{
		if (a_name < 0)
			return "none";
		if (a_name & kHdrSceneOutput)
			return "hdr-scene";
		if (a_name & kHdrUiOutput)
			return "hdr-ui";
		if (a_name & kDisplayTarget)
			return a_name & kDepthInput ? "display-depth" : "display-colour";
		if (a_name & kLatchSourceInput)
			return "latched";
		if (a_name & kDefaultTextureInput)
			return fmt::format("default{}", IndexOfName(a_name));
		const auto index = IndexOfName(a_name);
		if (a_name & kDepthInput)
			return fmt::format("depth{}", index);
		if (a_name & kCubeInput)
			return fmt::format("cube{}", index);
		const auto mip = MipOfName(a_name);
		return mip == AnchorPasses::kAllMips ? fmt::format("rt{}", index) : fmt::format("rt{}.mip{}", index, mip);
	}

	const RE::BSImagespaceShader* ManagerShader(RE::ImageSpaceManager::ImageSpaceEffectEnum a_effect)
	{
		auto* manager = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton());
		const std::uint32_t index = RE::ImageSpaceManager::GetCurrentIndex(a_effect);
		// NiTArray::size() counts non-null entries and would cut off the last effects. free_idx() is one past the highest set index.
		if (!manager || index >= manager->effects.free_idx() || index >= manager->effects.capacity())
			return nullptr;
		return static_cast<const RE::BSImagespaceShader*>(manager->effects[static_cast<decltype(manager->effects)::size_type>(index)]);
	}

	const RE::BSImagespaceShader* ShaderOf(std::size_t a_effect)
	{
		static std::array<const RE::BSImagespaceShader*, kEffects.size()> s_made{};
		if (kEffects[a_effect].own)
			return nullptr;
		if (!s_made[a_effect])
			s_made[a_effect] = ManagerShader(kEffects[a_effect].id);
		return s_made[a_effect];
	}

	bool EffectReady(std::size_t a_effect)
	{
		return kEffects[a_effect].own || ShaderOf(a_effect);
	}

	std::int32_t InputOfView(ID3D11ShaderResourceView* a_view)
	{
		auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
		if (!renderer || !a_view)
			return -1;
		if (const auto target = IdentifyField(a_view)) {
			if (target->kind == Targets::Kind::Depth)
				return target->view == Targets::View::Srv ? kDepthInput | static_cast<std::int32_t>(target->index) : -1;
			if (target->kind != Targets::Kind::Colour || target->view != Targets::View::Srv)
				return -1;
			// A mip view target's SRV is another field that names the same source.
			const auto index = static_cast<std::int32_t>(target->index);
			if (REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[target->index].SRV) == a_view)
				return index;
			return target->mip <= kMaxMip ? WithMip(index, target->mip) : -1;
		}
		for (std::uint32_t i = 0; i < kDefaultTextures; ++i)
			if (auto* texture = DefaultTextureOf(i); texture && REX::W32::AsReal(texture->resourceView) == a_view)
				return kDefaultTextureInput | static_cast<std::int32_t>(i);
		return -1;
	}

	std::int32_t TargetOfUav(const ID3D11UnorderedAccessView* a_view)
	{
		const auto target = IdentifyField(a_view);
		if (!target || target->kind != Targets::Kind::Colour || target->view != Targets::View::Uav)
			return -1;
		const auto index = static_cast<std::int32_t>(target->index);
		return target->mip != 0 && target->mip <= kMaxMip ? WithMip(index, target->mip) : index;
	}

	FrameAnchors::Texture ImportOf(std::int32_t a_name)
	{
		if (a_name < 0 || (a_name & kLatchSourceInput))
			return nullptr;
		if (a_name & kHdrSceneOutput)
			return Engine::UiTargets::With(true).sceneTarget;
		if (a_name & kHdrUiOutput)
			return Engine::UiTargets::With(true).hdrUi;
		if (a_name & kDisplayTarget)
			return a_name & kDepthInput ? Engine::Targets::DisplayDepth() : Engine::Targets::DisplayColour();
		const auto index = IndexOfName(a_name);
		if (a_name & kDefaultTextureInput) {
			auto* texture = DefaultTextureOf(index);
			return texture ? FrameAnchors::ImportTexture(fmt::format("cs.d3d11.engine.default-texture.{}", index), { .texture = static_cast<ID3D11Texture2D*>(REX::W32::AsReal(texture->texture)), .srv = REX::W32::AsReal(texture->resourceView), .immutable = true }) : nullptr;
		}
		if (a_name & kDepthInput)
			return FrameAnchors::EngineTexture(FrameAnchors::Depth(index));
		if (a_name & kCubeInput)
			return FrameAnchors::EngineTexture(FrameAnchors::Cubemap(index));
		if (index == static_cast<std::uint32_t>(RE::RENDER_TARGET::kFRAMEBUFFER))
			if (auto backBuffer = Engine::UiTargets::With(false).backBuffer)
				return backBuffer;
		return FrameAnchors::EngineTexture(FrameAnchors::Colour(index));
	}

	rhi::Format RtvFormatOf(std::int32_t a_name, const FrameAnchors::Texture& a_import)
	{
		if (a_name >= 0 && (a_name & (kHdrSceneOutput | kHdrUiOutput | kDisplayTarget)))
			return a_import ? a_import.Format() : rhi::Format::Unknown;
		const auto& targets = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetRuntimeData().renderTargets;
		if (auto* rtv = REX::W32::AsReal(targets[IndexOfName(a_name)].RTV)) {
			D3D11_RENDER_TARGET_VIEW_DESC view{};
			rtv->GetDesc(&view);
			return rhi::helpers::ToRHI(view.Format);
		}
		return a_import ? a_import.Format() : rhi::Format::Unknown;
	}

	bool BlendDescOf(std::uint32_t a_blend, D3D11_BLEND_DESC& a_out)
	{
		auto& state = IS();
		if (auto* object = BlendStateOf(a_blend)) {
			object->GetDesc(&a_out);
			state.blendDescs[a_blend] = a_out;
			return true;
		}
		const auto kept = state.blendDescs.find(a_blend);
		if (kept == state.blendDescs.end())
			return false;
		a_out = kept->second;
		return true;
	}

	bool SlotRead(const Spec& a_spec, std::uint32_t a_slot)
	{
		const auto& effect = kEffects[a_spec.key.effect];
		if (a_slot >= kMaxSlots || (effect.cubes & (1u << a_slot)))
			return false;
		const auto name = a_spec.key.inputs[a_slot];
		return a_spec.inputs[a_slot] || (name >= 0 && (name & kLatchSourceInput));
	}

	Frame::ProgramSet<rhi::Format, RasterProgram>& CapturePrograms()
	{
		struct CopyBlock
		{
			ShaderBindings::Handle colorInput;
		};
		static Frame::ProgramSet<rhi::Format, RasterProgram> programs{ "ImageSpace.CapturePrograms", [](const rhi::Format& a_format) {
																		  return RasterProgram::Desc{ .pixelSource = "Common/CopyHudlessPS.hlsl",
																			  .constantWords = ShaderBindings::Words<CopyBlock>(),
																			  .targets = { { .format = a_format } } };
																	  } };
		return programs;
	}

	Frame::Dependencies ProgramDependencies()
	{
		return Frame::DependsOn(RasterPrograms().Var(), ComputePrograms().Var(), CapturePrograms().Var());
	}

	const Frame::Inputs*& ProgramInputs()
	{
		static const Frame::Inputs* s_inputs = nullptr;
		return s_inputs;
	}

	bool& SpecProgramsMissing()
	{
		static bool s_missing = false;
		return s_missing;
	}

	void WantSpecProgram(Spec& a_spec)
	{
		if (!EffectReady(a_spec.key.effect))
			return;
		if (kEffects[a_spec.key.effect].compute) {
			a_spec.compute = SpecProgram(ComputePrograms(), a_spec.key.effect);
			return;
		}
		std::string error;
		if (!StatesKnown(a_spec, error))
			return;
		a_spec.raster = SpecProgram(RasterPrograms(), KeyOf(a_spec));
	}

	std::shared_ptr<org::RenderPass> MakePass(const std::shared_ptr<const Spec>& a_spec, const std::shared_ptr<const org::LatchBlock>& a_latch,
		const std::shared_ptr<const RunGate>& a_gate, const char* a_clientId)
	{
		const auto& spec = *a_spec;
		const auto& effect = kEffects[spec.key.effect];
		// The cases below that leave a pass out are states not reached yet. When the engine makes an effect or blend state, the shape changes and a
		// later build has the pass.
		if (!EffectReady(spec.key.effect)) {
			logger::info("[ORG] ImageSpace: {}: the engine has not made its effect yet; its pass is left out of this build", spec.name);
			return nullptr;
		}
		if (!effect.compute) {
			std::string error;
			if (!StatesKnown(spec, error)) {
				logger::info("[ORG] ImageSpace: {}: its blend state has no ORG form at the graph's build ({}); its pass is left out", spec.name,
					error);
				return nullptr;
			}
		}
		// Never built here: the spec took its program from its build's revision.
		if (!spec.raster && !spec.compute) {
			logger::error("[ORG] ImageSpace: {} has no program (its effect or states were not known when its spec was made); its pass is left out of the graph",
				spec.name);
			return nullptr;
		}
		const auto sampler = [&](std::uint32_t a_slot) {
			const auto address = spec.key.address[a_slot], filter = spec.key.filter[a_slot];
			const auto index = SamplerFor(address, filter);
			if (index == UINT32_MAX)
				RenderGraph::Fatal("ImageSpace", fmt::format("{}: sampler {} (address {}, filter {}) could not be made", spec.name, a_slot, address, filter));
			return index;
		};
		// The order of the shader's resource list: shared constants, t0.., s0.., u0.., latch.
		std::vector<AnchorPasses::Bind> bindings;
		bindings.push_back(AnchorPasses::Bind::Shared());
		// A latched slot has no SRV entry.
		const auto latched = LatchedSlots(spec.key.effect, spec.permutation);
		for (std::uint32_t slot = 0; slot < effect.slots; ++slot)
			if (!(latched & (1u << slot)))
				bindings.push_back(spec.inputs[slot] ? AnchorPasses::Bind::Srv(spec.inputs[slot], MipOfName(spec.key.inputs[slot])) : AnchorPasses::Bind::Unused());
		for (std::uint32_t slot = 0; slot < effect.samplers; ++slot)
			bindings.push_back(SlotRead(spec, slot) ? AnchorPasses::Bind::Handle(sampler(slot)) : AnchorPasses::Bind::Unused());
		if (ListsSkyTransmittance(effect))
			SkyTransmittanceBind(spec.key.effect, bindings);
		if (effect.features)
			FeatureBinds(spec.key.effect, bindings);
		const auto mip = MipOfName(spec.key.output);
		// Every compute effect writes one target.
		if (effect.compute)
			bindings.push_back(AnchorPasses::Bind::Uav(spec.output, mip));
		bindings.push_back(AnchorPasses::Bind::Latch(spec.entry * kLatchStride));
		if (latched)
			bindings.push_back(AnchorPasses::Bind::Latch(spec.entry * kLatchStride + static_cast<std::uint32_t>(sizeof(ConstantsAt))));
		// The passes may not write: each runs only when its step is staged, whatever later draws read.
		AnchorPasses::Builder builder(Anchor::ImageSpace, a_clientId, static_cast<std::int32_t>(spec.entry), a_latch, a_gate);
		if (effect.compute) {
			AnchorPasses::Dispatch dispatch{};
			dispatch.name = spec.name;
			dispatch.program = spec.compute;
			dispatch.bindings = std::move(bindings);
			dispatch.gate = spec.entry;
			dispatch.mayNotWrite = true;
			builder.Add(std::move(dispatch));
		} else {
			AnchorPasses::Draw draw{};
			draw.name = spec.name;
			draw.program = spec.raster;
			draw.bindings = std::move(bindings);
			draw.target = spec.output;
			draw.mip = mip;
			if (spec.output1)
				draw.extraTargets.push_back(spec.output1);
			if (spec.output2)
				draw.extraTargets.push_back(spec.output2);
			const auto shift = mip == AnchorPasses::kAllMips ? 0u : mip;
			draw.viewport = { .x = 0, .y = 0, .width = (std::max)(spec.width >> shift, 1u), .height = (std::max)(spec.height >> shift, 1u), .minDepth = 0.0f, .maxDepth = 1.0f };
			draw.load = rhi::LoadOp::Load;
			draw.gate = spec.entry;
			draw.mayNotWrite = true;
			builder.Add(std::move(draw));
		}
		auto passes = builder.Take();
		if (builder.Failed() || passes.empty() || !passes.front().make)
			RenderGraph::Fatal("ImageSpace", fmt::format("{} could not be made ({})", spec.name, builder.Failure()));
		return passes.front().make();
	}

	void CommitBatch(const std::vector<Pending>& a_batch, org::LatchBlock& a_latch, RunGate& a_gate)
	{
		auto& state = IS();
		const org::RunRef run = org::host::CurrentRun(*RenderGraphRuntime::Get().Host());
		// Batches of one run share a list.
		using Held = std::vector<std::shared_ptr<const void>>;
		std::shared_ptr<Held> held;
		for (const auto& pending : a_batch)
			if (pending.source) {
				if (!held) {
					const auto earlier = state.heldSources.Find(run);
					held = earlier ? std::make_shared<Held>(*earlier) : std::make_shared<Held>();
				}
				held->push_back(pending.source);
			}
		if (held)
			state.heldSources.Store(run, std::move(held));
		for (const auto& pending : a_batch) {
			if (pending.record) {
				a_latch.WriteValue(run, pending.entry * kLatchStride, *pending.record);
			} else {
				a_latch.WriteValue(run, pending.entry * kLatchStride, pending.at);
				if (pending.sources)
					a_latch.WriteValue(run, pending.entry * kLatchStride + static_cast<std::uint32_t>(sizeof(ConstantsAt)), *pending.sources);
			}
			if (!pending.open)
				continue;
			if (pending.compute)
				a_gate.OpenDispatch(pending.entry, pending.groups[0], pending.groups[1], pending.groups[2]);
			else
				a_gate.OpenDraw(pending.entry, pending.vertices);
			if (pending.shot)
				pending.shot->Take();
			if (pending.submitted)
				FrameAnchors::AfterSubmit(pending.submitted);
		}
	}

	bool Usable()
	{
		const auto& state = IS();
		return state.on && !state.flushing && FrameAnchors::IsRenderOwner() && RenderGraphRuntime::Get().IsActive();
	}

	void Flush()
	{
		auto& state = IS();
		std::size_t post = 0;
		for (const auto& client : state.post)
			post += client.batch.size();
		if (post == 0 || state.flushing)
			return;
		RunAnchor(post);
		for (auto& client : state.post)
			client.batch.clear();
	}

	void BeginFrame()
	{
		auto& state = IS();
		const auto frame = globals::state ? globals::state->frameCount : 0u;
		if (frame == state.frame)
			return;
		Flush();
		state.frame = frame;
	}
}
