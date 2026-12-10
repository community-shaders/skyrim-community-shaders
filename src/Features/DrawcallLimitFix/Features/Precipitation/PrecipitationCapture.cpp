// Engine-side hooks for the precipitation family. DrawTriShape latches an ENVCUBE draw and runs the anchor's pass for it at once,
// at its place in the grouped alphas. Render thread.
// A draw the family cannot take reaches the engine with nobody vouching for it. Its reason is logged once.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Engine/ShellState.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuResources.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PrecipitationOcclusion.h"

#include "Deferred.h"
#include "Features/RainRefraction.h"
#include "Globals.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Pipeline/Descriptions.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/PublishedResources.h"
#include "State.h"
#include "Utils/Logging.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		using ::RenderGraph::Engine::Tripwire::Unwrap;
		using Stage = Family::Constants::Stage;
		using Kind = GpuTextures::ViewKind;

		static_assert(sizeof(Deferred::DirectionalShadowLightData) == Water::kDirectionalShadowBytes, "t98's record");
		static_assert(sizeof(RainRefraction::PerFrame) == sizeof(DrawConstants::rainRefraction), "RainRefractionSettings' layout");

		// Light Limit Fix's strict lights at PS b3, bound once a frame by CS.
		constexpr std::uint32_t kStrictLightSlot = 3;

		/** @brief The inherent refusals, each logged once per reason. */
		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] precipitation: the engine draws");
			return log;
		}

		/** @brief The last uploaded directional shadow record. A frame with no sun shadow light keeps it, as t98 keeps its buffer. */
		Deferred::DirectionalShadowLightData& DirectionalShadow()
		{
			static Deferred::DirectionalShadowLightData record{};
			return record;
		}

		std::uint32_t FormatOf(ID3D11RenderTargetView* a_rtv)
		{
			if (!a_rtv)
				return 0;
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_rtv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		std::uint32_t FormatOf(ID3D11DepthStencilView* a_dsv)
		{
			if (!a_dsv)
				return 0;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_dsv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}
	}

	const char* ResolveRunHeaders(Run& a_run, DrawConstants& a_constants)
	{
		for (std::size_t h = 0; h <= Water::kHeaderRegisters.size(); ++h) {
			const bool raindrop = h == Water::kHeaderRegisters.size();
			const std::uint32_t reg = raindrop ? kRaindropRegister : Water::kHeaderRegisters[h];
			const Kind kind = raindrop ? Kind::Texture2D : Water::kHeaderKinds[h];
			Family::Header header;
			GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
			ID3D11ShaderResourceView* view = nullptr;
			const auto result = Family::ResolveHeader(reg, kind, GpuTextures::Tag(GpuTextures::Source::FamilyHeader, static_cast<std::uint32_t>(h)), header, a_run.owners,
				&failure, &view);
			if (result == Family::HeaderResult::Buffer) {
				// A D3D11 buffer, as on Light Limit Fix's D3D11 path, cannot be imported, so the precipitation stays the engine's.
				Refusals().Report(std::format("t{} is a D3D11 buffer the graph cannot read", reg), "turn on its feature's ORG path");
				return "a header is a D3D11 buffer";
			}
			if (result != Family::HeaderResult::Ok) {
				Refusals().Report(std::format("t{} could not be imported", reg), GpuTextures::DescribeFailure(view, reg, failure));
				return "a header could not be imported";
			}
			std::uint32_t index = header.index;
			if (!header.publishedId.empty()) {
				const auto read = PrecipitationDraws::ReadPublished(header.publishedId, index);
				if (read != Family::InputResult::Graph) {
					Refusals().Report(std::format("t{} holds '{}'", reg, header.publishedId), Family::ReasonOf(read));
					return "a header holds a published resource its client cannot read";
				}
			}
			if (raindrop)
				a_constants.raindropNormals = index;
			else
				a_run.headerIndices[h] = index;
		}
		return nullptr;
	}

	namespace
	{
		/**
		 * @brief Latches the draw the engine is about to make into a_run. Refractive rain uses Rain Refraction's own blend state.
		 * a_geometry(engine, geometry, owners, detail) latches the draw's geometry and returns null, else why it cannot.
		 * Returns null when latched, else why the engine must draw it.
		 */
		template <class GeometryLatch>
		const char* TryLatchDraw(Run& a_run, GeometryLatch&& a_geometry)
		{
			const auto& rss = CS_ENGINE_READ(ShadowState, CapturePoint, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
			const auto* vs = rss.currentVertexShader;
			const auto* ps = rss.currentPixelShader;
			const auto* state = globals::state;
			if (!vs || !ps || !state || !state->currentShader)
				return "no bound shader";
			const auto main = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			if (rss.cubeMapRenderTarget != static_cast<std::uint32_t>(-1))
				return "a cube face's draw";
			if (rss.depthStencil != main)
				return "a depth target other than kMAIN's";

			const auto engine = Pipeline::EngineDrawState::Latch();
			Draw draw{};
			const auto& engineTargets = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetRuntimeData().renderTargets;
			for (std::uint32_t i = 0; i < kMaxColours; ++i) {
				const auto target = static_cast<std::int32_t>(rss.renderTargets[i]);
				if (target < 0)
					break;
				const auto found = std::ranges::find(kTargets, target);
				if (i == 0 && target != kTargets[0]) {
					Refusals().Report(std::format("first colour target {}", target), "not kMAIN, the one first target the client imports");
					return "a colour target its client does not import";
				}
				// A second target the client does not import: write kMAIN alone, since Particle.hlsl's colour is what shows.
				if (found == kTargets.end()) {
					Refusals().Report(std::format("second colour target {} left bound", target), "drawn into kMAIN alone, its normal output dropped");
					break;
				}
				draw.colours[i] = static_cast<std::uint8_t>(found - kTargets.begin());
				draw.key.colourFormats[i] = FormatOf(engineTargets[target].RTV);
				if (!draw.key.colourFormats[i])
					return "a colour target with no format";
				draw.colourCount = i + 1;
			}
			if (draw.colourCount == 0)
				return "no colour target";
			// Particle.hlsl writes two outputs, so the engine's draw leaves any third target as it was, as seen on the river's water in rain.
			if (draw.colourCount == kMaxColours && static_cast<std::int32_t>(rss.renderTargets[kMaxColours]) >= 0) {
				static Util::ReasonLog extra("[DCLF] precipitation: a draw's targets past the pixel stage's two outputs are left out (the engine's draw leaves them as they were)");
				extra.Report(std::format("colour target {}", static_cast<std::int32_t>(rss.renderTargets[kMaxColours])));
			}
			const auto& depths = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetDepthStencilData().depthStencils;
			draw.key.depthFormat = FormatOf(depths[main].views[0]);
			if (!draw.key.depthFormat)
				return "no depth format";

			// Rain Refraction binds its own blend state on the context for refractive rain (ParticleShaderHacks).
			ID3D11BlendState* blend = Pipeline::EngineBlendState(engine.blendMode, engine.alphaToCoverage, engine.writeMode, engine.blendExtra);
			if (auto* refractive = globals::features::rainRefraction.RefractiveRainBlendState())
				blend = refractive;
			if (!Family::DescribeStates(draw.key, blend, Pipeline::EngineDepthStencilState(engine.depthMode, engine.stencilMode),
					Pipeline::EngineRasterState(engine.fill, engine.cull, engine.depthBias, engine.scissor)))
				return "a depth-stencil, blend or rasterizer state with no description";
			draw.stencilRef = engine.stencilRef;
			draw.key.descriptor = state->modifiedPixelDescriptor;
			draw.key.defineStage = Family::DefineStage::Pixel;

			auto& constants = draw.latch->constants;
			const auto use = Family::CaptureConstants();
			if (!use.Valid())
				return "the engine constants capture is not active";
			if (!Family::ConstantBytes(use, Stage::Vertex, 2))
				return "no vertex PerGeometry";
			Family::CopyRows(use, Stage::Vertex, 0, constants.vsTechnique, kVSTechniqueRows);
			Family::CopyRows(use, Stage::Vertex, 2, constants.vsGeometry, kVSGeometryRows);
			// Native: the rain emitter's projection is the capture's, from the game camera's eye, and the engine multiplied it by the
			// geometry's world, which is relative to the drawn eye. PrecipitationOcclusionWorldViewProj (rows 8 to 11) takes the
			// projection's move to the drawn eye in its translation column.
			if (::RenderGraph::Engine::Native::Active())
				if (const auto* occlusion = Snapshot::PrecipitationOcclusion::Current(); occlusion && occlusion->rainEmitter && occlusion->mask.valid) {
					const auto shift = Snapshot::PrecipitationOcclusion::DrawnShift(*occlusion);
					for (std::size_t i = 0; i < 4; ++i)
						constants.vsGeometry[kVSGeometryOcclusionRow + i][3] += shift[i];
				}
			Family::CopyRows(use, Stage::Pixel, 2, constants.psGeometry, kPSGeometryRows);
			Family::CopyConstants(use, Stage::Pixel, kStrictLightSlot, draw.latch->strictLights);
			auto& directionalShadow = DirectionalShadow();
			if (globals::deferred)
				globals::deferred->GetDirectionalShadowLightData(directionalShadow);
			std::memcpy(draw.latch->directionalShadow, &directionalShadow, Water::kDirectionalShadowBytes);
			const auto& frame = Snapshot::FrameCamera::Main().data;
			constants.projection[0] = frame.CameraProj.m[0][0];
			constants.projection[1] = frame.CameraProj.m[1][1];
			constants.projection[2] = frame.DynamicResolutionParams1.x;
			constants.projection[3] = frame.DynamicResolutionParams1.y;
			const auto& bufferDim = state->lastSharedData.BufferDim;
			constants.bufferDim[0] = bufferDim.x;
			constants.bufferDim[1] = bufferDim.y;
			constants.bufferDim[2] = bufferDim.z;
			constants.bufferDim[3] = bufferDim.w;
			const auto rain = globals::features::rainRefraction.GetCommonBufferData();
			std::memcpy(constants.rainRefraction, &rain, sizeof(constants.rainRefraction));
			const auto& permutation = state->permutationData;
			constants.descriptors[0] = permutation.VertexShaderDescriptor;
			constants.descriptors[1] = permutation.PixelShaderDescriptor;
			constants.descriptors[2] = permutation.ExtraShaderDescriptor;
			constants.descriptors[3] = permutation.ExtraFeatureDescriptor;
			constants.effectRadius = permutation.EffectRadius;

			draw.program = PrecipitationDraws::Program(draw.key, *state->currentShader);
			if (!draw.program)
				return "its ORG program cannot be built";

			// The geometry is read by device address. The run holds its leases until the GPU is done.
			Family::Owners owners;
			Family::Geometry geometry;
			std::string geometryDetail;
			if (const char* reason = a_geometry(engine, geometry, owners, geometryDetail)) {
				if (!geometryDetail.empty())
					Refusals().Report(std::format("a draw whose geometry is refused: {}", reason), geometryDetail);
				return reason;
			}
			constants.vertexRef = geometry.vertexRef;
			constants.indexRef = geometry.indexRef;
			constants.vertexLayout[0] = static_cast<std::uint32_t>(geometry.layout);
			constants.vertexLayout[1] = static_cast<std::uint32_t>(geometry.layout >> 32);
			constants.vertexStride = geometry.stride;
			constants.firstIndex = geometry.firstIndex;
			draw.indexCount = geometry.indexCount;

			// An empty slot reads zero, as on D3D11. A slot the techniques never sample gets a null view and the first sampler.
			for (std::uint32_t t = 0; t < kMaterialSlots; ++t) {
				const bool read = SlotRead(t);
				auto* view = read ? Unwrap(rss.PSTexture[t]) : nullptr;
				GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
				const auto slot = Family::SlotTexture(view, Kind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), constants.textures[t], owners, &failure);
				if (slot == Family::SlotResult::Published) {
					// An engine target a graph pass writes is read by published id, so the graph orders the write before the draw.
					const auto id = PublishedResources::ExportedId(view);
					const auto result = PrecipitationDraws::ReadPublished(id, constants.textures[t]);
					if (result != Family::InputResult::Graph) {
						Refusals().Report(std::format("t{} holds '{}'", t, id), Family::ReasonOf(result));
						return "a texture slot holds a published graph texture its client cannot read";
					}
				} else if (slot != Family::SlotResult::Ok) {
					Refusals().Report(std::format("texture t{} could not be imported", t), GpuTextures::DescribeFailure(view, t, failure));
					return "a texture it samples could not be imported";
				}
				constants.samplers[t] = read ? Family::SlotSampler(rss.PSTextureAddressMode[t].underlying(), rss.PSTextureFilterMode[t].underlying(), owners) :
				                               Family::SlotSampler(0, 0, owners);
				if (constants.samplers[t] == GpuTextures::kInvalid)
					return "its sampler modes have no graph sampler";
			}
			if (const char* reason = ResolveRunHeaders(a_run, constants)) {
				for (auto& owner : owners)
					if (owner)
						a_run.owners.push_back(std::move(owner));
				return reason;
			}

			// Native draws into the adopted revision's kMAIN, which the engine's viewport runs ahead of at a resize (decision 112).
			draw.viewport = Snapshot::FrameCamera::Owned() ? Family::FrameViewport(kTargets[0], static_cast<std::int32_t>(main), engine.depthBias) :
			                                                 Family::LatchViewport(engine.depthBias);

			for (auto& owner : owners)
				if (owner)
					a_run.owners.push_back(std::move(owner));
			a_run.draws.push_back(std::move(draw));
			return nullptr;
		}

		/** @brief Whether the family takes a BSParticleShader draw of an ENVCUBE technique now. */
		bool CanTakeDraw()
		{
			const auto* state = globals::state;
			if (!state || !state->currentShader || state->currentShader->shaderType.get() != RE::BSShader::Type::Particle ||
				!PrecipitationTechnique(state->currentPixelDescriptor))
				return false;
			if (!FrameAnchors::IsRenderOwner() || !PrecipitationDraws::Available())
				return false;
			Family::BeginBatch();
			return PrecipitationDraws::CanTake();
		}

		/** @brief Latches a draw whose geometry a_geometry latches, and has the anchor's pass draw it now. False leaves it to the engine. */
		template <class GeometryLatch>
		bool LatchAndSubmit(GeometryLatch&& a_geometry)
		{
			auto run = std::make_shared<Run>();
			if (const char* reason = TryLatchDraw(*run, std::forward<GeometryLatch>(a_geometry))) {
				Refusals().Report(std::format("a draw of technique {}: {}", globals::state->currentPixelDescriptor, reason));
				PrecipitationDraws::Keep(std::move(run->owners));
				return false;
			}
			return PrecipitationDraws::Submit(std::move(run));
		}

		/** @brief Latches an ENVCUBE BSParticleShader draw and has the anchor's pass draw it now. */
		bool TakeDraw(const Family::TriShape* a_shape, std::uint32_t a_start, std::uint32_t a_triangles)
		{
			if (!CanTakeDraw())
				return false;
			return LatchAndSubmit([&](const Pipeline::EngineDrawState& a_engine, Family::Geometry& a_out, Family::Owners& a_owners, std::string& a_detail) -> const char* {
				const auto* vs = CS_ENGINE_READ(ShadowState, CapturePoint, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData().currentVertexShader;
				const auto result = Family::LatchGeometry(a_shape, a_start, a_triangles, vs->vertexDesc, a_engine.topology, a_out, a_owners, &a_detail);
				return result == Family::GeometryResult::Ok ? nullptr : Family::ReasonOf(result);
			});
		}
	}

	void PreflightHooks()
	{
		if (!Enabled())
			return;
		HookSites::RequireKnown("DrawTriShape (the precipitation's draw)", Family::Address::kDrawTriShape.Known());
	}

	void InstallHooks()
	{
		if (!Family::AddDrawTaker("precipitation", &TakeDraw)) {
			logger::warn("[DCLF] precipitation: this runtime has no address for DrawTriShape; the precipitation stays the engine's");
			return;
		}
		Family::AddSetup("precipitation", [] { return PrecipitationDraws::Setup(); });
		logger::info("[DCLF] precipitation: hooks installed (the engine draw families' DrawTriShape taker)");
	}
}
