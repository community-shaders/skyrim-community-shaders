// Follows (AE 1.6.1170, SE 1.5.97) the world's masks AE 107141 / SE 100423, a menu scene's masks AE 52728 / SE 51856,
// BSUtilityShader::SetupTechnique AE 107759 / SE 100976 and SetupGeometry AE 107762 / SE 100979, the mask textures AE 107763 / SE 100980,
// the mask projections AE 107764 / SE 100981, and the descriptors AE 109050 and AE 109051 / SE 101730 and SE 101731.

#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"
#include "Features/LightLimitFix.h"
#include "Features/TerrainBlending/TerrainBlendingPasses.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Zones.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/PublishedResources.h"
#include "SceneRenderer/EngineAccess/Family/ProgramCache.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "ShaderCache.h"
#include "ShaderTools/LegacyGraphicsCompatibility.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/Runtime.h"

#include <rhi_helpers.h>

#include <cstring>
#include <format>

namespace DCLF::Features::ShadowMask::Native
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		using ::RenderGraph::Engine::Tripwire::Unwrap;
		using Flags = SIE::ShaderCache::UtilityShaderFlags;

		namespace Address
		{
			// AE, SE. std::uint32_t[4]: the write mode by mask channel.
			inline constexpr Engine::Offset kWorldBlend{ { 254901 }, { 304858 } };
			inline constexpr Engine::Offset kMenuBlend{ { 216241 }, { 270481 } };
		}

		// The same values on both runtimes.
		constexpr float kSplitCount = 4.0f;             // AE 255253 / SE 305513, the int 4: EndSplitDistances.y, StartSplitDistances.w
		constexpr float kNearParam = 1.0e8f;            // AE 208217 / SE 262344: ShadowLightParam.z for a light with +0x63 clear
		constexpr float kBiasFactor = 0.00025f;         // AE 255329 / SE 305660
		constexpr float kSecondBiasAe = 8.333334e-05f;  // AE 255328: SE multiplies kBiasFactor by kThird instead
		constexpr float kThird = 0.33333334f;           // SE 247774

		// The rows of PS b0 and PS b2 (Utility.hlsl's packoffsets).
		constexpr std::uint32_t kVPOSOffset = 0, kShadowSampleParam = 1, kEndSplits = 2, kStartSplits = 3, kFocusFade = 4;
		constexpr std::uint32_t kAlphaTestRef = 2, kShadowLightParam = 3, kFocusShadowMapProj = 4, kShadowMapProj = 16;
		constexpr std::uint32_t kFocusMaps = 4;
		// The main depth's stencil and the focus maps.
		constexpr std::uint32_t kStencilSlot = 5, kFocusMapSlot = 6;

		using Shadows::Native::LightKind;

		/** @brief The light's raw Utility technique: the engine's less 0x2B. */
		std::uint32_t TechniqueOf(View a_view, const Light& a_light, bool a_focusTargets)
		{
			if (a_view == View::World && a_light.kind == LightKind::Directional)
				return (a_focusTargets ? 0x2100u : 0x2000u) | 0x200002u;
			std::uint32_t bits = 0;
			if (a_light.kind == LightKind::Frustum)
				bits = a_view == View::World && a_light.drawFocusShadows ? 0x400100u : 0x400000u;
			else
				bits = a_light.omni ? 0x1000000u : 0x800000u;
			return bits | 0x2002u;
		}

		/**
		 * @brief AE 109051: the pixel descriptor of a mask technique, with the filter's bits at 17-20. SE and AE 1.6 read the filter global as a
		 * mask of the first three. AE 1.7 reads it as a number: 1-4 set one of the four, any other value none.
		 */
		std::uint32_t PixelDescriptorOf(std::uint32_t a_raw, std::uint32_t a_filterBits)
		{
			const std::uint32_t d = (a_raw & 0x1E00100u) | 0x2002u;
			if (Util::Runtime::Running() == Util::Runtime::Game::Ae17104)
				return a_filterBits - 1u < 4u ? d | (0x20000u << (a_filterBits - 1u)) : d;
			return d | ((a_filterBits & 7u) << 17);
		}

		void Row(float (*a_rows)[4], std::uint32_t a_row, float a_x, float a_y, float a_z, float a_w)
		{
			a_rows[a_row][0] = a_x;
			a_rows[a_row][1] = a_y;
			a_rows[a_row][2] = a_z;
			a_rows[a_row][3] = a_w;
		}

		/**
		 * @brief The first a_count rows of a light map's projection (AE 107764): the matrix with its translation row moved by a_adjust, transposed.
		 * The sums keep the engine's order.
		 */
		void Projection(const float* a_m, const RE::NiPoint3& a_adjust, bool a_cascade, float (*a_rows)[4], std::uint32_t a_count)
		{
			float m[16];
			std::memcpy(m, a_m, sizeof(m));
			for (int j = 0; j < 4; ++j) {
				// The cascade loop adds the translation last; the single map's sums y, x, z (both as the engine compiles them).
				m[12 + j] = a_cascade ? m[12 + j] + ((a_adjust.x * m[j] + a_adjust.y * m[4 + j]) + a_adjust.z * m[8 + j]) :
				                        m[12 + j] + a_adjust.y * m[4 + j] + a_adjust.x * m[j] + a_adjust.z * m[8 + j];
			}
			for (std::uint32_t r = 0; r < a_count; ++r)
				for (std::uint32_t c = 0; c < 4; ++c)
					a_rows[r][c] = m[c * 4 + r];
		}

		Family::RefusalLog& StencilRefusals()
		{
			static Family::RefusalLog log("[DCLF] shadow mask: focus shadows are drawn without the focus targets' stencil");
			return log;
		}

		Family::RefusalLog& LeftOut()
		{
			static Family::RefusalLog log("[DCLF] shadow mask: a draw is left out until its program is built");
			return log;
		}

		struct ProgramInputs
		{
			ID3D11BlendState* blend = nullptr;
			ID3D11RasterizerState* raster = nullptr;
			std::uint32_t technique = 0;
			bool sceneShadows = false;
			std::uint32_t filterBits = 0;
			std::uint32_t colourFormat = 0;
			bool operator==(const ProgramInputs&) const = default;
		};

		struct CachedProgram
		{
			ProgramInputs inputs;
			Family::ProgramKey key;
			std::shared_ptr<const void> program;
			std::uint64_t vertexDesc = 0;  // the screen quad's vertex shader's
		};

		// The inputs come from fixed engine tables, so only a changed target format makes new entries. Render thread.
		Family::ProgramCache<CachedProgram, 64> s_programs;

		std::uint32_t FormatOf(ID3D11RenderTargetView* a_rtv)
		{
			static ID3D11RenderTargetView* view = nullptr;
			static std::uint32_t format = 0;
			if (a_rtv != view) {
				view = a_rtv;
				format = 0;
				if (a_rtv) {
					D3D11_RENDER_TARGET_VIEW_DESC desc{};
					a_rtv->GetDesc(&desc);
					format = static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
				}
			}
			return format;
		}

		/** @brief What every light of a batch reads alike. */
		struct Frame
		{
			View view = View::World;
			State* state = nullptr;
			const RE::BSShader* shader = nullptr;
			const Family::TriShape* quad = nullptr;
			std::uint32_t quadTriangles = 0;
			RE::NiPoint3 adjust;
			bool haveCamera = false;
			float nearPlane = 0.0f, farPlane = 0.0f;  // the world camera's frustum: RenderShadowMasks' camera
			const Shadows::Native::SunSplits* sun = nullptr;
			const Shadows::Native::MaskSettings* settings = nullptr;
			float vposX = 0.0f, vposY = 0.0f;
			std::uint32_t colourFormat = 0;
			const std::uint32_t* writeTable = nullptr;
			Family::Viewport viewport;

			bool Read(View a_view, const Shadows::Native::MaskSettings& a_settings, const Shadows::Native::SunSplits& a_sun, const RE::NiPoint3* a_menuEye,
				std::string& a_why)
			{
				view = a_view;
				state = globals::state;
				shader = CS_ENGINE_READ(Shaders, RE::BSUtilityShader::GetSingleton());
				// The ImageSpace manager's screen quad (+0x48), which never changes.
				static RE::BSGeometry* screenQuad = nullptr;
				if (!screenQuad)
					if (auto* ism = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton()))
						screenQuad = Engine::At<RE::BSGeometry*>(ism, 0x48);
				if (!state || !shader || !screenQuad || screenQuad->GetType().get() != RE::BSGeometry::Type::kTriShape) {
					a_why = "no CS state, utility shader or screen quad";
					return false;
				}
				quad = reinterpret_cast<const Family::TriShape*>(screenQuad->GetGeometryRuntimeData().rendererData);
				quadTriangles = static_cast<RE::BSTriShape*>(screenQuad)->GetTrishapeRuntimeData().triangleCount;
				if (a_menuEye) {
					// A menu has no cascades, so the camera's planes are not read.
					adjust = *a_menuEye;
				} else {
					// The camera RenderShadowMasks would set. AE 107764 takes a lighting offset off it while the scene's shadows are off, when the
					// world has no masks.
					const auto& eye = Snapshot::FrameCamera::Main().data.CameraPosAdjust;
					adjust = { eye.x, eye.y, eye.z };
					if (const auto& drawn = Snapshot::FrameCamera::View(); drawn.valid) {
						haveCamera = true;
						nearPlane = drawn.frustum.fNear;
						farPlane = drawn.frustum.fFar;
					}
				}
				sun = a_sun.light ? &a_sun : nullptr;
				settings = &a_settings;
				// The adopted revision's target. The engine's own size runs ahead of it at a resize and does not know the render size.
				const auto mask = ::RenderGraph::Frame::Vars::Adopted(::RenderGraph::Frame::Vars::EngineTargetShapes()).colours[kShadowMaskTarget];
				if (!mask.width || !mask.height) {
					a_why = "kSHADOW_MASK has no size";
					return false;
				}
				vposX = 1.0f / static_cast<float>(mask.width);
				vposY = 1.0f / static_cast<float>(mask.height);
				colourFormat = FormatOf(REX::W32::AsReal(CS_ENGINE_READ(Renderer, globals::game::renderer)->GetRuntimeData().renderTargets[kShadowMaskTarget].RTV));
				if (!colourFormat) {
					a_why = "no shadow mask target";
					return false;
				}
				writeTable = reinterpret_cast<const std::uint32_t*>(REL::Offset(a_view == View::World ? Address::kWorldBlend : Address::kMenuBlend).address());
				viewport = a_menuEye ? Family::MenuViewport(static_cast<std::int32_t>(kShadowMaskTarget), -1, 1) :
				                       Family::FrameViewport(static_cast<std::int32_t>(kShadowMaskTarget), -1, 1);
				return true;
			}
		};

		/** @brief SetupTechnique's PS b0 rows for a mask technique (bit 21: the cascaded light). */
		bool TechniqueRows(const Frame& a_frame, std::uint32_t a_technique, float a_slice, DrawConstants& a_c, std::string& a_why)
		{
			auto* rows = a_c.psTechnique;
			const auto& settings = *a_frame.settings;
			Row(rows, kVPOSOffset, a_frame.vposX, a_frame.vposY, 0.0f, 0.0f);
			for (std::uint32_t i = 0; i < settings.focusCount; ++i)
				rows[kFocusFade][i] = settings.focusFade[i];
			const float sampleScale = settings.poisson / settings.resolution;
			// AE 107759 takes the Poisson radius for filters 2 and 3, and on AE 1.7 for 4 as well.
			const bool poisson = settings.filterMode - 2u < (Util::Runtime::Running() == Util::Runtime::Game::Ae17104 ? 3u : 2u);
			if (!(a_technique & 0x200000u)) {
				rows[kEndSplits][0] = a_slice;
				rows[kEndSplits][1] = kSplitCount;
				rows[kStartSplits][3] = kSplitCount;
				if (poisson) {
					rows[kShadowSampleParam][2] = sampleScale;
					rows[kShadowSampleParam][3] = settings.poisson * sampleScale;
				}
				return true;
			}
			const auto* sun = a_frame.sun;
			if (!sun || !a_frame.haveCamera) {
				a_why = "a cascaded mask with no sun light or camera";
				return false;
			}
			const auto count = sun->maps;
			if (count == 0 || count > 3) {
				a_why = std::format("a sun light with {} cascades", count);
				return false;
			}
			const float nearPlane = a_frame.nearPlane;
			const float farPlane = a_frame.farPlane;
			const float a = farPlane * nearPlane;
			const float b = farPlane - nearPlane;
			for (std::uint32_t i = 0; i < count; ++i) {
				const float end = sun->end[i];
				rows[kEndSplits][i] = (end * farPlane - a) / (end * b);
				const float start = sun->start[i];
				rows[kStartSplits][i] = (start * farPlane - a) / (start * b);
			}
			rows[kEndSplits][2] = rows[kEndSplits][count - 1];
			rows[kEndSplits][3] = static_cast<float>(count);
			rows[kStartSplits][3] = kSplitCount;
			if (poisson)
				rows[kShadowSampleParam][2] = rows[kShadowSampleParam][3] = sampleScale;
			return true;
		}

		/** @brief SetupGeometry's PS b2 rows for a mask technique: the projections, the biases and the light's parameters. */
		void GeometryRows(const Frame& a_frame, const Light& a_light, std::uint32_t a_technique, DrawConstants& a_c)
		{
			auto* rows = a_c.psGeometry;
			const auto& descriptors = a_light.descriptors;
			// AE 107764: a directional light has a 4x3 map per cascade.
			const bool cascades = a_light.kind == LightKind::Directional;
			if (cascades) {
				const auto count = (std::min)(a_light.maps, 3u);
				for (std::uint32_t i = 0; i < count && i < descriptors.size(); ++i)
					Projection(descriptors[i].lightTransform.data(), a_frame.adjust, true, rows + kShadowMapProj + i * 3, 3);
			} else if (!descriptors.empty()) {
				Projection(descriptors[0].lightTransform.data(), a_frame.adjust, false, rows + kShadowMapProj, 4);
			}
			if (a_light.drawFocusShadows)
				for (std::uint32_t i = 0; i < a_light.focus.size() && i < kFocusMaps; ++i)
					Projection(a_light.focus[i].lightTransform.data(), a_frame.adjust, true, rows + kFocusShadowMapProj + i * 3, 3);
			const auto& settings = *a_frame.settings;
			const float bias = a_light.biasScale;
			const float secondBias = Engine::Running() == Engine::Runtime::Se1597 ? bias * kBiasFactor * kThird : bias * kSecondBiasAe;
			rows[kAlphaTestRef][1] = bias * kBiasFactor * (cascades ? settings.sunBiasScale : 1.0f) * settings.biasScale;
			rows[kAlphaTestRef][2] = secondBias * settings.secondBiasScale * settings.biasScale;
			rows[kShadowLightParam][2] = a_light.farFlag ? settings.farParam : kNearParam;
			if (a_technique & 0x1800000u)
				rows[kShadowLightParam][0] = a_light.hasNiLight ? a_light.radius : 0.0f;
			else if (a_technique & 0x400000u)
				rows[kShadowLightParam][0] = a_light.spotFalloff;
		}

		PassResult BuildLight(const Frame& a_frame, const Light& a_light, Run& a_run, Draw& a_draw, std::string& a_why)
		{
			const auto fail = [&](std::string a_reason) {
				a_why = std::move(a_reason);
				return PassResult::Failed;
			};
			const auto technique = TechniqueOf(a_frame.view, a_light, a_frame.settings->focusTargets);
			if (a_light.descriptors.empty())
				return fail("a shadow light with no shadow map");
			const auto mask = a_light.maskIndex;
			static_assert(LightSelection::kMaxLights == 4);  // one light to each of the mask's channels
			if (mask > 3)
				return fail(std::format("a shadow light on mask channel {}", mask));

			auto& c = a_draw.constants;
			const float slice = static_cast<float>(static_cast<std::int32_t>(a_light.descriptors[0].slice));
			if (!TechniqueRows(a_frame, technique, slice, c, a_why))
				return PassResult::Failed;
			GeometryRows(a_frame, a_light, technique, c);

			const auto& settings = *a_frame.settings;
			// The engine's modes: the write mode of the light's channel, back faces culled, a depth bias and, for a local light, the scissor.
			const ProgramInputs inputs{ .blend = Pipeline::EngineBlendState(0, 0, a_frame.writeTable[mask], 0),
				.raster = Pipeline::EngineRasterState(0, 1, 1, (technique & 0x200000u) ? 0u : 1u),
				.technique = technique,
				.sceneShadows = settings.sceneShadows,
				.filterBits = settings.filterBits,
				.colourFormat = a_frame.colourFormat };
			const auto* cached = s_programs.Find(ShadowMaskDraws::Programs().Epoch(), inputs);
			if (!cached) {
				CachedProgram entry{ .inputs = inputs };
				const std::uint32_t vertexDescriptor = VertexDescriptorOf(technique, settings.sceneShadows);
				std::uint32_t pixelDescriptor = PixelDescriptorOf(technique, settings.filterBits);
				if (LegacyGraphicsCompatibility::IsLegacyVersion())
					pixelDescriptor = LegacyGraphicsCompatibility::NormalizeLegacyUtilityDescriptor(pixelDescriptor);
				auto modifiedVertex = vertexDescriptor;
				a_frame.state->ModifyShaderLookup(*a_frame.shader, modifiedVertex, pixelDescriptor);
				entry.key.descriptor = pixelDescriptor;
				entry.key.defineStage = Family::DefineStage::Pixel;
				if (!Family::DescribeStates(entry.key, inputs.blend, nullptr, inputs.raster))
					return fail("a blend or rasterizer state with no description");
				entry.key.colourFormats[0] = a_frame.colourFormat;
				entry.vertexDesc = Family::VertexDescOf(*a_frame.shader, vertexDescriptor);
				bool building = false;
				entry.program = ShadowMaskDraws::Programs().Get(entry.key, &building);
				if (!entry.program) {
					a_why = std::format("descriptor {:#x}: {}", pixelDescriptor, building ? Family::kProgramBuilding : "its program cannot be built");
					return building ? PassResult::LeftOut : PassResult::Failed;
				}
				cached = &s_programs.Add(std::move(entry));
			}
			a_draw.key = cached->key;
			a_draw.program = cached->program;

			Family::Owners owners;
			Family::Geometry geometry;
			std::string detail;
			if (const auto result = Family::LatchGeometry(a_frame.quad, 0, a_frame.quadTriangles, cached->vertexDesc,
					D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, geometry, owners, &detail);
				result != Family::GeometryResult::Ok)
				return fail(std::format("the screen quad: {} {}", Family::ReasonOf(result), detail));
			c.vertexRef = geometry.vertexRef;
			c.indexRef = geometry.indexRef;
			c.vertexLayout[0] = static_cast<std::uint32_t>(geometry.layout);
			c.vertexLayout[1] = static_cast<std::uint32_t>(geometry.layout >> 32);
			c.vertexStride = geometry.stride;
			c.firstIndex = geometry.firstIndex;
			a_draw.indexCount = geometry.indexCount;

			// t2 the main depth (WRAP, POINT), the light's map in t4 (t3 when the filter has no bits) and its sampler. The ORG build
			// reads the map through t4's index either way. Other slots get a null view and the first sampler.
			auto& depths = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils;
			const auto target = static_cast<std::uint32_t>(a_light.descriptors[0].target);
			if (target >= RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL)
				return fail(std::format("a shadow map in depth target {}", target));
			std::array<ID3D11ShaderResourceView*, kSlots> views{};
			views[2] = Unwrap(depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
			views[4] = Unwrap(depths[target].depthSRV);
			// AE 107763: a light that draws focus shadows binds kSHADOWMAPS, which holds the focus maps from slice 4, at t6.
			const bool focus = a_light.drawFocusShadows && (technique & 0x100u);
			if (focus)
				views[kFocusMapSlot] = Unwrap(depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS].depthSRV);
			std::string unread;
			const auto readPublished = [&](std::uint32_t a_slot, std::string_view a_id) {
				const auto result = ShadowMaskDraws::Clients().ReadPublished(a_id, c.textures[a_slot], a_frame.view);
				if (result != Family::InputResult::Graph)
					unread = std::format("t{} holds '{}': {}", a_slot, a_id, Family::ReasonOf(result));
				return result == Family::InputResult::Graph;
			};
			for (std::uint32_t t = 0; t < kSlots; ++t) {
				// Terrain Blending's depth stands in for the main one.
				if (t == 2 && TerrainBlendingPasses::Get().StandsInForDepth()) {
					if (!readPublished(t, TerrainBlendingPasses::kBlendedDepthId))
						return fail(unread);
					continue;
				}
				auto* view = views[t];
				Util::Outcome failure;
				const auto slot = Family::SlotTexture(view, SlotKind(t), GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], owners, &failure);
				if (slot == Family::SlotResult::Published) {
					// A depth a graph pass writes is read by published id, so the graph orders the write before the masks.
					if (!readPublished(t, PublishedResources::ExportedId(view)))
						return fail(unread);
				} else if (slot != Family::SlotResult::Ok) {
					return fail(std::format("a texture it samples could not be imported: {}", GpuTextures::DescribeFailure(view, t, failure)));
				}
			}
			// t1, t3 and t7: Interior Sun's window entry maps of the three cascades, where the shadow epoch drew them this frame
			// (Common/WindowShadow.hlsli, UTILITY_ORG). Their null views read as none.
			if (a_light.kind == LightKind::Directional && Integrations::InteriorSun::WindowEntries::DrewThisFrame()) {
				constexpr std::array<std::uint32_t, Integrations::InteriorSun::WindowEntries::kCascades> kEntrySlots{ 1, 3, 7 };
				for (std::uint32_t e = 0; e < kEntrySlots.size(); ++e)
					if (!readPublished(kEntrySlots[e], Integrations::InteriorSun::WindowEntries::kEntryIds[e]))
						return fail(unread);
			}
			// t5: the main depth's stencil, which holds each focus target's index + 1 where its marks were drawn. It is read through the published
			// main depth, since t2 may hold another depth (Terrain Blending's). Without it no pixel takes the focus maps.
			if (focus) {
				std::uint32_t stencil = 0;
				std::string why;
				if (ShadowMaskDraws::ReadMainStencil(a_frame.view, stencil, why))
					c.textures[kStencilSlot] = stencil;
				else
					StencilRefusals().Report(why);
			}
			// s4 compares (filter 4) when the filter has bits. SetupGeometry then leaves s3 alone, which holds the default sampler (address 0,
			// anisotropic) that the ORG build's filter-0 path reads. Without bits s3 is POINT.
			const bool comparison = settings.filterBits != 0;
			for (std::uint32_t s = 0; s < kSlots; ++s) {
				std::uint32_t filter = 0;
				if ((s == 4 && comparison) || (s == kFocusMapSlot && focus))
					filter = 4;
				else if (s == 3 && comparison)
					filter = 3;
				c.samplers[s] = Family::SlotSampler(0, filter, owners);
				if (c.samplers[s] == GpuTextures::kInvalid)
					return fail("its sampler modes have no graph sampler");
			}
			a_draw.viewport = a_frame.viewport;
			for (auto& owner : owners)
				if (owner)
					a_run.owners.push_back(std::move(owner));
			return PassResult::Drawn;
		}
	}

	std::uint32_t VertexDescriptorOf(std::uint32_t a_raw, bool a_sceneShadows)
	{
		std::uint32_t d = a_raw & 0xF7E5FF9Fu;
		if (a_sceneShadows && (a_raw & 0x1E00000u) && (Engine::Running() == Engine::Runtime::Se1597 || (d & 0x2000u)))
			d = (a_raw & 0x1E00000u) | 0x2002u;
		if ((d & 0x14000u) != 0x14000u && ((d & 0x20004000u) == 0x4000u || (d & 0x1E02000u) == 0x2000u) && !(d & 0x80u) && (d & 0x14000u) != 0x10000u)
			d &= 0xDFFFE1E4u;
		return d;
	}

	/**
	 * @brief Whether nothing reads a_light's channel of the world's mask. Light Limit Fix looks a light with a cached map up there. Only
	 * the first channel has other readers, which take it for the sun's: Lighting while passes have ShadowDir, and grass outdoors. Without
	 * a sun the first channel can be a local light's, and those readers then see that light's shadow.
	 */
	static bool MaskUnread(const Light& a_light)
	{
		if (a_light.kind == LightKind::Directional || !globals::features::lightLimitFix.LitFromLocalShadowCache(a_light.light))
			return false;
		const auto& globals = SceneRenderer::FrameGlobals::Current();
		return a_light.maskIndex != 0 || (globals.interior && globals.noSunShadowDir && !globals.sunlitInterior);
	}

	bool Build(View a_view, Run& a_run, std::span<const Light> a_lights, const Shadows::Native::MaskSettings& a_settings, const Shadows::Native::SunSplits& a_sun,
		std::string& a_why, const RE::NiPoint3* a_menuEye, std::uint32_t* a_leftOut)
	{
		DCLF_ZONE("CS.DCLF.ShadowMask.Build");
		Frame frame;
		if (!frame.Read(a_view, a_settings, a_sun, a_menuEye, a_why))
			return false;
		for (const auto& light : a_lights) {
			if (!light.maps) {
				a_why = "a shadow light with no maps";
				return false;
			}
			if (a_view == View::World && (!Shadows::Native::DrewMaps(light.light) || MaskUnread(light)))
				continue;
			Draw draw{};
			std::string why;
			switch (BuildLight(frame, light, a_run, draw, why)) {
			case PassResult::Drawn:
				a_run.draws.push_back(std::move(draw));
				break;
			case PassResult::LeftOut:
				LeftOut().Report(PassResult::LeftOut, why);
				if (a_leftOut && light.maskIndex < 4)
					*a_leftOut |= 1u << light.maskIndex;
				break;
			case PassResult::Failed:
				a_why = std::move(why);
				return false;
			}
		}
		return true;
	}

	const RE::ShadowSceneNode* MenuSceneNode()
	{
		return CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode[1];
	}

	Shadows::Native::SunSplits ReadSun()
	{
		auto* node0 = CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode[0];
		return Shadows::Native::ReadSun(node0 ? reinterpret_cast<const RE::BSShadowLight*>(node0->GetRuntimeData().sunShadowDirLight) : nullptr);
	}

	bool DrawsSun(std::span<const Light> a_lights)
	{
		return std::ranges::any_of(a_lights, [](const Light& a_light) {
			return a_light.kind == LightKind::Directional && !a_light.descriptors.empty() && a_light.descriptors[0].target == RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM &&
			       Shadows::Native::DrewMaps(a_light.light);
		});
	}
}
