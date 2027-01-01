#include "Snapshot/CoreFrame.h"

#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Features/LinearLighting.h"
#include "Features/SkySync.h"
#include "Globals.h"
#include "Utils/Game.h"
#include "Utils/Moon.h"

namespace Snapshot
{
	namespace
	{
		void CaptureLight(CoreFrame& a_core, bool a_loading)
		{
			const auto* shaderManager = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
			const auto& transform = shaderManager->directionalAmbientTransform;
			for (int row = 0; row < 3; ++row)
				for (int column = 0; column < 3; ++column)
					a_core.dalc[row * 3 + column] = transform.rotate.entry[row][column];
			a_core.dalc[9] = transform.translate.x;
			a_core.dalc[10] = transform.translate.y;
			a_core.dalc[11] = transform.translate.z;

			auto* shadowSceneNode = shaderManager->shadowSceneNode[0];
			// A load tears the sun light down while the pointer still names it, so the block keeps its defaults then.
			const auto* sunLight = shadowSceneNode && !a_loading ? shadowSceneNode->GetRuntimeData().sunLight : nullptr;
			const auto* light = sunLight ? skyrim_cast<RE::NiDirectionalLight*>(sunLight->light.get()) : nullptr;
			if (!light)
				return;
			const auto& lightData = light->GetLightRuntimeData();
			const auto& linearLighting = globals::features::linearLighting;
			a_core.dirLightColor = lightData.diffuse;
			a_core.dirLightFade = lightData.fade;
			a_core.dirLightDirection = light->GetWorldDirection();
			a_core.dirLightOverridden = linearLighting.IsSunlightOverridden(light);
			a_core.sunlightScale = linearLighting.GetSunlightScale(light);
		}

		void CaptureSky(CoreFrame& a_core)
		{
			const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky);
			if (!sky)
				return;
			a_core.hideSky = sky->flags.any(RE::Sky::Flags::kHideSky);
			a_core.fullSky = sky->mode.get() == RE::Sky::Mode::kFull;
			const auto& skySync = globals::features::skySync;
			const auto toFloat4 = [](const RE::NiPoint3& a_dir) { return float4{ a_dir.x, a_dir.y, a_dir.z, 0.0f }; };
			const auto moonColor = [&](const RE::Moon* a_moon, const Util::ColorSpace::LightColor& a_base) {
				return Util::Moon::GetLightColor(a_moon, a_base, skySync.settings.NewMoonIntensity.Adopted(), skySync.settings.CrescentMoonIntensity.Adopted(), skySync.settings.FullMoonIntensity.Adopted());
			};

			if (const auto* sun = sky->sun; sun && sun->root && sky->root) {
				a_core.sunDirection = toFloat4(skySync.GetCelestialDirection(sky, SkySync::Caster::Sun));
				if (sun->sunBase)
					if (const auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(sun->sunBase->GetGeometryRuntimeData().shaderProperty.get())) {
						const auto& color = property->kBlendColor;
						a_core.sun = { .color = { color.red, color.green, color.blue }, .intensity = color.alpha, .alpha = color.alpha };
					}
			}
			if (const auto* masser = sky->masser) {
				a_core.masserDirection = toFloat4(skySync.GetCelestialDirection(sky, SkySync::Caster::Masser));
				if (masser->root && !masser->root->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					a_core.masser = moonColor(masser, Util::Moon::MasserBaseColor);
			}
			// Drawn without Effects 11's cloud scattering. The sky permutation finds its draws by this geometry.
			constexpr std::uint16_t kNoScatteringCloudLayer = 28;
			if (sky->clouds && kNoScatteringCloudLayer < sky->clouds->numLayers)
				a_core.noScatteringCloud = EngineRef(sky->clouds->clouds[kNoScatteringCloudLayer].get());
			if (const auto* secunda = sky->secunda) {
				a_core.secundaMoonMesh = EngineRef(secunda->moonMesh.get());
				a_core.secundaShadowMesh = EngineRef(secunda->shadowMesh.get());
				a_core.secundaDirection = toFloat4(skySync.GetCelestialDirection(sky, SkySync::Caster::Secunda));
				if (secunda->root && !secunda->root->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					a_core.secunda = moonColor(secunda, Util::Moon::SecundaBaseColor);
			}
		}
	}

	void CaptureCore(Builder& a_builder)
	{
		CoreFrame core{};
		const auto& main = a_builder.GameCamera();
		if (main.valid) {
			core.cameraNear = main.frustum.fNear;
			core.cameraFar = main.frustum.fFar;
		} else if (const auto* camera = CS_ENGINE_READ(Camera, RE::Main::WorldRootCamera())) {
			const auto& frustum = camera->GetRuntimeData2().viewFrustum;
			core.cameraNear = frustum.fNear;
			core.cameraFar = frustum.fFar;
		}
		// Finding a setting by name scans every INI setting, and they live as long as the game.
		static const RE::Setting* clampSetting = RE::GetINISetting("fDRClampOffset:Display");
		static const RE::Setting* gammaSetting = RE::GetINISetting("fGamma:Display");
		if (const auto* clamp = CS_ENGINE_READ(Ini, clampSetting))
			core.drClampOffset = clamp->data.f;
		if (const auto* gamma = CS_ENGINE_READ(Ini, gammaSetting); gamma && gamma->data.f > 0.0f)
			core.inverseGamma = 1.0f / gamma->data.f;
		core.fovDegrees = Util::GetGameWorldFOVDegrees();
		core.noSky = Util::IsGameInterior();
		if (const auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()))
			core.worldspace = player->GetWorldspace();
		CaptureLight(core, a_builder.Built().menus.loading);
		CaptureSky(core);
		// Each cell is read at its centre, so a position on a border never names its neighbour.
		if (main.valid) {
			core.waterCell = { static_cast<std::int32_t>(std::floor(main.position.x / 4096.0f)), static_cast<std::int32_t>(std::floor(main.position.y / 4096.0f)) };
			constexpr int reach = kWaterCells / 2;
			for (int k = -reach; k <= reach; ++k)
				for (int i = -reach; i <= reach; ++i) {
					const RE::NiPoint3 centre{ (static_cast<float>(core.waterCell[0] + i) + 0.5f) * 4096.0f, (static_cast<float>(core.waterCell[1] + k) + 0.5f) * 4096.0f,
						main.position.z };
					core.water[(i + reach) + (k + reach) * kWaterCells] = Util::TryGetWaterData(centre);
				}
		} else
			core.water.fill(float4(1.0f, 1.0f, 1.0f, -FLT_MAX));
		a_builder.Set(core);
	}

	const CoreFrame& Core(std::source_location a_where)
	{
		static const CoreFrame empty{};
		const auto* core = CurrentBlock<CoreFrame>(a_where);
		return core ? *core : empty;
	}
}
