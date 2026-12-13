#include "Snapshot/SideEffects.h"

#include "Simulation/Lane/Lane.h"

#include "Features/SubsurfaceScattering.h"
#include "Globals.h"
#include "Snapshot/CopyGroup.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/GameCamera.h"
#include "StallProbe.h"
#include "State.h"

#include "Snapshot/FaceTint.h"
#include "Snapshot/StealthLights.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/EngineEvents.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesAddresses.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Runtime.h"
#include "Utils/VersionedRelocation.h"

#include <ORGModuleServices/Cpu/SphereCull.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace Snapshot::SideEffects
{
	namespace
	{
		// NiAVObject::flags (+0xF4, the same on SE and AE).
		constexpr std::size_t kObjectFlags = 0xF4;
		constexpr std::uint32_t kFlagPreprocessed = 1u << 12;  // BSFadeNodeCuller::Process1 marks the roots it tested
		constexpr std::uint32_t kFlagNotVisible = 1u << 20;    // the actor pre-cull's "not visible"
		constexpr std::uint32_t kFlagAccumulated = 1u << 26;   // kAccumulated: passed the last cull that reached it
		constexpr std::size_t kCurrentFade = 0x130;            // BSFadeNode::currentFade
		// HighActorCuller::Operate's "fully faded in" threshold (AE 0x1417afdc4, SE 0x14156b7b4: 1e-5).
		constexpr float kFadedIn = 9.99999975e-06f;
		// The skin property the animation's visibility stamp is on (MiddleHighProcessData +0x178) and the stamp (+0x80), SE and AE.
		constexpr std::size_t kMiddleHighSkinProperty = 0x178;
		constexpr std::size_t kPropertyStamp = 0x80;
		// The pre-cull's bits in the actor (AE +0x27C, SE +0x274): 1 occluder-tested, 2 visible, 4 faded in.
		constexpr std::uint32_t kActorTested = 1u, kActorVisible = 2u, kActorFadedIn = 4u;
		// BSTempEffectSimpleDecal states (BGSDecalManager's update, AE 15220): 3 waits for the test, 4 for its query, 5 places the decal.
		constexpr std::uint32_t kDecalAwaitingTest = 3, kDecalPlace = 5;
		// The fade enable flags come back on after more than this many world frames (Main::Draw's tail, AE 107143, SE 100425).
		constexpr std::int32_t kFadeEnableFrames = 0x14;

		bool installed = false;
		thread_local bool t_renderHalf = false;

		struct Stats
		{
			std::uint64_t updates = 0, skipped = 0, engineStagesSkipped = 0;
			std::uint64_t decalsAccepted = 0, decalsStuck = 0, fadeEnables = 0;
			std::uint64_t actors = 0, actorsInView = 0, actorsHidden = 0, actorsFadedIn = 0, actorsNoFadeNode = 0;
			// Where the pre-cull's spheres came from: the actor family's published records, the live root bound, or the actor's last
			// sphere because the live bound read zero (the lane was rebuilding it).
			std::uint64_t actorsPublished = 0, actorsLive = 0, actorsHeld = 0;
			// The hidden rate's audit: actors whose animation in this update ran at the hidden rate, those of them in view at this
			// capture, and actors in view only through a camera drawn since the last capture.
			std::uint64_t actorsSlow = 0, actorsSlowInView = 0, actorsDrawnOnly = 0;
			// Actors whose hidden-rate update a render then drew: in a drawn camera of the snapshot that update made.
			// Of those, the ones nearer than the animation's far distance: only there does the hidden rate lengthen the graph's interval.
			std::uint64_t actorsSlowDrawn = 0, actorsSlowDrawnNear = 0;
			// The drawn cameras the captures counted, and those dropped as older than a history break.
			std::uint64_t drawnViews = 0, drawnDropped = 0;
			std::uint64_t animatedRoots = 0, animatedByDclf = 0, animatedInView = 0, animatedDrawnOnly = 0;
		};
		Stats stats;  // game thread
		// At the copy group's seal. The game thread's reports take them.
		struct GroupStats
		{
			std::atomic<std::uint64_t> stagesSignalled{ 0 }, releasedEarly{ 0 }, maskClears{ 0 }, fadesStepped{ 0 };
			std::atomic<std::uint32_t> maskBefore{ 0 }, maskAfter{ 0 };  // the last clear's
		};
		GroupStats groupStats;

		// The main thread's render-unsafe bit (its TLS +0x688), read on the main thread at each capture, so ReleaseWriters clears it
		// by value.
		std::atomic<std::uint32_t> g_mainBit{ 0 };
		// Main thread: the last stage of 5 to 9 ReleaseWriters signalled in this update, 4 for none.
		std::uint32_t g_released = 4;

		std::uint32_t& FrameCounter()
		{
			// gFrameCounter (BSGraphics::State+0x4C, AE 1.7.104 +0x54).
			static REL::Relocation<std::uint32_t*> counter{ REL::RelocationID(525008, 411489) };
			return *counter;
		}

		std::uint32_t& RenderUnsafeMask()
		{
			// The threads that are inside the render half (TaskQueueInterface::ShouldUseTaskQueue reads it).
			static REL::Relocation<std::uint32_t*> mask{ REL::RelocationID(517486, 404075) };
			return *mask;
		}

		std::uint32_t AtomicFlags(void* a_object, std::uint32_t a_set, std::uint32_t a_clear)
		{
			std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(a_object) + kObjectFlags));
			if (a_set)
				flags.fetch_or(a_set, std::memory_order_relaxed);
			if (a_clear)
				flags.fetch_and(~a_clear, std::memory_order_relaxed);
			return flags.load(std::memory_order_relaxed);
		}

		/**
		* @brief A call whose thunk skips it (a_when): the engine's a_target, or another plugin's hook, which is skipped with it (logged
		* once). Fatal otherwise.
		*/
		void RequireSkippingCall(const char* a_what, std::uintptr_t a_site, std::uintptr_t a_target, std::string_view a_when)
		{
			RenderGraph::Engine::CodeCheck::RequireSkippingCall("snapshot side effects", a_what, a_site, a_target, a_when);
		}

		void RequireBytes(const char* a_what, std::uintptr_t a_site, std::initializer_list<std::uint8_t> a_bytes)
		{
			RenderGraph::Engine::CodeCheck::RequireBytes("snapshot side effects", a_what, a_site, a_bytes);
		}

		/**
		* @brief A short jump from a_from to a_to over engine code, after checking the bytes it replaces. Another plugin's hook inside the
		* jumped-over code does not run then, which is logged.
		*/
		void JumpOver(const char* a_what, std::uintptr_t a_from, std::initializer_list<std::uint8_t> a_bytes, std::uintptr_t a_to)
		{
			RequireBytes(a_what, a_from, a_bytes);
			RenderGraph::Engine::CodeCheck::NoteSkippedBranchesIn("snapshot side effects", a_what, a_from, a_to, "in graph mode");
			const auto distance = static_cast<std::intptr_t>(a_to) - static_cast<std::intptr_t>(a_from + 2);
			if (distance < 0 || distance > 0x7F)
				RenderGraph::Fatal("snapshot side effects", fmt::format("{}: no short jump reaches {:#x} from {:#x}", a_what, a_to, a_from));
			const std::uint8_t jump[2]{ 0xEB, static_cast<std::uint8_t>(distance) };
			REL::safe_write(a_from, jump, sizeof(jump));
		}

		/**
		* @brief The main camera's list culls: Main::Draw (SE 35560, AE 36559) queues DrawWorld_BuildSceneLists and
		* waits for it around Main::RenderWaterEffects, runs Main::FirstPersonCulling after the shadow caster selection, and clears the
		* scene lists in jobs around Main::RenderWorld. CS's frame draws nothing from the lists or the first-person cull, and the culls'
		* game-visible effects are produced here (WriteAnimatedVisibility) and by DCLF, so Main::Draw jumps over all of it. The list accumulation jobs
		* are not queued either (NativeCasters.cpp). Offsets are the same on SE and AE up to the last one. AE 1.7.104 matches AE up to the
		* first-person cull and has 0x12 more bytes after its call, so the blocks from the clears on are later there.
		*/
		void SkipListCulls()
		{
			const auto draw = REL::RelocationID(35560, 36559).address();
			// The lock, QueueJob(BuildSceneLists), unlock and Begin, up to RenderWaterEffects; then its Finish.
			JumpOver("Main::Draw's scene list build", draw + 0x12A, { 0x48, 0x8B, 0x15 }, draw + 0x16F);
			JumpOver("Main::Draw's scene list build's Finish", draw + 0x177, { 0x48, 0x8B, 0x0D }, draw + 0x183);
			// Main::FirstPersonCulling(main, firstPerson) and its argument setup.
			JumpOver("Main::Draw's first-person cull", draw + 0x1EB, { 0x41, 0x0F, 0xB6, 0xD6 }, draw + 0x1F7);
			// The ClearLists job list's creation, its jobs and Begin. R15D is the function's zero register, set inside the block.
			const auto clear = draw + Util::VersionedRelocation::Select(0x3CB, 0x3CB, 0x3E9);
			RequireBytes("Main::Draw's scene list clears", clear, { 0x48, 0x8B, 0x05 });
			const auto clearEnd = draw + Util::VersionedRelocation::Select(0x519, 0x519, 0x539);
			RenderGraph::Engine::CodeCheck::NoteSkippedBranchesIn("snapshot side effects", "Main::Draw's scene list clears", clear, clearEnd, "in graph mode");
			std::uint8_t skip[8]{ 0x45, 0x31, 0xFF, 0xE9 };  // xor r15d, r15d; jmp rel32
			const auto relative = static_cast<std::int32_t>(static_cast<std::intptr_t>(clearEnd) - static_cast<std::intptr_t>(clear + sizeof(skip)));
			std::memcpy(skip + 4, &relative, sizeof(relative));
			REL::safe_write(clear, skip, sizeof(skip));
			// The ClearLists Finish after Main::RenderWorld.
			JumpOver("Main::Draw's scene list clears' Finish", draw + Util::VersionedRelocation::Select(0x836, 0x846, 0x863), { 0x48, 0x8B, 0x0D },
				draw + Util::VersionedRelocation::Select(0x842, 0x852, 0x86F));
		}

		/** @brief SetJobTaskEvent (SE 68165, AE 69514). Inside the render half, stages 5 to 9 are left to ReleaseWriters. */
		struct SetStageEvent
		{
			static void thunk(std::uint32_t a_stage)
			{
				if (t_renderHalf && a_stage >= 5 && a_stage <= 9) {
					++stats.engineStagesSkipped;
					return;
				}
				func(a_stage);
				if (a_stage >= 5 && a_stage <= 9)
					StallProbe::OnLookHop(StallProbe::LookHop::Stage, static_cast<float>(a_stage));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::Draw's clear of the main thread's render-unsafe bit after the world draw (AE 39034 with 0). ReleaseWriters clears it. */
		struct SkipRenderUnsafeClear
		{
			static void thunk([[maybe_unused]] bool a_set) {}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The high actor culler object (HighActorCuller, SE 517032, AE 403540). +0x148 is null until its first run initialises it.
		constexpr std::size_t kCullerReady = 0x148;
		constexpr std::size_t kCullerCamera = 0x28;
		constexpr std::size_t kCullerProcess = 0x10;
		constexpr std::size_t kCameraFrustum = 0x150;  // NiCamera::viewFrustum

		std::byte* Culler()
		{
			static REL::Relocation<std::byte*> culler{ REL::RelocationID(517032, 403540) };
			return culler.get();
		}

		/**
		* @brief Main::Draw's camera setup runs the high actor culler (AE 40336, SE 39263): it stores the camera, sets its culling
		* process's frustum, then walks the high actors. AfterCapture does all three, so this runs only the first, initialising call.
		*/
		struct SkipHighActorCuller
		{
			static void thunk(void* a_culler, void* a_camera)
			{
				if (!*reinterpret_cast<void**>(static_cast<std::byte*>(a_culler) + kCullerReady))
					func(a_culler, a_camera);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief AE 40336's setup: the camera and NiCullingProcess::SetFrustum (SE 69699, AE 71081) with the world camera's frustum.
		* CS reads that frustum's near and far at the next capture (Util::GetCameraData), so it is a side effect too.
		*/
		bool SetCullerFrustum()
		{
			auto* culler = Culler();
			auto* camera = RE::Main::WorldRootCamera();
			if (!camera || !*reinterpret_cast<void**>(culler + kCullerReady))
				return false;
			using SetFrustum = void (*)(void*, const void*);
			static REL::Relocation<SetFrustum> setFrustum{ REL::RelocationID(69699, 71081) };
			*reinterpret_cast<RE::NiCamera**>(culler + kCullerCamera) = camera;
			setFrustum(culler + kCullerProcess, reinterpret_cast<const std::byte*>(camera) + kCameraFrustum);
			return true;
		}

		/**
		* @brief BGSDecalManager's update moved new decals that need an occlusion test to state 3 and queued them
		* in +0x60, which Main::DrawFrame tests (Main::DecalTest, SE 35563, AE 36562). The test only decides placement, so every
		* queued decal is accepted: state 5 with a non-zero count, which the next update places, as a visible answer would.
		*/
		void AcceptQueuedDecals()
		{
			auto* manager = RE::BGSDecalManager::GetSingleton();
			if (!manager)
				return;
			for (auto& decal : manager->simpleDecals) {
				if (!decal || decal->state != kDecalAwaitingTest)
					continue;
				decal->unk40 = 1;
				decal->state = kDecalPlace;
				++stats.decalsAccepted;
			}
			manager->simpleDecals.clear();
			// Nothing should wait for a test: a decal in state 3 or 4 here is stuck.
			for (const auto& effect : manager->decals) {
				const auto* simple = effect ? netimmerse_cast<RE::BSTempEffectSimpleDecal*>(effect.get()) : nullptr;
				if (simple && (simple->state == kDecalAwaitingTest || simple->state == kDecalAwaitingTest + 1))
					++stats.decalsStuck;
			}
		}

		/**
		* @brief Main::Draw's tail (AE 107143, SE 100425) turns both fade enable flags back on after 20 world frames with the
		* first clear. A teleport or load (AE 40438) clears it. Counted once per world update here; the engine's count is patched out.
		*/
		void CountFadeEnable(bool a_world)
		{
			if (!a_world)
				return;
			static REL::Relocation<std::uint8_t*> fadeLodUpdates{ REL::RelocationID(513141, 390865) };
			static REL::Relocation<std::uint8_t*> fadesOn{ REL::RelocationID(513142, 390866) };
			static REL::Relocation<std::int32_t*> frames{ REL::RelocationID(527629, 414558) };
			if (*fadeLodUpdates != 0)
				return;
			if (++*frames <= kFadeEnableFrames)
				return;
			*fadeLodUpdates = 1;
			*fadesOn = 1;
			*frames = 0;
			++stats.fadeEnables;
			logger::info("[Snapshot] fade enable flags back on at update {} (counted on the game thread)", stats.updates);
		}

		/** @brief A camera's six planes, packed for the SIMD sphere cull. */
		struct PackedPlanes
		{
			float plane[6][4]{};
			std::uint32_t count = 0;
		};

		void PackPlanes(const CameraView& a_view, PackedPlanes& a_out)
		{
			RE::NiTransform world;
			world.rotate = a_view.rotation;
			world.translate = a_view.position;
			world.scale = 1.0f;
			DCLF::ShadowCameras::Planes planes;
			DCLF::ShadowCameras::FrustumPlanes(a_view.frustum, world, planes);
			a_out.count = 0;
			for (std::uint32_t p = 0; p < 6; ++p)
				if ((planes.mask >> p) & 1)
					std::memcpy(a_out.plane[a_out.count++], planes.plane[p].data(), sizeof(a_out.plane[0]));
		}

		/** @brief A main camera a render frame drew, and the snapshot it drew. */
		struct DrawnView
		{
			std::uint64_t snapshot = 0;
			PackedPlanes planes;
		};
		// Render thread to game thread: each render frame's drawn main camera. The capture drains it.
		RenderGraph::Frame::EventQueue<DrawnView, 64> drawnViews;

		// Game thread: the last capture that broke the camera's history (a cut, a teleport or a load), and the drawn views this
		// capture counts.
		std::uint64_t g_breakSnapshot = 0;
		std::vector<DrawnView> g_drawn;

		/**
		* @brief Takes the views drawn since the last capture. A view of a snapshot before the last history break shows another place,
		* so it is dropped, and a capture that breaks the history counts only its own camera. Views equal to the last one taken (a
		* repeat render without late look's turn) are counted once.
		*/
		void TakeDrawnViews(const FrameSnapshot& a_snapshot)
		{
			const auto& events = a_snapshot.events;
			if (events.Has(Event::CameraCut) || events.Has(Event::Teleport) || events.Has(Event::LoadStarted) || events.Has(Event::FirstAfterLoad))
				g_breakSnapshot = a_snapshot.id;
			g_drawn.clear();
			drawnViews.Drain([&](DrawnView&& a_view) {
				if (a_view.snapshot < g_breakSnapshot) {
					++stats.drawnDropped;
					return;
				}
				if (!g_drawn.empty() && g_drawn.back().snapshot == a_view.snapshot &&
					std::memcmp(&g_drawn.back().planes, &a_view.planes, sizeof(PackedPlanes)) == 0)
					return;
				g_drawn.push_back(a_view);
			});
			stats.drawnViews += g_drawn.size();
		}

		/** @brief The planes of the snapshot's main camera. False without a valid world view. */
		bool MainPlanes(const FrameSnapshot& a_snapshot, PackedPlanes& a_out)
		{
			const auto& view = GameCameraAccess::Main(a_snapshot);
			a_out.count = 0;
			if (a_snapshot.kind != FrameKind::World || !view.valid)
				return false;
			PackPlanes(view, a_out);
			return true;
		}

		/** @brief The SIMD sphere cull (org::cpu) of the spheres against the packed planes. */
		void CullSpheres(const std::vector<float>& a_x, const std::vector<float>& a_y, const std::vector<float>& a_z, const std::vector<float>& a_r,
			const PackedPlanes& a_planes, std::vector<std::uint8_t>& a_pass)
		{
			const auto count = static_cast<std::uint32_t>(a_x.size());
			a_pass.assign(count, 0);
			if (!count)
				return;
			const org::cpu::Spheres spheres{ a_x.data(), a_y.data(), a_z.data(), a_r.data() };
			static const auto wide = org::cpu::WideFrustum(org::cpu::Supported());
			if (wide)
				wide(spheres, count, a_planes.plane, a_planes.count, nullptr, a_pass.data());
			else
				org::cpu::FrustumSse(spheres, count, a_planes.plane, a_planes.count, a_pass.data());
		}

		/**
		* @brief In view: the sphere meets the capture's main camera or a camera drawn since the last capture (g_drawn). a_drawnOnly
		* marks the spheres only a drawn camera holds.
		*/
		void CullInView(const std::vector<float>& a_x, const std::vector<float>& a_y, const std::vector<float>& a_z, const std::vector<float>& a_r,
			const PackedPlanes& a_main, std::vector<std::uint8_t>& a_pass, std::vector<std::uint8_t>& a_drawnOnly)
		{
			CullSpheres(a_x, a_y, a_z, a_r, a_main, a_pass);
			a_drawnOnly.assign(a_pass.size(), 0);
			static std::vector<std::uint8_t> drawn;
			for (const auto& view : g_drawn) {
				CullSpheres(a_x, a_y, a_z, a_r, view.planes, drawn);
				for (std::size_t i = 0; i < a_pass.size(); ++i)
					if (!a_pass[i] && drawn[i]) {
						a_pass[i] = 1;
						a_drawnOnly[i] = 1;
					}
			}
		}

		/**
		* @brief The sphere the actor pre-cull tests for a_actor. Job threads can rebuild an NPC's bounds while the
		* capture runs, and a read of the root's bound mid-update can see radius 0 and drop an actor in view for one
		* update (the focus shadows' target list, which skips kNotVisible actors, then switched an NPC for a frame). The
		* sphere is the union of the geometry bounds of the actor's newest published record, which is what the render draws. An actor
		* with no record yet (DCLF lists none of its geometry) has only its root bound; a radius of zero keeps its last sphere.
		*/
		std::array<float, 4> ActorSphere(const RE::Actor& a_actor, const RE::BSFadeNode& a_fade, const DCLF::WriterPublish::ActorTable* a_published,
			const ankerl::unordered_dense::map<const RE::Actor*, std::array<float, 4>>& a_last)
		{
			if (const auto* record = a_published ? a_published->Record(&a_actor) : nullptr) {
				std::array<float, 4> sphere{ 0.0f, 0.0f, 0.0f, -1.0f };
				for (const auto& geometry : record->geometries) {
					if (!geometry.rows)
						continue;
					const float* bound = geometry.transform + 24;
					// A hidden row's radius is negative; a row without a bound has +max.
					if (!(bound[3] >= 0.0f) || bound[3] >= 1.0e30f)
						continue;
					if (sphere[3] < 0.0f) {
						sphere = { bound[0], bound[1], bound[2], bound[3] };
						continue;
					}
					const float dx = bound[0] - sphere[0], dy = bound[1] - sphere[1], dz = bound[2] - sphere[2];
					const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
					if (d + bound[3] <= sphere[3])
						continue;
					if (d + sphere[3] <= bound[3]) {
						sphere = { bound[0], bound[1], bound[2], bound[3] };
						continue;
					}
					const float radius = 0.5f * (d + sphere[3] + bound[3]);
					const float t = (radius - sphere[3]) / d;
					sphere = { sphere[0] + dx * t, sphere[1] + dy * t, sphere[2] + dz * t, radius };
				}
				if (sphere[3] > 0.0f) {
					++stats.actorsPublished;
					return sphere;
				}
			}
			const auto& bound = a_fade.worldBound;
			if (bound.radius <= 0.0f)
				if (const auto found = a_last.find(&a_actor); found != a_last.end()) {
					++stats.actorsHeld;
					return found->second;
				}
			++stats.actorsLive;
			return { bound.center.x, bound.center.y, bound.center.z, bound.radius };
		}

		/**
		* @brief The animation's far interpolation distance (fAnimInterpFarDist:Animation, 800 by default). From it on the behavior graph
		* updates at its longest interval whether the actor is visible or not, so the hidden rate shows only nearer.
		*/
		float AnimationNearDistance()
		{
			static const float distance = [] {
				auto* ini = RE::INISettingCollection::GetSingleton();
				const auto* setting = ini ? ini->GetSetting("fAnimInterpFarDist:Animation") : nullptr;
				return setting && setting->GetType() == RE::Setting::Type::kFloat && setting->GetFloat() > 0.0f ? setting->GetFloat() : 800.0f;
			}();
			return distance;
		}

		bool WithinDistance(const RE::NiPoint3& a_eye, float a_x, float a_y, float a_z, float a_r, float a_distance)
		{
			const float dx = a_x - a_eye.x, dy = a_y - a_eye.y, dz = a_z - a_eye.z;
			const float reach = a_distance + a_r;
			return dx * dx + dy * dy + dz * dz < reach * reach;
		}

		/** @brief The spheres of the actors whose animation ran at the hidden rate in the update of snapshot `snapshot`. Game thread. */
		struct SlowActors
		{
			std::uint64_t snapshot = 0;
			RE::NiPoint3 eye{};
			std::vector<float> x, y, z, r;
		};
		SlowActors g_slow;

		/**
		* @brief The audit of a visible hidden-rate step: the last capture's hidden-rate actors that a render of that capture's snapshot
		* drew, so their slower animation was on screen.
		*/
		void CountSlowDrawn()
		{
			static std::vector<std::uint8_t> pass, any;
			any.assign(g_slow.x.size(), 0);
			for (const auto& view : g_drawn) {
				if (view.snapshot != g_slow.snapshot)
					continue;
				CullSpheres(g_slow.x, g_slow.y, g_slow.z, g_slow.r, view.planes, pass);
				for (std::size_t i = 0; i < any.size(); ++i)
					any[i] |= pass[i];
			}
			const float nearDistance = AnimationNearDistance();
			for (std::size_t i = 0; i < any.size(); ++i) {
				stats.actorsSlowDrawn += any[i];
				if (any[i] && WithinDistance(g_slow.eye, g_slow.x[i], g_slow.y[i], g_slow.z[i], g_slow.r[i], nearDistance))
					++stats.actorsSlowDrawnNear;
			}
		}

		/**
		* @brief HighActorCuller::Operate (AE 40335, SE 39262) for every high actor, with the main camera's frustum
		* tested by the SIMD sphere cull: BSFadeNodeCuller::Process1's six planes on the root's world bound, then the fade threshold.
		* The occluder test (FUN_1414a8ba0) is not repeated: a root in view and faded in counts as tested and not occluded.
		*/
		void DecideActorPreCull(const FrameSnapshot& a_snapshot)
		{
			// bPreCullActors:General gates the engine's culler.
			static REL::Relocation<bool*> preCull{ REL::RelocationID(508891, 380927) };
			auto* lists = RE::ProcessLists::GetSingleton();
			PackedPlanes active;
			// Main::Draw runs the culler only when it draws the world.
			if (!*preCull || !lists || !MainPlanes(a_snapshot, active) || !SetCullerFrustum())
				return;

			struct Entry
			{
				RE::Actor* actor;
				RE::NiAVObject* root;
				RE::BSFadeNode* fade;
			};
			static std::vector<Entry> entries;
			static std::vector<float> x, y, z, r;
			static std::vector<std::uint8_t> pass;
			// Each actor's last sphere, for a root bound read while a job thread rebuilds it. Rebuilt every capture from the listed actors.
			static ankerl::unordered_dense::map<const RE::Actor*, std::array<float, 4>> lastSphere;
			static ankerl::unordered_dense::map<const RE::Actor*, std::array<float, 4>> nextSphere;
			nextSphere.clear();
			const auto* published = DCLF::WriterPublish::ReadActors(a_snapshot.sim.get());
			entries.clear();
			x.clear();
			y.clear();
			z.clear();
			r.clear();
			for (const auto& handle : lists->highActorHandles) {
				const auto actor = handle.get();
				// The engine's list walk (AE 0x14076bff0) skips references with form flag bit 21.
				if (!actor || ((actor->GetFormFlags() >> 21) & 1))
					continue;
				auto* root = actor->Get3D();
				auto* fade = root ? root->AsFadeNode() : nullptr;
				entries.push_back({ actor.get(), root, fade });
				if (!fade)
					continue;
				const auto sphere = ActorSphere(*actor, *fade, published, lastSphere);
				nextSphere[actor.get()] = sphere;
				x.push_back(sphere[0]);
				y.push_back(sphere[1]);
				z.push_back(sphere[2]);
				r.push_back(sphere[3]);
			}
			std::swap(lastSphere, nextSphere);
			CountSlowDrawn();
			static std::vector<std::uint8_t> drawnOnly;
			CullInView(x, y, z, r, active, pass, drawnOnly);
			static std::vector<std::uint32_t> slow;
			slow.clear();
			const std::uint32_t counter = FrameCounter();
			const std::size_t bitsOffset = REL::Relocate(0x274, 0x27C);
			std::uint32_t lane = 0;
			for (const auto& entry : entries) {
				std::uint32_t bits = 0;
				++stats.actors;
				if (entry.root && !entry.fade) {
					AtomicFlags(entry.root, kFlagNotVisible, 0);
					++stats.actorsNoFadeNode;
				} else if (entry.fade) {
					const bool byDrawn = drawnOnly[lane] != 0;
					const bool inView = pass[lane++] != 0;
					// What this update's animation job read (Actor::ModifyAnimationUpdateData): the last capture's kNotVisible, and the
					// skin property's stamp from Main::Update's entry (ActorRate.cpp) against the counter, which moves at the seal.
					if (AtomicFlags(entry.fade, 0, 0) & kFlagNotVisible) {
						const auto* process = entry.actor->GetActorRuntimeData().currentProcess;
						const auto* middleHigh = process ? process->middleHigh : nullptr;
						auto* property = middleHigh ? *reinterpret_cast<std::byte* const*>(reinterpret_cast<const std::byte*>(middleHigh) + kMiddleHighSkinProperty) : nullptr;
						const bool stamped = property && std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(property + kPropertyStamp)).load(std::memory_order_relaxed) == counter;
						if (!stamped) {
							slow.push_back(lane - 1);
							++stats.actorsSlow;
							stats.actorsSlowInView += inView ? 1 : 0;
						}
					}
					stats.actorsDrawnOnly += byDrawn ? 1 : 0;
					AtomicFlags(entry.fade, kFlagPreprocessed | (inView ? 0u : kFlagNotVisible), inView ? kFlagNotVisible : 0u);
					const float currentFade = *reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(entry.fade) + kCurrentFade);
					bits = kActorVisible | (currentFade >= kFadedIn ? kActorFadedIn : 0u);
					if (inView && (bits & kActorFadedIn))
						bits |= kActorTested;
					stats.actorsInView += inView ? 1 : 0;
					stats.actorsHidden += inView ? 0 : 1;
					stats.actorsFadedIn += (bits & kActorFadedIn) ? 1 : 0;
				}
				std::atomic_ref<std::uint32_t> word(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(entry.actor) + bitsOffset));
				word.store((word.load(std::memory_order_relaxed) & ~0xFu) | bits, std::memory_order_relaxed);
			}
			g_slow.snapshot = a_snapshot.id;
			g_slow.eye = GameCameraAccess::Main(a_snapshot).position;
			g_slow.x.clear();
			g_slow.y.clear();
			g_slow.z.clear();
			g_slow.r.clear();
			for (const auto i : slow) {
				g_slow.x.push_back(x[i]);
				g_slow.y.push_back(y[i]);
				g_slow.z.push_back(z[i]);
				g_slow.r.push_back(r[i]);
			}
		}

		/**
		* @brief The roots DCLF has no verdict for. The animation jobs (UpdateAnimationJob, UpdateManagedNodesJob,
		* UpdateAnimatedRefsJob) ask AE 19384 (SE 18972) whether an animated reference's root passed the last cull (kAccumulated).
		* The roots are the attached cells' animated references (LOADED_CELL_DATA +0x40). Each root DCLF does not list is tested here
		* against the snapshot's main camera; ReleaseWriters writes the verdicts before stage 5, so CS's is the value the next
		* update reads. DCLF writes its own roots' verdicts at Main::Update's entry.
		*/
		struct AnimatedVerdict
		{
			RE::NiPointer<RE::NiAVObject> root;
			bool visible;
			std::uint32_t plan;  // the fade plan (FadeState::PlanOf), kFadeRootOther for a root StepFade does not step
		};
		std::vector<AnimatedVerdict> animatedVerdicts;  // the game thread's from AfterCapture; the seal takes them

		// BSFadeNode fields, the same on SE and AE.
		constexpr std::size_t kFadeAmount = 0x100;
		constexpr std::size_t kLastVisible = 0x13C;  // the fade frame counter an OnVisible last stamped
		constexpr std::size_t kLodBlend = 0x14C;
		constexpr std::size_t kLodLevels = 0x152;
		constexpr std::size_t kLodType = 0x153;
		constexpr std::size_t kTreeLodSwitch = 0x180;  // BSTreeNode: its LOD switch, with a count at +0x12C
		constexpr std::uint32_t kFlagFadedIn = 1u << 14;
		constexpr std::uint32_t kFlagSettled = 1u << 15;
		constexpr std::size_t kCameraLodAdjust = 0x184;

		/** @brief The camera an OnVisible of the main camera's cull reads: the world camera's position and LOD adjust. */
		bool FadeCamera(float (&a_camera)[4])
		{
			const auto* camera = RE::Main::WorldRootCamera();
			if (!camera)
				return false;
			a_camera[0] = camera->world.translate.x;
			a_camera[1] = camera->world.translate.y;
			a_camera[2] = camera->world.translate.z;
			a_camera[3] = *reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(camera) + kCameraLodAdjust);
			return true;
		}

		/**
		* @brief What the main camera's cull did to a fade root in view, without the children. BSLeafAnimNode's
		* and BSTreeNode's LOD step (AE 105588, 105604), then BSFadeNode::OnVisible's fade part (SE 98848, AE 105485): the LOD type 6
		* step or the fade state machine (SE 98849, AE 105486), and the +0x13C stamp. The main camera's list processes have
		* cameraRelatedUpdates set and the tree height test off. CPU only: the engine's own fade functions, as AE 19384 calls them.
		*/
		void StepFade(std::byte* a_node, std::uint32_t a_plan, const float (&a_camera)[4])
		{
			using namespace DCLF::Engine;
			namespace FadeAddress = DCLF::Features::Fades::Address;
			const std::int32_t counter = Global<std::int32_t>(FadeAddress::kFadeFrameCounter);
			if ((a_plan == DCLF::kFadeRootLeaf || a_plan == DCLF::kFadeRootTree) && Global<std::uint8_t>(Address::kFadeLodUpdates)) {
				using Distance = float (*)(void*, const float*, std::int32_t*);
				using LevelUpdate = void (*)(void*, std::int32_t);
				std::int32_t level = 0;
				reinterpret_cast<Distance>(REL::Module::get().base() + FadeAddress::kFadeDistance)(a_node, a_camera, &level);
				reinterpret_cast<LevelUpdate>(REL::Module::get().base() + Address::kLodLevelUpdate)(a_node, level);
				At<std::int32_t>(a_node, kLastVisible) = counter;
			}
			[&] {
				if (!Global<std::uint8_t>(Address::kFadesOn))
					return;
				const float one = Global<float>(FadeAddress::kFloatOne);
				const float amount = At<float>(a_node, kFadeAmount);
				auto& current = At<float>(a_node, kCurrentFade);
				if ((At<std::uint32_t>(a_node, kObjectFlags) & kFlagSettled) && one == amount && one == current)
					return;
				if ((At<std::uint8_t>(a_node, kLodType) & 0xF) == 6 && !(Global<float>(Address::kFadeSpecialA) != Global<float>(Address::kFadeSpecialB))) {
					if (!Global<std::uint8_t>(Address::kFadeLodUpdates)) {
						AtomicFlags(a_node, kFlagFadedIn, 0);
						current = 1.0f;
					}
					if (!(At<std::uint32_t>(a_node, kObjectFlags) & kFlagFadedIn)) {
						if (counter - At<std::int32_t>(a_node, kLastVisible) < 2) {
							float step = Global<float>(FadeAddress::kFadeStepTime) / Global<float>(FadeAddress::kFadeStepDivisor);
							if (Global<float>(FadeAddress::kFadeStepMax) <= step)
								step = Global<float>(FadeAddress::kFadeStepMax);
							float fade = step + current;
							if (one <= fade)
								fade = one;
							current = fade;
							if (!(fade < one))
								AtomicFlags(a_node, kFlagFadedIn, 0);
						} else {
							current = 1.0f;
							AtomicFlags(a_node, kFlagFadedIn, 0);
						}
					}
				} else {
					using FadeUpdate = std::uint64_t (*)(void*, float, const float*);
					reinterpret_cast<FadeUpdate>(REL::Module::get().base() + Address::kFadeUpdate)(a_node, amount, a_camera);
				}
				At<std::int32_t>(a_node, kLastVisible) = counter;
			}();
			// BSTreeNode::OnVisible's LOD fix-up, after BSLeafAnimNode's.
			if (a_plan == DCLF::kFadeRootTree)
				if (const auto* lod = At<const std::byte*>(a_node, kTreeLodSwitch); lod && At<std::int32_t>(lod, 0x12C) > 0) {
					At<std::uint8_t>(a_node, kLodType) = static_cast<std::uint8_t>((At<std::uint8_t>(a_node, kLodType) & 0xAF) | 0x20);
					At<float>(a_node, kLodBlend) = 0.0f;
				}
		}

		void DecideAnimatedVisibility(const FrameSnapshot& a_snapshot)
		{
			animatedVerdicts.clear();
			PackedPlanes planes;
			auto* tes = RE::TES::GetSingleton();
			if (!tes || !MainPlanes(a_snapshot, planes))
				return;
			static std::vector<RE::NiPointer<RE::NiAVObject>> roots;
			static std::vector<float> x, y, z, r;
			static std::vector<std::uint8_t> pass;
			roots.clear();
			x.clear();
			y.clear();
			z.clear();
			r.clear();
			tes->ForEachCell([&](RE::TESObjectCELL* a_cell) {
				auto* loaded = a_cell && a_cell->IsAttached() ? a_cell->GetRuntimeData().loadedData : nullptr;
				if (!loaded)
					return;
				for (const auto& handle : loaded->unk040) {
					const auto reference = handle.get();
					auto* root = reference ? reference->Get3D() : nullptr;
					if (!root)
						continue;
					++stats.animatedRoots;
					bool dclf = false;
					if (DCLF::Extensions::ListedVerdictOf(root, dclf)) {
						++stats.animatedByDclf;
						continue;
					}
					roots.emplace_back(root);
					x.push_back(root->worldBound.center.x);
					y.push_back(root->worldBound.center.y);
					z.push_back(root->worldBound.center.z);
					r.push_back(root->worldBound.radius);
				}
			});
			static std::vector<std::uint8_t> drawnOnly;
			CullInView(x, y, z, r, planes, pass, drawnOnly);
			animatedVerdicts.reserve(roots.size());
			for (std::size_t i = 0; i < roots.size(); ++i) {
				const bool visible = pass[i] != 0;
				stats.animatedInView += visible ? 1 : 0;
				stats.animatedDrawnOnly += drawnOnly[i];
				// A root DCLF lists is DCLF's to fade even before its first visibility verdict.
				const std::uint32_t plan = roots[i]->AsFadeNode() && !DCLF::Features::Fades::FadeWrittenByDclf(roots[i].get()) ?
				                               DCLF::FadeState::PlanOf(*roots[i]) :
				                               DCLF::kFadeRootOther;
				animatedVerdicts.push_back({ std::move(roots[i]), visible, plan });
			}
		}

		/** @brief The verdicts, then the fade step for the roots in view: once per game update, as the engine's cull ran once per rendered update. */
		void WriteAnimatedVisibility()
		{
			float camera[4]{};
			const bool haveCamera = FadeCamera(camera);
			for (const auto& verdict : animatedVerdicts) {
				AtomicFlags(verdict.root.get(), verdict.visible ? kFlagAccumulated : 0u, verdict.visible ? 0u : kFlagAccumulated);
				if (verdict.visible && verdict.plan != DCLF::kFadeRootOther && haveCamera) {
					StepFade(reinterpret_cast<std::byte*>(verdict.root.get()), verdict.plan, camera);
					// The tree LOD fix-up stores the LOD type directly; the scene family reads the root's geometries again at the next take.
					DCLF::ScenePublish::NoteFade(verdict.root.get());
					groupStats.fadesStepped.fetch_add(1, std::memory_order_relaxed);
				}
			}
			animatedVerdicts.clear();
		}

		/** @brief The calling thread's slot in Skyrim's TLS (the module's TLS directory index), or null before it has one. */
		std::byte* EngineTls()
		{
			static const DWORD index = [] {
				const auto base = REL::Module::get().base();
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
				const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
				if (!dir.VirtualAddress)
					RenderGraph::Fatal("snapshot side effects", "the game has no TLS directory, so the main thread's render-unsafe bit cannot be read");
				const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(base + dir.VirtualAddress);
				return *reinterpret_cast<const DWORD*>(tls->AddressOfIndex);
			}();
			auto** slots = reinterpret_cast<std::byte**>(__readgsqword(0x58));
			return slots ? slots[index] : nullptr;
		}

		/** @brief Main thread: its render-unsafe bit and stage set (TLS +0x688, +0x880; SE and AE). Fatal unless the set is 1 and the bit one bit. */
		void ReadMainBit()
		{
			const auto* tls = EngineTls();
			const auto bit = tls ? *reinterpret_cast<const std::uint32_t*>(tls + 0x688) : 0u;
			const auto set = tls ? *reinterpret_cast<const std::uint32_t*>(tls + 0x880) : 0u;
			if (set != 1 || std::popcount(bit) != 1)
				RenderGraph::Fatal("snapshot side effects", fmt::format("the main thread's stage set is {} and its render-unsafe bit {:#x}; expected set 1 and one bit", set, bit));
			g_mainBit.store(bit, std::memory_order_relaxed);
		}

	}

	namespace
	{
		/**
		* @brief The post-render list's Sky (SE 38131, AE 39087), Shared particles (SE 38140, AE 39097) and Update grass (SE 38141, AE
		* 39098) jobs (render-effects.md 5.4). A job thread that reaches one only counts it; the main thread runs it after the update's
		* frame-job wait (AtFrameJobsJoined), before any other main-tick work. That is where the job ran last before: it was among the
		* last list's entries, which the wait joins, and the wait's callbacks ran after it. So Sky::Update, the grass fades and the shared
		* particles' upkeep run once per main iteration on the main thread, as Sky::Update's nine main-thread callers already do.
		*/
		enum PostRenderJob : std::uint32_t
		{
			kSkyJob,
			kSharedParticlesJob,
			kGrassJob,
			kPostRenderJobs
		};
		constexpr const char* kPostRenderJobNames[kPostRenderJobs] = { "Sky", "Shared particles", "Update grass" };

		struct PostRenderCounts
		{
			std::array<std::atomic<std::uint32_t>, kPostRenderJobs> pending{};  // reached on a job thread, not yet run
			std::array<std::uint64_t, kPostRenderJobs> ran{};                  // main thread
			std::uint32_t mostPending = 0;                                     // main thread: the most one tick found
		};
		PostRenderCounts postRender;

		template <PostRenderJob Job>
		struct DeferredJob
		{
			static void thunk([[maybe_unused]] void* a_data)
			{
				// The three thunks ignore their argument and read their singleton themselves (Main, none, TES).
				postRender.pending[Job].fetch_add(1, std::memory_order_acq_rel);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <PostRenderJob Job>
		void DeferJob(REL::RelocationID a_id)
		{
			stl::detour_thunk<DeferredJob<Job>>(a_id);
			if (!DeferredJob<Job>::func.address())
				RenderGraph::Fatal("snapshot side effects", fmt::format("the post-render list's {} job could not be detoured", kPostRenderJobNames[Job]));
		}

		template <PostRenderJob Job>
		void RunDeferred()
		{
			const auto count = postRender.pending[Job].exchange(0, std::memory_order_acq_rel);
			postRender.mostPending = std::max(postRender.mostPending, count);
			for (std::uint32_t i = 0; i < count; ++i)
				DeferredJob<Job>::func(nullptr);
			postRender.ran[Job] += count;
		}
	}

	namespace
	{
		/**
		* @brief CS's engine writes, once per game update before the render half (plain D3D11: State::Reset at each frame's end). They
		* read and write game state, so they belong to the game thread's publish, not the render side's frame end.
		*/
		void WriteCsEngineState(float a_gameDelta)
		{
			State::WriteCsEngineState(a_gameDelta);
			// The subsurface character light is the graph modes' only.
			auto& sss = globals::features::subsurfaceScattering;
			if (sss.loaded)
				sss.ApplyCharacterLight(sss.settings.EnableCharacterLighting.Adopted() != 0, sss.settings.CharacterLightingStrength.Adopted());
		}
	}

	void InstallHooks()
	{
		if (REL::Module::IsVR() || !RenderGraph::Engine::DrivesFrame() || !Util::Runtime::Gate("snapshot side effects", Util::Runtime::kAll))
			return;
		// The stage signals inside the render half.
		stl::detour_thunk<SetStageEvent>(REL::RelocationID(68165, 69514));
		if (!SetStageEvent::func.address())
			RenderGraph::Fatal("snapshot side effects", "SetJobTaskEvent could not be detoured");
		// Renderer::End's `inc dword [gFrameCounter]` (6 bytes).
		const auto increment = REL::RelocationID(75461, 77246).address() + REL::Relocate(0x50, 0xBB);
		RequireBytes("Renderer::End's frame counter increment", increment, { 0xFF, 0x05 });
		REL::safe_fill(increment, 0x90, 6);
		// Main::Draw's clear of the render-unsafe bit.
		const auto maskClear = REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0xA01, 0xA0F, 0xA2C);
		RequireSkippingCall("Main::Draw's render-unsafe clear", maskClear, REL::RelocationID(38080, 39034).address(), "in graph mode");
		stl::write_thunk_call<SkipRenderUnsafeClear>(maskClear);
		// Main::Draw's tail counts only while the flag is clear; `jne` over the count becomes `jmp`.
		const auto fadeCount = REL::RelocationID(100425, 107143).address() + 0x3D;
		RequireBytes("the fade enable count's branch", fadeCount, { 0x75 });
		REL::safe_write(fadeCount, std::uint8_t{ 0xEB });
		// The high actor culler in Main::Draw's camera setup.
		const auto culler = REL::RelocationID(35562, 36561).address() + REL::Relocate(0x148, 0x11B);
		RequireSkippingCall("Main::Draw's high actor culler", culler, REL::RelocationID(39263, 40336).address(), "after its first run (graph mode)");
		stl::write_thunk_call<SkipHighActorCuller>(culler);
		// WriteAnimatedVisibility and DCLF produce what the main camera's list culls wrote, so they do not run.
		SkipListCulls();
		// Main::Draw's VL block (gVolumetricLightingEnabled: SetCameraData, the VL descriptor, VolumetricLighting::Render): CS computes the
		// VL render's constants from the snapshot in its RenderPostProcess driver (ORGVolumetricLighting::RenderNative). SE and AE share offsets;
		// AE 1.7.104's are 0x1E later.
		const auto draw = REL::RelocationID(35560, 36559).address();
		JumpOver("Main::Draw's volumetric lighting render", draw + Util::VersionedRelocation::Select(0x2F1, 0x2F1, 0x30F), { 0x80, 0x3D },
			draw + Util::VersionedRelocation::Select(0x33A, 0x33A, 0x358));
		// The post-render list's sky, shared particle and grass jobs run on the main thread after the frame-job wait.
		DeferJob<kSkyJob>(REL::RelocationID(38131, 39087));
		DeferJob<kSharedParticlesJob>(REL::RelocationID(38140, 39097));
		DeferJob<kGrassJob>(REL::RelocationID(38141, 39098));
		StealthLights::InstallHooks();
		RenderGraph::Engine::Native::WorldPass::InstallCapture();
		installed = true;
		logger::info(
			"[Snapshot] side effects: render stages 5-9, the frame counter, the render-unsafe bit, the fade enable count, the actor pre-cull, "
			"the decal tests and the animated roots' visibility and fades are produced on the game thread; the engine's writes and "
			"the main camera's list culls are off; the post-render list's sky, shared particle and grass jobs run on the main thread after the "
			"frame-job wait");
	}

	namespace
	{
		/** @brief What a main iteration's side effects need from it. */
		struct Iteration
		{
			bool world = false;      // the iteration shows the world (FrameKind::World): the fade count counts only those
			float gameDelta = 0.0f;  // the game time it stepped (0 while paused): CS's own engine writes
		};

		/** @brief Once per main iteration: the main thread's render-unsafe bit, the decal tests, the fade enable count and CS's engine writes. */
		void EveryIteration(const Iteration& a_iteration)
		{
			if (!installed)
				return;
			++stats.updates;
			ReadMainBit();
			AcceptQueuedDecals();
			CountFadeEnable(a_iteration.world);
			WriteCsEngineState(a_iteration.gameDelta);
		}

		/**
		* @brief Once per capture, after EveryIteration: the actor pre-cull and the animated roots' verdicts, from the capture's main camera
		* and the main cameras drawn since the last capture.
		*/
		void EveryCapture(const FrameSnapshot& a_snapshot)
		{
			if (!installed)
				return;
			TakeDrawnViews(a_snapshot);
			DecideActorPreCull(a_snapshot);
			DecideAnimatedVisibility(a_snapshot);
		}
	}

	void AfterCapture(const FrameSnapshot& a_snapshot)
	{
		EveryIteration({ .world = a_snapshot.kind == FrameKind::World, .gameDelta = a_snapshot.gameDelta });
		EveryCapture(a_snapshot);
	}

	void PostDrawnView(const FrameSnapshot& a_snapshot, const CameraView& a_view)
	{
		if (!installed || a_snapshot.kind != FrameKind::World || !a_view.valid)
			return;
		DrawnView drawn{ .snapshot = a_snapshot.id };
		PackPlanes(a_view, drawn.planes);
		drawnViews.Push(drawn);
	}

	void AtFrameJobsJoined()
	{
		// With the simulation lane's tail still running, the jobs wait: the lane runs them at its join, in the post-render list's order.
		if (!installed || Simulation::Lane::TailOutstanding())
			return;
		RunDeferred<kSkyJob>();
		RunDeferred<kSharedParticlesJob>();
		RunDeferred<kGrassJob>();
	}

	bool Installed()
	{
		return installed;
	}

	void AtSeal(std::uint32_t a_renders)
	{
		if (!installed)
			return;
		stats.skipped += a_renders == 0 ? 1 : 0;
	}

	void ReleaseWriters(std::uint32_t a_last)
	{
		if (!installed || a_last <= g_released)
			return;
		if (g_released < 5) {
			// What the jobs behind stage 5 read, and list 1 to 3 of the next update.
			WriteAnimatedVisibility();
			// The current camera (SE 527667 / AE 414580): the world camera, as RenderPostProcess left it in the engine's world frame. Game
			// code reads it: ImageSpaceModifierInstanceDOF's constructor and Apply take a target's distance from it (AE 0x141482cd0). The
			// caster selection leaves another camera in it.
			static REL::Relocation<RE::NiCamera**> currentCamera{ REL::RelocationID(527667, 414580) };
			*currentCamera.get() = RE::Main::WorldRootCamera();
			// Once per game update, where Renderer::End moved it. Before the jobs: NiAVObject::UpdateWorldData keeps a node's previous
			// transform once per value, so a node moved by these jobs and again by the next update's must see one value.
			std::atomic_ref<std::uint32_t>(FrameCounter()).fetch_add(1, std::memory_order_relaxed);
		}
		if (g_released < 6 && a_last >= 6) {
			// The main thread's bit, by value, with the engine helper's atomic and-not (SE 38080, AE 39034 clear the caller's). While it is
			// set, the jobs queue their changes to the scene graph, so it goes only once nothing on this thread walks it for the frame.
			std::atomic_ref<std::uint32_t> mask(RenderUnsafeMask());
			const auto bit = g_mainBit.load(std::memory_order_relaxed);
			groupStats.maskBefore.store(mask.fetch_and(~bit, std::memory_order_acq_rel), std::memory_order_relaxed);
			groupStats.maskAfter.store(mask.load(std::memory_order_relaxed), std::memory_order_relaxed);
			groupStats.maskClears.fetch_add(1, std::memory_order_relaxed);
		}
		// The stages in the render half's order, on the main thread's set. Last: the engine's later writers start here.
		for (std::uint32_t stage = g_released + 1; stage <= a_last; ++stage)
			CopyGroup::SignalMainStage(stage);
		g_released = a_last;
	}

	void AfterGroup()
	{
		if (!installed)
			return;
		groupStats.releasedEarly.fetch_add(g_released > 4 ? 1 : 0, std::memory_order_relaxed);
		groupStats.stagesSignalled.fetch_add(1, std::memory_order_relaxed);
		ReleaseWriters(9);
		g_released = 4;
	}

	RenderHalfScope::RenderHalfScope() { t_renderHalf = true; }
	RenderHalfScope::~RenderHalfScope() { t_renderHalf = false; }

	std::string TakeStatsLine()
	{
		if (!installed)
			return {};
		const auto s = std::exchange(stats, {});
		const auto take = [](auto& a_value) { return a_value.exchange(0, std::memory_order_relaxed); };
		const auto signalled = take(groupStats.stagesSignalled), early = take(groupStats.releasedEarly), maskClears = take(groupStats.maskClears), fadesStepped = take(groupStats.fadesStepped);
		const auto maskBefore = groupStats.maskBefore.load(std::memory_order_relaxed), maskAfter = groupStats.maskAfter.load(std::memory_order_relaxed);
		const double perUpdate = s.updates ? 1.0 / static_cast<double>(s.updates) : 0.0;
		return fmt::format(
				   "[Snapshot] side effects over {} updates ({} skipped): stages 5-9 signalled {} times by CS ({} of them from the game half's end on, the rest at the seal), {} engine signals skipped; "
				   "frame counter {}; render-unsafe bit cleared {} times (last mask {:#x} to {:#x}); decals accepted {} ({} stuck in the test states); fade enables {}; "
				   "actor pre-cull {:.1f} actors an update, {:.1f} in view, {:.1f} not visible, {:.1f} faded in, {:.1f} without a fade node "
				   "(spheres {:.1f} published, {:.1f} live, {:.2f} held over a zero live bound)",
				   s.updates, s.skipped, signalled, early, s.engineStagesSkipped, FrameCounter(), maskClears, maskBefore, maskAfter, s.decalsAccepted,
				   s.decalsStuck, s.fadeEnables, double(s.actors) * perUpdate, double(s.actorsInView) * perUpdate, double(s.actorsHidden) * perUpdate,
				   double(s.actorsFadedIn) * perUpdate, double(s.actorsNoFadeNode) * perUpdate, double(s.actorsPublished) * perUpdate,
				   double(s.actorsLive) * perUpdate, double(s.actorsHeld) * perUpdate) +
		       fmt::format(
				   "; hidden rate {:.1f} actors an update ({:.2f} of them in view at the capture, {:.3f} drawn by a render of their update, "
				   "{:.3f} of those near), {:.2f} in view only by a drawn camera "
				   "({:.2f} drawn cameras a capture, {} dropped by a history break)",
				   double(s.actorsSlow) * perUpdate, double(s.actorsSlowInView) * perUpdate, double(s.actorsSlowDrawn) * perUpdate,
				   double(s.actorsSlowDrawnNear) * perUpdate, double(s.actorsDrawnOnly) * perUpdate,
				   double(s.drawnViews) * perUpdate, s.drawnDropped) +
		       fmt::format("; animated roots {:.1f} an update ({:.1f} DCLF's, {:.1f} of the rest in view, {:.2f} only by a drawn camera)",
				   double(s.animatedRoots) * perUpdate, double(s.animatedByDclf) * perUpdate, double(s.animatedInView) * perUpdate,
				   double(s.animatedDrawnOnly) * perUpdate) +
		       fmt::format("; {:.1f} of their fades stepped (S8)", double(fadesStepped) * perUpdate) +
		       fmt::format("; post-render jobs on the main thread: sky {}, shared particles {}, grass {} (at most {} for one job at one frame-job wait)",
				   std::exchange(postRender.ran[kSkyJob], 0), std::exchange(postRender.ran[kSharedParticlesJob], 0), std::exchange(postRender.ran[kGrassJob], 0),
				   std::exchange(postRender.mostPending, 0)) +
		       "; " + StealthLights::TakeStatsLine() + "; " + FaceTint::TakeStatsLine();
	}
}
