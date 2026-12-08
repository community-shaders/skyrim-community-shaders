// The effect particles in native: a shader effect's particle shader geometry (Precipitation.h). The game half takes each geometry
// under the engine's particle shader root into the frame ticket (TicketPart::EffectParticles): its quads, the property's values
// SetupGeometry reads, its world transform, alpha property and textures. The render half computes each draw's constants as
// BSParticleShader::SetupTechnique and SetupGeometry write them, and draws them with the precipitation family's client at the
// main pass's blended draw, where the engine's grouped alphas draw them. It reads only the ticket, CS's state and the renderer.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuResources.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "Deferred.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "RenderGraph/Engine/Buffers/EngineBuffers.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Native/RenderScene.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "RenderGraph/Engine/Pipeline/Descriptions.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/PublishedResources.h"
#include "State.h"
#include "Utils/Logging.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <memory>
#include <vector>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		using ::RenderGraph::Engine::Tripwire::Unwrap;
		using Kind = GpuTextures::ViewKind;

		namespace ParticleAddress
		{
			// The node every TESEffectShader's particle shader geometry hangs under (TESEffectShader AE 17325), updated by AE 17341.
			inline constexpr Engine::Offset kParticleRoot{ { 400800 }, { 514640 } };
			// SetupTechnique's ScaleAdjust: the render target manager's screen width and height, and a BSShaderManager::State scale.
			inline constexpr Engine::Offset kScreenWidth{ { 411453 }, { 524972 } };
			inline constexpr Engine::Offset kScreenHeight{ { 411454 }, { 524973 } };
			inline constexpr Engine::Offset kParticleScale{ { 391777 }, { 513786 } };
			// SetupGeometry's ColorScale factor (BSShaderManager::State VParams).
			inline constexpr Engine::Offset kVParams{ { 390973 }, { 513233 } };
			// The BSParticleShader singleton.
			inline constexpr Engine::Offset kParticleShader{ { 415316 }, { 528370 } };
			// BSGraphics::Renderer::MapDynamicBuffer and the renderer's 16-bit quad index list.
			inline constexpr Engine::Offset kMapDynamicBuffer{ { 77271 }, { 75484 } };
			inline constexpr Engine::Offset kQuadIndexBuffer{ { 411353 }, { 524734 } };
		}

		template <class T>
		T Field(const void* a_base, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::byte*>(a_base) + a_offset, sizeof(T));
			return value;
		}

		/** @brief The D3D11 view of a NiSourceTexture's renderer texture (+0x48, then +0x10), or null. */
		ID3D11ShaderResourceView* ViewOf(const void* a_texture)
		{
			if (!a_texture)
				return nullptr;
			const auto* renderer = Field<const std::byte*>(a_texture, 0x48);
			return renderer ? Unwrap(Field<ID3D11ShaderResourceView*>(renderer, 0x10)) : nullptr;
		}

		/** @brief The engine's 4x4 from a transform, less a position adjustment (FUN_1414aaf10): rows are the rotation's columns. */
		std::array<float, 16> MatrixOf(const RE::NiTransform& a_world, const float* a_adjust)
		{
			const auto& r = a_world.rotate.entry;
			const float s = a_world.scale;
			return { s * r[0][0], s * r[1][0], s * r[2][0], 0.0f,
				s * r[0][1], s * r[1][1], s * r[2][1], 0.0f,
				s * r[0][2], s * r[1][2], s * r[2][2], 0.0f,
				a_world.translate.x - a_adjust[0], a_world.translate.y - a_adjust[1], a_world.translate.z - a_adjust[2], 1.0f };
		}

		/** @brief D3DXMatrixMultiplyTranspose: transpose(a * b), b as the engine stores it. */
		void MultiplyTranspose(const std::array<float, 16>& a_a, const float* a_b, float* a_out)
		{
			for (int i = 0; i < 4; ++i)
				for (int j = 0; j < 4; ++j) {
					float sum = 0.0f;
					for (int k = 0; k < 4; ++k)
						sum += a_a[i * 4 + k] * a_b[k * 4 + j];
					a_out[j * 4 + i] = sum;
				}
		}

		/** @brief The frame values the draws share, taken with the ticket. */
		struct Globals
		{
			float scaleAdjust[2]{};  // SetupTechnique's VS b0 x and y
			float vParams = 0.0f;
		};

		/** @brief A frame's effect particles, taken once per game update (TicketPart::EffectParticles). */
		struct Captured
		{
			std::vector<EffectParticle> draws;
			Globals globals;
		};

		/** @brief Whether a_object and every ancestor up to the root are shown. */
		bool Shown(const RE::NiAVObject* a_object)
		{
			for (std::uint32_t depth = 0; a_object && depth < 64; a_object = a_object->parent, ++depth)
				if (a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					return false;
			return true;
		}

		/** @brief The game half (TicketPart::EffectParticles). Native only. */
		std::shared_ptr<const void> Capture()
		{
			// With CS_DCLF_PARTICLE_SHADER the glows are DCLF scene objects (Features/ParticleShader), drawn by the forward epoch.
			if (!::RenderGraph::Engine::Native::Active() || ParticleShader::Enabled())
				return nullptr;
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			auto* root = *reinterpret_cast<RE::NiNode* const*>(REL::Offset(ParticleAddress::kParticleRoot).address());
			if (!root)
				return nullptr;
			auto out = std::make_shared<Captured>();
			EffectParticleGlobals(out->globals.scaleAdjust, out->globals.vParams);
			if (!Shown(root))
				return out;
			for (const auto& child : root->GetChildren()) {
				auto* geometry = child ? child->AsGeometry() : nullptr;
				if (!geometry || geometry->GetType().underlying() != static_cast<std::uint8_t>(RE::BSGeometry::Type::kParticleShaderDynamicTriShape) ||
					!Shown(geometry))
					continue;
				EffectParticle draw;
				if (TakeEffectParticle(*geometry, draw))
					out->draws.push_back(std::move(draw));
			}
			static bool logged = false;
			if (!out->draws.empty() && !std::exchange(logged, true))
				logger::info("[DCLF] precipitation: the first frame ticket with effect particles ({} of the root's {} children)", out->draws.size(),
					root->GetChildren().size());
			return out;
		}

		/** @brief Why a native effect particles draw stays undrawn, logged once per reason. */
		Util::ReasonLog& NativeRefusals()
		{
			static Util::ReasonLog log("[DCLF] precipitation: an effect particles draw is not drawn in native", spdlog::level::warn);
			return log;
		}

		std::uint32_t TargetFormatOf(ID3D11RenderTargetView* a_rtv)
		{
			if (!a_rtv)
				return 0;
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_rtv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		std::uint32_t TargetFormatOf(ID3D11DepthStencilView* a_dsv)
		{
			if (!a_dsv)
				return 0;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_dsv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		/** @brief Copies a draw's quads into the dynamic ring and latches them with the quad index list. Null when latched, else why not. */
		const char* UploadQuads(const EffectParticle& a_draw, Family::Geometry& a_out, Family::Owners& a_owners)
		{
			const std::uint32_t count = static_cast<std::uint32_t>(a_draw.vertices.size() / kEffectParticleStride);
			if (count < 4)
				return "no vertices";
			auto* indexBuffer = *reinterpret_cast<ID3D11Buffer* const*>(REL::Offset(ParticleAddress::kQuadIndexBuffer).address());
			if (!indexBuffer)
				return "the renderer has no quad index list";
			auto& buffers = GpuResources::Frame();
			auto indices = buffers.Acquire(indexBuffer);
			if (!indices || !indices->buffer.ref)
				return "the quad index list could not be read";
			const std::uint32_t indexCount = (count >> 2) * 6;
			if (std::uint64_t(indexCount) * 2 > indices->buffer.size)
				return "more quads than the quad index list holds";
			// The engine's map: with the graph active it is the graph's upload ring, which its first map starts (native draws nothing
			// through the engine, so this may be that first map).
			using Map = void* (*)(void*, std::uint32_t, std::uint32_t*);
			static REL::Relocation<Map> map{ REL::Offset(ParticleAddress::kMapDynamicBuffer) };
			auto* const* ring = reinterpret_cast<ID3D11Buffer* const*>(REL::Offset(Family::Address::kDynamicRing).address());
			const auto& current = *reinterpret_cast<const std::uint32_t*>(REL::Offset(Family::Address::kDynamicRingCurrent).address());
			const auto bytes = static_cast<std::uint32_t>(a_draw.vertices.size());
			std::uint32_t offset = 0;
			void* data = map(globals::game::renderer, bytes, &offset);
			if (!data)
				return "the dynamic ring could not be mapped";
			if (current >= 3 || !::RenderGraph::Engine::Buffers::Owns(ring[current]))
				return "the dynamic ring is not the graph's";
			std::memcpy(data, a_draw.vertices.data(), bytes);
			auto vertices = buffers.Acquire(ring[current]);
			if (!vertices || !vertices->buffer.ref || std::uint64_t(offset) + bytes > vertices->buffer.size)
				return "the dynamic ring could not be read";
			a_out.vertexRef = vertices->buffer.ref + offset;
			a_out.indexRef = indices->buffer.ref;
			a_out.stride = kEffectParticleStride;
			a_out.firstIndex = 0;
			a_out.indexCount = indexCount;
			a_owners.push_back(std::move(vertices->owner));
			a_owners.push_back(std::move(indices->owner));
			return nullptr;
		}

		/** @brief The frame values every native draw reads, read once per blended draw. */
		struct NativeFrame
		{
			std::array<std::uint8_t, kMaxColours> colours{};
			std::array<std::uint32_t, kMaxColours> colourFormats{};
			std::uint32_t depthFormat = 0;
			float posAdjust[3]{};
			float viewProj[16]{};
			std::uint32_t extra = 0;
			bool linearLighting = false;
			std::array<std::byte, Water::kStrictLightBytes> strictLights{};
		};

		/** @brief Reads the frame's targets, camera and CS state. Null when read, else why the draws stay undrawn. */
		const char* ReadFrame(NativeFrame& a_frame)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			if (!renderer || !globals::state)
				return "no renderer or CS state";
			// The grouped alphas draw into kMAIN and the frame's normals target (the TAA mask the PS's second output writes).
			const std::array<std::int32_t, kMaxColours> targets{ kTargets[0], ::RenderGraph::Engine::Native::Scene::Current().normalsTarget };
			const auto& engineTargets = renderer->GetRuntimeData().renderTargets;
			for (std::uint32_t i = 0; i < kMaxColours; ++i) {
				const auto found = std::ranges::find(kTargets, targets[i]);
				if (found == kTargets.end())
					return "a colour target its client does not import";
				a_frame.colours[i] = static_cast<std::uint8_t>(found - kTargets.begin());
				a_frame.colourFormats[i] = TargetFormatOf(engineTargets[targets[i]].RTV);
				if (!a_frame.colourFormats[i])
					return "a colour target with no format";
			}
			const auto main = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			a_frame.depthFormat = TargetFormatOf(renderer->GetDepthStencilData().depthStencils[main].views[0]);
			if (!a_frame.depthFormat)
				return "no depth format";
			const auto& frame = Snapshot::FrameCamera::Main().data;
			a_frame.posAdjust[0] = frame.CameraPosAdjust.x;
			a_frame.posAdjust[1] = frame.CameraPosAdjust.y;
			a_frame.posAdjust[2] = frame.CameraPosAdjust.z;
			const auto viewProj = Snapshot::FrameCamera::RowMajor(&frame.CameraViewProj);
			std::memcpy(a_frame.viewProj, viewProj.data(), sizeof(a_frame.viewProj));
			using Extra = State::ExtraShaderDescriptors;
			a_frame.extra = globals::state->permutationData.ExtraShaderDescriptor & ~static_cast<std::uint32_t>(Extra::SourceAlphaBlend);
			auto& linear = globals::features::linearLighting;
			a_frame.linearLighting = linear.loaded && linear.IsLinearLightingActive();
			if (globals::features::lightLimitFix.loaded)
				std::memcpy(a_frame.strictLights.data(), &globals::features::lightLimitFix.strictLightDataTemp, a_frame.strictLights.size());
			return nullptr;
		}

		/** @brief A captured draw's Draw, or why not. The run's headers are resolved already. */
		const char* BuildDraw(const EffectParticle& a_particle, const Globals& a_globals, const NativeFrame& a_frame, std::uint32_t a_raindrop, Draw& a_draw,
			Family::Owners& a_owners)
		{
			// The grouped alphas' state for an effect particles pass: the alpha property's blend pair, depth test (and write with kZBufferWrite),
			// no stencil, the blended pass's write mode and depth bias.
			const std::uint32_t blendMode = a_particle.blending ? EffectParticleBlendMode(a_particle.alphaFlags) : 0;
			ID3D11BlendState* blend = Pipeline::EngineBlendState(blendMode, 0, kEffectParticleWriteMode, 0);
			if (!Family::DescribeStates(a_draw.key, blend, Pipeline::EngineDepthStencilState(a_particle.depthMode, 0),
					Pipeline::EngineRasterState(0, kEffectParticleCull, kEffectParticleDepthBias, 0)))
				return "a depth-stencil, blend or rasterizer state with no description";
			for (std::uint32_t i = 0; i < kMaxColours; ++i) {
				a_draw.colours[i] = a_frame.colours[i];
				a_draw.key.colourFormats[i] = a_frame.colourFormats[i];
			}
			a_draw.colourCount = kMaxColours;
			a_draw.key.depthFormat = a_frame.depthFormat;
			a_draw.key.descriptor = a_particle.technique;
			a_draw.key.defineStage = Family::DefineStage::Pixel;

			auto& c = a_draw.latch->constants;
			ComputeEffectParticleRows(a_particle, a_globals.scaleAdjust, a_globals.vParams, a_frame.posAdjust, a_frame.viewProj, c);
			std::memcpy(a_draw.latch->strictLights, a_frame.strictLights.data(), a_frame.strictLights.size());
			Deferred::DirectionalShadowLightData shadow{};
			if (globals::deferred)
				globals::deferred->GetDirectionalShadowLightData(shadow);
			static_assert(sizeof(shadow) == Water::kDirectionalShadowBytes, "t98's record");
			std::memcpy(a_draw.latch->directionalShadow, &shadow, Water::kDirectionalShadowBytes);
			const auto& frame = Snapshot::FrameCamera::Main().data;
			c.projection[0] = frame.CameraProj.m[0][0];
			c.projection[1] = frame.CameraProj.m[1][1];
			c.projection[2] = frame.DynamicResolutionParams1.x;
			c.projection[3] = frame.DynamicResolutionParams1.y;
			const auto& bufferDim = globals::state->lastSharedData.BufferDim;
			c.bufferDim[0] = bufferDim.x;
			c.bufferDim[1] = bufferDim.y;
			c.bufferDim[2] = bufferDim.z;
			c.bufferDim[3] = bufferDim.w;
			// The permutation block LinearLighting's SetupGeometry hook gives the draw (SourceAlphaBlend), with the frame's other bits.
			c.descriptors[0] = 0;  // GetVertexTechnique: the Particle techniques' vertex shader is technique 0
			c.descriptors[1] = 0;  // the uploaded pixel descriptor keeps no technique bits for the particle shader
			c.descriptors[2] = a_frame.extra | (a_frame.linearLighting && a_particle.sourceAlphaBlend ? static_cast<std::uint32_t>(State::ExtraShaderDescriptors::SourceAlphaBlend) : 0u);
			c.descriptors[3] = globals::state->permutationData.ExtraFeatureDescriptor;
			c.effectRadius = a_particle.radius;
			c.raindropNormals = a_raindrop;

			Family::Geometry geometry;
			if (const char* reason = UploadQuads(a_particle, geometry, a_owners))
				return reason;
			c.vertexRef = geometry.vertexRef;
			c.indexRef = geometry.indexRef;
			c.vertexStride = geometry.stride;
			c.firstIndex = 0;
			a_draw.indexCount = geometry.indexCount;

			// t0 the texture, t1 the palette for the grayscale techniques; SetupGeometry's sampler modes.
			for (std::uint32_t t = 0; t < kMaterialSlots; ++t) {
				const bool read = SlotRead(a_particle.technique, t);
				auto* view = read ? (t == 0 ? a_particle.textureView.get() : a_particle.paletteView.get()) : nullptr;
				if (Family::SlotTexture(view, Kind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], a_owners) != Family::SlotResult::Ok)
					return "a texture it samples could not be imported";
				const auto modes = read ? kEffectParticleSamplers[t] : std::array<std::uint32_t, 2>{ 0, 0 };
				c.samplers[t] = Family::SlotSampler(modes[0], modes[1], a_owners);
				if (c.samplers[t] == GpuTextures::kInvalid)
					return "its sampler modes have no graph sampler";
			}

			// The programs take their defines from the shader type alone, so the shader is not read.
			const auto* shader = *reinterpret_cast<const RE::BSShader* const*>(REL::Offset(ParticleAddress::kParticleShader).address());
			if (!shader)
				return "no particle shader";
			a_draw.program = PrecipitationDraws::Program(a_draw.key, *shader);
			if (!a_draw.program)
				return "its ORG program is not built yet";
			// Native's RenderWorld writes no shadow state: the viewport is the world pass's, from CS's frame (the render size and the
			// post-resolve's depth shift window).
			namespace WorldPass = ::RenderGraph::Engine::Native::WorldPass;
			a_draw.viewport = Family::FrameViewport(kTargets[0], static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN), kEffectParticleDepthBias,
				WorldPass::InShiftWindow());
			return nullptr;
		}
	}

	void EffectParticleGlobals(float* a_scaleAdjust, float& a_vParams)
	{
		CS_ENGINE_READ_MARK(ShaderManagerState, CapturePoint);
		const auto width = Field<std::uint32_t>(reinterpret_cast<const void*>(REL::Offset(ParticleAddress::kScreenWidth).address()), 0);
		const auto height = Field<std::uint32_t>(reinterpret_cast<const void*>(REL::Offset(ParticleAddress::kScreenHeight).address()), 0);
		const auto scale = Field<float>(reinterpret_cast<const void*>(REL::Offset(ParticleAddress::kParticleScale).address()), 0);
		a_scaleAdjust[0] = 1.0f / scale;
		a_scaleAdjust[1] = height ? (static_cast<float>(width) / static_cast<float>(height)) / scale : 0.0f;
		a_vParams = Field<float>(reinterpret_cast<const void*>(REL::Offset(ParticleAddress::kVParams).address()), 0);
	}

	std::uint32_t EffectParticleBlendMode(std::uint16_t a_alphaFlags)
	{
		// NiAlphaProperty's pair (bits 1-4 and 5-8) as the engine's blend modes (LightingDescriptors' AlphaBlendModeOf).
		using Function = RE::NiAlphaProperty::AlphaFunction;
		const auto source = static_cast<Function>((a_alphaFlags >> 1) & 0xF);
		const auto dest = static_cast<Function>((a_alphaFlags >> 5) & 0xF);
		if (source == Function::kSrcAlpha && dest == Function::kInvSrcAlpha)
			return 1;
		if ((source == Function::kSrcAlpha && dest == Function::kOne) || (source == Function::kOne && dest == Function::kOne) ||
			(source == Function::kSrcAlpha && dest == Function::kInvDestAlpha))
			return 2;
		if ((source == Function::kZero && dest == Function::kSrcColor) || (source == Function::kDestColor && dest == Function::kZero))
			return 4;
		if (source == Function::kDestColor && dest == Function::kInvSrcAlpha)
			return 3;
		return 0;
	}

	bool TakeEffectParticle(const RE::BSGeometry& a_geometry, EffectParticle& a_out)
	{
		const auto& data = a_geometry.GetGeometryRuntimeData();
		const auto* property = data.shaderProperty.get();
		static REL::Relocation<const RE::NiRTTI*> particleProperty{ RE::BSParticleShaderProperty::Ni_RTTI };
		if (!property || property->GetRTTI() != particleProperty.get())
			return false;
		// GetRenderPasses: no pass without vertices, or for an emitter's (precipitation) property; the technique from the greyscale flags.
		const auto* shape = static_cast<const RE::BSDynamicTriShape*>(&a_geometry);
		const std::uint32_t count = static_cast<const RE::BSTriShape*>(&a_geometry)->GetTrishapeRuntimeData().vertexCount;
		if (count < 4 || Field<const void*>(property, 0x190))
			return false;
		a_out.technique = (Field<std::uint8_t>(property, 0x89) ? 1u : 0u) | (Field<std::uint8_t>(property, 0x8A) ? 2u : 0u);
		std::memcpy(a_out.property.data(), reinterpret_cast<const std::byte*>(property) + kEffectParticlePropertyStart, a_out.property.size());
		a_out.world = a_geometry.world;
		a_out.radius = a_geometry.worldBound.radius;
		const auto flags = property->flags.underlying();
		// SetupGeometry's depth mode: test, and write with kZBufferWrite (bit 32); none without kZBufferTest (bit 31).
		a_out.depthMode = (flags & (1ull << 31)) ? ((flags & (1ull << 32)) ? 3u : 1u) : 0u;
		if (const auto* alpha = data.alphaProperty.get()) {
			a_out.alphaFlags = alpha->alphaFlags;
			a_out.blending = alpha->GetAlphaBlending();
			using Function = RE::NiAlphaProperty::AlphaFunction;
			a_out.sourceAlphaBlend = !property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kPremultAlpha) && a_out.blending &&
			                         alpha->GetSrcBlendMode() == Function::kSrcAlpha &&
			                         (alpha->GetDestBlendMode() == Function::kInvSrcAlpha || alpha->GetDestBlendMode() == Function::kOne);
		}
		a_out.textureView.copy_from(ViewOf(Field<const void*>(property, 0x140)));
		a_out.paletteView.copy_from(ViewOf(Field<const void*>(property, 0x148)));
		// The quads, under the geometry's lock: UpdateDownwardPass writes them on the thread that updates the root.
		auto& dynamic = const_cast<RE::BSDynamicTriShape*>(shape)->GetDynamicTrishapeRuntimeData();
		RE::BSSpinLockGuard guard(dynamic.lock);
		const std::size_t bytes = std::size_t(count) * kEffectParticleStride;
		if (!dynamic.dynamicData || dynamic.dataSize < bytes)
			return false;
		a_out.vertices.resize(bytes);
		std::memcpy(a_out.vertices.data(), dynamic.dynamicData, bytes);
		return true;
	}

	void ComputeEffectParticleRows(const EffectParticle& a_particle, const float* a_scaleAdjust, float a_vParams, const float* a_posAdjust, const float* a_viewProj,
		DrawConstants& a_out)
	{
		const auto P = [&](std::size_t a_offset) { return Field<float>(a_particle.property.data(), a_offset - kEffectParticlePropertyStart); };
		const auto U = [&](std::size_t a_offset) { return Field<std::uint32_t>(a_particle.property.data(), a_offset - kEffectParticlePropertyStart); };
		const bool worldSpace = Field<std::uint8_t>(a_particle.property.data(), 0x88 - kEffectParticlePropertyStart) != 0;
		// SetupTechnique: VS b0 ScaleAdjust.
		a_out.vsTechnique[0][0] = a_scaleAdjust[0];
		a_out.vsTechnique[0][1] = a_scaleAdjust[1];
		a_out.vsTechnique[0][2] = 1.0f;
		a_out.vsTechnique[0][3] = 1.0f;
		// SetupGeometry: VS b2, rows in Particle.hlsl's PerGeometry order (WorldViewProj 0, WorldView 4 unwritten, fVars0 8 ... Wind 18).
		auto& g = a_out.vsGeometry;
		std::memset(g, 0, sizeof(g));
		MultiplyTranspose(MatrixOf(a_particle.world, a_posAdjust), a_viewProj, &g[0][0]);
		const auto set = [&](std::uint32_t a_row, float a_x, float a_y, float a_z, float a_w) {
			g[a_row][0] = a_x;
			g[a_row][1] = a_y;
			g[a_row][2] = a_z;
			g[a_row][3] = a_w;
		};
		set(8, 0.0f, P(0x8C), P(0x94), P(0x9C));
		set(9, P(0xF4), P(0xF8), P(0xFC), 0.0f);
		set(10, P(0x130), P(0x134), P(0x138), P(0x13C));
		const auto& w = a_particle.world;
		set(11, worldSpace ? w.translate.x : 0.0f, worldSpace ? w.translate.y : 0.0f, worldSpace ? w.translate.z : 0.0f, P(0x30));
		set(12, 1.0f / static_cast<float>(U(0x174)), 1.0f / static_cast<float>(U(0x178)), 0.0f, 0.0f);
		set(13, P(0x100), P(0x104), P(0x108), P(0x10C));
		set(14, P(0x110), P(0x114), P(0x118), P(0x11C));
		set(15, P(0x120), P(0x124), P(0x128), P(0x12C));
		set(16, P(0xA0), P(0xA4), P(0xA8), 0.0f);
		set(17, P(0xAC), P(0xB0), P(0xB4), 0.0f);
		// The wind point, in the geometry's space unless the particles are in world space: R^T (p - t) / s.
		float wind[3]{ P(0x17C), P(0x180), P(0x184) };
		if (!worldSpace) {
			const auto& r = w.rotate.entry;
			const float d[3]{ wind[0] - w.translate.x, wind[1] - w.translate.y, wind[2] - w.translate.z };
			for (int i = 0; i < 3; ++i)
				wind[i] = (r[0][i] * d[0] + r[1][i] * d[1] + r[2][i] * d[2]) / w.scale;
		}
		set(18, wind[0], wind[1], wind[2], P(0x188));
		// PS b2: ColorScale.
		std::memset(a_out.psGeometry, 0, sizeof(a_out.psGeometry));
		a_out.psGeometry[0][0] = a_vParams * P(0xF0);
	}

	void RegisterEffectParticlesCapture()
	{
		RegisterTicketPart(TicketPart::EffectParticles, &Capture);
	}

	void NativeEffectParticles()
	{
		if (!::RenderGraph::Engine::Native::Active())
			return;
		const auto* captured = static_cast<const Captured*>(TicketPartOf(TicketPart::EffectParticles));
		if (!captured || captured->draws.empty())
			return;
		if (!FrameAnchors::IsRenderOwner() || !PrecipitationDraws::Available()) {
			NativeRefusals().Report("the render thread does not own the frame, or the client is not made");
			return;
		}
		Family::BeginBatch();
		if (!PrecipitationDraws::CanTake()) {
			NativeRefusals().Report("the client's stage does not hold it at the blended draw");
			return;
		}
		NativeFrame frame;
		if (const char* reason = ReadFrame(frame)) {
			NativeRefusals().Report(reason);
			return;
		}
		auto run = std::make_shared<Run>();
		DrawConstants headerConstants{};
		if (const char* reason = ResolveRunHeaders(*run, headerConstants)) {
			NativeRefusals().Report(reason);
			PrecipitationDraws::Keep(std::move(run->owners));
			return;
		}
		for (const auto& particle : captured->draws) {
			if (run->draws.size() >= kMaxRunDraws) {
				NativeRefusals().Report("more effect particles draws than a run holds");
				break;
			}
			Draw draw{};
			Family::Owners owners;
			if (const char* reason = BuildDraw(particle, captured->globals, frame, headerConstants.raindropNormals, draw, owners)) {
				NativeRefusals().Report(reason);
				PrecipitationDraws::Keep(std::move(owners));
				continue;
			}
			for (auto& owner : owners)
				if (owner)
					run->owners.push_back(std::move(owner));
			run->draws.push_back(std::move(draw));
		}
		if (run->draws.empty()) {
			PrecipitationDraws::Keep(std::move(run->owners));
			return;
		}
		static bool logged = false;
		if (!std::exchange(logged, true))
			logger::info("[DCLF] precipitation: the first native effect particles run ({} draws, from the frame ticket)", run->draws.size());
		PrecipitationDraws::Submit(std::move(run));
	}
}
