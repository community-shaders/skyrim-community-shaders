// Two constant rows and the soft effects' depth. The camera and the depth are sampled on the render thread by each commit, and the game's
// values are captured with the frame's globals.

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/FrameCamera.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/TerrainBlending/TerrainBlendingPasses.h"

#include <string_view>

namespace DCLF::Features::Effects
{
	namespace
	{
		/** @brief Far, near and far - near, as SetupTechnique (AE 107524) passes them. */
		void SampleEffectCamera(float* a_out)
		{
			namespace WorldPass = ::RenderGraph::Engine::Native::WorldPass;
			// The far plane is nearer inside a depth shift window.
			const auto current = WorldPass::CurrentCameraPlanes();
			const auto planes = current ? *current : WorldPass::CameraPlanes(false);
			a_out[0] = planes[1];
			a_out[1] = planes[0];
			a_out[2] = planes[1] - planes[0];
			a_out[3] = 0.0f;
		}

		/** @brief AlphaTestRef.yz (AE 415167, AE 415168), written only by BSTempEffectWeaponBlood. Game side. */
		void CaptureEffectBlood(float* a_out)
		{
			static const REL::Relocation<const float*> globals{ REL::Offset(Address::kEffectBlood) };
			const float* blood = globals.get();
			a_out[1] = blood[0];
			a_out[2] = blood[1];
		}

		constexpr std::string_view kDepthCopyId = "Engine::Depth::kPOST_ZPREPASS_COPY";

		/** @brief By id, as the colour passes declare it. */
		std::string_view SoftDepthId() { return TerrainBlendingPasses::Get().StandsInForDepth() ? TerrainBlendingPasses::kBlendedDepthId : kDepthCopyId; }
	}

	void RegisterFrame(Api::InstallContext& a_context)
	{
		a_context.RegisterFrameConstantRow({ .name = "effect camera", .row = kEffectCameraFrameRow, .sample = &SampleEffectCamera });
		a_context.RegisterFrameConstantRow({ .name = "effect blood", .row = kEffectBloodFrameRow, .capture = &CaptureEffectBlood });
		a_context.RegisterFrameTexture({ .name = "effect soft depth",
			.textureRegister = kSoftDepthRegister,
			.faces = true,
			.graphResources = { TerrainBlendingPasses::kBlendedDepthId, kDepthCopyId },
			.graphId = &SoftDepthId });
	}
}
