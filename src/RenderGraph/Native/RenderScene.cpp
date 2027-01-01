// Native's world frame driver, in place of Main::RenderScene (AE 36558, SE 35559) and Main::RenderPlayerView (AE 36559, SE 35560), whose
// calls it follows one by one (offsets below, SE then AE).

#include "RenderGraph/Native/RenderScene.h"

#include "Deferred.h"
#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/ForeignHooks/ForeignHooks.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/LightLimitFix.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/ChainedCalls.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/SceneClient.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "RenderGraph/Native/WorldPass.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/Logging.h"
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

		// The object is hidden: NiAVObject::flags bit 0.
		constexpr std::size_t kObjectFlags = 0xF4;
		constexpr std::uint32_t kHidden = 1u;
		constexpr std::size_t kWorldTranslate = 0xA0;
		constexpr std::size_t kCameraFrustum = 0x150;  // NiCamera::viewFrustum

		using Access::Field;
		using Access::Global;

		std::uint32_t& Flags(RE::NiAVObject* a_object) { return Field<std::uint32_t>(a_object, kObjectFlags); }

		/**
		* @brief A call of Main::RenderPlayerView (SE, AE and AE 1.7.104 offsets): the function its CALL leads to, which is CS's hook chain. One
		* that still leads to the engine's own function is logged once.
		*/
		template <class F>
		F Point(const ChainedCalls::Call& a_call)
		{
			const auto target = Util::VersionedRelocation::GetCallTarget(a_call.Site());
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			if (target >= text.address() && target < text.address() + text.size()) {
				static Util::ReasonLog log("[ORG native] skeleton: a point of Main::RenderPlayerView is not hooked, so the engine's function runs");
				log.Report(a_call.name);
			}
			return reinterpret_cast<F>(target);
		}

		/** @brief What RenderScene and RenderPlayerView decide their branches with. Returns the first-person root. Main thread. */
		RE::NiAVObject* ReadBranches(RE::PlayerCharacter& a_player, const Snapshot::FrameSnapshot& a_snapshot, Prepared& a_frame)
		{
			auto* ui = RE::UI::GetSingleton();
			a_frame.firstPerson = ShowsFirstPerson(a_player, a_snapshot);
			static REL::Relocation<void** (*)(RE::Actor*)> getController{ REL::RelocationID(36776, 37792) };
			if (void** controller = getController(&a_player); controller && *controller) {
				using Driven = bool (*)(void*);
				a_frame.controlDriven = (*reinterpret_cast<Driven**>(*controller))[0x78 / sizeof(void*)](*controller);
			}
			a_frame.menuMode = ui && Field<std::int32_t>(ui, 0x160) != 0;
			return a_player.Get3D1(true);
		}

		/**
		* @brief RenderPlayerView's start: the list processes take the world camera and its frustum, which the queued lights' walk, DCLF's primary
		* cull and the shadow casters' AfterFullFrustum point read. Nothing fills the processes, so their resets (AE 76557) are not made.
		*/
		void SetListProcessCameras(RE::NiCamera* a_camera)
		{
			const auto count = Global<std::uint32_t>(REL::RelocationID(528071, 415016));
			auto** processes = Global<std::byte**>(REL::RelocationID(528077, 415022));
			static REL::Relocation<void (*)(void*, const void*)> setFrustum{ REL::RelocationID(69699, 71081) };
			for (std::uint32_t i = 0; processes && i < count; ++i) {
				Field<RE::NiCamera*>(processes[i], 0x18) = a_camera;
				setFrustum(processes[i], reinterpret_cast<const std::byte*>(a_camera) + kCameraFrustum);
			}
		}

		/** @brief With the first-person root shown, as RenderPlayerView does. */
		void ProcessQueuedLights(RE::NiAVObject* a_firstPersonRoot)
		{
			auto** processes = Global<void**>(REL::RelocationID(528077, 415022));
			static REL::Relocation<void (*)(void*)> processAll{ REL::RelocationID(99703, 106337) };
			if (a_firstPersonRoot)
				Flags(a_firstPersonRoot) &= ~kHidden;
			processAll(processes ? processes[0] : nullptr);
			if (a_firstPersonRoot)
				Flags(a_firstPersonRoot) |= kHidden;
		}

		/**
		* @brief The first-person root shift: the player's first-person nodes and magic light moved by the negated root position, then the
		* first-person camera and node shift before the world's passes, or the shift back after the first-person view.
		*/
		void ShiftFirstPerson(RE::PlayerCharacter& a_player, bool a_back)
		{
			auto* root = a_player.Get3D1(true);
			if (!root)
				return;
			const auto& at = Field<const RE::NiPoint3>(root, kWorldTranslate);
			const RE::NiPoint3 negated{ -at.x, -at.y, -at.z };
			static REL::Relocation<void (*)(RE::PlayerCharacter*, const RE::NiPoint3*)> shiftPlayer{ REL::RelocationID(39494, 40573) };
			shiftPlayer(&a_player, &negated);
			static REL::Relocation<void (*)()> shift{ REL::RelocationID(100405, 107123) };
			static REL::Relocation<void (*)()> shiftBack{ REL::RelocationID(100406, 107124) };
			(a_back ? shiftBack : shift)();
		}

		/**
		* @brief The sky colours RenderPlayerView copies into renderer objects. DCLF's material port reads the lighting shader's (415094 +0xD0,
		* +0xE0), the native SAO the SAO helper's (ImageSpaceManager +0x1C8), the snow pass its helper's (+0x1E8).
		*/
		void CopySkyColours()
		{
			auto* tes = RE::TES::GetSingleton();
			auto* sky = tes ? Field<std::byte*>(tes, 0x100) : nullptr;
			auto* lighting = Global<std::byte*>(REL::RelocationID(528150, 415094));
			auto* manager = Global<std::byte*>(REL::RelocationID(527731, 414660));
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
		* @brief The clears RenderPlayerView makes before RenderWorld. The TAA mask is cleared too: rain and snow add to it, and the engine clears
		* it only while its ApplyReflections effect is on, which CS keeps off.
		*/
		void ClearWorldTargets(const Prepared& a_frame)
		{
			const float normals[4]{ a_frame.normalsClear, a_frame.normalsClear, 0.0f, 0.0f };
			Skeleton::ClearColour(static_cast<RE::RENDER_TARGET>(a_frame.normalsTarget), normals);
			const float main[4]{ a_frame.mainClear[0], a_frame.mainClear[1], a_frame.mainClear[2], 1.0f };
			Skeleton::ClearColour(RE::RENDER_TARGET::kMAIN, main);
			const float mask[4]{};
			Skeleton::ClearColour(RE::RENDER_TARGET::kTEMPORAL_AA_MASK, mask);
		}

		/** @brief The first-person camera (415007) as the shift placed it, with Main::DrawWorld's eye (415027, world space). */
		Prepared::FirstPersonCamera TakeFirstPersonCamera()
		{
			Prepared::FirstPersonCamera taken;
			auto* camera = Global<RE::NiCamera*>(REL::RelocationID(528062, 415007));
			if (!camera)
				return taken;
			taken.valid = true;
			taken.world = camera->world;
			const auto& data = camera->GetRuntimeData2();
			taken.frustum = data.viewFrustum;
			std::memcpy(taken.port.data(), &data.port, sizeof(taken.port));  // NiRect<float>'s members are protected
			taken.eye = Global<const std::array<float, 3>>(REL::RelocationID(528082, 415027));
			return taken;
		}

		// The game half's values while the render half records from them. Render half only.
		const Prepared* g_rendering = nullptr;
		thread_local bool t_routedGameHalf = false;

		/**
		* @brief The driver's game half, on the game thread, in the engine's order. The shadow casters' point is game-side work (the selection,
		* the light cameras, the maps' bookkeeping) and hands the render half the light set. The SetupSunAndSky point runs here for DCLF's
		* game-side frame start, which makes the ticket and takes the first-person rows before the shift.
		*/
		Prepared PrepareFrame(RE::Main* a_main, RE::PlayerCharacter& a_player, RE::NiCamera* a_camera, const Snapshot::FrameSnapshot& a_snapshot)
		{
			ZoneScopedN("CS.Native.RenderScene.Game");
			sceneClient.gameHalfStart();
			Prepared p;
			p.valid = true;
			// The radial blur modifier's projection reads it on the game side (AE 107753).
			Global<RE::NiCamera*>(REL::RelocationID(528353, 415299)) = a_camera;
			auto* const firstPersonRoot = ReadBranches(a_player, a_snapshot, p);
			SetListProcessCameras(a_camera);
			// +0xD3. Its result holds the node the shadow casters skip in first person.
			const auto sky = Point<std::uintptr_t (*)(RE::Main*)>(ChainedCalls::kSetupSunAndSky)(a_main);
			if (t_routedGameHalf)
				p.sceneTicket = sceneClient.gameTicket();
			if (firstPersonRoot)
				Flags(firstPersonRoot) |= kHidden;
			ProcessQueuedLights(firstPersonRoot);
			// +0x1C4
			RE::NiAVObject* skipped = p.firstPerson && sky ? Field<RE::NiAVObject*>(reinterpret_cast<void*>(sky), 0x18) : nullptr;
			const bool skippedHidden = skipped && (Flags(skipped) & kHidden);
			if (skipped)
				Flags(skipped) |= kHidden;
			Point<void (*)(RE::NiCamera*)>(ChainedCalls::kShadowCasterLights)(a_camera);
			if (skipped && !skippedHidden)
				Flags(skipped) &= ~kHidden;
			p.shadowLights = DCLF::Features::Shadows::Native::LastSet();
			// After the queued lights and the casters' mask channels.
			if (globals::features::lightLimitFix.loaded) {
				p.pointLights = globals::features::lightLimitFix.CaptureLights(a_snapshot);
			} else {
				p.plainLights = sceneClient.capturePlainLights(a_snapshot);
			}
			if (p.firstPerson) {
				ShiftFirstPerson(a_player, false);
				p.firstPersonCamera = TakeFirstPersonCamera();
				// RenderDepth's first-person cull: its hidden bits are taken on the game thread.
				p.firstPersonNode = firstPersonRoot->AsNode() != nullptr;
				if (p.firstPersonNode)
					DCLF::Features::FirstPerson::CullPoint();
			}
			// +0x2EC, after the first-person shift, as in the game. Only the plugins' detours run here, and the render half calls CS's hook alone.
			// Improved Camera's moves the player's collision objects in Havok, which has no memory router beside the world's step on another thread.
			if (const auto chain = Point<void (*)()>(ChainedCalls::kRenderShadowMaps); chain != &Deferred::Hooks::Main_RenderShadowMaps::thunk) {
				const Deferred::Hooks::Main_RenderShadowMaps::PluginsOnly pluginsOnly;
				chain();
			}
			CopySkyColours();
			// The first-person camera's port, when 411491 is set.
			if (Global<const bool>(REL::RelocationID(525010, 411491)))
				Field<std::array<float, 4>>(Global<RE::NiCamera*>(REL::RelocationID(528062, 415007)), 0x174) = Global<const std::array<float, 4>>(REL::RelocationID(259744, 207173));
			p.normalsClear = Global<const float>(REL::RelocationID(230690, 187405));
			// Every native reader of the normals target uses the snapshot's SSR switch and frame counter.
			if (const auto* imageSpace = a_snapshot.Block<ImageSpace::Block>(); imageSpace && imageSpace->inputs.read)
				p.normalsTarget = WorldPass::NormalsTargetOf(imageSpace->world.ssrOn, imageSpace->inputs.frameCounter);
			else
				p.normalsTarget = WorldPass::EngineNormalsTarget();
			p.mainClear = Global<const std::array<float, 3>>(REL::RelocationID(527696, 414618));
			if (p.firstPerson) {
				Flags(firstPersonRoot) &= ~kHidden;
				ShiftFirstPerson(a_player, true);
			}
			// The end-of-frame ImageSpace, and gEnableEOFImageSpace.
			p.endOfFrame = Global<const bool>(REL::RelocationID(527654, 414573)) && Global<const bool>(REL::RelocationID(513299, 391055));
			// The screen splatter draws when its root has children.
			auto* splatter = RE::ScreenSplatter::GetSingleton();
			auto* splatterRoot = splatter ? Field<std::byte*>(splatter, 0x8) : nullptr;
			p.splatter = splatterRoot && Field<std::uint16_t>(splatterRoot, 0x124) != 0;
			p.sceneShadows = Global<const bool>(REL::RelocationID(513204, 390933));
			p.keptCasters = Global<const std::int32_t>(REL::RelocationID(528090, 415035));
			p.sunShadowsOff = Global<const bool>(REL::RelocationID(528095, 415040));
			if (auto* manager = RE::ImageSpaceManager::GetSingleton())
				if (auto* taa = Field<std::byte*>(manager, 0x1f0))
					p.taaWaterHistory = Field<bool>(taa, 0x38);
			if (auto* water = RE::TESWaterSystem::GetSingleton())
				p.waterHeight = Field<float>(water, 0xc0);
			p.localMapPasses = Global<const bool>(REL::RelocationID(527793, 414746));
			if (auto* dofCamera = Global<RE::NiCamera*>(REL::RelocationID(528062, 415007))) {
				const auto& frustum = dofCamera->GetRuntimeData2().viewFrustum;
				p.dofCamera = true;
				p.dofNear = frustum.fNear;
				p.dofFar = frustum.fFar;
			}
			sceneClient.gameHalfEnd();
			// +0xA78, Main::Draw's tail: the sun's occlusion query flag, the engine's per-frame releases and the fade enable count. Nothing in a
			// native world frame fills what it releases, so it ends the game half.
			static REL::Relocation<void (*)()> tail{ REL::RelocationID(100425, 107143) };
			tail();
			return p;
		}

		/** @brief The driver's render half: CS's points from the shadow maps on. */
		void RecordFrame(const Prepared& a_frame, std::uint32_t a_target)
		{
			if (a_frame.sceneTicket)
				sceneClient.beginRenderHalf();
			// Where Main::Draw's SetupSunAndSky point ran it, also under a menu that pauses or freezes its background, so the queue does not grow.
			WaterEffects::Render();
			ZoneScopedN("CS.Native.RenderScene.Render");
			g_rendering = &a_frame;
			const SKSE::stl::scope_exit doneRendering([]() noexcept { g_rendering = nullptr; });
			DCLF::Features::Shadows::Native::AdoptSet(a_frame.shadowLights);
			sceneClient.adoptPlainLights(a_frame.plainLights);
			// +0x2EC
			Deferred::Hooks::Main_RenderShadowMaps::thunk();
			Point<void (*)(bool, bool)>(ChainedCalls::kRenderDepth)(a_frame.firstPerson, a_frame.controlDriven);
			Point<void (*)(bool)>(ChainedCalls::kRenderShadowMasks)(true);
			Point<void (*)()>(ChainedCalls::kRenderPrecipitation)();
			ClearWorldTargets(a_frame);
			Point<void (*)(bool)>(ChainedCalls::kRenderWorld)(a_frame.menuMode);
			// Main::ClearMasks, called before it, only fills an accumulator that nothing draws from.
			if (a_frame.firstPerson)
				Point<void (*)(bool, bool)>(ChainedCalls::kRenderFirstPersonView)(a_frame.menuMode, a_frame.controlDriven);
			if (!a_frame.endOfFrame)
				return;
			Engine::PostChain::RunWorld(a_target);
			if (a_frame.splatter)
				Point<void (*)()>(ChainedCalls::kRenderScreenSplatter)();
		}

		/** @brief Main thread, inside Main::DrawFrame. */
		void RenderScene(RE::Main* a_main, std::uint32_t a_target)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* camera = RE::Main::WorldRootCamera();
			if (!player || !camera)
				RenderGraph::Fatal("native frame skeleton", "Main::DrawFrame drew the world without the player or the world camera");
			// The update's snapshot, not the render side's adopted one.
			const auto& snapshot = Snapshot::Building();
			if (!snapshot)
				RenderGraph::Fatal("native frame skeleton", "Main::DrawFrame drew the world before any game update's snapshot");
			ZoneScopedN("CS.Native.RenderScene");
			// The capture runs SetupSunAndSky for world snapshots only. A menu's frozen background needs it too: it gives the first-person shift the
			// player's current first-person root, else null or a freed one.
			if (snapshot->kind != Snapshot::FrameKind::World)
				WaterEffects::SetupSunAndSky();
			const auto prepared = PrepareFrame(a_main, *player, camera, *snapshot);
			RecordFrame(prepared, a_target);
		}

		/** @brief Main::DrawFrame's two calls of Main::RenderScene: the world's, and the one that draws it once into kMENUBG when a menu
		*  freezes the background. */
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
		const auto world = REL::RelocationID(35556, 36555).address() + REL::Relocate(0x2DC, 0x4C8);
		const auto frozen = REL::RelocationID(35558, 36555).address() + REL::Relocate(0x78, 0x284);
		const auto check = [](std::uintptr_t a_site, const char* a_what) {
			CodeCheck::RequireSkippingCall("native frame skeleton", a_what, a_site, REL::RelocationID(35559, 36558).address(), "while native renders");
			ForeignHooks::NoteReplacedCall(a_site, REL::RelocationID(35559, 36558));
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
		RecordFrame(a_frame, 0);
	}

	bool InGameHalf()
	{
		return t_routedGameHalf;
	}

	bool ShowsFirstPerson(RE::PlayerCharacter& a_player, const Snapshot::FrameSnapshot& a_snapshot)
	{
		// The root's bit comes from the snapshot, taken before the water update, which hides the root in first person.
		if (!a_player.Get3D1(true) || !a_snapshot.firstPersonShown)
			return false;
		// RenderScene's test (AE 82074).
		auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
		const auto* strings = RE::InterfaceStrings::GetSingleton();
		if (ui && strings && ui->IsMenuOpen(strings->mainMenu.c_str()))
			return false;
		const auto* camera = CS_ENGINE_READ(Camera, RE::PlayerCamera::GetSingleton());
		return !camera || camera->currentState.get() != camera->GetRuntimeData().cameraStates[RE::CameraStates::kFree].get();
	}

	const Prepared& Current()
	{
		static const Prepared none{};
		return g_rendering ? *g_rendering : none;
	}
}
