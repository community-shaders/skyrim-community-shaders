// The rain and snow (Precipitation.h). The game half takes the sky's precipitation geometries (Precipitation::currentPrecip
// and lastPrecip, under the scene's "Weather" node) into the frame ticket (TicketPart::Precipitation): the geometry, held, its cube
// emitter's values and its property's texture and depth flags. The render half computes each pass's constants as
// BSParticleShaderProperty::GetRenderPasses, BSParticleShader::SetupTechnique and SetupGeometry make them for the ENVCUBE techniques,
// and draws them through the family's client at the main pass's blended draw point, after the forward epoch, where the engine's
// grouped alphas draw them. It reads only the ticket, the snapshot's occlusion block, CS's state and the renderer's targets.
//
// The engine functions this follows (AE 1.6.1170): GetRenderPasses 0x1414c6890 (AE 107044), SetupTechnique 0x14150cb20 (AE 108346),
// SetupGeometry 0x14150ccc0 (AE 108347).

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Features/Upscaling/LegacyRenderScale.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "SceneRenderer/Render/Dropped.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "Features/LightLimitFix.h"
#include "Features/RealRain.h"
#include "Features/RealRain/ORGRealRain.h"
#include "Features/WindFeature.h"
#include "Globals.h"
#include "RenderGraph/Native/WorldPass.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/PublishedResources.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <vector>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		namespace WorldPass = ::RenderGraph::Engine::Native::WorldPass;
		using ::RenderGraph::Engine::Tripwire::Unwrap;
		using Kind = GpuTextures::ViewKind;

		namespace Address
		{
			// SetupTechnique's ScaleAdjust: the render target manager's screen width and height, and a BSShaderManager::State scale.
			inline constexpr Engine::Offset kScreenWidth{ { 411453 }, { 524972 } };
			inline constexpr Engine::Offset kScreenHeight{ { 411454 }, { 524973 } };
			inline constexpr Engine::Offset kParticleScale{ { 391777 }, { 513786 } };
			// SetupGeometry's ColorScale (BSShaderManager::State VParams).
			inline constexpr Engine::Offset kVParams{ { 390973 }, { 513233 } };
			// The BSParticleShader singleton, whose type the programs take their defines from.
			inline constexpr Engine::Offset kParticleShader{ { 415316 }, { 528370 } };
		}

		// BSParticleShaderProperty's source texture (NiSourceTexture*).
		constexpr std::size_t kSourceTexture = 0x140;
		// BSShaderProperty flags SetupGeometry reads: depth test (kZBufferTest) and depth write (kZBufferWrite).
		constexpr std::uint64_t kZBufferTest = 1ull << 31, kZBufferWrite = 1ull << 32;
		// The cube emitter's instance offsets, one per pass: a property draws at most this many layers.
		constexpr std::uint32_t kMaxLayers = 10;
		// SetupGeometry's PS TextureSize.x: the occlusion map's size, a constant (0x44000000).
		constexpr float kOcclusionMapSize = 512.0f;
		// Under water (the shader state 391008 is 2) SetupGeometry draws the precipitation only where the stencil is 0xFF.
		constexpr std::uint32_t kUnderwaterStencilMode = 0x27, kUnderwaterStencilRef = 0xFF;
		constexpr std::int32_t kUnderwaterCamera = 2;
		// The grouped alphas' pass state SetupGeometry does not set.
		constexpr std::uint32_t kWriteMode = 1, kBlendExtra = 1, kDepthBias = 0;
		// SetupGeometry: blend mode 2 (additive), no cull, alpha test with reference 0.
		constexpr std::uint32_t kBlendMode = 2, kCull = 0;
		// SetupGeometry's sampler modes (address, filter): t0 the source texture, t2 the occlusion map (read with Load), t3 the underwater
		// mask. t1 is not read.
		constexpr std::array<std::array<std::uint32_t, 2>, kMaterialSlots> kSamplers{ { { 0, 2 }, { 0, 0 }, { 0, 0 }, { 0, 0 } } };

		// Particle.hlsl's VS PerGeometry rows (ENVCUBE): WorldViewProj 0, PrecipitationOcclusionWorldViewProj 8, fVars0 12, fVars1 13,
		// fVars2 14, Velocity 20.
		constexpr std::uint32_t kRowViewProj = 0, kRowOcclusion = 8, kRowVars0 = 12, kRowVars1 = 13, kRowVars2 = 14, kRowVelocity = 20;

		template <class T>
		T Field(const void* a_base, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::byte*>(a_base) + a_offset, sizeof(T));
			return value;
		}

		template <class T>
		T Global(const Engine::Offset& a_offset)
		{
			return Field<T>(reinterpret_cast<const void*>(REL::Offset(a_offset).address()), 0);
		}

		/** @brief The D3D11 view of a NiSourceTexture's renderer texture (+0x48, then +0x10), or null. */
		ID3D11ShaderResourceView* ViewOf(const void* a_texture)
		{
			if (!a_texture)
				return nullptr;
			const auto* renderer = Field<const std::byte*>(a_texture, 0x48);
			return renderer ? Unwrap(Field<ID3D11ShaderResourceView*>(renderer, 0x10)) : nullptr;
		}

		/** @brief One precipitation geometry as the game half took it: what its passes read. */
		struct Fall
		{
			RE::NiPointer<RE::BSGeometry> geometry;  // held: its buffers are read after the capture
			const Family::TriShape* shape = nullptr;
			std::uint32_t triangles = 0;
			std::uint32_t technique = 0;  // EnvCubeSnow 4 (a snow emitter) or EnvCubeRain 5
			std::uint32_t layers = 0;     // GetRenderPasses' passes: the density rounded up
			std::uint32_t depthMode = 0;  // SetupGeometry's: test, and write with kZBufferWrite; none without kZBufferTest
			winrt::com_ptr<ID3D11ShaderResourceView> source;
			// BSParticleShaderCubeEmitter's values, as Precipitation::Update left them.
			std::array<float, 16> occlusionProjection{};
			// offset is the volume's drift in the world, velocity what moves it, per game second.
			RE::NiPoint3 cameraOffset, compositeOffset, offset, velocity, frameVelocity, windVelocity;
			float rotation = 0.0f, cubeSize = 0.0f, density = 0.0f;
			std::array<RE::NiPoint3, kMaxLayers> instanceOffsets{};
			float radius = 0.0f;  // the geometry's world bound radius: CS's permutation block's EffectRadius
		};

		/** @brief A frame's precipitation, taken once per game update (TicketPart::Precipitation). */
		struct Captured
		{
			std::vector<Fall> falls;
			float scaleAdjust[2]{};  // SetupTechnique's VS b0 x and y
			float vParams = 0.0f;
		};

		/** @brief Why a precipitation draw is not drawn. */
		Family::RefusalLog& NativeRefusals()
		{
			static Family::RefusalLog log("[DCLF] precipitation: a rain or snow draw is not drawn");
			return log;
		}

		/** @brief Whether a_object is attached and it and every ancestor are shown. */
		bool Shown(const RE::NiAVObject* a_object)
		{
			if (!a_object || !a_object->parent)
				return false;
			for (std::uint32_t depth = 0; a_object && depth < 64; a_object = a_object->parent, ++depth)
				if (a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					return false;
			return true;
		}

		/**
		 * @brief The passes GetRenderPasses makes for a cube emitter's density: its ceiling (the engine rounds a fraction up), held to the
		 * emitter's instance offsets.
		 */
		std::uint32_t LayersOf(float a_density)
		{
			if (!(a_density > 0.0f))
				return 0;
			const float layers = std::ceil(a_density);
			if (layers > static_cast<float>(kMaxLayers)) {
				static Util::ReasonLog log("[DCLF] precipitation: a cube emitter's density is past its instance offsets; its layers are held to them");
				log.Report(std::format("density {}", a_density));
				return kMaxLayers;
			}
			return static_cast<std::uint32_t>(layers);
		}

		/** @brief Takes a precipitation geometry. False when the engine would make no pass for it. Reads the engine. */
		bool TakeFall(const RE::BSGeometry& a_geometry, Fall& a_out)
		{
			if (a_geometry.GetType().get() != RE::BSGeometry::Type::kTriShape)
				return false;
			const auto& data = a_geometry.GetGeometryRuntimeData();
			auto* property = netimmerse_cast<RE::BSParticleShaderProperty*>(data.shaderProperty.get());
			const auto* emitter = property ? reinterpret_cast<const RE::BSParticleShaderCubeEmitter*>(property->particleEmitter) : nullptr;
			if (!emitter)
				return false;
			using Type = RE::BSParticleShaderEmitter::EMITTER_TYPE;
			const auto type = emitter->emitterType.get();
			if (type != Type::kSnow && type != Type::kRain) {
				NoteDropped("precipitation", "its emitter is neither snow nor rain", a_geometry.name.c_str() ? a_geometry.name.c_str() : "");
				return false;
			}
			const auto& shape = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData();
			if (!shape.vertexCount || !data.rendererData)
				return false;
			a_out.layers = LayersOf(emitter->density);
			if (!a_out.layers)
				return false;
			a_out.geometry.reset(const_cast<RE::BSGeometry*>(&a_geometry));
			a_out.shape = reinterpret_cast<const Family::TriShape*>(data.rendererData);
			a_out.triangles = shape.triangleCount;
			a_out.radius = a_geometry.worldBound.radius;
			a_out.technique = type == Type::kSnow ? 4u : kRainTechnique;
			const auto flags = property->flags.underlying();
			a_out.depthMode = (flags & kZBufferTest) ? ((flags & kZBufferWrite) ? 3u : 1u) : 0u;
			a_out.source.copy_from(ViewOf(Field<const void*>(property, kSourceTexture)));
			std::memcpy(a_out.occlusionProjection.data(), &emitter->occlusionProjection, sizeof(a_out.occlusionProjection));
			a_out.cameraOffset = emitter->cameraOffsetVector;
			a_out.compositeOffset = emitter->compositeOffsetVector;
			a_out.offset = emitter->offsetVector;
			a_out.velocity = emitter->windVelocity + emitter->gravityVelocity;
			a_out.frameVelocity = emitter->frameVelocityVector;
			a_out.windVelocity = emitter->windVelocity;
			a_out.rotation = emitter->rotation;
			a_out.cubeSize = emitter->cubeSize;
			a_out.density = emitter->density;
			std::copy(std::begin(emitter->instanceOffsets), std::end(emitter->instanceOffsets), a_out.instanceOffsets.begin());
			return true;
		}

		/** @brief SetupTechnique's ScaleAdjust and SetupGeometry's ColorScale. Reads the engine. */
		void TakeGlobals(float* a_scaleAdjust, float& a_vParams)
		{
			CS_ENGINE_READ_MARK(ShaderManagerState, CapturePoint);
			const auto width = Global<std::uint32_t>(Address::kScreenWidth);
			const auto height = Global<std::uint32_t>(Address::kScreenHeight);
			const auto scale = Global<float>(Address::kParticleScale);
			a_scaleAdjust[0] = 1.0f / scale;
			a_scaleAdjust[1] = height ? (static_cast<float>(width) / static_cast<float>(height)) / scale : 0.0f;
			a_vParams = Global<float>(Address::kVParams);
		}

		/** @brief The game half (TicketPart::Precipitation). */
		std::shared_ptr<const void> Capture()
		{
			auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
			auto* precip = sky ? sky->precip : nullptr;
			if (!precip)
				return nullptr;
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			auto out = std::make_shared<Captured>();
			// The one going out first, then the one coming in. Both blend additively, so the order shows only in the TAA mask.
			for (const auto* geometry : { Snapshot::PrecipitationOcclusion::FadingFall(*precip), precip->currentPrecip.get() }) {
				if (!geometry || !Shown(geometry))
					continue;
				Fall fall;
				if (TakeFall(*geometry, fall))
					out->falls.push_back(std::move(fall));
			}
			if (out->falls.empty())
				return nullptr;
			TakeGlobals(out->scaleAdjust, out->vParams);
			static bool logged = false;
			if (!std::exchange(logged, true)) {
				const auto& fall = out->falls.front();
				logger::info("[DCLF] precipitation: the first frame ticket with precipitation ({} geometries; technique {}, {} layers, {} triangles, cube {})",
					out->falls.size(), fall.technique, fall.layers, fall.triangles, fall.cubeSize);
			}
			return out;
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

		/** @brief The frame values every pass reads alike. */
		struct Frame
		{
			std::array<std::uint8_t, kMaxColours> colours{};
			std::array<std::uint32_t, kMaxColours> colourFormats{};
			std::uint32_t depthFormat = 0;
			float viewProj[16]{};               // the drawn camera's unjittered view-projection, in the engine's constant rows
			std::array<float, 16> occlusion{};  // the occlusion projection from the drawn eye, or none (Fall::occlusionProjection)
			bool occlusionValid = false;
			float inverseWidth = 0.0f, inverseHeight = 0.0f;  // kMAIN's
			bool underwater = false;
			ID3D11ShaderResourceView* occlusionMap = nullptr;
			ID3D11ShaderResourceView* underwaterMask = nullptr;
			std::array<std::byte, Water::kStrictLightBytes> strictLights{};
			Deferred::DirectionalShadowLightData directionalShadow{};
			Integrations::PhysicalSky::OrgHandles physSky;
			RainConstants rain{};                    // but its index count
			ID3D11BlendState* rainBlend = nullptr;  // Real Rain's, or null for the engine's
			double behind = 0.0;                     // game seconds the drawn frame is behind the ticket
		};

		/**
		 * @brief Places a_fall's volume for the drawn frame, as Precipitation::Update does for the game's camera: the drift at the
		 * presented time, the drawn eye, and the volume half a cube ahead of it.
		 */
		void PlaceFall(Fall& a_fall, const Frame& a_frame)
		{
			const auto& view = Snapshot::FrameCamera::View();
			const float cube = a_fall.cubeSize;
			if (!view.valid || !(cube > 0.0f))
				return;
			const auto behind = static_cast<float>(a_frame.behind);
			const RE::NiPoint3 offset = a_fall.offset - a_fall.velocity * behind - Snapshot::FrameCamera::DrawnEye();
			a_fall.compositeOffset = { std::fmod(offset.x, cube), std::fmod(offset.y, cube), std::fmod(offset.z, cube) };
			const auto& r = view.rotation.entry;
			a_fall.cameraOffset = RE::NiPoint3{ r[0][0], r[1][0], r[2][0] } * (cube * 0.5f);
		}

		/** @brief Real Rain's values for the frame's rain draws. */
		void ReadRain(Frame& a_frame)
		{
			const auto& realRain = globals::features::realRain;
			const auto& values = realRain.GetFrame();
			if (!realRain.loaded || !values.Enable)
				return;
			auto& rain = a_frame.rain;
			rain.textureBounds = values.TextureBounds;
			rain.dropVelocity = values.DropVelocity;
			rain.gustPush = values.GustPush;
			rain.cameraVelocity = values.CameraVelocity;
			rain.textureRadiusScale = values.TextureRadiusScale;
			const auto& camera = Snapshot::FrameCamera::Main().data;
			rain.projectionScale[0] = camera.CameraProj.m[0][0];
			rain.projectionScale[1] = camera.CameraProj.m[1][1];
			const auto ratios = LegacyRenderScale::Addressing().ratios;
			const auto& bufferDim = globals::state->lastSharedData.BufferDim;
			rain.renderSize[0] = bufferDim.x * ratios.width;
			rain.renderSize[1] = bufferDim.y * ratios.height;
			rain.fallPhase = values.FallPhase;
			rain.motionStretch = values.MotionStretch;
			rain.rainVisibility = values.RainVisibility;
			rain.rainRate = values.RainRate;
			rain.storminess = values.Storminess;
			rain.eyeHeight = Snapshot::FrameCamera::DrawnEye().z;
			rain.enable = 1;
			a_frame.rainBlend = realRain.GetBlendState();
		}

		/** @brief The raindrop texture's index into a_frame, a null view while Real Rain is off. False, logged, when it cannot be read. */
		bool ResolveRaindrops(Frame& a_frame, Family::Owners& a_owners)
		{
			auto* view = a_frame.rain.enable ? globals::features::realRain.GetRaindropSRV() : nullptr;
			const auto tag = GpuTextures::Tag(GpuTextures::Source::FamilyHeader, static_cast<std::uint32_t>(Water::kHeaderRegisters.size()));
			Family::Header header;
			GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
			if (Family::ResolveHeaderView(view, Kind::Texture2D, tag, header, a_owners, &failure) != Family::HeaderResult::Ok || !header.publishedId.empty()) {
				NativeRefusals().Report("the raindrop texture could not be imported", GpuTextures::DescribeFailure(view, RealRain::kRaindropTextureSlot, failure));
				return false;
			}
			a_frame.rain.raindropNormals = header.index;
			return true;
		}

		/** @brief SetupGeometry's constants for layer a_layer of a_fall, with a_scaleAdjust and a_vParams the ticket's globals. */
		void ComputeRows(const Fall& a_fall, std::uint32_t a_layer, const float* a_scaleAdjust, float a_vParams, const Frame& a_frame, DrawConstants& a_out)
		{
			// SetupTechnique: VS b0 ScaleAdjust.
			a_out.vsTechnique[0][0] = a_scaleAdjust[0];
			a_out.vsTechnique[0][1] = a_scaleAdjust[1];
			a_out.vsTechnique[0][2] = 1.0f;
			a_out.vsTechnique[0][3] = 1.0f;
			// SetupGeometry's ENVCUBE branch: the camera's unjittered view-projection with no world (the cube is camera-relative), the emitter's
			// occlusion projection, then fVars0-2 and the rain's Velocity. The rows it leaves are zero.
			auto& g = a_out.vsGeometry;
			std::memset(g, 0, sizeof(g));
			std::memcpy(&g[kRowViewProj][0], a_frame.viewProj, sizeof(a_frame.viewProj));
			std::memcpy(&g[kRowOcclusion][0], a_frame.occlusionValid ? a_frame.occlusion.data() : a_fall.occlusionProjection.data(), 16 * sizeof(float));
			const auto& offset = a_fall.instanceOffsets[(std::min)(a_layer, kMaxLayers - 1)];
			g[kRowVars0][0] = (a_fall.compositeOffset.x - a_fall.cameraOffset.x) + offset.x;
			g[kRowVars0][1] = (a_fall.compositeOffset.y - a_fall.cameraOffset.y) + offset.y;
			g[kRowVars0][2] = (a_fall.compositeOffset.z - a_fall.cameraOffset.z) + offset.z;
			g[kRowVars0][3] = a_fall.rotation;
			g[kRowVars1][0] = a_fall.cameraOffset.x;
			g[kRowVars1][1] = a_fall.cameraOffset.y;
			g[kRowVars1][2] = a_fall.cameraOffset.z;
			// The layer's alpha: the density past the layers below it, at most 1.
			g[kRowVars1][3] = (std::min)((std::max)(a_fall.density - static_cast<float>(a_layer), 0.0f), 1.0f);
			g[kRowVars2][0] = a_fall.cubeSize;
			if (a_fall.technique == kRainTechnique) {
				g[kRowVelocity][0] = a_fall.frameVelocity.x;
				g[kRowVelocity][1] = a_fall.frameVelocity.y;
				g[kRowVelocity][2] = a_fall.frameVelocity.z;
			}
			// PS b2: ColorScale, and TextureSize (the occlusion map's size, then the inverse of the colour target's).
			std::memset(a_out.psGeometry, 0, sizeof(a_out.psGeometry));
			a_out.psGeometry[0][0] = a_vParams;
			a_out.psGeometry[1][0] = kOcclusionMapSize;
			a_out.psGeometry[1][1] = a_frame.inverseWidth;
			a_out.psGeometry[1][2] = a_frame.inverseHeight;
		}

		/** @brief kMAIN's size in the adopted revision, inverted, as SetupGeometry's TextureSize takes the bound colour target's. */
		void MainInverseSize(Frame& a_frame)
		{
			namespace Vars = ::RenderGraph::Frame::Vars;
			const auto shapes = Vars::Adopted(Vars::EngineTargetShapes());
			const auto& shape = shapes.colours[static_cast<std::size_t>(RE::RENDER_TARGET::kMAIN)];
			a_frame.inverseWidth = shape.width ? 1.0f / static_cast<float>(shape.width) : 0.0f;
			a_frame.inverseHeight = shape.height ? 1.0f / static_cast<float>(shape.height) : 0.0f;
		}

		/** @brief Reads the frame's targets, camera and CS state. Null when read, else why the draws stay undrawn. Render owner. */
		const char* ReadFrame(Frame& a_frame)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			if (!renderer || !globals::state)
				return "no renderer or CS state";
			// SetupTechnique binds kMAIN and the TAA mask (SetRenderTarget(1, kTEMPORAL_AA_MASK)): Particle.hlsl's two outputs.
			const std::array<std::int32_t, kMaxColours> targets{ kTargets[0], static_cast<std::int32_t>(RE::RENDER_TARGET::kTEMPORAL_AA_MASK) };
			const auto& engineTargets = renderer->GetRuntimeData().renderTargets;
			for (std::uint32_t i = 0; i < kMaxColours; ++i) {
				const auto found = std::ranges::find(kTargets, targets[i]);
				if (found == kTargets.end())
					return "a colour target its client does not import";
				a_frame.colours[i] = static_cast<std::uint8_t>(found - kTargets.begin());
				a_frame.colourFormats[i] = TargetFormatOf(REX::W32::AsReal(engineTargets[targets[i]].RTV));
				if (!a_frame.colourFormats[i])
					return "a colour target with no format";
			}
			const auto& depths = renderer->GetDepthStencilData().depthStencils;
			a_frame.depthFormat = TargetFormatOf(REX::W32::AsReal(depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0]));
			if (!a_frame.depthFormat)
				return "no depth format";
			a_frame.occlusionMap = Unwrap(depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP].depthSRV);
			a_frame.underwaterMask = Unwrap(engineTargets[RE::RENDER_TARGET::kUNDERWATER_MASK].SRV);
			// The per-frame block holds its matrices as the engine's constant rows (transposed), as SetupGeometry writes them.
			const auto& frame = Snapshot::FrameCamera::Main().data;
			std::memcpy(a_frame.viewProj, &frame.CameraViewProjUnjittered, sizeof(a_frame.viewProj));
			// The emitter's projection is the capture's, from the game camera's eye; the cube is drawn around the drawn eye.
			if (const auto* occlusion = Snapshot::PrecipitationOcclusion::Current(); occlusion && occlusion->rainEmitter && occlusion->mask.valid) {
				a_frame.occlusion = Snapshot::PrecipitationOcclusion::DrawnProjection(*occlusion);
				a_frame.occlusionValid = true;
			}
			if (const auto& snapshot = Snapshot::Current())
				a_frame.behind = std::clamp(snapshot->gameTime - Snapshot::PresentationClock::GameTime(*snapshot), 0.0, 1.0);
			ReadRain(a_frame);
			MainInverseSize(a_frame);
			a_frame.underwater = WorldPass::Underwater() == kUnderwaterCamera;
			if (globals::features::lightLimitFix.loaded)
				std::memcpy(a_frame.strictLights.data(), &globals::features::lightLimitFix.strictLightDataTemp, a_frame.strictLights.size());
			if (globals::deferred)
				globals::deferred->GetDirectionalShadowLightData(a_frame.directionalShadow);
			static_assert(sizeof(a_frame.directionalShadow) == Water::kDirectionalShadowBytes, "t98's record");
			return nullptr;
		}

		/**
		 * @brief Layer a_layer of a captured fall as a Draw, or why not (with a_detail when there is more to say). The run's headers are
		 * resolved already. a_copies: how many times the draw repeats the volume, for Real Rain's drop density.
		 */
		const char* BuildDraw(const Fall& a_fall, std::uint32_t a_layer, std::uint32_t a_copies, const Captured& a_captured, const Frame& a_frame, Draw& a_draw,
			Family::Owners& a_owners, std::string& a_detail)
		{
			const bool rain = a_fall.technique == kRainTechnique;
			// Refractive drops cover what is behind them, where the engine's rain adds to it.
			ID3D11BlendState* blend = rain && a_frame.rainBlend ? a_frame.rainBlend : Pipeline::EngineBlendState(kBlendMode, 0, kWriteMode, kBlendExtra);
			const std::uint32_t stencilMode = a_frame.underwater ? kUnderwaterStencilMode : 0u;
			if (!Family::DescribeStates(a_draw.key, blend, Pipeline::EngineDepthStencilState(a_fall.depthMode, stencilMode),
					Pipeline::EngineRasterState(0, kCull, kDepthBias, 0)))
				return "a depth-stencil, blend or rasterizer state with no description";
			a_draw.stencilRef = a_frame.underwater ? kUnderwaterStencilRef : 0u;
			for (std::uint32_t i = 0; i < kMaxColours; ++i) {
				a_draw.colours[i] = a_frame.colours[i];
				a_draw.key.colourFormats[i] = a_frame.colourFormats[i];
			}
			a_draw.colourCount = kMaxColours;
			a_draw.key.depthFormat = a_frame.depthFormat;
			a_draw.key.descriptor = a_fall.technique;
			a_draw.key.defineStage = Family::DefineStage::Pixel;

			auto& c = a_draw.latch.constants;
			ComputeRows(a_fall, a_layer, a_captured.scaleAdjust, a_captured.vParams, a_frame, c);
			std::memcpy(a_draw.latch.strictLights, a_frame.strictLights.data(), a_frame.strictLights.size());
			std::memcpy(a_draw.latch.directionalShadow, &a_frame.directionalShadow, Water::kDirectionalShadowBytes);
			const auto& permutation = globals::state->permutationData;
			c.descriptors[0] = a_fall.technique;
			c.descriptors[1] = 0;
			c.descriptors[2] = permutation.ExtraShaderDescriptor & ~static_cast<std::uint32_t>(State::ExtraShaderDescriptors::SourceAlphaBlend);
			c.descriptors[3] = permutation.ExtraFeatureDescriptor;
			c.effectRadius = a_fall.radius;
			c.physSky = a_frame.physSky;
			if (rain)
				c.rain = a_frame.rain;

			// The programs take their defines from the shader type alone, so the shader is not read.
			const auto* shader = Global<const RE::BSShader*>(Address::kParticleShader);
			if (!shader)
				return "no particle shader";
			bool building = false;
			a_draw.program = PrecipitationDraws::Program(a_draw.key, *shader, &building);
			if (!a_draw.program)
				return building ? Family::kProgramBuilding : "its program cannot be built";

			// The vertex stage reads every attribute the precipitation geometry has (position, the two texture coordinates).
			Family::Geometry geometry;
			if (const auto result = Family::LatchGeometry(a_fall.shape, 0, a_fall.triangles, ~0ull, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, geometry, a_owners, &a_detail);
				result != Family::GeometryResult::Ok)
				return Family::ReasonOf(result);
			c.vertexRef = geometry.vertexRef;
			c.indexRef = geometry.indexRef;
			c.vertexLayout[0] = static_cast<std::uint32_t>(geometry.layout);
			c.vertexLayout[1] = static_cast<std::uint32_t>(geometry.layout >> 32);
			c.vertexStride = geometry.stride;
			c.firstIndex = geometry.firstIndex;
			a_draw.indexCount = geometry.indexCount * a_copies;
			if (rain)
				c.rain.copyIndexCount = geometry.indexCount;

			// t0 the source texture, t2 the occlusion map, t3 the underwater mask; t1 is not read. A graph-written target is read by its
			// published id, so the graph orders its write before the draw.
			const std::array<ID3D11ShaderResourceView*, kMaterialSlots> views{ a_fall.source.get(), nullptr, a_frame.occlusionMap, a_frame.underwaterMask };
			for (std::uint32_t t = 0; t < kMaterialSlots; ++t) {
				auto* view = SlotRead(t) ? views[t] : nullptr;
				GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
				const auto slot = Family::SlotTexture(view, Kind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], a_owners, &failure);
				if (slot == Family::SlotResult::Published) {
					const auto id = PublishedResources::ExportedId(view);
					if (PrecipitationDraws::ReadPublished(id, c.textures[t]) != Family::InputResult::Graph)
						return "a texture slot holds a published graph texture its client cannot read";
				} else if (slot != Family::SlotResult::Ok) {
					a_detail = GpuTextures::DescribeFailure(view, t, failure);
					return "a texture it samples could not be imported";
				}
				c.samplers[t] = Family::SlotSampler(kSamplers[t][0], kSamplers[t][1], a_owners);
				if (c.samplers[t] == GpuTextures::kInvalid)
					return "its sampler modes have no graph sampler";
			}

			// The driver's RenderWorld writes no shadow state: the viewport is the world pass's, from CS's frame (the render size and the
			// post-resolve's depth shift window).
			a_draw.viewport = Family::FrameViewport(kTargets[0], static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN), kDepthBias, WorldPass::InShiftWindow());
			return nullptr;
		}
	}

	void RegisterNativeCapture()
	{
		RegisterTicketPart(TicketPart::Precipitation, &Capture);
	}

	void NativePrecipitation()
	{
		const auto* captured = static_cast<const Captured*>(TicketPartOf(TicketPart::Precipitation));
		if (!captured || captured->falls.empty())
			return;
		if (!PrecipitationDraws::CanTake())
			return;
		Family::BeginBatch();
		Frame frame;
		if (const char* reason = ReadFrame(frame)) {
			NativeRefusals().Report(reason);
			return;
		}
		auto run = std::make_shared<Run>();
		if (!ResolveRunHeaders(*run)) {
			PrecipitationDraws::Keep(std::move(run->owners));
			return;
		}
		const auto readPhysSky = [](std::string_view a_id, std::uint32_t& a_index, std::string& a_why) {
			const auto result = PrecipitationDraws::ReadPublished(a_id, a_index);
			a_why = Family::ReasonOf(result);
			return result == Family::InputResult::Graph;
		};
		if (std::string why; !Integrations::PhysicalSky::ResolveOrgHandles(frame.physSky, run->owners, readPhysSky, why, false, true)) {
			NativeRefusals().Report("a run's Physical Sky resources", why);
			PrecipitationDraws::Keep(std::move(run->owners));
			return;
		}
		if (!ResolveRaindrops(frame, run->owners)) {
			PrecipitationDraws::Keep(std::move(run->owners));
			return;
		}
		// The drop copies belong to one volume: the denser rain's, while one weather's rain gives way to another's.
		const Fall* densest = nullptr;
		for (const auto& fall : captured->falls)
			if (fall.technique == kRainTechnique && (!densest || fall.density > densest->density))
				densest = &fall;
		bool rainDrawn = false;
		// GetRenderPasses' order: each geometry's layers, from the first.
		for (const auto& taken : captured->falls) {
			// The shared wind's gusts and shifts, as Hooks.cpp adds them to the engine's draws.
			Fall fall = taken;
			PlaceFall(fall, frame);
			if (auto& wind = globals::features::wind; wind.DriftsPrecipitation())
				wind.DriftPrecipitation(fall.technique == kRainTechnique, fall.windVelocity, fall.cubeSize, fall.compositeOffset, fall.frameVelocity);
			for (std::uint32_t layer = 0; layer < fall.layers; ++layer) {
				const std::uint32_t copies = &taken == densest && layer == 0 && frame.rain.enable ? globals::features::realRain.GetDropCopies() : 1u;
				Draw draw{};
				Family::Owners owners;
				std::string detail;
				if (const char* reason = BuildDraw(fall, layer, copies, *captured, frame, draw, owners, detail)) {
					NativeRefusals().Report(std::format("technique {}: {}", fall.technique, reason), detail);
					PrecipitationDraws::Keep(std::move(owners));
					continue;
				}
				for (auto& owner : owners)
					if (owner)
						run->owners.push_back(std::move(owner));
				run->draws.push_back(std::move(draw));
				rainDrawn |= &taken == densest;
			}
		}
		if (run->draws.empty()) {
			PrecipitationDraws::Keep(std::move(run->owners));
			return;
		}
		static bool logged = false;
		if (!std::exchange(logged, true))
			logger::info("[DCLF] precipitation: the first precipitation run ({} draws, from the frame ticket)", run->draws.size());
		const bool drawn = PrecipitationDraws::Submit(std::move(run));
		// The rain beyond the engine's volume goes over its drops, as D3D11 draws it.
		if (drawn && rainDrawn && frame.rain.enable)
			ORGRealRain::Get().Draw({ .occlusion = frame.occlusionValid ? frame.occlusion : densest->occlusionProjection, .occlusionSize = kOcclusionMapSize, .cubeSize = densest->cubeSize });
	}
}
