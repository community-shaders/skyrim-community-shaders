// The engine state BSWaterShader's setup reads each frame, and a water shape's own fields.

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/WorldPass.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LinearLighting.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "State.h"

#include <bit>
#include <cstring>

namespace DCLF::Features::Water::Port
{
	namespace
	{
		template <class T>
		T Read(const Engine::Offset& a_offset)
		{
			T value{};
			if (const auto offset = a_offset.Get())
				std::memcpy(&value, reinterpret_cast<const void*>(REL::Module::get().base() + offset), sizeof(T));
			return value;
		}

		template <class T, std::size_t N>
		std::array<T, N> ReadArray(const Engine::Offset& a_offset)
		{
			return Read<std::array<T, N>>(a_offset);
		}

		template <class T>
		T Field(const void* a_base, std::size_t a_offset)
		{
			T value{};
			std::memcpy(&value, static_cast<const std::byte*>(a_base) + a_offset, sizeof(T));
			return value;
		}

		// ImageSpaceManager +0x1C0 is BSImagespaceShaderReflectionsRayTracing (SSR). SetupMaterial reads its +0x10 byte.
		constexpr std::size_t kSsrShader = 0x1C0;
		constexpr std::size_t kSsrShaderEnabled = 0x10;

		/**
		 * @brief The timer SetupMaterial loads into ReflectionColor.w. SSE Engine Fixes (bWaterflowAnimation) replaces that load with a jump to code
		 * that loads its own timer, which runs with real time and not with the timescale. That timer is found in the code: `mov r9, [rip+x]`,
		 * x being where the timer's address is kept.
		 */
		const float* ReflectionTimer()
		{
			static const float* const timer = [] {
				const auto offset = Address::kReflectionTimer.Get();
				const auto* engine = offset ? reinterpret_cast<const float*>(REL::Module::get().base() + offset) : nullptr;
				const auto* load = reinterpret_cast<const std::uint8_t*>(REL::RelocationID(100602, 107363).address() + REL::Relocate(0x4A9, 0x4BC));
				// The operand of a 6 or 7 byte instruction with a displacement from its end.
				const auto operand = [](const std::uint8_t* a_code, std::size_t a_opcode) {
					std::int32_t displacement = 0;
					std::memcpy(&displacement, a_code + a_opcode, sizeof(displacement));
					const std::uint8_t* value = nullptr;
					std::memcpy(&value, a_code + a_opcode + sizeof(displacement) + displacement, sizeof(value));
					return value;
				};
				constexpr std::uint8_t kLoad[] = { 0xF3, 0x0F, 0x10 };          // movss: the engine's own load
				constexpr std::uint8_t kJump[] = { 0xFF, 0x25 };                // jmp [rip+x]
				constexpr std::uint8_t kTimerAddress[] = { 0x4C, 0x8B, 0x0D };  // mov r9, [rip+x]
				if (std::memcmp(load, kLoad, sizeof(kLoad)) == 0)
					return engine;
				if (std::memcmp(load, kJump, sizeof(kJump)) == 0) {
					const auto* code = operand(load, sizeof(kJump));
					if (std::memcmp(code, kTimerAddress, sizeof(kTimerAddress)) == 0) {
						logger::info("[DCLF] water: the flow runs on the timer of a plugin (Engine Fixes' water flow patch)");
						return reinterpret_cast<const float*>(operand(code, sizeof(kTimerAddress)));
					}
				}
				logger::warn("[DCLF] water: a plugin replaced the load of the flow's timer with code that isn't known; the flow runs on the game's timer");
				return engine;
			}();
			return timer;
		}
	}

	void ReadGame(FrameInputs& f)
	{
		if (const auto* sm = CS_ENGINE_READ(ShaderManagerState, globals::game::smState)) {
			f.invFrameBufferRange = sm->invFrameBufferRange;
			// Not BSShaderManager::State's timerValues[0], which runs on a different clock.
			if (const auto* timer = ReflectionTimer())
				f.timer = *timer;
			f.interior = sm->interior;
			const auto* sceneNode = sm->sceneGraph < 4 ? sm->shadowSceneNode[sm->sceneGraph] : nullptr;
			if (const auto* fog = sceneNode ? sceneNode->GetRuntimeData().fogProperty.get() : nullptr) {
				f.hasFog = true;
				f.fogNearColor = { fog->nearColor.red, fog->nearColor.green, fog->nearColor.blue };
				f.fogFarColor = { fog->farColor.red, fog->farColor.green, fog->farColor.blue };
				f.fogNear = fog->nearDistance;
				f.fogFar = fog->farDistance;
				f.fogPower = fog->power;
				f.fogClamp = fog->clamp;
			}
		}
		if (!f.hasFog) {
			const auto color = ReadArray<float, 3>(Address::kDefaultFogColor);
			f.fogNearColor = color;
			f.fogFarColor = color;
		}
		f.sunDir = ReadArray<float, 4>(Address::kSunDir);
		f.sunColor = ReadArray<float, 4>(Address::kSunColor);
		static const REL::Relocation<const std::byte* const*> imageSpace{ REL::Offset(Engine::Address::kImageSpaceManager) };
		if (const std::byte* manager = *imageSpace.get())
			if (const auto* ssr = Field<const std::byte*>(manager, kSsrShader))
				f.ssrEnabled = Field<std::uint8_t>(ssr, kSsrShaderEnabled) != 0;
		f.ssrIntensity = Read<float>(Address::kSsrIntensity);
		f.ssrBlur = Read<float>(Address::kSsrBlur);
		f.ssrPerturbation = Read<float>(Address::kSsrPerturbation);
		f.waterLighting = ReadArray<float, 4>(Address::kWaterLighting);
		f.viewProjJittered = Read<bool>(Address::kViewProjJittered);
		const auto mesh = ReadArray<float, 2>(Address::kDisplacementMesh);
		f.displacementCell = { mesh[0] / 4096.0f, mesh[1] / 4096.0f };
		f.waterLodRoot = Read<const RE::NiNode*>(Address::kWaterLOD);
		f.cameraUnderwater = Read<bool>(Address::kCameraUnderwater);
		f.waterEnabled = Read<bool>(Address::kWaterEnabled);
		f.localMapPasses = Read<bool>(Address::kLocalMapPasses);
		if (auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton())) {
			auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
			auto* cell = player ? player->GetParentCell() : nullptr;
			f.inInterior = tes->interiorCell || (cell && cell->IsInteriorCell());
		}
		f.unifiedWater = globals::features::unifiedWater.InUse();
	}

	void CaptureGame(Snapshot::Builder& a_builder)
	{
		GameBlock block;
		ReadGame(block.inputs);
		auto* white = Read<RE::NiSourceTexture*>(Address::kWhiteTexture);
		block.white = Snapshot::EngineRef(white);
		block.whiteView = white && white->rendererTexture ? REX::W32::AsReal(white->rendererTexture->resourceView) : nullptr;
		a_builder.Set(std::move(block));
	}

	FrameInputs CaptureFrame()
	{
		const auto* block = Snapshot::CurrentBlock<GameBlock>();
		FrameInputs f = block ? block->inputs : FrameInputs{};
		if (const auto& snapshot = Snapshot::Current(); block && snapshot) {
			// At the render's game time, between the snapshots' timers.
			static Snapshot::Presented<double, Snapshot::ClockTraits> timer;
			f.timer = static_cast<float>(Snapshot::PresentationClock::AtGameTime(timer, snapshot->gameTime, static_cast<double>(f.timer)));
		}
		f.frame = globals::state ? globals::state->frameCount : 0;
		const auto& camera = Snapshot::FrameCamera::Main().data;
		f.posAdjust = { camera.CameraPosAdjust.x, camera.CameraPosAdjust.y, camera.CameraPosAdjust.z };
		f.previousPosAdjust = { camera.CameraPreviousPosAdjust.x, camera.CameraPreviousPosAdjust.y, camera.CameraPreviousPosAdjust.z };
		f.viewProj = Snapshot::FrameCamera::RowMajor(f.viewProjJittered ? &camera.CameraViewProj : &camera.CameraViewProjUnjittered);
		const auto proj = Snapshot::FrameCamera::RowMajor(&camera.CameraProj);
		f.proj00 = proj[0];
		f.proj11 = proj[5];
		// The far plane is nearer inside the resolve functions' depth shift windows, as in the engine's current camera at the water batches.
		const auto planes = ::RenderGraph::Engine::Native::WorldPass::CameraPlanes(::RenderGraph::Engine::Native::WorldPass::InShiftWindow());
		f.cameraNear = planes[0];
		f.cameraFar = planes[1];
		// kMAIN's shape in the adopted revision.
		const auto shapes = ::RenderGraph::Frame::Vars::Adopted(::RenderGraph::Frame::Vars::EngineTargetShapes());
		f.renderWidth = shapes.colours[RE::RENDER_TARGET::kMAIN].width;
		f.renderHeight = shapes.colours[RE::RENDER_TARGET::kMAIN].height;
		f.eyePosition = f.posAdjust;
		f.rawWater = ::RenderGraph::Engine::Native::WorldPass::RawWater();
		f.linearLighting = globals::features::linearLighting.IsLinearLightingActive();
		if (!f.inInterior)
			f.flow = WaterFlowMap::Current();
		f.mapMenuOpen = globals::state && globals::state->isMapMenuOpen;
		return f;
	}

	ObjectInputs CaptureObject(const RE::BSWaterShaderProperty& a_property, const RE::BSGeometry& a_geometry)
	{
		ObjectInputs o;
		o.waterFlags = a_property.waterFlags.underlying();
		o.stencilBit = a_property.unk8C;
		o.plane = { a_property.plane.normal.x, a_property.plane.normal.y, a_property.plane.normal.z, a_property.plane.constant };
		o.world = a_geometry.world;
		o.localScale = a_geometry.local.scale;
		o.vertexDescLow = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(a_geometry.GetGeometryRuntimeData().vertexDesc));
		return o;
	}
}
