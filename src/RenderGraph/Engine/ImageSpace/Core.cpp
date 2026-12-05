// The ImageSpace steps' core: the effects CS covers, how a step's pass is described (Spec) and made, its programs and states, and
// the batches that open the passes a frame drew.

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/StepSource.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DynamicCubemaps/ORGDynamicCubemaps.h"
#include "Features/ExponentialHeightFog/ORGExponentialHeightFog.h"
#include "Features/HDRDisplay.h"
#include "Features/HDRDisplay/ORGHDRDisplay.h"
#include "Features/IBL/ORGIBL.h"
#include "Features/PhysicalSky/ORGPhysicalSky.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/Pipeline/Descriptions.h"
#include "RenderGraph/Engine/Pipeline/StateConversion.h"
#include "RenderGraph/Engine/Targets/TargetRef.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/ProgramSet.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "ShaderCache.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"

#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <cfloat>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		constexpr std::uint32_t kFeatureWords = 7;

		/** @brief The VL and lens flare composites list Physical Sky's transmittance LUT after their samplers, in every form. */
		bool ListsSkyTransmittance(const EffectInfo& a_effect)
		{
			return std::string_view(a_effect.source) == "ISCompositeLensFlareVolumetricLighting.hlsl";
		}

		/** @brief As BlendDescOf, for a depth-stencil table index (depth mode * kStencilModes + stencil mode). */
		bool DepthDescOf(std::uint32_t a_index, D3D11_DEPTH_STENCIL_DESC& a_out);

		constexpr std::uint32_t kDepthModes = 6;
		ID3D11BlendState* BlendStateOf(std::uint32_t a_blend)
		{
			if (a_blend == kNoBlend)
				return nullptr;
			return Pipeline::EngineBlendState(a_blend & 0xFF, (a_blend >> 8) & 0xFF, (a_blend >> 16) & 0xFF, (a_blend >> 24) & 0xFF);
		}

		bool DepthWrites(const D3D11_DEPTH_STENCIL_DESC& a_desc)
		{
			const auto writes = [](const D3D11_DEPTH_STENCILOP_DESC& a_face) {
				return a_face.StencilFailOp != D3D11_STENCIL_OP_KEEP || a_face.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP || a_face.StencilPassOp != D3D11_STENCIL_OP_KEEP;
			};
			return (a_desc.DepthEnable && a_desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL) ||
			       (a_desc.StencilEnable && a_desc.StencilWriteMask != 0 && (writes(a_desc.FrontFace) || writes(a_desc.BackFace)));
		}

		constexpr std::uint32_t kStencilModes = 40;
		static_assert(sizeof(ConstantsAt) == 48);
		static_assert(sizeof(SourcesAt) == 64);

		/** @brief The engine target a field handle is (Targets::Identify). Empty for anything else: a loaded texture, a CS texture. */
		std::optional<Targets::TargetRef> IdentifyField(const ID3D11View* a_view)
		{
			if (!a_view || !Tripwire::IsHandle(a_view))
				return std::nullopt;
			return Targets::Identify(a_view);
		}

		/** @brief BSGraphics::State's black, white, grey and flat normal map. */
		constexpr std::uint32_t kDefaultTextures = 4;

		RE::BSGraphics::Texture* DefaultTextureOf(std::uint32_t a_index)
		{
			auto* state = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
			if (!state)
				return nullptr;
			auto& data = state->GetRuntimeData();
			RE::NiSourceTexture* texture = nullptr;
			switch (a_index) {
			case 0:
				texture = data.defaultTextureBlack.get();
				break;
			case 1:
				texture = data.defaultTextureWhite.get();
				break;
			case 2:
				texture = data.defaultTextureGrey.get();
				break;
			case 3:
				texture = data.defaultTextureNormalMap.get();
				break;
			default:
				break;
			}
			return texture ? texture->rendererTexture : nullptr;
		}

		/** @brief The water's flow map (SE 527694 / AE 414616, the NiSourceTexture "FlowMap"). Null before it is made. */
		RE::NiSourceTexture*& FlowMapSlot()
		{
			static REL::Relocation<RE::NiSourceTexture**> slot{ REL::RelocationID(527694, 414616) };
			return *slot.get();
		}

		FrameAnchors::Texture FlowMapImport()
		{
			auto* map = FlowMap();
			return map ? FrameAnchors::ImportTexture(kFlowMapId, { .texture = FlowMapTexture(), .srv = map->resourceView, .uav = map->UAV }) : nullptr;
		}

		/** @brief Either view may be a tripwire handle. */
		bool IsFlowMapUav(const ID3D11UnorderedAccessView* a_view)
		{
			const auto* map = FlowMap();
			return a_view && map && map->UAV && Tripwire::Unwrap(a_view) == Tripwire::Unwrap(static_cast<const ID3D11UnorderedAccessView*>(map->UAV));
		}

		std::array<std::uint32_t, 6> ViewportBits(const rhi::Viewport& a_viewport)
		{
			return { std::bit_cast<std::uint32_t>(a_viewport.x), std::bit_cast<std::uint32_t>(a_viewport.y), std::bit_cast<std::uint32_t>(a_viewport.width),
				std::bit_cast<std::uint32_t>(a_viewport.height), std::bit_cast<std::uint32_t>(a_viewport.minDepth), std::bit_cast<std::uint32_t>(a_viewport.maxDepth) };
		}

		/** @brief The engine's sampler table: 6 address modes by 5 filter modes. */
		constexpr std::uint32_t kSamplerAddressModes = 6;
		constexpr std::uint32_t kSamplerFilterModes = 5;

		/**
		* @brief Effect, the first two output formats, packed blend, depth-stencil format (Unknown for none), depth-stencil table index,
		* the feature define permutation (Spec::permutation), whether the vertex stage takes its viewport from the latch, and the
		* third output's format (Unknown for none).
		*/
		using ProgramKey = std::tuple<std::size_t, rhi::Format, rhi::Format, std::uint32_t, rhi::Format, std::uint32_t, std::uint32_t, bool, rhi::Format>;

		/** @brief The fullscreen vertex stage that draws a quad in the viewport its latch holds (ConstantsAt::viewport). */
		constexpr const char* kLatchViewportVertexShader = "RenderGraph/FullscreenLatchViewportVS.hlsl";

		rhi::Viewport ViewportOf(const ShapeKey& a_key)
		{
			const auto& bits = a_key.viewport;
			return { .x = std::bit_cast<float>(bits[0]),
				.y = std::bit_cast<float>(bits[1]),
				.width = std::bit_cast<float>(bits[2]),
				.height = std::bit_cast<float>(bits[3]),
				.minDepth = std::bit_cast<float>(bits[4]),
				.maxDepth = std::bit_cast<float>(bits[5]) };
		}

		/**
		* @brief The viewport's pixels inside the output, rounded outward. A viewport that differs from that area goes to the draw,
		* so TEXCOORD0 still spans the engine's viewport. False when nothing is inside.
		*/
		bool RenderAreaOf(const ShapeKey& a_key, std::uint32_t a_width, std::uint32_t a_height, RasterProgram::Viewport& a_area, bool& a_exact)
		{
			const auto viewport = ViewportOf(a_key);
			const double left = (std::max)(std::floor(static_cast<double>(viewport.x)), 0.0);
			const double top = (std::max)(std::floor(static_cast<double>(viewport.y)), 0.0);
			const double right = (std::min)(std::ceil(static_cast<double>(viewport.x) + viewport.width), static_cast<double>(a_width));
			const double bottom = (std::min)(std::ceil(static_cast<double>(viewport.y) + viewport.height), static_cast<double>(a_height));
			if (!(right > left) || !(bottom > top))
				return false;
			a_area = { .x = static_cast<std::uint32_t>(left),
				.y = static_cast<std::uint32_t>(top),
				.width = static_cast<std::uint32_t>(right - left),
				.height = static_cast<std::uint32_t>(bottom - top),
				.minDepth = viewport.minDepth,
				.maxDepth = viewport.maxDepth };
			a_exact = viewport.x == static_cast<float>(a_area.x) && viewport.y == static_cast<float>(a_area.y) && viewport.width == static_cast<float>(a_area.width) &&
			          viewport.height == static_cast<float>(a_area.height);
			return true;
		}

		/**
		* @brief The engine's sampler for an address and filter mode, built as the renderer builds its table (SE 75831 / AE 77653).
		* Made from the modes alone, so a pass has its sampler before the engine fills its table.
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
			// CS caps the engine's anisotropy at 8 in EngineHooks.cpp. The engine asks for 16.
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

		/** @brief Made on first use. UINT32_MAX on failure. */
		std::uint32_t SamplerFor(std::uint32_t a_address, std::uint32_t a_filter)
		{
			auto& state = IS();
			const auto key = std::make_pair(a_address, a_filter);
			if (const auto it = state.samplers.find(key); it != state.samplers.end())
				return it->second ? it->second.Index() : UINT32_MAX;
			D3D11_SAMPLER_DESC desc{};
			if (!EngineSamplerDesc(a_address, a_filter, desc))
				return UINT32_MAX;
			org::OwnedDescriptorBinding binding = ShaderBindings::CreateSamplerFromD3D11(desc);
			state.samplers.emplace(key, binding);
			return binding ? binding.Index() : UINT32_MAX;
		}

		bool DepthDescOf(std::uint32_t a_index, D3D11_DEPTH_STENCIL_DESC& a_out)
		{
			auto& state = IS();
			if (auto* object = Pipeline::EngineDepthStencilState(a_index / kStencilModes, a_index % kStencilModes)) {
				object->GetDesc(&a_out);
				state.depthDescs[a_index] = a_out;
				return true;
			}
			const auto kept = state.depthDescs.find(a_index);
			if (kept == state.depthDescs.end())
				return false;
			a_out = kept->second;
			return true;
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

		/** @brief The defines ShaderCache uses for the effect's D3D11 build, without the stage define. */
		std::vector<std::pair<std::string, std::string>> LiveDefinesOf(std::size_t a_effect)
		{
			std::vector<std::pair<std::string, std::string>> defines;
			const auto* shader = ShaderOf(a_effect);
			if (!shader)
				return defines;
			const auto shaderClass = kEffects[a_effect].compute ? SIE::ShaderClass::Compute : SIE::ShaderClass::Pixel;
			for (const auto& [name, value] : SIE::ShaderCache::GetCompileDefines(*shader, shaderClass, 0)) {
				if (name == "VSHADER" || name == "PSHADER" || name == "CSHADER")
					continue;
				defines.emplace_back(name, value);
			}
			return defines;
		}

		/**
		* @brief LiveDefinesOf with the feature defines a registration's key carries in place of the live ones. ENABLESSR comes from
		* a_permutation for the SSR raymarch, so its program is the one its revision's EnabledSSR selects.
		*/
		std::vector<std::pair<std::wstring, std::wstring>> DefinesOf(std::size_t a_effect, std::uint32_t a_permutation = 0)
		{
			auto defines = LiveDefinesOf(a_effect);
			if (kEffects[a_effect].id == Effects::ISReflectionsRayTracing) {
				std::erase_if(defines, [](const auto& a_define) { return a_define.first == "ENABLESSR"; });
				if (a_permutation & kSsrPermutation)
					defines.emplace_back("ENABLESSR", "");
			}
			if (a_permutation & kLoadedSourcePermutation)
				defines.emplace_back("ORG_LOADED_SOURCE", "");
			return AnchorPasses::Defines(defines);
		}

		/** @brief Made on first use. UINT32_MAX if it could not be made. Render thread. */
		std::uint32_t NoFogVolume()
		{
			auto& state = IS();
			if (state.noFogTried)
				return state.noFogIndex;
			state.noFogTried = true;
			auto* device = globals::d3d::device;
			if (!device)
				return UINT32_MAX;
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = desc.Height = desc.Depth = 1;
			desc.MipLevels = 1;
			desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			const std::array<float, 4> texel{ 0.0f, 0.0f, 0.0f, 1.0f };
			D3D11_SUBRESOURCE_DATA data{ .pSysMem = texel.data(), .SysMemPitch = sizeof(texel), .SysMemSlicePitch = sizeof(texel) };
			winrt::com_ptr<ID3D11Texture3D> texture;
			if (FAILED(device->CreateTexture3D(&desc, &data, texture.put())) ||
				FAILED(device->CreateShaderResourceView(texture.get(), nullptr, state.noFogView.put()))) {
				logger::warn("[ORG] ImageSpace: the no-fog volume could not be made");
				return UINT32_MAX;
			}
			Util::SetResourceName(texture.get(), "ImageSpace::NoFogVolume");
			Util::SetResourceName(state.noFogView.get(), "ImageSpace::NoFogVolume SRV");
			// Immutable and never written, so the graph exempts it from declarations.
			auto binding = ::DCLF::GpuTextures::Get().ResolveBinding(state.noFogView.get(), kImageSpaceTag);
			if (!binding) {
				logger::warn("[ORG] ImageSpace: the no-fog volume has no heap index");
				return UINT32_MAX;
			}
			state.noFogIndex = binding.index;
			state.noFogOwner = std::move(binding.owner);
			return state.noFogIndex;
		}

		/**
		* @brief Binds for an effect that reads CS's feature headers. Each included header reads its feature's published output,
		* which orders the pass after that feature. False with a_missing when the feature is not on the graph.
		*/
		bool FeatureBinds(std::size_t a_effect, std::vector<AnchorPasses::Bind>& a_out, std::string& a_missing)
		{
			auto& state = IS();
			const auto defines = LiveDefinesOf(a_effect);
			const auto has = [&](std::string_view a_name) { return std::ranges::any_of(defines, [&](const auto& a_define) { return a_define.first == a_name; }); };
			const bool fog = has("EXP_HEIGHT_FOG") && has("APPLY_FOG");
			// CS binds nothing at s9 here, so D3D11 reads its default linear clamp sampler.
			if (!state.defaultSampler) {
				D3D11_SAMPLER_DESC desc{};
				desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
				desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
				desc.MaxAnisotropy = 1;
				desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
				desc.MinLOD = -FLT_MAX;
				desc.MaxLOD = FLT_MAX;
				state.defaultSampler = ShaderBindings::CreateSamplerFromD3D11(desc);
			}
			a_out.push_back(fog && state.defaultSampler ? AnchorPasses::Bind::Handle(state.defaultSampler.Index()) : AnchorPasses::Bind::Unused());
			const auto read = [&](bool a_included, std::string_view a_id, bool a_fogVolume) {
				if (!a_included) {
					a_out.push_back(AnchorPasses::Bind::Unused());
					return true;
				}
				// IsDeclarable notes a refused id. Its later publish rebuilds every graph and this pass then reads it.
				if (PublishedResources::IsDeclarable(a_id)) {
					a_out.push_back(AnchorPasses::Bind::Published(a_id));
					return true;
				}
				// The fog publishes its volumes at its first graph frame, and never while volumetric fog is off.
				// Until then read the no-fog volume, as D3D11 reads a null view.
				if (a_fogVolume) {
					if (const auto index = NoFogVolume(); index != UINT32_MAX) {
						a_out.push_back(AnchorPasses::Bind::Handle(index));
						return true;
					}
				}
				a_missing = std::string(a_id);
				return false;
			};
			// The fog header reads Physical Sky's transmittance LUT for the directional light's inscattering.
			return read(has("IBL"), ORGIBL::kEnvId, false) && read(has("IBL"), ORGIBL::kSkyId, false) && read(fog, ORGExponentialHeightFog::kNearIntegratedId, true) &&
			       read(fog, ORGExponentialHeightFog::kFarIntegratedId, true) && read(fog && has("DYNAMIC_CUBEMAPS"), ORGDynamicCubemaps::kEnvBC6HId, false) &&
			       read(fog && has("PHYSICAL_SKY"), ORGPhysicalSky::kTransmittanceLutId, false);
		}

		/**
		* @brief The composite's transmittance LUT handle. Only a form that draws the rays with Physical Sky reads it, and reading the
		* published LUT orders the pass after its writer. False with a_missing when the LUT is not on the graph.
		*/
		bool SkyTransmittanceBind(std::size_t a_effect, std::vector<AnchorPasses::Bind>& a_out, std::string& a_missing)
		{
			const auto defines = LiveDefinesOf(a_effect);
			const auto has = [&](std::string_view a_name) { return std::ranges::any_of(defines, [&](const auto& a_define) { return a_define.first == a_name; }); };
			if (!has("VOLUMETRIC_LIGHTING") || !has("PHYSICAL_SKY")) {
				a_out.push_back(AnchorPasses::Bind::Unused());
				return true;
			}
			if (!PublishedResources::IsDeclarable(ORGPhysicalSky::kTransmittanceLutId)) {
				a_missing = std::string(ORGPhysicalSky::kTransmittanceLutId);
				return false;
			}
			a_out.push_back(AnchorPasses::Bind::Published(ORGPhysicalSky::kTransmittanceLutId));
			return true;
		}

		/** @brief False when the engine's table has not had the entry yet. */
		bool DepthStateFor(std::uint32_t a_index, rhi::DepthStencilState& a_out, bool* a_writes = nullptr)
		{
			D3D11_DEPTH_STENCIL_DESC desc{};
			if (!DepthDescOf(a_index, desc))
				return false;
			a_out = Pipeline::DepthStencilFromD3D11(desc);
			if (a_writes)
				*a_writes = DepthWrites(desc);
			return true;
		}

		/** @brief Needs the engine's effect object. Blend and depth-stencil must already be checked. */
		RasterProgram::Desc DescribeRaster(const ProgramKey& a_key)
		{
			const auto& [effectIndex, format, format1, blendBits, depthFormat, depthIndex, permutation, latchViewport, format2] = a_key;
			const auto& effect = kEffects[effectIndex];
			std::array<rhi::BlendAttachment, kMaxTargets> blend{};
			std::string error;
			BlendFor(blendBits, effect.targets, blend, error);
			RasterProgram::Desc desc{};
			desc.pixelSource = effect.source;
			if (effect.geometry || effect.vertexStage)
				desc.vertexSource = effect.source;
			// FXC-era sources use vector conditions in ?:.
			desc.languageVersion = L"2018";
			const auto latched = LatchedSlots(effectIndex, permutation);
			// Shared (4), SRVs, samplers, the sky's transmittance, feature handles, latch (2), sources' latch (2).
			desc.constantWords = 4 + effect.slots - static_cast<std::uint32_t>(std::popcount(latched)) + effect.samplers + (ListsSkyTransmittance(effect) ? 1 : 0) +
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
			if (depthFormat != rhi::Format::Unknown) {
				desc.depthFormat = depthFormat;
				DepthStateFor(depthIndex, desc.depth);
			}
			return desc;
		}

		/** @brief DispatchComputeShader dispatches technique 0 (100952 / 107734). */
		ComputeProgram::Desc DescribeCompute(std::size_t a_effect)
		{
			const auto& effect = kEffects[a_effect];
			ComputeProgram::Desc desc{};
			desc.source = effect.source;
			// Shared (4), SRVs, samplers, UAVs, latch (2).
			desc.constantWords = 4 + effect.slots + effect.samplers + effect.targets + 2;
			desc.defines = DefinesOf(a_effect);
			return desc;
		}

		ProgramKey KeyOf(const Spec& a_spec)
		{
			const auto depthIndex = a_spec.depth ? a_spec.key.depthMode * kStencilModes + a_spec.key.stencilMode : 0u;
			return { a_spec.key.effect, a_spec.format, a_spec.format1, a_spec.key.blend, a_spec.depth ? a_spec.depthFormat : rhi::Format::Unknown, depthIndex,
				a_spec.permutation, a_spec.latchViewport, a_spec.format2 };
		}

		/** @brief Whether the blend and depth-stencil states are known yet. a_error says which is not. */
		bool StatesKnown(const Spec& a_spec, std::string& a_error)
		{
			std::array<rhi::BlendAttachment, kMaxTargets> blend{};
			if (!BlendFor(a_spec.key.blend, kEffects[a_spec.key.effect].targets, blend, a_error))
				return false;
			rhi::DepthStencilState depth{};
			if (a_spec.depth && !DepthStateFor(std::get<5>(KeyOf(a_spec)), depth)) {
				a_error = "no engine depth-stencil state";
				return false;
			}
			return true;
		}

		/**
		* @brief The programs, by key. A step group build wants them as it makes its specs (WantSpecProgram). Made at the first step
		* group's setup, on the render owner.
		*/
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

		/** @brief Taps the anchor for a_count withheld step draws. A tap that did not draw them is an error. */
		void RunAnchor(std::size_t a_count)
		{
			auto& state = IS();
			const auto count = a_count;
			state.executed = false;
			state.flushing = true;
			const auto result = FrameAnchors::Run(Anchor::ImageSpace);
			state.flushing = false;
			if (!result || !state.executed) {
				state.lost += count;
				static Util::ReasonLog s_lost("[ORG] ImageSpace: a batch the anchor could run did not draw", spdlog::level::err);
				s_lost.Report(result ? "its graph did not hold the client" : "the anchor's run did not submit", fmt::format("{} draws missed this frame", count));
				return;
			}
			state.taken += count;
			++state.batches;
			if (state.batches == 1)
				logger::info("[ORG] ImageSpace: the first batch ({} draws) ran on the graph", count);
		}
		static_assert(sizeof(IS().post) / sizeof(PostClient) == static_cast<std::size_t>(PostPart::Count), "a post client per part");
	}

	ImageSpaceState& IS()
	{
		static ImageSpaceState state;
		return state;
	}

	void Refuse(std::string_view a_reason, std::size_t a_effect, std::string_view a_detail)
	{
		auto& state = IS();
		++state.refused;
		state.lastRefusal = a_reason;
		if (auto& log = state.fallbacks[a_effect])
			log->Report(a_reason, a_detail);
	}

	std::string NameForLog(std::int32_t a_name)
	{
		if (a_name < 0)
			return "none";
		if (a_name & kFlowMapOutput)
			return "flowmap";
		if (a_name & kHdrSceneOutput)
			return "hdr-scene";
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

	const RE::BSImagespaceShader* ShaderOf(std::size_t a_effect)
	{
		static std::array<const RE::BSImagespaceShader*, kEffects.size()> s_made{};
		if (s_made[a_effect])
			return s_made[a_effect];
		auto* manager = CS_ENGINE_READ(ImageSpace, RecordTime, RE::ImageSpaceManager::GetSingleton());
		const std::uint32_t index = RE::ImageSpaceManager::GetCurrentIndex(kEffects[a_effect].id);
		// NiTArray::size() counts non-null entries and would cut off the last effects. free_idx() is one past the highest set index.
		if (!manager || index >= manager->effects.free_idx() || index >= manager->effects.capacity())
			return nullptr;
		return s_made[a_effect] = static_cast<const RE::BSImagespaceShader*>(manager->effects[static_cast<decltype(manager->effects)::size_type>(index)]);
	}

	std::int32_t EffectOf(const RE::BSImagespaceShader* a_shader)
	{
		auto& state = IS();
		// A miss rescans, since the manager makes some effects after the first lookups.
		if (const auto it = state.effectOf.find(a_shader); it != state.effectOf.end()) {
			if (ShaderOf(static_cast<std::size_t>(it->second)) == a_shader)
				return it->second;
			state.effectOf.erase(it);
		}
		for (std::size_t i = 0; i < kEffects.size(); ++i)
			if (ShaderOf(i) == a_shader) {
				state.effectOf.emplace(a_shader, static_cast<std::int32_t>(i));
				// The first sight of an effect object is the engine's creation event for it. Its pass needs a build with it.
				if (state.on)
					RaiseShape("ImageSpace: the engine made an effect");
				return static_cast<std::int32_t>(i);
			}
		return -1;
	}

	std::int32_t EffectNamed(std::string_view a_name)
	{
		for (std::size_t i = 0; i < kEffects.size(); ++i)
			if (kEffects[i].effectName == a_name)
				return static_cast<std::int32_t>(i);
		return -1;
	}

	std::int32_t InputOfView(ID3D11ShaderResourceView* a_view)
	{
		auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		if (!renderer || !a_view)
			return -1;
		if (const auto target = IdentifyField(a_view)) {
			if (target->kind == Targets::Kind::Depth)
				return target->view == Targets::View::Srv ? kDepthInput | static_cast<std::int32_t>(target->index) : -1;
			if (target->kind != Targets::Kind::Colour || target->view != Targets::View::Srv)
				return -1;
			// The source's own SRV reads every mip. A mip view target's SRV is another field naming the same source.
			const auto index = static_cast<std::int32_t>(target->index);
			if (renderer->GetRuntimeData().renderTargets[target->index].SRV == a_view)
				return index;
			return target->mip <= kMaxMip ? WithMip(index, target->mip) : -1;
		}
		for (std::uint32_t i = 0; i < kDefaultTextures; ++i)
			if (auto* texture = DefaultTextureOf(i); texture && texture->resourceView == a_view)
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

	RE::BSGraphics::Texture* FlowMap()
	{
		auto* texture = FlowMapSlot();
		return texture ? texture->rendererTexture : nullptr;
	}

	ID3D11Texture2D* FlowCopyTexture()
	{
		const auto* map = FlowMap();
		return map && map->UAV && map->texture ? static_cast<ID3D11Texture2D*>(map->texture) : nullptr;
	}

	void MakeFlowMap()
	{
		if (FlowMapSlot())
			return;
		static REL::Relocation<const std::int32_t*> sizeSetting{ REL::RelocationID(501245, 359676) };
		const auto cells = *sizeSetting;
		if (cells <= 0 || cells > 64) {
			logger::warn("[ORG] ImageSpace: the flow map's size setting is {}; the flow map is left for the engine to make", cells);
			return;
		}
		const auto size = static_cast<std::uint32_t>(cells) << 6;
		using CreateTexture2D = RE::BSGraphics::Texture*(RE::BSGraphics::Renderer*, std::uint32_t, std::uint32_t, const void*, D3D11_USAGE, DXGI_FORMAT, bool);
		using CreateUav = void(RE::BSGraphics::Renderer*, RE::BSGraphics::Texture*, DXGI_FORMAT);
		using MakeSourceTexture = RE::NiSourceTexture*(const RE::BSFixedString*);
		static REL::Relocation<CreateTexture2D*> createTexture{ REL::RelocationID(75511, 77303) };
		static REL::Relocation<CreateUav*> createUav{ REL::RelocationID(75533, 77330) };
		static REL::Relocation<MakeSourceTexture*> makeSourceTexture{ REL::RelocationID(69335, 70717) };
		auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		if (!renderer)
			return;
		const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(size) * size * 4, 0);
		auto* texture = createTexture(renderer, size, size, zeros.data(), D3D11_USAGE_DEFAULT, DXGI_FORMAT_R8G8B8A8_UNORM, true);
		if (!texture) {
			logger::warn("[ORG] ImageSpace: the flow map could not be made; it is left for the engine to make");
			return;
		}
		createUav(renderer, texture, DXGI_FORMAT_R8G8B8A8_UNORM);
		const RE::BSFixedString name{ "FlowMap" };
		auto* source = makeSourceTexture(&name);
		if (!source)
			return;
		source->IncRefCount();
		source->rendererTexture = texture;
		FlowMapSlot() = source;
		logger::info("[ORG] ImageSpace: made the water's flow map ({0}x{0}) for the flow copies' pass", size);
	}

	ID3D11Texture2D* FlowMapTexture()
	{
		auto* map = FlowMap();
		return map && map->texture ? static_cast<ID3D11Texture2D*>(map->texture) : nullptr;
	}

	void PublishFlowMap()
	{
		auto* map = FlowMap();
		const auto import = FlowMapImport();
		if (!map || !import || !PublishedResources::PublishImport(kFlowMapId, import, Tripwire::Unwrap(map->resourceView))) {
			logger::warn("[ORG] ImageSpace: the flow map is not published; the water's draws import its view");
			return;
		}
		IS().publishedFlowMap = FlowMapTexture();
	}

	FrameAnchors::Texture ImportOf(std::int32_t a_name)
	{
		if (a_name < 0 || (a_name & kLatchSourceInput))
			return nullptr;
		if (a_name & kFlowMapOutput)
			return FlowMapImport();
		if (a_name & kHdrSceneOutput)
			return ORGHDRDisplay::Get().GraphOf(ChainHdrTarget());
		const auto index = IndexOfName(a_name);
		if (a_name & kDefaultTextureInput) {
			auto* texture = DefaultTextureOf(index);
			return texture ? FrameAnchors::ImportTexture(fmt::format("cs.d3d11.engine.default-texture.{}", index), { .texture = static_cast<ID3D11Texture2D*>(texture->texture), .srv = texture->resourceView, .immutable = true }) : nullptr;
		}
		if (a_name & kDepthInput)
			return FrameAnchors::EngineTexture(FrameAnchors::Depth(index));
		if (a_name & kCubeInput)
			return FrameAnchors::EngineTexture(FrameAnchors::Cubemap(index));
		return FrameAnchors::EngineTexture(FrameAnchors::Colour(index));
	}

	rhi::Format RtvFormatOf(std::int32_t a_name, const FrameAnchors::Texture& a_import)
	{
		if (a_name >= 0 && (a_name & kHdrSceneOutput))
			return a_import ? a_import.Format() : rhi::Format::Unknown;
		const auto& targets = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets;
		if (auto* rtv = targets[IndexOfName(a_name)].RTV) {
			D3D11_RENDER_TARGET_VIEW_DESC view{};
			rtv->GetDesc(&view);
			return rhi::helpers::ToRHI(view.Format);
		}
		return a_import ? a_import.Format() : rhi::Format::Unknown;
	}

	bool FlowCopyBound() { return IsFlowMapUav(CS_ENGINE_READ(ShadowState, BoundState, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData().CSUAV[0]); }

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
			return RasterProgram::Desc{ .pixelSource = "Upscaling/CopyHudlessPS.hlsl",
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
		if (!ShaderOf(a_spec.key.effect))
			return;
		if (a_spec.key.compute) {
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
		// The cases below that leave a pass out are states not reached yet. The engine shape counts the effects and blend states
		// the engine has made, and a publish rebuilds every graph, so a later build has the pass. Until then the engine cannot
		// draw the effect either, or the step's draw is a NoPass tap error.
		if (!ShaderOf(spec.key.effect)) {
			logger::info("[ORG] ImageSpace: {}: the engine has not made its effect yet; its pass is left out of this build", spec.name);
			return nullptr;
		}
		// The engine fills its blend and depth-stencil tables after Setup, so read them here.
		if (!spec.key.compute) {
			std::string error;
			if (!StatesKnown(spec, error)) {
				logger::info("[ORG] ImageSpace: {}: its blend or depth-stencil state has no ORG form at the graph's build ({}); its pass is left out", spec.name,
					error);
				return nullptr;
			}
		}
		std::array<std::uint32_t, kMaxSlots> samplers{};
		for (std::uint32_t slot = 0; slot < effect.samplers; ++slot) {
			if (!SlotRead(spec, slot))
				continue;
			samplers[slot] = SamplerFor(spec.key.address[slot], spec.key.filter[slot]);
			if (samplers[slot] == UINT32_MAX) {
				RenderGraph::Fatal("ImageSpace", fmt::format("{}: sampler {} (address {}, filter {}) could not be made", spec.name, slot,
														 spec.key.address[slot], spec.key.filter[slot]));
			}
		}
		// Never built here. The spec read it from its build's revision, and its clients registered once it was built.
		const std::shared_ptr<const RasterProgram> raster = spec.key.compute ? nullptr : spec.raster;
		const std::shared_ptr<const ComputeProgram> compute = spec.key.compute ? spec.compute : nullptr;
		if (!raster && !compute) {
			logger::error("[ORG] ImageSpace: {} has no program (its effect or states were not known when its spec was made); its pass is left out of the graph",
				spec.name);
			return nullptr;
		}
		// Resource list order: shared constants, t0.., s0.., u0.., constants location.
		std::vector<AnchorPasses::Bind> bindings;
		bindings.push_back(AnchorPasses::Bind::Shared());
		// A latched slot is read by heap index and has no SRV entry.
		const auto latched = LatchedSlots(spec.key.effect, spec.permutation);
		for (std::uint32_t slot = 0; slot < effect.slots; ++slot)
			if (!(latched & (1u << slot)))
				bindings.push_back(spec.inputs[slot] ? AnchorPasses::Bind::Srv(spec.inputs[slot], MipOfName(spec.key.inputs[slot])) : AnchorPasses::Bind::Unused());
		for (std::uint32_t slot = 0; slot < effect.samplers; ++slot)
			bindings.push_back(SlotRead(spec, slot) ? AnchorPasses::Bind::Handle(samplers[slot]) : AnchorPasses::Bind::Unused());
		if (ListsSkyTransmittance(effect)) {
			std::string missing;
			if (!SkyTransmittanceBind(spec.key.effect, bindings, missing)) {
				logger::info("[ORG] ImageSpace: {}: {} is not published (its feature's ORG path is off or has not run yet); its pass is left out until it is", spec.name, missing);
				return nullptr;
			}
		}
		if (effect.features) {
			std::string missing;
			if (!FeatureBinds(spec.key.effect, bindings, missing)) {
				logger::info("[ORG] ImageSpace: {}: {} is not published (its feature's ORG path is off or has not run yet); its pass is left out until it is", spec.name, missing);
				return nullptr;
			}
		}
		if (effect.compute) {
			const std::array<std::pair<FrameAnchors::Texture, std::int32_t>, 3> uavs{ { { spec.output, spec.key.output }, { spec.output1, spec.key.output1 },
				{ spec.output2, spec.key.output2 } } };
			for (std::uint32_t u = 0; u < effect.targets && u < uavs.size(); ++u) {
				if (!uavs[u].first)
					RenderGraph::Fatal("ImageSpace", fmt::format("{}: its effect writes {} UAVs and its step names no u{}", spec.name, effect.targets, u));
				bindings.push_back(AnchorPasses::Bind::Uav(uavs[u].first, MipOfName(uavs[u].second)));
			}
		}
		bindings.push_back(AnchorPasses::Bind::Latch(spec.entry * kLatchStride));
		if (latched)
			bindings.push_back(AnchorPasses::Bind::Latch(spec.entry * kLatchStride + static_cast<std::uint32_t>(sizeof(ConstantsAt))));
		AnchorPasses::Builder builder(Anchor::ImageSpace, a_clientId, static_cast<std::int32_t>(spec.entry), a_latch, a_gate);
		if (effect.compute) {
			AnchorPasses::Dispatch dispatch{};
			dispatch.name = spec.name;
			dispatch.program = compute;
			dispatch.bindings = std::move(bindings);
			dispatch.gate = spec.entry;
			// The engine's draw: it runs only when the engine makes it, whatever later draws read.
			dispatch.mayNotWrite = true;
			builder.Add(std::move(dispatch));
		} else {
			AnchorPasses::Draw draw{};
			draw.name = spec.name;
			draw.program = raster;
			draw.bindings = std::move(bindings);
			draw.target = spec.output;
			draw.mip = MipOfName(spec.key.output);
			if (spec.output1)
				draw.extraTargets.push_back(spec.output1);
			if (spec.output2)
				draw.extraTargets.push_back(spec.output2);
			const auto mip = MipOfName(spec.key.output);
			const auto shift = mip == AnchorPasses::kAllMips ? 0u : mip;
			bool exact = false;
			if (!RenderAreaOf(spec.key, (std::max)(spec.width >> shift, 1u), (std::max)(spec.height >> shift, 1u), draw.viewport, exact))
				RenderGraph::Fatal("ImageSpace", fmt::format("{}: its viewport is outside its output", spec.name));
			if (!exact)
				draw.dynamicViewport = ViewportOf(spec.key);
			if (spec.key.scissored) {
				const auto& rect = spec.key.scissor;
				draw.scissor = rhi::ScissorRect{ .x = rect[0],
					.y = rect[1],
					.width = static_cast<std::uint32_t>((std::max)(rect[2] - rect[0], 0)),
					.height = static_cast<std::uint32_t>((std::max)(rect[3] - rect[1], 0)) };
			}
			if (spec.depth) {
				bool writes = false;
				rhi::DepthStencilState depth{};
				DepthStateFor(std::get<5>(KeyOf(spec)), depth, &writes);
				draw.depth = spec.depth;
				draw.depthReadOnly = !writes;
				draw.stencilReference = spec.key.stencilRef;
			}
			draw.load = rhi::LoadOp::Load;
			draw.gate = spec.entry;
			// The engine's draw: it runs only when the engine makes it, whatever later draws read.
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
		const org::RunRef run = RenderGraphRuntime::Get().Host()->CurrentRun();
		// Batches of the same run share one list. A new run of the index drops the previous one's.
		std::shared_ptr<std::vector<std::shared_ptr<const void>>> held;
		for (const auto& pending : a_batch)
			if (pending.source) {
				if (!held) {
					const auto earlier = state.heldSources.Find(run);
					held = earlier ? std::make_shared<std::vector<std::shared_ptr<const void>>>(*earlier) : std::make_shared<std::vector<std::shared_ptr<const void>>>();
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
		if (frame % 1000 == 0) {
			const auto& native = NativeSteps::Get();
			logger::info("[ORG] ImageSpace native: {} steps staged natively, {} declined", native.taken, native.declined);
		}
		// Last frame's post segments were submitted at their end taps, so their constant chunks are no longer read.
		state.postKeep.clear();
	}

	float SnapToPixel(float a_value)
	{
		const float rounded = std::round(a_value);
		return std::abs(a_value - rounded) <= 1.0f / 64.0f ? rounded : a_value;
	}

	std::array<std::uint32_t, 6> OriginViewport(float a_width, float a_height)
	{
		return ViewportBits({ .width = SnapToPixel(a_width), .height = SnapToPixel(a_height), .minDepth = 0.0f, .maxDepth = 1.0f });
	}

	std::array<float, 4> RenderViewportOf(const Spec& a_spec)
	{
		const auto mip = MipOfName(a_spec.key.output);
		const auto shift = mip == AnchorPasses::kAllMips ? 0u : mip;
		const float width = static_cast<float>((std::max)(a_spec.width >> shift, 1u));
		const float height = static_cast<float>((std::max)(a_spec.height >> shift, 1u));
		const auto* graphics = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
		if (!graphics)
			return { 1.0f, 1.0f, 0.0f, 0.0f };
		const auto& data = graphics->GetRuntimeData();
		// A StepArea::Dynamic step draws the whole output while dynamic resolution is locked, as UpdateViewPort(0, 0, false) gives it,
		// and when its native step reads the image unscaled (NativePost's dynamicViewport).
		if (a_spec.followsLock && (data.dynamicResolutionLock != 0 || StepSource::WholeOutput()))
			return { 1.0f, 1.0f, 0.0f, 0.0f };
		const float x = std::clamp(SnapToPixel(width * data.dynamicResolutionWidthRatio), 1.0f, width);
		const float y = std::clamp(SnapToPixel(height * data.dynamicResolutionHeightRatio), 1.0f, height);
		return { x / width, y / height, 0.0f, 0.0f };
	}
}
