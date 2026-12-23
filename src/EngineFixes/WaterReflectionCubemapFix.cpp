#include "WaterReflectionCubemapFix.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix.h"
#include "Globals.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "State.h"
#include "Utils/NativeHooks.h"

namespace
{
	/** @brief Builds a dynamic cubemap reflection the way TESWaterReflections' constructor builds an exterior water's, with no water material. */
	RE::TESWaterReflections* CreateDynamicReflections()
	{
		auto* reflections = RE::malloc<RE::TESWaterReflections>();
		if (!reflections)
			return nullptr;
		std::memset(static_cast<void*>(reflections), 0, sizeof(RE::TESWaterReflections));
		*reinterpret_cast<std::uintptr_t*>(reflections) = RE::VTABLE_TESWaterReflections[0].address();
		stl::atomic_ref objectCount{ *RE::NiRefObject::GetTotalObjectCount() };
		++objectCount;

		reflections->flags.set(RE::TESWaterReflections::Flags::kDynamicCubemap);
		for (std::uint32_t side = 0; side < std::size(reflections->cubeMapSides); ++side)
			reflections->cubeMapSides[side] = { side, 0.0f };
		reflections->IncRefCount();
		return reflections;
	}
}

void WaterReflectionCubemapFix::Install()
{
	installed = true;
	stl::detour_thunk<Main_RenderWaterEffects>(REL::RelocationID(35561, 36560));
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
	NativeHooks::ReplacedBy<Main_RenderWaterEffects>("the capture's water update (RenderGraph/Native/WaterEffects.cpp)");
	NativeHooks::ReplacedBy<BSWaterShader_SetupGeometry>("the water draws (Features/Water)");
	NativeHooks::ReplacedBy<BSCubeMapCamera_RenderCubemap>("the capture's water update, which records the faces");
	// With DCLF, CS's water update records the faces and calls RenderExteriorCubemap itself. CS_DCLF=0 keeps the engine's face render.
	faceHook = !RenderGraph::Engine::GraphMode() || !DrawcallLimitFix::SwitchedOn();
	if (faceHook)
		stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);
}

bool WaterReflectionCubemapFix::SceneChanged()
{
	const auto tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
	if (!installed || !tes)
		return false;

	const auto interiorCell = tes->interiorCell;
	const auto worldSpace = interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
	static const RE::TESObjectCELL* previousInteriorCell = nullptr;
	static const RE::TESWorldSpace* previousWorldSpace = nullptr;
	static bool initialized = false;
	if (initialized && interiorCell == previousInteriorCell && worldSpace == previousWorldSpace)
		return false;
	previousInteriorCell = interiorCell;
	previousWorldSpace = worldSpace;
	initialized = true;
	return true;
}

void WaterReflectionCubemapFix::ClearCubemap()
{
	const auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	const auto context = globals::d3d::context;
	if (!renderer || !context)
		return;

	auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	for (auto* rtv : reflections.cubeSideRTV)
		if (!rtv)
			return;

	const float clear[4]{};
	// The faces can be tripwire handles (CS_ORG_ENGINE_TARGET_HANDLES): DXVK's context takes the objects they wrap.
	for (auto* rtv : reflections.cubeSideRTV)
		context->ClearRenderTargetView(RenderGraph::Engine::Tripwire::Unwrap(rtv), clear);
}

void WaterReflectionCubemapFix::RenderExteriorCubemap(bool a_mapOpen)
{
	// Dynamic Cubemaps and IBL read the cubemap every frame outdoors, but the engine renders it only for dynamic-cubemap water
	const auto sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
	if (!installed || !sky || sky->mode.get() != RE::Sky::Mode::kFull || a_mapOpen)
		return;

	const auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	const auto waterSystem = CS_ENGINE_READ(Water, CapturePoint, RE::TESWaterSystem::GetSingleton());
	if (!player || !player->GetParentCell() || !waterSystem)
		return;

	if (!exteriorReflections)
		exteriorReflections = CreateDynamicReflections();
	if (!exteriorReflections)
		return;

	// TESWaterSystem::Update holds this lock while it updates the water's own reflections
	RE::BSSpinLockGuard guard(waterSystem->lock);
	DrawcallLimitFix::UpdateWaterReflection(exteriorReflections);
}

void WaterReflectionCubemapFix::Main_RenderWaterEffects::thunk()
{
	if (SceneChanged())
		ClearCubemap();
	func();
	if (faceHook && lastCubemapFrame != globals::state->frameCount)
		RenderExteriorCubemap(globals::state->isMapMenuOpen);
}

void WaterReflectionCubemapFix::BSWaterShader_SetupGeometry::thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
{
	func(shader, pass, renderFlags);

	const auto tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
	const auto renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
	const auto shadowState = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState);
	if (!tes || !renderer || !shadowState || globals::state->isMapMenuOpen)
		return;

	const auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	if (!REX::W32::AsReal(reflections.SRV) || REX::W32::AsReal(shadowState->GetRuntimeData().PSTexture[3]) != REX::W32::AsReal(reflections.SRV))
		return;

	if (!tes->interiorCell) {
		const auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
		const auto cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !cell->IsInteriorCell())
			return;
	}

	shadowState->SetPSTexture(3, nullptr);
}

void WaterReflectionCubemapFix::BSCubeMapCamera_RenderCubemap::thunk(RE::NiAVObject* camera, int faces, bool a3, bool a4, bool a5)
{
	lastCubemapFrame = globals::state->frameCount;
	func(camera, faces, a3, a4, a5);
}
