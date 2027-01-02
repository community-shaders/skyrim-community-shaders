// The game half takes the sky's precipitation geometries into the frame ticket (TicketPart::Precipitation). The render half computes a
// fall's constants as the engine's GetRenderPasses (AE 107044), SetupTechnique (AE 108346) and SetupGeometry (AE 108347) do for the
// ENVCUBE techniques, and draws at the main pass's blended draw point, after the forward epoch, where the engine's grouped alphas draw it.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LightLimitFix.h"
#include "Features/RealRain.h"
#include "Features/RealRain/RealRainPasses.h"
#include "Features/WindFeature.h"
#include "Globals.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/WorldPass.h"
#include "State.h"
#include "Utils/Logging.h"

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
			inline constexpr Engine::Offset kParticleShader{ { 415316 }, { 528370 } };
		}

		// BSParticleShaderProperty's source texture (NiSourceTexture*).
		constexpr std::size_t kSourceTexture = 0x140;
		constexpr std::uint64_t kZBufferTest = 1ull << 31, kZBufferWrite = 1ull << 32;
		// Under water (the shader state 391008 is 2) SetupGeometry draws the precipitation only where the stencil is 0xFF.
		constexpr std::uint32_t kUnderwaterStencilMode = 0x27, kUnderwaterStencilRef = 0xFF;
		constexpr std::int32_t kUnderwaterCamera = 2;
		// The grouped alphas' pass state SetupGeometry does not set.
		constexpr std::uint32_t kWriteMode = 1, kBlendExtra = 1, kDepthBias = 0;
		// SetupGeometry: blend mode 2 (additive), no cull, alpha test with reference 0.
		constexpr std::uint32_t kBlendMode = 2, kCull = 0;
		// SetupGeometry's sampler modes (address, filter). The occlusion map is read with Load.
		constexpr std::array<std::array<std::uint32_t, 2>, kMaterialSlots> kSamplers{ { { 0, 2 }, { 0, 0 }, { 0, 0 } } };

		struct Fall
		{
			// Held, as the source is: a plugin may replace the geometry's mesh before the draw.
			winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;
			std::uint64_t vertexDesc = 0;
			std::uint32_t triangles = 0;
			std::uint32_t technique = 0;  // EnvCubeSnow 4 (a snow emitter) or EnvCubeRain 5
			std::uint32_t layers = 0;     // the density rounded up
			std::uint32_t depthMode = 0;  // 1 test, 3 test and write
			winrt::com_ptr<ID3D11ShaderResourceView> source;
			// BSParticleShaderCubeEmitter's values, as Precipitation::Update left them. offset is the volume's drift in the world, velocity what moves
			// it, per game second.
			RE::NiPoint3 offset, velocity, frameVelocity, windVelocity;
			RE::NiPoint3 cameraOffset, compositeOffset;  // PlaceFall's
			float rotation = 0.0f, cubeSize = 0.0f, density = 0.0f;
			std::array<RE::NiPoint3, kMaxLayers> instanceOffsets{};
		};

		struct Captured
		{
			std::vector<Fall> falls;
			std::array<float, 2> scaleAdjust{};    // SetupTechnique's VS b0 x and y
			const RE::BSShader* shader = nullptr;  // the programs take their defines from its type
		};

		Family::RefusalLog& NativeRefusals()
		{
			static Family::RefusalLog log("[DCLF] precipitation: a rain or snow draw is not drawn");
			return log;
		}

		bool Shown(const RE::NiAVObject* a_object)
		{
			if (!a_object || !a_object->parent)
				return false;
			for (std::uint32_t depth = 0; a_object && depth < 64; a_object = a_object->parent, ++depth)  // lifetime-ok: the main thread, on the sky's own geometry
				if (a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					return false;
			return true;
		}

		/** @brief GetRenderPasses' layers: the density rounded up, at most the emitter's instance offsets. */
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

		/** @brief False when the engine would make no pass for it. */
		bool TakeFall(const RE::BSGeometry& a_geometry, Fall& a_out)
		{
			if (a_geometry.GetType().get() != RE::BSGeometry::Type::kTriShape)
				return false;
			const auto& data = a_geometry.GetGeometryRuntimeData();
			auto* property = netimmerse_cast<RE::BSParticleShaderProperty*>(data.shaderProperty.get());
			const auto* emitter = property ? reinterpret_cast<const RE::BSParticleShaderCubeEmitter*>(property->particleEmitter) : nullptr;  // lifetime-ok: the engine's GetRenderPasses follows it too for a shown fall
			if (!emitter)
				return false;
			using Type = RE::BSParticleShaderEmitter::EMITTER_TYPE;
			const auto& shape = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData();
			if (!shape.vertexCount || !data.rendererData)
				return false;
			// A volume of no size shows nothing.
			a_out.layers = emitter->cubeSize > 0.0f ? LayersOf(emitter->density) : 0u;
			if (!a_out.layers)
				return false;
			const auto& mesh = *reinterpret_cast<const Family::TriShape*>(data.rendererData);
			a_out.vertexBuffer.copy_from(mesh.vertexBuffer);
			a_out.indexBuffer.copy_from(mesh.indexBuffer);
			a_out.vertexDesc = mesh.vertexDesc;
			a_out.triangles = shape.triangleCount;
			a_out.technique = emitter->emitterType.get() == Type::kSnow ? 4u : kRainTechnique;
			const auto flags = property->flags.underlying();
			a_out.depthMode = (flags & kZBufferTest) ? ((flags & kZBufferWrite) ? 3u : 1u) : 0u;
			a_out.source.copy_from(Family::ViewOf(Engine::At<const void*>(property, kSourceTexture)));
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

		std::shared_ptr<const void> Capture()
		{
			auto* sky = CS_ENGINE_READ(Sky, globals::game::sky);
			auto* precip = sky ? sky->precip : nullptr;
			if (!precip)
				return nullptr;
			CS_ENGINE_READ_MARK(Scene);
			auto out = std::make_shared<Captured>();
			// Both blend additively, so their order shows only in the TAA mask.
			for (const auto* geometry : { Snapshot::PrecipitationOcclusion::FadingFall(*precip), precip->currentPrecip.get() }) {
				if (!geometry || !Shown(geometry))
					continue;
				Fall fall;
				if (TakeFall(*geometry, fall))
					out->falls.push_back(std::move(fall));
			}
			if (out->falls.empty())
				return nullptr;
			CS_ENGINE_READ_MARK(ShaderManagerState);
			out->scaleAdjust = Engine::ParticleScaleAdjust();
			out->shader = Engine::Global<const RE::BSShader*>(Address::kParticleShader);
			static bool logged = false;
			if (!std::exchange(logged, true)) {
				const auto& fall = out->falls.front();
				logger::info("[DCLF] precipitation: the first frame ticket with precipitation ({} geometries; technique {}, {} layers, {} triangles, cube {})",
					out->falls.size(), fall.technique, fall.layers, fall.triangles, fall.cubeSize);
			}
			return out;
		}

		struct Frame
		{
			std::array<std::uint32_t, kTargets.size()> colourFormats{};
			std::uint32_t depthFormat = 0;
			float viewProj[16]{};                             // unjittered, as the engine's constant rows
			std::array<float, 16> occlusion{};                // the occlusion projection from the drawn eye
			float inverseWidth = 0.0f, inverseHeight = 0.0f;  // kMAIN's
			bool underwater = false;
			ID3D11ShaderResourceView* occlusionMap = nullptr;
			ID3D11ShaderResourceView* underwaterMask = nullptr;
			std::array<std::byte, Family::LitHeaders::kStrictLightBytes> strictLights{};
			Deferred::DirectionalShadowLightData directionalShadow{};
			Integrations::PhysicalSky::LatchedHandles physSky;
			RainConstants rain{};
			double behind = 0.0;  // game seconds the drawn frame is behind the ticket
		};

		/** @brief Moves the volume as Precipitation::Update does, but for the presented time and the drawn eye: half a cube ahead of it. */
		void PlaceFall(Fall& a_fall, const Frame& a_frame)
		{
			const float cube = a_fall.cubeSize;
			const auto behind = static_cast<float>(a_frame.behind);
			const RE::NiPoint3 offset = a_fall.offset - a_fall.velocity * behind - Snapshot::FrameCamera::DrawnEye();
			a_fall.compositeOffset = { std::fmod(offset.x, cube), std::fmod(offset.y, cube), std::fmod(offset.z, cube) };
			const auto& r = Snapshot::FrameCamera::View().rotation.entry;
			a_fall.cameraOffset = RE::NiPoint3{ r[0][0], r[1][0], r[2][0] } * (cube * 0.5f);
		}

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
			const auto& bufferDim = globals::state->lastSharedData.BufferDim;
			rain.renderSize[0] = bufferDim.x;
			rain.renderSize[1] = bufferDim.y;
			rain.fallPhase = values.FallPhase;
			rain.motionStretch = values.MotionStretch;
			rain.rainVisibility = values.RainVisibility;
			rain.rainRate = values.RainRate;
			rain.storminess = values.Storminess;
			rain.eyeHeight = Snapshot::FrameCamera::DrawnEye().z;
			rain.enable = 1;
		}

		/** @brief A null view while Real Rain is off. False, logged, when it cannot be read. */
		bool ResolveRaindrops(Frame& a_frame, Family::Owners& a_owners)
		{
			auto* view = a_frame.rain.enable ? globals::features::realRain.GetRaindropSRV() : nullptr;
			const auto tag = GpuTextures::Tag(GpuTextures::Source::FamilyHeader, static_cast<std::uint32_t>(Family::LitHeaders::kRegisters.size()));
			Util::Outcome failure;
			if (Family::SlotTexture(view, Kind::Texture2D, tag, a_frame.rain.raindropNormals, a_owners, &failure) != Family::SlotResult::Ok) {
				NativeRefusals().Report(Family::ResultOf(failure), "the raindrop texture could not be imported", GpuTextures::DescribeFailure(view, RealRain::kRaindropTextureSlot, failure));
				return false;
			}
			return true;
		}

		void FillConstants(const Fall& a_fall, const Captured& a_captured, const Frame& a_frame, DrawConstants& a_out)
		{
			const auto copy = [](const RE::NiPoint3& a_point, float* a_to) {
				a_to[0] = a_point.x;
				a_to[1] = a_point.y;
				a_to[2] = a_point.z;
			};
			for (std::uint32_t layer = 0; layer < a_fall.layers; ++layer) {
				copy((a_fall.compositeOffset - a_fall.cameraOffset) + a_fall.instanceOffsets[layer], a_out.layers[layer]);
				// The density past the layers below, at most 1.
				a_out.layers[layer][3] = std::clamp(a_fall.density - static_cast<float>(layer), 0.0f, 1.0f);
			}
			std::ranges::copy(a_frame.viewProj, a_out.viewProj);
			std::ranges::copy(a_frame.occlusion, a_out.occlusion);
			copy(a_fall.cameraOffset, a_out.cameraOffset);
			a_out.cubeSize = a_fall.cubeSize;
			copy(a_fall.frameVelocity, a_out.velocity);
			a_out.rotation = a_fall.rotation;
			a_out.scaleAdjust = a_captured.scaleAdjust;
			a_out.inverseTargetSize[0] = a_frame.inverseWidth;
			a_out.inverseTargetSize[1] = a_frame.inverseHeight;
			const auto& permutation = globals::state->permutationData;
			a_out.descriptors[0] = a_fall.technique;
			a_out.descriptors[1] = 0;
			a_out.descriptors[2] = permutation.ExtraShaderDescriptor & ~static_cast<std::uint32_t>(State::ExtraShaderDescriptors::SourceAlphaBlend);
			a_out.descriptors[3] = permutation.ExtraFeatureDescriptor;
			a_out.physSky = a_frame.physSky;
			if (a_fall.technique == kRainTechnique)
				a_out.rain = a_frame.rain;
		}

		/** @brief kMAIN's, as SetupGeometry's TextureSize takes the bound colour target's. */
		void MainInverseSize(Frame& a_frame)
		{
			namespace Vars = ::RenderGraph::Frame::Vars;
			const auto shapes = Vars::Adopted(Vars::EngineTargetShapes());
			const auto& shape = shapes.colours[static_cast<std::size_t>(RE::RENDER_TARGET::kMAIN)];
			a_frame.inverseWidth = shape.width ? 1.0f / static_cast<float>(shape.width) : 0.0f;
			a_frame.inverseHeight = shape.height ? 1.0f / static_cast<float>(shape.height) : 0.0f;
		}

		/** @brief Null when read, else why the draws stay undrawn. Render owner. */
		const char* ReadFrame(Frame& a_frame)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			if (!renderer)
				return "no renderer";
			for (std::size_t i = 0; i < kTargets.size(); ++i)
				if (!(a_frame.colourFormats[i] = Family::ColourFormat(kTargets[i])))
					return "a colour target with no format";
			const auto& depths = renderer->GetDepthStencilData().depthStencils;
			a_frame.depthFormat = Family::DepthFormat(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			if (!a_frame.depthFormat)
				return "no depth format";
			a_frame.occlusionMap = Unwrap(depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP].depthSRV);
			a_frame.underwaterMask = Unwrap(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kUNDERWATER_MASK].SRV);
			const auto& frame = Snapshot::FrameCamera::Main().data;
			std::memcpy(a_frame.viewProj, &frame.CameraViewProjUnjittered, sizeof(a_frame.viewProj));
			if (!Snapshot::FrameCamera::View().valid)
				return "no camera view";
			const auto* occlusion = Snapshot::PrecipitationOcclusion::Current();
			if (!occlusion || !occlusion->mask.valid)
				return "no camera of the occlusion map";
			a_frame.occlusion = Snapshot::PrecipitationOcclusion::DrawnProjection(*occlusion);
			if (const auto& snapshot = Snapshot::Current())
				a_frame.behind = std::clamp(snapshot->gameTime - Snapshot::PresentationClock::GameTime(*snapshot), 0.0, 1.0);
			ReadRain(a_frame);
			MainInverseSize(a_frame);
			a_frame.underwater = WorldPass::Underwater() == kUnderwaterCamera;
			if (globals::features::lightLimitFix.loaded)
				std::memcpy(a_frame.strictLights.data(), &globals::features::lightLimitFix.strictLightData, a_frame.strictLights.size());
			a_frame.directionalShadow = Deferred::Sun().light;
			static_assert(sizeof(a_frame.directionalShadow) == Family::LitHeaders::kDirectionalShadowBytes, "t98's record");
			return nullptr;
		}

		/** @brief One draw repeats the volume for every layer. a_copies: the first layer's volumes, for Real Rain's drop density. */
		Family::PassResult BuildDraw(const Fall& a_fall, std::uint32_t a_copies, const Captured& a_captured, const Frame& a_frame, Draw& a_draw,
			Family::Owners& a_owners, std::string& a_why)
		{
			using enum Family::PassResult;
			const std::uint32_t stencilMode = a_frame.underwater ? kUnderwaterStencilMode : 0u;
			if (!Family::DescribeStates(a_draw.key, Pipeline::EngineBlendState(kBlendMode, 0, kWriteMode, kBlendExtra), Pipeline::EngineDepthStencilState(a_fall.depthMode, stencilMode),
					Pipeline::EngineRasterState(0, kCull, kDepthBias, 0))) {
				a_why = "a depth-stencil, blend or rasterizer state with no description";
				return Failed;
			}
			// Refractive drops cover what is behind them, where the engine's rain adds to it.
			if (a_fall.technique == kRainTechnique && a_frame.rain.enable)
				Family::SetAlphaOver(a_draw.key, D3D11_BLEND_ONE);
			a_draw.stencilRef = a_frame.underwater ? kUnderwaterStencilRef : 0u;
			std::ranges::copy(a_frame.colourFormats, a_draw.key.colourFormats.begin());
			a_draw.key.depthFormat = a_frame.depthFormat;
			a_draw.key.descriptor = a_fall.technique;
			a_draw.key.defineStage = Family::DefineStage::Pixel;

			auto& c = a_draw.latch.constants;
			FillConstants(a_fall, a_captured, a_frame, c);
			std::memcpy(a_draw.latch.strictLights, a_frame.strictLights.data(), a_frame.strictLights.size());
			std::memcpy(a_draw.latch.directionalShadow, &a_frame.directionalShadow, Family::LitHeaders::kDirectionalShadowBytes);
			if (!a_captured.shader) {
				a_why = "no particle shader";
				return Failed;
			}
			bool building = false;
			a_draw.program = PrecipitationDraws::Programs().Get(a_draw.key, &building);
			if (!a_draw.program) {
				a_why = building ? Family::kProgramBuilding : "its program cannot be built";
				return building ? LeftOut : Failed;
			}

			const Family::TriShape shape{ a_fall.vertexBuffer.get(), a_fall.indexBuffer.get(), a_fall.vertexDesc };
			if (Family::LatchTriangles(&shape, a_fall.triangles, Family::kEveryAttribute, a_draw, c, a_owners, a_why) != Family::GeometryResult::Ok)
				return Failed;
			c.volumeIndexCount = a_draw.indexCount;
			c.volumeCopies = a_copies;
			a_draw.indexCount *= a_copies + a_fall.layers - 1;

			const std::array<ID3D11ShaderResourceView*, kMaterialSlots> views{ a_fall.source.get(), a_frame.occlusionMap, a_frame.underwaterMask };
			for (std::uint32_t t = 0; t < kMaterialSlots; ++t)
				if (const auto bound = Family::BindSlot(views[t], Kind::Texture2D, t, kSamplers[t][0], kSamplers[t][1], PrecipitationDraws::Clients().Reader(), c,
						a_owners, a_why);
					bound != Drawn)
					return bound;

			a_draw.viewport = Family::FrameViewport(static_cast<std::int32_t>(kTargets[0]), static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN), kDepthBias, WorldPass::InShiftWindow());
			return Drawn;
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
		if (!PrecipitationDraws::Clients().CanTake())
			return;
		Frame frame;
		if (const char* reason = ReadFrame(frame)) {
			NativeRefusals().Report(reason);
			return;
		}
		auto run = std::make_shared<Run>();
		const auto read = PrecipitationDraws::Clients().Reader();
		const auto resolve = [&] {
			if (!Family::ResolveHeaders(Family::LitHeaders::kRegisters, Family::LitHeaders::kKinds, run->headerIndices, read, NativeRefusals(), "a run"))
				return false;
			if (std::string why; !Integrations::PhysicalSky::ResolveLatchedHandles(frame.physSky, run->owners, read, why, false, true)) {
				NativeRefusals().Report("a run's Physical Sky resources", why);
				return false;
			}
			return ResolveRaindrops(frame, run->owners);
		};
		if (!resolve()) {
			PrecipitationDraws::Clients().Keep(std::move(run->owners));
			return;
		}
		// The drop copies belong to the denser rain's volume while one weather's rain gives way to another's.
		const Fall* densest = nullptr;
		for (const auto& fall : captured->falls)
			if (fall.technique == kRainTechnique && (!densest || fall.density > densest->density))
				densest = &fall;
		bool rainDrawn = false;
		for (const auto& taken : captured->falls) {
			Fall fall = taken;
			PlaceFall(fall, frame);
			if (auto& wind = globals::features::wind; wind.DriftsPrecipitation())
				wind.DriftPrecipitation(fall.technique == kRainTechnique, fall.windVelocity, fall.cubeSize, fall.compositeOffset, fall.frameVelocity);
			const std::uint32_t copies = &taken == densest && frame.rain.enable ? globals::features::realRain.GetDropCopies() : 1u;
			Draw draw{};
			std::string why;
			if (const auto built = BuildDraw(fall, copies, *captured, frame, draw, run->owners, why); built != Family::PassResult::Drawn) {
				NativeRefusals().Report(built, std::format("technique {}", fall.technique), why);
				continue;
			}
			run->draws.push_back(std::move(draw));
			rainDrawn |= &taken == densest;
		}
		if (run->draws.empty()) {
			PrecipitationDraws::Clients().Keep(std::move(run->owners));
			return;
		}
		static bool logged = false;
		if (!std::exchange(logged, true))
			logger::info("[DCLF] precipitation: the first precipitation run ({} draws, from the frame ticket)", run->draws.size());
		const bool drawn = PrecipitationDraws::Clients().Submit(std::move(run));
		if (drawn && rainDrawn && frame.rain.enable)
			RealRainPasses::Get().Draw({ .occlusion = frame.occlusion, .occlusionSize = kOcclusionMapSize, .cubeSize = densest->cubeSize });
	}
}
