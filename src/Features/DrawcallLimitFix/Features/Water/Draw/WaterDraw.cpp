#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "RenderGraph/Native/WorldPass.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/UnifiedWater/WorldFlowMap.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "State.h"

#include <Render/Runtime/NullViews.h>
#include <atomic>

namespace DCLF::Features::Water::Indirect
{
	namespace
	{

		// RE::RENDER_TARGET values (Water.h's kMaskTargets and kSurfaceTargets).
		constexpr std::uint32_t kMainTarget = 1, kNormalMaskTarget = 4, kNormalMaskSwapTarget = 5, kMotionVectorTarget = 7, kRawWaterTarget = 88;

		const void* WaterShaderSource() { return ShaderPrograms::FamilyShader(Api::ProgramFamily::Water); }

		/** @brief A vertex colour makes the stencil pass 6E. */
		constexpr bool HasColours(std::uint64_t a_vertexLayout) { return ((static_cast<std::uint32_t>(a_vertexLayout) >> 0x16) & 0x3C) != 0; }

		/** @brief The Stencil technique, with Vc when the geometry has colours. */
		Api::ProgramKey MaskProgramKey(const Api::ProgramKey& a_key)
		{
			auto key = a_key;
			key.vertexDescriptor = key.pixelDescriptor = Port::RawDescriptor(HasColours(a_key.vertexLayout) ? Port::kMaskColorsPass : Port::kMaskPass);
			return key;
		}

		/** @brief The stencil is off, for which the engine's reference is 0xFF. */
		bool DrawsMask(const Api::ProgramKey&, std::uint8_t& a_stencilRef)
		{
			a_stencilRef = 0xFF;
			return true;
		}

		/** @brief A key the surface cannot draw fails its build in SurfaceState and draws nothing. */
		bool DrawsSurface(const Api::ProgramKey&, std::uint8_t& a_stencilRef)
		{
			a_stencilRef = WaterScene::kSurfaceStencilRef;
			return true;
		}

		/** @brief Writes only the normals mask and the motion vectors, with the stencil off, as the engine draws water without a water-type bit. */
		bool MaskState(const Api::ProgramKey&, Api::DeferredRangeState& a_state)
		{
			a_state = { .writeMode = kMaskWriteMode, .depthMode = kMaskDepthMode, .stencilMode = 0, .stencilWriteMask = 0, .twoSided = true };
			return true;
		}

		/** @brief The plain techniques (0, LOD and simple, without Wading), also under water. Tests bit 0 (mode 30, ref 1) whatever the water type. */
		bool SurfaceState(const Api::ProgramKey& a_key, Api::DeferredRangeState& a_state)
		{
			const std::uint32_t technique = Port::TechniqueOf(a_key.vertexDescriptor);
			if (technique != 0 && technique != Port::kTechniqueLod && technique != Port::kTechniqueSimple)
				return false;
			if (a_key.vertexDescriptor & Port::Flag::kWading)
				return false;
			a_state = { .writeMode = kSurfaceWriteMode, .depthMode = kSurfaceDepthMode, .stencilMode = kSurfaceStencilMode, .twoSided = true };
			return true;
		}

		/** @brief Technique 8 of the same shape. */
		Api::ProgramKey UnderwaterProgramKey(const Api::ProgramKey& a_key)
		{
			auto key = a_key;
			key.vertexDescriptor = Port::UnderwaterDescriptor(a_key.vertexDescriptor);
			key.pixelDescriptor = Port::UnderwaterDescriptor(a_key.pixelDescriptor);
			return key;
		}

		/** @brief As the adopted snapshot took it. Render thread. */
		bool CameraUnderwater()
		{
			const auto* block = Snapshot::CurrentBlock<Port::GameBlock>();
			return block && block->inputs.cameraUnderwater;
		}

		/** @brief The normals target alternates with its swap by frame: set 0 has kNORMAL_TAAMASK_SSRMASK and set 1 its swap. */
		FrameAnchors::Texture MaskTarget(std::uint32_t a_variant, std::uint32_t a_index)
		{
			if (a_index > 1)
				return nullptr;
			const std::uint32_t normals = a_variant ? kNormalMaskSwapTarget : kNormalMaskTarget;
			return FrameAnchors::EngineTexture(FrameAnchors::Colour(a_index == 0 ? normals : kMotionVectorTarget));
		}

		/** @brief GetImageSpaceRenderTarget_TAAMASK_SSRMASK_SWAP (100460): the swap on every other frame while SSR is on. Render thread. */
		std::uint32_t MaskVariant()
		{
			return ::RenderGraph::Engine::Native::WorldPass::NormalsTarget() == static_cast<std::int32_t>(kNormalMaskSwapTarget) ? 1u : 0u;
		}

		/** @brief kMAIN, or kRAW_WATER when ISWaterBlend composites the water. The two share a format. */
		FrameAnchors::Texture SurfaceTarget(std::uint32_t a_variant, std::uint32_t a_index)
		{
			return a_index == 0 ? FrameAnchors::EngineTexture(FrameAnchors::Colour(a_variant ? kRawWaterTarget : kMainTarget)) : nullptr;
		}

		/** @brief 1 for kRAW_WATER. The RenderWorld driver decides it, in place of the global SetupTechnique reads (528167 / 415112). Render thread. */
		std::uint32_t SurfaceVariant()
		{
			return ::RenderGraph::Engine::Native::WorldPass::RawWater() ? 1u : 0u;
		}

		/** @brief Whether the view's water pass, which draws its range, is in the graphs. */
		bool MaskHostReady() { return WaterDraws::Clients().Registered(View::Mask); }
		bool SurfaceHostReady() { return WaterDraws::Clients().Registered(View::Surface); }

		/** @brief None in an interior, or before the map is made. */
		std::string_view FlowMapId()
		{
			const auto* block = Snapshot::CurrentBlock<Port::GameBlock>();
			return block && !block->inputs.inInterior && WaterFlowMap::Current() ? WaterFlowMap::kId : std::string_view{};
		}

		/** @brief CS leaves t3 empty where the engine binds kREFLECTIONS: in an interior, outside the map menu. */
		bool GlobalCubeUnbound()
		{
			const auto* block = Snapshot::CurrentBlock<Port::GameBlock>();
			return block && block->inputs.inInterior && !(globals::state && globals::state->isMapMenuOpen);
		}
		constexpr std::string_view kRefractionId = "Engine::kMAIN Copy", kDepthId = "Engine::Depth::kPOST_ZPREPASS_COPY", kSsrId = "Engine::kSSR",
								   kSsrRawId = "Engine::kSSR_RAW", kGlobalCubeId = "Engine::Cubemap::kREFLECTIONS";
		std::string_view RefractionId() { return kRefractionId; }
		std::string_view DepthId() { return kDepthId; }
		std::string_view SsrId() { return kSsrId; }
		std::string_view SsrRawId() { return kSsrRawId; }
		std::string_view GlobalCubeId() { return GlobalCubeUnbound() ? std::string_view{} : kGlobalCubeId; }
	}

	void Register(Api::InstallContext& a_context)
	{
		a_context.RegisterProgramFamily({
			.family = Api::ProgramFamily::Water,
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Water),
			.name = "Water",
			.keyName = "water",
			.sourcePath = "Data/Shaders/Water.hlsl",
			.build = Api::ProgramBuild::DeferredRanges,
			.programSource = &WaterShaderSource,
		});
		a_context.RegisterDeferredRange({ .slot = Api::DeferredRangeSlot::Range0,
			.name = "water-mask",
			.timing = "cs.dclf.deferred.water-mask",
			.family = Api::ProgramFamily::Water,
			.draws = &DrawsMask,
			.target = &MaskTarget,
			.variants = 2,
			.variant = &MaskVariant,
			.programKey = &MaskProgramKey,
			.state = &MaskState,
			.hostReady = &MaskHostReady });
		a_context.RegisterDeferredRange({ .slot = Api::DeferredRangeSlot::Range1,
			.name = "water-surface",
			.timing = "cs.dclf.deferred.water-surface",
			.family = Api::ProgramFamily::Water,
			.draws = &DrawsSurface,
			.target = &SurfaceTarget,
			.variants = 2,
			.variant = &SurfaceVariant,
			.alternateKey = &UnderwaterProgramKey,
			.alternate = &CameraUnderwater,
			.state = &SurfaceState,
			.hostReady = &SurfaceHostReady });
		// Graph passes write the engine's targets, so each is read by its published id.
		a_context.RegisterFrameTexture({ .name = "water refraction",
			.textureRegister = kRefractionRegister,
			.faces = true,
			.graphResources = { kRefractionId },
			.graphId = &RefractionId });
		a_context.RegisterFrameTexture(
			{ .name = "water depth", .textureRegister = kDepthRegister, .faces = true, .graphResources = { kDepthId }, .graphId = &DepthId });
		a_context.RegisterFrameTexture({ .name = "water flow map",
			.textureRegister = kFlowMapRegister,
			.faces = true,
			.graphResources = { WaterFlowMap::kId },
			.graphId = &FlowMapId,
			.declared = org::runtime::NullViewKind::StructuredBuffer });
		a_context.RegisterFrameTexture({ .name = "water SSR", .textureRegister = kSsrRegister, .faces = true, .graphResources = { kSsrId }, .graphId = &SsrId });
		a_context.RegisterFrameTexture(
			{ .name = "water SSR raw", .textureRegister = kSsrRawRegister, .faces = true, .graphResources = { kSsrRawId }, .graphId = &SsrRawId });
		a_context.RegisterFrameTexture({ .name = "water global cube",
			.textureRegister = kGlobalCubeRegister,
			.faces = true,
			.graphResources = { kGlobalCubeId },
			.graphId = &GlobalCubeId,
			.declared = org::runtime::NullViewKind::TextureCube });
		logger::info("[DCLF] water: the Water program family and the water-mask and water-surface deferred ranges are registered");
	}
}
