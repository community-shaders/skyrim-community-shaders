// Native's world frame skeleton driven by CS. See RenderScene.h.
// Main::RenderScene (AE 1.6.1170 0x140644360, SE 1.5.97 0x1405b1710): the TLS task tag and a flag around the call, the reflections'
// camera (415299), the clear colour, BSShaderManager::State's and the first-person accumulator's eye, AE 107122 (the first-person
// camera at DrawWorld's eye), the main menu test, then Main::RenderPlayerView (AE 0x1406444b0, SE 0x1405b1860), whose calls the driver
// follows one by one (offsets below, SE then AE).

#include "RenderGraph/Native/RenderScene.h"

#include "Deferred.h"
#include "EngineZones.h"
#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/LightLimitFix.h"
#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/SceneClient.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "RenderGraph/Native/WorldPass.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/PostChain.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/MotionTrace.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"
#include "Utils/Logging.h"
#include "Utils/NativeHooks.h"
#include "Utils/Runtime.h"
#include "Utils/VersionedRelocation.h"

#include "Globals.h"
#include "State.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace RenderGraph::Engine::Native::Scene
{
	namespace
	{
		bool installed = false;

		// NiAVObject::flags (+0xF4) bit 0: the object is hidden. NiAVObject::world.translate is +0xA0.
		constexpr std::size_t kObjectFlags = 0xF4;
		constexpr std::uint32_t kHidden = 1u;
		constexpr std::size_t kWorldTranslate = 0xA0;
		constexpr std::size_t kCameraFrustum = 0x150;  // NiCamera::viewFrustum

		using Access::Field;
		using Access::Global;

		std::uint32_t& Flags(RE::NiAVObject* a_object) { return Field<std::uint32_t>(a_object, kObjectFlags); }

		std::uintptr_t PlayerView() { return REL::RelocationID(35560, 36559).address(); }

		/** @brief What a point's CALL is meant to lead to. */
		enum class PointTarget : bool
		{
			Hook,    // CS's hook chain at the call site
			Engine,  // the engine's function, which CS detours inside (its prologue)
		};

		/**
		* @brief A call of Main::RenderPlayerView (SE, AE and AE 1.7.104 offsets): the function its CALL leads to, past the engine-render detector's
		* stub. Each is CS's hook chain in native, which enters no engine function. A point still leading to the engine's own function (a
		* feature that did not hook it) is logged once: the engine's function then runs, as it did inside RenderPlayerView. A point marked
		* PointTarget::Engine is meant to call the engine's function and is not logged.
		*/
		template <class F>
		F Point(std::uint32_t a_se, std::uint32_t a_ae, std::uint32_t a_ae17, const char* a_what, PointTarget a_expected = PointTarget::Hook)
		{
			const auto target = EngineZones::CallTarget(PlayerView() + Util::VersionedRelocation::Select(a_se, a_ae, a_ae17));
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			if (a_expected == PointTarget::Hook && target >= text.address() && target < text.address() + text.size()) {
				static Util::ReasonLog log("[ORG native] skeleton: a point of Main::RenderPlayerView is not hooked, so the engine's function runs");
				log.Report(a_what);
			}
			return reinterpret_cast<F>(target);
		}

		/**
		* @brief The game-side reads RenderScene and RenderPlayerView decide their branches with, into a_frame's firstPerson,
		* controlDriven and menuMode. Returns the first-person root. Main thread.
		*/
		RE::NiAVObject* ReadBranches(RE::PlayerCharacter& a_player, const Snapshot::FrameSnapshot& a_snapshot, Prepared& a_frame)
		{
			auto* ui = RE::UI::GetSingleton();
			const auto* strings = RE::InterfaceStrings::GetSingleton();
			// RenderScene's test (AE 82074): the main menu is open.
			const bool mainMenu = ui && strings && ui->IsMenuOpen(strings->mainMenu.c_str());
			auto* firstPersonRoot = a_player.Get3D1(true);
			// RenderPlayerView's: the first-person root shown, no main menu, and the camera not in its free state. The root's bit comes
			// from the snapshot, taken before the water update that native runs in the capture (it hides the root in first person).
			const auto* camera = RE::PlayerCamera::GetSingleton();
			const bool freeCamera = camera && camera->currentState.get() == camera->GetRuntimeData().cameraStates[RE::CameraStates::kFree].get();
			a_frame.firstPerson = firstPersonRoot && a_snapshot.firstPersonShown && !mainMenu && !freeCamera;
			// Actor::GetMovementController (SE 36776, AE 37792), then the controller's vfunc +0x78.
			using GetController = void** (*)(RE::Actor*);
			static REL::Relocation<GetController> getController{ REL::RelocationID(36776, 37792) };
			if (void** controller = getController(&a_player); controller && *controller) {
				using Driven = bool (*)(void*);
				a_frame.controlDriven = (*reinterpret_cast<Driven**>(*controller))[0x78 / sizeof(void*)](*controller);
			}
			a_frame.menuMode = ui && Field<std::int32_t>(ui, 0x160) != 0;
			return firstPersonRoot;
		}

		/**
		* @brief RenderPlayerView's start: the list processes take the world camera and its frustum. Game side: the queued lights' walk
		* (ProcessAllQueuedLights) tests each light against the first process's planes and camera, and DCLF's primary cull and the
		* shadow casters' AfterFullFrustum point read them. Their resets (AE 76557) are not made: nothing fills the processes in native,
		* since the list culls do not run.
		*/
		void SetListProcessCameras(RE::NiCamera* a_camera)
		{
			const auto count = Global<std::uint32_t>(528071, 415016);
			auto** processes = Global<std::byte**>(528077, 415022);
			using SetFrustum = void (*)(void*, const void*);
			static REL::Relocation<SetFrustum> setFrustum{ REL::RelocationID(69699, 71081) };
			for (std::uint32_t i = 0; processes && i < count; ++i) {
				Field<RE::NiCamera*>(processes[i], 0x18) = a_camera;
				setFrustum(processes[i], reinterpret_cast<const std::byte*>(a_camera) + kCameraFrustum);
			}
		}

		/** @brief ShadowSceneNode::ProcessAllQueuedLights (SE 99703, AE 106337) with the first-person root shown, as RenderPlayerView makes it. */
		void ProcessQueuedLights(RE::NiAVObject* a_firstPersonRoot)
		{
			auto** processes = Global<void**>(528077, 415022);
			using ProcessAll = void (*)(void*);
			static REL::Relocation<ProcessAll> processAll{ REL::RelocationID(99703, 106337) };
			if (a_firstPersonRoot)
				Flags(a_firstPersonRoot) &= ~kHidden;
			processAll(processes ? processes[0] : nullptr);
			if (a_firstPersonRoot)
				Flags(a_firstPersonRoot) |= kHidden;
		}

		/**
		* @brief The first-person root shift: the player's first-person nodes and magic light moved by the
		* negated root position (SE 39494, AE 40573), then the first-person camera and node shift (SE 100405, AE 107123) before the
		* world's passes, or the shift back (SE 100406, AE 107124) after the first-person view. DCLF reads the first-person camera
		* 107123 places (415007), and the depth of field its near and far.
		*/
		void ShiftFirstPerson(RE::PlayerCharacter& a_player, bool a_back)
		{
			auto* root = a_player.Get3D1(true);
			if (!root)
				return;
			const auto& at = Field<const RE::NiPoint3>(root, kWorldTranslate);
			const RE::NiPoint3 negated{ -at.x, -at.y, -at.z };
			using ShiftPlayer = void (*)(RE::PlayerCharacter*, const RE::NiPoint3*);
			static REL::Relocation<ShiftPlayer> shiftPlayer{ REL::RelocationID(39494, 40573) };
			shiftPlayer(&a_player, &negated);
			using Shift = void (*)();
			static REL::Relocation<Shift> shift{ REL::RelocationID(100405, 107123) };
			static REL::Relocation<Shift> shiftBack{ REL::RelocationID(100406, 107124) };
			(a_back ? shiftBack : shift)();
		}

		/**
		* @brief The sky colours RenderPlayerView copies into renderer objects: the sky's two colours (Sky +0xA8, +0xFC) and the sun light's
		* (Sky +0x80 -> +0x40 -> +0x128). DCLF's material port reads the lighting shader's (415094 +0xD0, +0xE0), the native SAO the SAO
		* helper's (ImageSpaceManager +0x1C8 +0x58, +0x64), the snow pass its helper's (+0x1E8 +0x0C, +0x18).
		*/
		void CopySkyColours()
		{
			auto* tes = RE::TES::GetSingleton();
			auto* sky = tes ? Field<std::byte*>(tes, 0x100) : nullptr;
			auto* lighting = Global<std::byte*>(528150, 415094);
			auto* manager = Global<std::byte*>(527731, 414660);
			if (!sky || !lighting || !manager)
				return;
			const auto& first = Field<const std::array<float, 3>>(sky, 0xA8);
			const auto& second = Field<const std::array<float, 3>>(sky, 0xFC);
			auto* sunObject = Field<std::byte*>(sky, 0x80);
			auto* sun = sunObject ? Field<std::byte*>(sunObject, 0x40) : nullptr;
			if (!sun)
				return;
			const auto& sunColour = Field<const std::array<float, 3>>(sun, 0x128);
			Field<std::array<float, 4>>(lighting, 0xD0) = { first[0], first[1], first[2], 1.0f };
			Field<std::array<float, 4>>(lighting, 0xE0) = { sunColour[0], sunColour[1], sunColour[2], 1.0f };
			auto* snow = Field<std::byte*>(manager, 0x1E8);
			Field<std::array<float, 3>>(snow, 0x18) = second;
			Field<std::array<float, 3>>(snow, 0x0C) = first;
			auto* sao = Field<std::byte*>(manager, 0x1C8);
			Field<std::array<float, 3>>(sao, 0x64) = second;
			Field<std::array<float, 3>>(sao, 0x58) = first;
		}

		/**
		* @brief The clears RenderPlayerView makes before RenderWorld, through the skeleton as Renderer::ClearColor's detour takes them:
		* the normals target to (c, c, 0, 0), kMAIN to RenderScene's clear colour (alpha 1). The
		* values are the game half's.
		*/
		void ClearWorldTargets(const Prepared& a_frame)
		{
			const float normals[4]{ a_frame.normalsClear, a_frame.normalsClear, 0.0f, 0.0f };
			Access::MustTake(Skeleton::ClearColour(static_cast<RE::RENDER_TARGET>(a_frame.normalsTarget), normals), "the normals target's clear");
			const float main[4]{ a_frame.mainClear[0], a_frame.mainClear[1], a_frame.mainClear[2], 1.0f };
			Access::MustTake(Skeleton::ClearColour(RE::RENDER_TARGET::kMAIN, main), "kMAIN's clear");
		}

		/**
		* @brief The first-person camera (415007) as the shift placed it, with Main::DrawWorld's eye (415027, world space). The motion
		* record (MotionTrace) gets the eye's offset from a_world, the world camera, in its space.
		*/
		Prepared::FirstPersonCamera TakeFirstPersonCamera(const RE::NiCamera& a_world, std::uint64_t a_snapshotId)
		{
			Prepared::FirstPersonCamera taken;
			auto* camera = Global<RE::NiCamera*>(528062, 415007);
			if (!camera)
				return taken;
			taken.valid = true;
			taken.world = camera->world;
			const auto& data = camera->GetRuntimeData2();
			taken.frustum = data.viewFrustum;
			std::memcpy(taken.port.data(), &data.port, sizeof(taken.port));  // NiRect<float>'s members are protected
			taken.eye = Global<const std::array<float, 3>>(528082, 415027);
			if constexpr (Snapshot::MotionTrace::kBuilt) {
				const RE::NiPoint3 eye{ taken.eye[0], taken.eye[1], taken.eye[2] };
				const RE::NiPoint3 offset = a_world.world.rotate.Transpose() * (eye - a_world.world.translate);
				Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Eye, a_snapshotId, { offset.x, offset.y, offset.z });
			}
			return taken;
		}

		// The game half's values the render half is recording from (RecordFrame), null outside it. Only the render half reads it.
		const Prepared* g_rendering = nullptr;
		// Set while this thread runs a routed update's game half.
		thread_local bool t_routedGameHalf = false;

		/**
		* @brief The driver's game half, on the game thread, in the engine's order: the reflections' camera, the branches, the
		* list processes' camera, the queued lights and the shadow casters with the first-person root and the sky node hidden, the
		* first-person shift with its camera taken, the sky colours, the first-person port, the shift back, and Main::Draw's tail. The shadow
		* casters' point is game-side work (the selection, the light cameras and the maps' bookkeeping) and hands the render half the light
		* set. The SetupSunAndSky point (+0xD3) runs here for DCLF's game-side frame start, which makes the ticket and takes the first-person
		* rows before the shift, and for the sky result. In a routed update the render half draws the ticket and the queued water work. The
		* other points are the render half's.
		*/
		Prepared PrepareFrame(RE::Main* a_main, RE::PlayerCharacter& a_player, RE::NiCamera* a_camera, const Snapshot::FrameSnapshot& a_snapshot)
		{
			ZoneScopedN("CS.Native.RenderScene.Game");
			{
				const StallProbe::SlowScope slow("scene prepare: DCLF game half start");
				sceneClient.gameHalfStart();
			}
			Prepared p;
			p.valid = true;
			p.camera = a_camera;
			// The reflections' camera (SE 528353, AE 415299): the radial blur modifier's projection reads it on the game side (AE 107753).
			Global<RE::NiCamera*>(528353, 415299) = a_camera;
			auto* const firstPersonRoot = ReadBranches(a_player, a_snapshot, p);
			SetListProcessCameras(a_camera);
			// +0xD3, Main::SetupSunAndSky: DCLF's frame start (the ticket). Its result (the capture's) holds the node the shadow casters
			// skip in first person.
			const auto sky = [&] {
				const StallProbe::SlowScope slow("scene prepare: SetupSunAndSky (DCLF frame start)");
				return Point<std::uintptr_t (*)(RE::Main*)>(0xD3, 0xD3, 0xD3, "SetupSunAndSky")(a_main);
			}();
			if (t_routedGameHalf)
				p.sceneTicket = sceneClient.gameTicket();
			if (firstPersonRoot)
				Flags(firstPersonRoot) |= kHidden;
			{
				const StallProbe::SlowScope slow("scene prepare: queued lights");
				ProcessQueuedLights(firstPersonRoot);
			}
			// +0x1C4, the shadow casters, with the sky result's node hidden in first person.
			RE::NiAVObject* skipped = p.firstPerson && sky ? Field<RE::NiAVObject*>(reinterpret_cast<void*>(sky), 0x18) : nullptr;
			const bool skippedHidden = skipped && (Flags(skipped) & kHidden);
			if (skipped)
				Flags(skipped) |= kHidden;
			{
				const StallProbe::SlowScope slow("scene prepare: shadow casters");
				Point<void (*)(RE::NiCamera*)>(0x1C4, 0x1C4, 0x1C4, "CalculateAndDrawShadowCasterLights")(a_camera);
			}
			if (skipped && !skippedHidden)
				Flags(skipped) &= ~kHidden;
			p.shadowLights = DCLF::Features::Shadows::Native::LastSet();
			// Light Limit Fix's scene lights, after the queued lights (added and removed above) and the casters' mask channels.
			if (globals::features::lightLimitFix.loaded) {
				const StallProbe::SlowScope slow("scene prepare: LLF light capture");
				p.pointLights = globals::features::lightLimitFix.CaptureLights(a_snapshot);
			} else {
				p.plainLights = sceneClient.capturePlainLights(a_snapshot);
			}
			// The first-person depth epoch takes the camera the shift placed, before the port below (as RenderDepth saw it).
			if (p.firstPerson) {
				ShiftFirstPerson(a_player, false);
				p.firstPersonCamera = TakeFirstPersonCamera(*a_camera, a_snapshot.id);
				// RenderDepth's first-person cull: its hidden bits are taken here, on the game thread, where the game half stands in for it.
				p.firstPersonNode = firstPersonRoot->AsNode() != nullptr;
				if (p.firstPersonNode)
					DCLF::Features::FirstPerson::CullPoint();
			}
			// +0x2EC, RenderShadowMaps, comes after the first-person shift, as in the game, and after the first-person cull above. The
			// plugins' detours on its call run here, on the game thread, with CS's hook doing nothing; the render half calls CS's hook
			// alone. Improved Camera's shrinks the first-person body's nodes and updates them, which moves the player's collision objects
			// in Havok. On the render thread that ran beside the world's step, with no Havok memory router there.
			{
				using ShadowMaps = void (*)();
				const auto chain = Point<ShadowMaps>(0x2EC, 0x2EC, 0x30A, "RenderShadowMaps");
				if (chain != &Deferred::Hooks::Main_RenderShadowMaps::thunk) {
					const StallProbe::SlowScope slow("scene prepare: plugins' shadow map hooks");
					const Deferred::Hooks::Main_RenderShadowMaps::PluginsOnly pluginsOnly;
					chain();
				}
			}
			CopySkyColours();
			// The first-person camera's port, when 411491 is set (SE 525010; the constant SE 259744, AE 207173).
			if (Global<const bool>(525010, 411491))
				Field<std::array<float, 4>>(Global<RE::NiCamera*>(528062, 415007), 0x174) = Global<const std::array<float, 4>>(259744, 207173);
			p.normalsClear = Global<const float>(230690, 187405);
			// The update's snapshot carries the SSR switch and frame counter every native reader of the normals target uses.
			if (const auto* imageSpace = a_snapshot.Block<ImageSpace::Block>(); imageSpace && imageSpace->inputs.read)
				p.normalsTarget = WorldPass::NormalsTargetOf(imageSpace->world.ssrOn, imageSpace->inputs.frameCounter);
			else
				p.normalsTarget = WorldPass::EngineNormalsTarget();
			p.mainClear = Global<const std::array<float, 3>>(527696, 414618);
			if (p.firstPerson) {
				Flags(firstPersonRoot) &= ~kHidden;
				ShiftFirstPerson(a_player, true);
			}
			// The end-of-frame ImageSpace (SE 527654 / AE 414573 and gEnableEOFImageSpace SE 513299 / AE 391055).
			p.endOfFrame = Global<const bool>(527654, 414573) && Global<const bool>(513299, 391055);
			// The compute SAO when its helper's flag is set; the screen splatter when ScreenSplatter's root has children.
			auto* sao = Field<std::byte*>(Global<std::byte*>(527731, 414660), 0x1D0);
			p.saoHelper = sao;
			p.saoCompute = sao && Field<bool>(sao, 0x20);
			auto* splatter = RE::ScreenSplatter::GetSingleton();
			auto* splatterRoot = splatter ? Field<std::byte*>(splatter, 0x8) : nullptr;
			p.splatter = splatterRoot && Field<std::uint16_t>(splatterRoot, 0x124) != 0;
			p.sceneShadows = Global<const bool>(513204, 390933);
			p.keptCasters = Global<const std::int32_t>(528090, 415035);
			p.sunShadowsOff = Global<const bool>(528095, 415040);
			p.postResolveFlag = Global<const bool>(513335, 391110);
			if (auto* manager = RE::ImageSpaceManager::GetSingleton())
				if (auto* taa = Field<std::byte*>(manager, 0x1f0))
					p.taaWaterHistory = Field<bool>(taa, 0x38);
			if (auto* water = RE::TESWaterSystem::GetSingleton())
				p.waterHeight = Field<float>(water, 0xc0);
			p.localMapPasses = Global<const bool>(527793, 414746);
			if (auto* dofCamera = Global<RE::NiCamera*>(528062, 415007)) {
				const auto& frustum = dofCamera->GetRuntimeData2().viewFrustum;
				p.dofCamera = true;
				p.dofNear = frustum.fNear;
				p.dofFar = frustum.fFar;
			}
			// DCLF confirms the late poses with the scene graph as the render half sees it.
			{
				const StallProbe::SlowScope slow("scene prepare: DCLF game half end");
				sceneClient.gameHalfEnd();
			}
			// +0xA78, Main::Draw's tail (SE 100425, AE 107143): the sun's occlusion query flag, the engine's per-frame releases (an
			// accumulator's pass list, a frozen ImageSpace texture, the batch renderer's last state), and the fade enable count (CS's, Snapshot/SideEffects.h).
			// Nothing in a native world frame fills what it releases, so it ends the game half.
			using Tail = void (*)();
			static REL::Relocation<Tail> tail{ REL::RelocationID(100425, 107143) };
			tail();
			return p;
		}

		/**
		* @brief The driver's render half: CS's points from the shadow maps on, through their call sites' hook chains, with the game half's
		* values. a_camera only goes to the engine's RenderSaoCs, whose dispatches ImageSpace takes as steps.
		*/
		void RecordFrame(const Prepared& a_frame, RE::NiCamera* a_camera, std::uint32_t a_target)
		{
			// A routed render: DCLF's frame start renders the game half's ticket.
			if (a_frame.sceneTicket)
				sceneClient.beginRenderHalf();
			// The water work the captures queued up to the adopted snapshot draws where Main::Draw's SetupSunAndSky point ran it, also under a
			// menu that pauses or freezes its background, so the queue does not grow while one shows.
			WaterEffects::Render();
			ZoneScopedN("CS.Native.RenderScene.Render");
			NativeHooks::NoteWorldFrame();
			const Snapshot::EngineReads::RenderHalfScope half(Snapshot::EngineReads::Half::Record);
			// Guest: a plugin that draws on the engine's D3D11 context expects the world camera in its per-frame buffer (b12) and its camera
			// data. Only this call sets them. CS reads neither.
			if (!Active())
				globals::game::graphicsState->SetCameraData(a_camera, 1);
			// The points below read a_frame through Current().
			struct Rendering
			{
				explicit Rendering(const Prepared& a_frame) { g_rendering = &a_frame; }
				~Rendering() { g_rendering = nullptr; }
				Rendering(const Rendering&) = delete;
				Rendering& operator=(const Rendering&) = delete;
			} rendering(a_frame);
			// The shadow maps, masks and lens flares draw from the game half's light set.
			DCLF::Features::Shadows::Native::AdoptSet(a_frame.shadowLights);
			sceneClient.adoptPlainLights(a_frame.plainLights);
			// +0x2EC, the shadow maps: CS's hook only. The game half ran the plugins' detours around it.
			Deferred::Hooks::Main_RenderShadowMaps::thunk();
			// +0x395, +0x39C, +0x3A1: the depth pass, the masks, the precipitation.
			Point<void (*)(bool, bool)>(0x395, 0x395, 0x3B3, "RenderDepth")(a_frame.firstPerson, a_frame.controlDriven);
			// Guest: the engine signals these after the world and after the first person, whose draws read the live scene. Here the last walk of
			// it was the depth pass's (the late poses, the player's tree as a plugin left it at the shadow maps).
			Snapshot::ReleaseWritersInRender(7);
			Point<void (*)(bool)>(0x39C, 0x39C, 0x3BA, "RenderShadowMasks")(true);
			Point<void (*)()>(0x3A1, 0x3A1, 0x3BF, "RenderPrecipitation")();
			ClearWorldTargets(a_frame);
			// +0x841, RenderWorld.
			Point<void (*)(bool)>(0x831, 0x841, 0x85E, "RenderWorld")(a_frame.menuMode);
			if (a_frame.firstPerson) {
				// +0x8CE, Main::ClearMasks: DCLF's sun mask hook and the first-person hook (which makes no engine call in native).
				Point<void (*)()>(0x8BE, 0x8CE, 0x8EB, "ClearMasks")();
				// +0x954, the first-person view.
				Point<void (*)(bool, bool)>(0x944, 0x954, 0x971, "RenderFirstPersonView")(a_frame.menuMode, a_frame.controlDriven);
			}
			if (!a_frame.endOfFrame)
				return;
			// +0xA4C, the compute SAO: the engine's function, whose dispatches ImageSpace takes as steps.
			if (a_frame.saoCompute)
				Point<void (*)(void*, RE::NiCamera*)>(0xA3E, 0xA4C, 0xA69, "RenderSaoCs", PointTarget::Engine)(a_frame.saoHelper, a_camera);
			// +0xA54, RenderWorldPostProcess.
			Frame::PostChain::RunWorld(a_target);
			// +0xA73, the screen splatter.
			if (a_frame.splatter)
				Point<void (*)()>(0xA6A, 0xA73, 0xA90, "RenderScreenSplatter")();
		}

		/** @brief Main::RenderScene and Main::RenderPlayerView in native: see RenderScene.h. Main thread, inside Main::DrawFrame. */
		void RenderScene(RE::Main* a_main, std::uint32_t a_target)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* camera = RE::Main::WorldRootCamera();
			if (!player || !camera)
				RenderGraph::Fatal("native frame skeleton", "Main::DrawFrame drew the world without the player or the world camera");
			// The game half reads the update's snapshot, not the render side's adopted one.
			const auto& snapshot = Snapshot::Building();
			if (!snapshot)
				RenderGraph::Fatal("native frame skeleton", "Main::DrawFrame drew the world before any game update's snapshot");
			ZoneScopedN("CS.Native.RenderScene");
			globals::state->BeginPerfEvent("Player View");
			const auto prepared = PrepareFrame(a_main, *player, camera, *snapshot);
			// The engine's place for stage 5 is after the caster selection, before the shadow maps.
			Snapshot::ReleaseWritersInRender(5);
			RecordFrame(prepared, camera, a_target);
			globals::state->EndPerfEvent();
		}

		/**
		* @brief Main::DrawFrame's calls of Main::RenderScene: the world's (SE 35556 +0x2DC, AE 36555 +0x4C8), and the one that draws the world
		* once into kMENUBG when a menu freezes the background (SE 35558 +0x78, which DrawFrame calls, AE 36555 +0x284).
		*/
		template <int>
		struct DrawFrame_RenderScene
		{
			static void thunk(RE::Main* a_main, std::uint32_t a_target)
			{
				RenderScene(a_main, a_target);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		if (REL::Module::IsVR() || !DrivesFrame() || !Util::Runtime::Gate("native frame skeleton", Util::Runtime::kAll))
			return;
		const auto world = REL::RelocationID(35556, 36555).address() + REL::Relocate(0x2DC, 0x4C8);
		const auto frozen = REL::RelocationID(35558, 36555).address() + REL::Relocate(0x78, 0x284);
		const auto check = [](std::uintptr_t a_site, const char* a_what) {
			CodeCheck::RequireSkippingCall("native frame skeleton", a_what, a_site, REL::RelocationID(35559, 36558).address(), "while native renders");
		};
		check(world, "Main::DrawFrame's world call of Main::RenderScene");
		check(frozen, "Main::DrawFrame's call of Main::RenderScene for a menu's frozen background");
		stl::write_thunk_call<DrawFrame_RenderScene<0>>(world);
		stl::write_thunk_call<DrawFrame_RenderScene<1>>(frozen);
		installed = true;
		logger::info("[ORG native] frame skeleton: Main::DrawFrame's world and frozen background run CS's driver; Main::RenderScene and Main::RenderPlayerView are not entered");
	}

	bool Owns()
	{
		return installed;
	}

	Prepared PrepareRouted(RE::Main* a_main, const Snapshot::FrameSnapshot& a_snapshot)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* camera = RE::Main::WorldRootCamera();
		if (!player || !camera)
			RenderGraph::Fatal("native frame skeleton", "a routed update's game half ran without the player or the world camera");
		const bool outer = std::exchange(t_routedGameHalf, true);
		auto prepared = PrepareFrame(a_main, *player, camera, a_snapshot);
		t_routedGameHalf = outer;
		return prepared;
	}

	void RecordRouted(const Prepared& a_frame)
	{
		ZoneScopedN("CS.Native.RenderScene");
		globals::state->BeginPerfEvent("Player View");
		RecordFrame(a_frame, a_frame.camera, 0);
		globals::state->EndPerfEvent();
	}

	bool InGameHalf()
	{
		return t_routedGameHalf;
	}

	const Prepared& Current()
	{
		static const Prepared none{};
		return g_rendering ? *g_rendering : none;
	}
}
