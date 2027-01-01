#include "Snapshot/SideEffects.h"

#include "Simulation/Lane/Lane.h"

#include "EngineFixes/LODBlendRingFix.h"
#include "Features/SubsurfaceScattering.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/Retire.h"
#include "State.h"

#include "Snapshot/FaceTint.h"
#include "Snapshot/StealthLights.h"

#include "EnginePorts/CodeCheck.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesAddresses.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "Snapshot/ShadowCameras.h"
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
		// NiAVObject::flags, the same on SE and AE.
		constexpr std::size_t kObjectFlags = 0xF4;
		constexpr std::uint32_t kFlagPreprocessed = 1u << 12;  // on the roots BSFadeNodeCuller::Process1 tested
		constexpr std::uint32_t kFlagNotVisible = 1u << 20;    // the actor pre-cull's "not visible"
		constexpr std::uint32_t kFlagAccumulated = 1u << 26;   // passed the last cull that reached it
		constexpr std::size_t kCurrentFade = 0x130;            // BSFadeNode::currentFade
		// HighActorCuller::Operate's "fully faded in" threshold (AE 190314, SE 235554: 1e-5).
		constexpr float kFadedIn = 9.99999975e-06f;
		// The pre-cull's bits in the actor (AE +0x27C, SE +0x274): 1 occluder-tested, 2 visible, 4 faded in.
		constexpr std::uint32_t kActorTested = 1u, kActorVisible = 2u, kActorFadedIn = 4u;
		// BSTempEffectSimpleDecal states (BGSDecalManager's update, AE 15220): 3 waits for the test, 4 for its query, 5 places the decal.
		constexpr std::uint32_t kDecalAwaitingTest = 3, kDecalPlace = 5;
		// The fade enable flags come back on after more than this many world frames (Main::Draw's tail, AE 107143, SE 100425).
		constexpr std::int32_t kFadeEnableFrames = 0x14;

		thread_local bool t_renderHalf = false;

		/** @brief Since the last line. Game thread. */
		struct Stats
		{
			std::uint64_t updates = 0, actorsInView = 0, decalsAccepted = 0, postRenderJobs = 0;
		};
		Stats stats;

		std::uint32_t& FrameCounter()
		{
			// BSGraphics::State+0x4C, AE 1.7.104 +0x54.
			static REL::Relocation<std::uint32_t*> counter{ REL::RelocationID(525008, 411489) };
			return *counter;
		}

		std::uint32_t& RenderUnsafeMask()
		{
			// The threads inside the render half, which TaskQueueInterface::ShouldUseTaskQueue reads.
			static REL::Relocation<std::uint32_t*> mask{ REL::RelocationID(517486, 404075) };
			return *mask;
		}

		void AtomicFlags(void* a_object, std::uint32_t a_set, std::uint32_t a_clear)
		{
			std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(a_object) + kObjectFlags));
			if (a_set)
				flags.fetch_or(a_set, std::memory_order_relaxed);
			if (a_clear)
				flags.fetch_and(~a_clear, std::memory_order_relaxed);
		}

		/** @brief Fatal unless the call is the engine's a_target or another plugin's hook, which is skipped with it (logged once). */
		void RequireSkippingCall(const char* a_what, std::uintptr_t a_site, std::uintptr_t a_target, std::string_view a_when)
		{
			RenderGraph::Engine::CodeCheck::RequireSkippingCall("snapshot side effects", a_what, a_site, a_target, a_when);
		}

		void RequireBytes(const char* a_what, std::uintptr_t a_site, std::initializer_list<std::uint8_t> a_bytes)
		{
			RenderGraph::Engine::CodeCheck::RequireBytes("snapshot side effects", a_what, a_site, a_bytes);
		}

		/** @brief Another plugin's hook in the skipped code does not run then, which is logged. */
		void JumpOver(const char* a_what, std::uintptr_t a_from, std::initializer_list<std::uint8_t> a_bytes, std::uintptr_t a_to)
		{
			RequireBytes(a_what, a_from, a_bytes);
			RenderGraph::Engine::CodeCheck::NoteSkippedBranchesIn("snapshot side effects", a_what, a_from, a_to, "while CS draws the game");
			const auto distance = static_cast<std::intptr_t>(a_to) - static_cast<std::intptr_t>(a_from + 2);
			if (distance < 0 || distance > 0x7F)
				RenderGraph::Fatal("snapshot side effects", fmt::format("{}: no short jump reaches {:#x} from {:#x}", a_what, a_to, a_from));
			const std::uint8_t jump[2]{ 0xEB, static_cast<std::uint8_t>(distance) };
			REL::safe_write(a_from, jump, sizeof(jump));
		}

		/**
		 * @brief Main::Draw (SE 35560, AE 36559) skips its scene list culls and clears and Main::FirstPersonCulling: CS draws nothing from them, and
		 * WriteAnimatedVisibility and DCLF give game code the culls' results. AE 1.7.104 has 0x12 more bytes after the first-person cull.
		 */
		void SkipListCulls()
		{
			const auto draw = REL::RelocationID(35560, 36559).address();
			JumpOver("Main::Draw's scene list build", draw + 0x12A, { 0x48, 0x8B, 0x15 }, draw + 0x16F);
			JumpOver("Main::Draw's scene list build's Finish", draw + 0x177, { 0x48, 0x8B, 0x0D }, draw + 0x183);
			JumpOver("Main::Draw's first-person cull", draw + 0x1EB, { 0x41, 0x0F, 0xB6, 0xD6 }, draw + 0x1F7);
			// R15D is the function's zero register, set inside the block.
			const auto clear = draw + Util::VersionedRelocation::Select(0x3CB, 0x3CB, 0x3E9);
			RequireBytes("Main::Draw's scene list clears", clear, { 0x48, 0x8B, 0x05 });
			const auto clearEnd = draw + Util::VersionedRelocation::Select(0x519, 0x519, 0x539);
			RenderGraph::Engine::CodeCheck::NoteSkippedBranchesIn("snapshot side effects", "Main::Draw's scene list clears", clear, clearEnd, "while CS draws the game");
			std::uint8_t skip[8]{ 0x45, 0x31, 0xFF, 0xE9 };  // xor r15d, r15d; jmp rel32
			const auto relative = static_cast<std::int32_t>(static_cast<std::intptr_t>(clearEnd) - static_cast<std::intptr_t>(clear + sizeof(skip)));
			std::memcpy(skip + 4, &relative, sizeof(relative));
			REL::safe_write(clear, skip, sizeof(skip));
			JumpOver("Main::Draw's scene list clears' Finish", draw + Util::VersionedRelocation::Select(0x836, 0x846, 0x863), { 0x48, 0x8B, 0x0D },
				draw + Util::VersionedRelocation::Select(0x842, 0x852, 0x86F));
		}

		/** @brief SetJobTaskEvent. Inside the render half, stages 5 to 9 are left to ReleaseWriters. */
		struct SetStageEvent
		{
			static void thunk(std::uint32_t a_stage)
			{
				if (t_renderHalf && a_stage >= 5 && a_stage <= 9)
					return;
				Signal(a_stage);
			}

			static void Signal(std::uint32_t a_stage)
			{
				func(a_stage);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::Draw's clear (AE 39034 with 0), which ReleaseWriters does later. */
		struct SkipRenderUnsafeClear
		{
			static void thunk([[maybe_unused]] bool a_set) {}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// HighActorCuller. +0x148 is null until its first run initialises it.
		constexpr std::size_t kCullerReady = 0x148;
		/** @brief AfterCapture does what the high actor culler does (AE 40336, SE 39263), so only its first, initialising call runs. */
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
		 * @brief BGSDecalManager queues new decals in state 3 for Main::DecalTest (SE 35563, AE 36562). Each gets a visible answer: state 5 with a non-zero
		 * count, which the next update places.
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
		}

		/** @brief As Main::Draw's tail (AE 107143, SE 100425), whose own count is patched out: a teleport or load clears the flags. */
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
			logger::info("[Snapshot] fade enable flags back on (counted on the game thread)");
		}

		struct PackedPlanes
		{
			float plane[6][4]{};
			std::uint32_t count = 0;
		};

		PackedPlanes PackPlanes(const CameraView& a_view)
		{
			RE::NiTransform world;
			world.rotate = a_view.rotation;
			world.translate = a_view.position;
			world.scale = 1.0f;
			DCLF::ShadowCameras::Planes planes;
			DCLF::ShadowCameras::FrustumPlanes(a_view.frustum, world, planes);
			PackedPlanes packed;
			for (std::uint32_t p = 0; p < 6; ++p)
				if ((planes.mask >> p) & 1)
					std::memcpy(packed.plane[packed.count++], planes.plane[p].data(), sizeof(packed.plane[0]));
			return packed;
		}

		struct DrawnView
		{
			std::uint64_t snapshot = 0;
			PackedPlanes planes;
		};
		// Pushed by the render thread, drained by the capture.
		RenderGraph::Frame::EventQueue<DrawnView, 64> drawnViews;

		std::uint64_t g_breakSnapshot = 0;
		std::vector<DrawnView> g_drawn;

		/** @brief A view older than the last history break shows another place, so it is dropped. A repeated view counts once. */
		void TakeDrawnViews(const FrameSnapshot& a_snapshot)
		{
			if (a_snapshot.events.breaksHistory)
				g_breakSnapshot = a_snapshot.id;
			g_drawn.clear();
			drawnViews.Drain([&](DrawnView&& a_view) {
				if (a_view.snapshot < g_breakSnapshot)
					return;
				if (!g_drawn.empty() && g_drawn.back().snapshot == a_view.snapshot &&
					std::memcmp(&g_drawn.back().planes, &a_view.planes, sizeof(PackedPlanes)) == 0)
					return;
				g_drawn.push_back(a_view);
			});
		}

		bool MainPlanes(const FrameSnapshot& a_snapshot, PackedPlanes& a_out)
		{
			const auto& view = GameCameraAccess::Main(a_snapshot);
			if (a_snapshot.kind != FrameKind::World || !view.valid)
				return false;
			a_out = PackPlanes(view);
			return true;
		}

		struct Spheres
		{
			std::vector<float> x, y, z, r;

			void Clear()
			{
				for (auto* values : { &x, &y, &z, &r })
					values->clear();
			}
			void Add(const std::array<float, 4>& a_sphere)
			{
				x.push_back(a_sphere[0]);
				y.push_back(a_sphere[1]);
				z.push_back(a_sphere[2]);
				r.push_back(a_sphere[3]);
			}
		};

		void CullSpheres(const Spheres& a_spheres, const PackedPlanes& a_planes, std::vector<std::uint8_t>& a_pass)
		{
			const auto count = static_cast<std::uint32_t>(a_spheres.x.size());
			a_pass.assign(count, 0);
			if (!count)
				return;
			const org::cpu::Spheres spheres{ a_spheres.x.data(), a_spheres.y.data(), a_spheres.z.data(), a_spheres.r.data() };
			static const auto wide = org::cpu::WideFrustum(org::cpu::Supported());
			if (wide)
				wide(spheres, count, a_planes.plane, a_planes.count, nullptr, a_pass.data());
			else
				org::cpu::FrustumSse(spheres, count, a_planes.plane, a_planes.count, a_pass.data());
		}

		/** @brief Against a_main and every view drawn since the last capture. */
		void CullInView(const Spheres& a_spheres, const PackedPlanes& a_main, std::vector<std::uint8_t>& a_pass)
		{
			CullSpheres(a_spheres, a_main, a_pass);
			static std::vector<std::uint8_t> drawn;
			for (const auto& view : g_drawn) {
				CullSpheres(a_spheres, view.planes, drawn);
				for (std::size_t i = 0; i < a_pass.size(); ++i)
					a_pass[i] |= drawn[i];
			}
		}

		/**
		 * @brief The union of the geometry bounds in the actor's newest published record, which is what the render draws. Without a record it is the root
		 * bound. Job threads may be rebuilding that one, so while it reads zero the actor keeps its last sphere.
		 */
		std::array<float, 4> ActorSphere(const RE::Actor& a_actor, const RE::BSFadeNode& a_fade, const SceneRenderer::WriterPublish::ActorTable* a_published,
			const ankerl::unordered_dense::map<const RE::Actor*, std::array<float, 4>>& a_last)
		{
			if (const auto* record = a_published ? a_published->Record(&a_actor) : nullptr) {
				std::array<float, 4> sphere{ 0.0f, 0.0f, 0.0f, -1.0f };
				for (const auto& geometry : record->geometries) {
					if (!geometry.rows)
						continue;
					const float* bound = geometry.transform + 24;
					// Negative for a hidden row, +max without a bound.
					if (!(bound[3] >= 0.0f) || bound[3] >= 1.0e30f)
						continue;
					const float dx = bound[0] - sphere[0], dy = bound[1] - sphere[1], dz = bound[2] - sphere[2];
					const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
					if (d + bound[3] <= sphere[3])
						continue;
					if (sphere[3] < 0.0f || d + sphere[3] <= bound[3]) {
						sphere = { bound[0], bound[1], bound[2], bound[3] };
						continue;
					}
					const float radius = 0.5f * (d + sphere[3] + bound[3]);
					const float t = (radius - sphere[3]) / d;
					sphere = { sphere[0] + dx * t, sphere[1] + dy * t, sphere[2] + dz * t, radius };
				}
				if (sphere[3] > 0.0f)
					return sphere;
			}
			const auto& bound = a_fade.worldBound;
			if (bound.radius <= 0.0f)
				if (const auto found = a_last.find(&a_actor); found != a_last.end())
					return found->second;
			return { bound.center.x, bound.center.y, bound.center.z, bound.radius };
		}

		/**
		 * @brief HighActorCuller::Operate (AE 40335, SE 39262): the frustum on the root's world bound, then the fade threshold. Without its occluder test
		 * (AE 106433), a root in view and faded in counts as tested and not occluded.
		 */
		void DecideActorPreCull(const FrameSnapshot& a_snapshot)
		{
			// bPreCullActors:General gates the engine's culler.
			static REL::Relocation<bool*> preCull{ REL::RelocationID(508891, 380927) };
			auto* lists = RE::ProcessLists::GetSingleton();
			PackedPlanes active;
			if (!*preCull || !lists || !MainPlanes(a_snapshot, active))
				return;

			struct Entry
			{
				RE::Actor* actor;
				RE::NiAVObject* root;
				RE::BSFadeNode* fade;
			};
			static std::vector<Entry> entries;
			static Spheres spheres;
			static std::vector<std::uint8_t> pass;
			// Rebuilt at every capture from the listed actors.
			static ankerl::unordered_dense::map<const RE::Actor*, std::array<float, 4>> lastSphere;
			static ankerl::unordered_dense::map<const RE::Actor*, std::array<float, 4>> nextSphere;
			nextSphere.clear();
			const auto* published = SceneRenderer::WriterPublish::ReadActors(a_snapshot.sim.get());
			entries.clear();
			spheres.Clear();
			for (const auto& handle : lists->highActorHandles) {
				const auto actor = handle.get();
				// The engine's list walk (AE 41326) skips references with form flag bit 21.
				if (!actor || ((actor->GetFormFlags() >> 21) & 1))
					continue;
				auto* root = actor->Get3D();
				auto* fade = root ? root->AsFadeNode() : nullptr;
				entries.push_back({ actor.get(), root, fade });
				if (!fade)
					continue;
				const auto sphere = ActorSphere(*actor, *fade, published, lastSphere);
				nextSphere[actor.get()] = sphere;
				spheres.Add(sphere);
			}
			std::swap(lastSphere, nextSphere);
			CullInView(spheres, active, pass);
			const std::size_t bitsOffset = REL::Relocate(0x274, 0x27C);
			std::uint32_t lane = 0;
			for (const auto& entry : entries) {
				std::uint32_t bits = 0;
				if (entry.root && !entry.fade) {
					AtomicFlags(entry.root, kFlagNotVisible, 0);
				} else if (entry.fade) {
					const bool inView = pass[lane++] != 0;
					AtomicFlags(entry.fade, kFlagPreprocessed | (inView ? 0u : kFlagNotVisible), inView ? kFlagNotVisible : 0u);
					const float currentFade = *reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(entry.fade) + kCurrentFade);
					bits = kActorVisible | (currentFade >= kFadedIn ? kActorFadedIn : 0u);
					if (inView && (bits & kActorFadedIn))
						bits |= kActorTested;
					stats.actorsInView += inView ? 1 : 0;
				}
				std::atomic_ref<std::uint32_t> word(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(entry.actor) + bitsOffset));
				word.store((word.load(std::memory_order_relaxed) & ~0xFu) | bits, std::memory_order_relaxed);
			}
		}

		/**
		 * @brief The animation jobs ask AE 19384 (SE 18972) whether an animated reference's root passed the last cull (kAccumulated). ReleaseWriters writes
		 * this before stage 5, so the next update reads it.
		 */
		struct AnimatedVerdict
		{
			RE::NiPointer<RE::NiAVObject> root;  // holder: Retire.EngineLane
			bool visible;
			std::uint32_t plan;  // FadeState::PlanOf, or kFadeRootOther for a root StepFade leaves alone
		};
		std::vector<AnimatedVerdict> animatedVerdicts;

		// BSFadeNode fields, the same on SE and AE.
		constexpr std::size_t kFadeAmount = 0x100;
		constexpr std::size_t kLastVisible = 0x13C;  // the fade frame counter an OnVisible last stamped
		constexpr std::size_t kLodBlend = 0x14C;
		constexpr std::size_t kLodType = 0x153;
		constexpr std::size_t kTreeLodSwitch = 0x180;  // BSTreeNode: its LOD switch, with a count at +0x12C
		constexpr std::uint32_t kFlagFadedIn = 1u << 14;
		constexpr std::uint32_t kFlagSettled = 1u << 15;
		constexpr std::size_t kCameraLodAdjust = 0x184;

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
		 * @brief The main camera's cull of a fade root in view: the LOD step of BSLeafAnimNode and BSTreeNode (AE 105588, 105604), then
		 * BSFadeNode::OnVisible's fade part (SE 98848, AE 105485) with its LOD type 6 step or the fade state machine (SE 98849, AE 105486).
		 * The main camera's list processes have cameraRelatedUpdates set and the tree height test off.
		 */
		void StepFade(std::byte* a_node, std::uint32_t a_plan, const float (&a_camera)[4])
		{
			using namespace SceneRenderer::Engine;
			namespace FadeAddress = DCLF::Features::Fades::Address;
			const std::int32_t counter = Global<std::int32_t>(FadeAddress::kFadeFrameCounter);
			if ((a_plan == SceneRenderer::kFadeRootLeaf || a_plan == SceneRenderer::kFadeRootTree) && Global<std::uint8_t>(Address::kFadeLodUpdates)) {
				using Distance = float (*)(void*, const float*, float*);
				using LevelUpdate = void (*)(void*, float);
				float distance = 0.0f;
				reinterpret_cast<Distance>(REL::Module::get().base() + FadeAddress::kFadeDistance)(a_node, a_camera, &distance);
				reinterpret_cast<LevelUpdate>(REL::Module::get().base() + Address::kLodLevelUpdate)(a_node, distance);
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
				if ((At<std::uint8_t>(a_node, kLodType) & 0xF) == 6 && Global<float>(Address::kFadeSpecialA) == Global<float>(Address::kFadeSpecialB)) {
					if (!Global<std::uint8_t>(Address::kFadeLodUpdates)) {
						AtomicFlags(a_node, kFlagFadedIn, 0);
						current = 1.0f;
					}
					if (!(At<std::uint32_t>(a_node, kObjectFlags) & kFlagFadedIn)) {
						if (counter - At<std::int32_t>(a_node, kLastVisible) < 2) {
							const float step = Global<float>(FadeAddress::kFadeStepTime) / Global<float>(FadeAddress::kFadeStepDivisor);
							current = std::min(std::min(step, Global<float>(FadeAddress::kFadeStepMax)) + current, one);
						} else {
							current = 1.0f;
						}
						if (!(current < one))
							AtomicFlags(a_node, kFlagFadedIn, 0);
					}
				} else {
					using FadeUpdate = std::uint64_t (*)(void*, float, const float*);
					reinterpret_cast<FadeUpdate>(REL::Module::get().base() + Address::kFadeUpdate)(a_node, amount, a_camera);
				}
				At<std::int32_t>(a_node, kLastVisible) = counter;
			}();
			if (a_plan == SceneRenderer::kFadeRootTree)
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
			static std::vector<RE::NiPointer<RE::NiAVObject>> roots;  // holder: Retire.EngineLane
			static Spheres spheres;
			static std::vector<std::uint8_t> pass;
			roots.clear();
			spheres.Clear();
			tes->ForEachCell([&](RE::TESObjectCELL* a_cell) {
				auto* loaded = a_cell && a_cell->IsAttached() ? a_cell->GetRuntimeData().loadedData : nullptr;
				if (!loaded)
					return;
				for (const auto& handle : loaded->unk040) {
					const auto reference = handle.get();
					auto* root = reference ? reference->Get3D() : nullptr;
					if (!root)
						continue;
					bool dclf = false;
					if (SceneRenderer::Extensions::ListedVerdictOf(root, dclf))
						continue;
					roots.emplace_back(root);
					const auto& bound = root->worldBound;
					spheres.Add({ bound.center.x, bound.center.y, bound.center.z, bound.radius });
				}
			});
			CullInView(spheres, planes, pass);
			animatedVerdicts.reserve(roots.size());
			for (std::size_t i = 0; i < roots.size(); ++i) {
				const bool visible = pass[i] != 0;
				// Even before DCLF's first visibility verdict.
				const std::uint32_t plan = roots[i]->AsFadeNode() && !DCLF::Features::Fades::FadeWrittenByDclf(roots[i].get()) ?
				                               DCLF::FadeState::PlanOf(*roots[i]) :
				                               SceneRenderer::kFadeRootOther;
				animatedVerdicts.push_back({ std::move(roots[i]), visible, plan });
			}
		}

		void WriteAnimatedVisibility()
		{
			float camera[4]{};
			const bool haveCamera = FadeCamera(camera);
			for (auto& verdict : animatedVerdicts) {
				AtomicFlags(verdict.root.get(), verdict.visible ? kFlagAccumulated : 0u, verdict.visible ? 0u : kFlagAccumulated);
				if (verdict.visible && verdict.plan != SceneRenderer::kFadeRootOther && haveCamera) {
					StepFade(reinterpret_cast<std::byte*>(verdict.root.get()), verdict.plan, camera);
					// The tree LOD fix-up stores the LOD type directly, so the scene family reads the root's geometries again.
					SceneRenderer::ScenePublish::ValueLane::PublishNode(*verdict.root);
				}
				// The update's jobs still run, so a root detached meanwhile is not destroyed here.
				Retire::Release(std::move(verdict.root));
			}
			animatedVerdicts.clear();
		}

		/** @brief The main thread's render-unsafe bit (TLS +0x688). Fatal unless the thread signals stage set 1 (+0x880). */
		std::uint32_t MainThreadBit()
		{
			const auto* tls = reinterpret_cast<const std::byte*>(RE::GetStaticTLSData());
			const auto bit = *reinterpret_cast<const std::uint32_t*>(tls + 0x688);
			const auto set = *reinterpret_cast<const std::uint32_t*>(tls + 0x880);
			if (set != 1 || std::popcount(bit) != 1)
				RenderGraph::Fatal("snapshot side effects", fmt::format("the main thread's stage set is {} and its render-unsafe bit {:#x}; expected set 1 and one bit", set, bit));
			return bit;
		}

		/**
		 * @brief Sky (SE 38131, AE 39087), Shared particles (SE 38140, AE 39097) and Update grass (SE 38141, AE 39098). The main thread runs them after the
		 * frame-job wait, where Sky::Update's other callers run too.
		 */
		enum PostRenderJob : std::uint32_t
		{
			kSkyJob,
			kSharedParticlesJob,
			kGrassJob,
			kPostRenderJobs
		};
		constexpr const char* kPostRenderJobNames[kPostRenderJobs] = { "Sky", "Shared particles", "Update grass" };

		// The jobs the engine's list asked for, by PostRenderJob.
		std::array<std::atomic<std::uint32_t>, kPostRenderJobs> pendingJobs{};

		template <PostRenderJob Job>
		struct DeferredJob
		{
			static void thunk([[maybe_unused]] void* a_data)
			{
				pendingJobs[Job].fetch_add(1, std::memory_order_acq_rel);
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
			const auto count = pendingJobs[Job].exchange(0, std::memory_order_acq_rel);
			for (std::uint32_t i = 0; i < count; ++i)
				DeferredJob<Job>::func(nullptr);
			stats.postRenderJobs += count;
		}

		/** @brief At the publish, not the render side's frame end, since these read and write game state. */
		void WriteCsEngineState()
		{
			State::WriteCsEngineState();
			LODBlendRingFix::GetInstance().Update();
			auto& sss = globals::features::subsurfaceScattering;
			if (sss.loaded)
				sss.ApplyCharacterLight(sss.settings.EnableCharacterLighting.Adopted() != 0, sss.settings.CharacterLightingStrength.Adopted());
		}
	}

	void InstallHooks()
	{
		stl::detour_thunk<SetStageEvent>(REL::RelocationID(68165, 69514));
		if (!SetStageEvent::func.address())
			RenderGraph::Fatal("snapshot side effects", "SetJobTaskEvent could not be detoured");
		// Renderer::End's `inc dword [gFrameCounter]` (6 bytes).
		const auto increment = REL::RelocationID(75461, 77246).address() + REL::Relocate(0x50, 0xBB);
		RequireBytes("Renderer::End's frame counter increment", increment, { 0xFF, 0x05 });
		REL::safe_fill(increment, 0x90, 6);
		const auto maskClear = REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0xA01, 0xA0F, 0xA2C);
		RequireSkippingCall("Main::Draw's render-unsafe clear", maskClear, REL::RelocationID(38080, 39034).address(), "while CS draws the game");
		stl::write_thunk_call<SkipRenderUnsafeClear>(maskClear);
		// `jne` over the count becomes `jmp`.
		const auto fadeCount = REL::RelocationID(100425, 107143).address() + 0x3D;
		RequireBytes("the fade enable count's branch", fadeCount, { 0x75 });
		REL::safe_write(fadeCount, std::uint8_t{ 0xEB });
		const auto culler = REL::RelocationID(35562, 36561).address() + REL::Relocate(0x148, 0x11B);
		RequireSkippingCall("Main::Draw's high actor culler", culler, REL::RelocationID(39263, 40336).address(), "after its first run");
		stl::write_thunk_call<SkipHighActorCuller>(culler);
		SkipListCulls();
		// CS computes the VL render's constants from the snapshot (VolumetricLightingPasses::Run). AE 1.7.104's offsets are 0x1E later.
		const auto draw = REL::RelocationID(35560, 36559).address();
		JumpOver("Main::Draw's volumetric lighting render", draw + Util::VersionedRelocation::Select(0x2F1, 0x2F1, 0x30F), { 0x80, 0x3D },
			draw + Util::VersionedRelocation::Select(0x33A, 0x33A, 0x358));
		DeferJob<kSkyJob>(REL::RelocationID(38131, 39087));
		DeferJob<kSharedParticlesJob>(REL::RelocationID(38140, 39097));
		DeferJob<kGrassJob>(REL::RelocationID(38141, 39098));
		StealthLights::InstallHooks();
		RenderGraph::Engine::Native::WorldPass::InstallCapture();
		logger::info(
			"[Snapshot] side effects: render stages 5-9, the frame counter, the render-unsafe bit, the fade enable count, the actor pre-cull, "
			"the decal tests and the animated roots' visibility and fades are produced on the game thread; the engine's writes and "
			"the main camera's list culls are off; the post-render list's sky, shared particle and grass jobs run on the main thread after the "
			"frame-job wait");
	}

	void AfterCapture(const FrameSnapshot& a_snapshot)
	{
		++stats.updates;
		AcceptQueuedDecals();
		CountFadeEnable(a_snapshot.kind == FrameKind::World);
		WriteCsEngineState();
		TakeDrawnViews(a_snapshot);
		DecideActorPreCull(a_snapshot);
		DecideAnimatedVisibility(a_snapshot);
	}

	void PostDrawnView(const FrameSnapshot& a_snapshot, const CameraView& a_view)
	{
		if (a_snapshot.kind != FrameKind::World || !a_view.valid)
			return;
		drawnViews.Push({ a_snapshot.id, PackPlanes(a_view) });
	}

	void AtFrameJobsJoined()
	{
		// The simulation lane's join runs them, in the list's order.
		if (Simulation::Lane::TailOutstanding())
			return;
		RunDeferred<kSkyJob>();
		RunDeferred<kSharedParticlesJob>();
		RunDeferred<kGrassJob>();
	}

	void ReleaseWriters()
	{
		WriteAnimatedVisibility();
		// ImageSpaceModifierInstanceDOF takes a target's distance from it (AE 105692), and the caster selection leaves another camera in it.
		static REL::Relocation<RE::NiCamera**> currentCamera{ REL::RelocationID(527667, 414580) };
		auto* const camera = RE::Main::WorldRootCamera();
		*currentCamera.get() = camera;
		// Fires of one kind share a master particle system, whose emitter pass (SE 75132 / AE 76893) serves only the emitters nearest this point.
		if (camera) {
			static REL::Relocation<std::array<float, 3>*> emitterPoint{ REL::RelocationID(524699, 411319) };
			const auto& eye = camera->world.translate;
			*emitterPoint.get() = { eye.x, eye.y, eye.z };
		}
		// Before the jobs: NiAVObject::UpdateWorldData keeps a node's previous transform once per value, so these jobs and the next update's must see one
		// value.
		std::atomic_ref<std::uint32_t>(FrameCounter()).fetch_add(1, std::memory_order_relaxed);
		// While the bit is set the jobs queue their scene graph changes, so it goes only once nothing on this thread walks the graph for the frame (SE
		// 38080, AE 39034).
		std::atomic_ref<std::uint32_t>(RenderUnsafeMask()).fetch_and(~MainThreadBit(), std::memory_order_acq_rel);
		// Last, since the engine's later writers start here.
		for (std::uint32_t stage = 5; stage <= 9; ++stage)
			SetStageEvent::Signal(stage);
	}

	RenderHalfScope::RenderHalfScope() { t_renderHalf = true; }
	RenderHalfScope::~RenderHalfScope() { t_renderHalf = false; }

	std::string TakeStatsLine()
	{
		const auto s = std::exchange(stats, {});
		return fmt::format("[Snapshot] side effects over {} updates: {:.1f} actors in view an update, {} decals accepted, {} post-render jobs; {}", s.updates,
			s.updates ? static_cast<double>(s.actorsInView) / static_cast<double>(s.updates) : 0.0, s.decalsAccepted, s.postRenderJobs, FaceTint::TakeStatsLine());
	}
}
