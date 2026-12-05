#include "Testing/ChainHookTest.h"

#include "Testing/Testing.h"
#include "Utils/Runtime.h"
#include "Utils/Switches.h"

#include <atomic>
#include <cstdint>

namespace Testing::ChainHookTest
{
#if !defined(CS_RELEASE_PROFILE)
	namespace
	{
		// One counter per test hook; each hook counts its calls and calls on.
		std::atomic<std::uint64_t> g_fadeUpdates{ 0 }, g_registerPasses{ 0 }, g_fadeOnVisibles{ 0 }, g_renderScenes{ 0 }, g_jobThreadInits{ 0 }, g_notifies{ 0 };

		/** @brief The animation job's fade update call (SE 18972 +0xE4, AE 19384 +0xE4): DCLF skips it for roots it writes. */
		struct FadeUpdate
		{
			static void thunk(void* a_node, float a_amount, const float* a_camera)
			{
				g_fadeUpdates.fetch_add(1, std::memory_order_relaxed);
				func(a_node, a_amount, a_camera);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSBatchRenderer::RegisterPass (vtable slot 2): DCLF withholds some passes. */
		struct RegisterPass
		{
			static void thunk(RE::BSBatchRenderer* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_technique)
			{
				g_registerPasses.fetch_add(1, std::memory_order_relaxed);
				func(a_this, a_pass, a_technique);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSFadeNode::OnVisible (SE 98848, AE 105485), detoured: DCLF's detour skips it for roots it writes. */
		struct FadeOnVisible
		{
			static void thunk(void* a_node, RE::NiCullingProcess* a_process, std::int32_t a_arg)
			{
				g_fadeOnVisibles.fetch_add(1, std::memory_order_relaxed);
				func(a_node, a_process, a_arg);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::DrawFrame's world call of Main::RenderScene (SE 35556 +0x2DC, AE 36555 +0x4C8): native skips it. */
		struct RenderScene
		{
			static void thunk(RE::Main* a_main, std::uint32_t a_target)
			{
				g_renderScenes.fetch_add(1, std::memory_order_relaxed);
				func(a_main, a_target);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main's init's JobThread init call (SE 35548 +0x642, AE 36547 +0x9B2): the engine jobs call through it. */
		struct JobThreadInit
		{
			static void thunk(void* a_priorities, std::uint32_t a_count, std::uint32_t a_maxThreads)
			{
				g_jobThreadInits.fetch_add(1, std::memory_order_relaxed);
				func(a_priorities, a_count, a_maxThreads);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Submit's NotifyJobThreadForBegin call (SE 68008 +0xDF, AE 69376 +0x1F3): the engine jobs never make it. */
		struct Notify
		{
			static void thunk(void* a_list)
			{
				g_notifies.fetch_add(1, std::memory_order_relaxed);
				func(a_list);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		if (!Switches::On("CS_TEST_CHAIN_HOOK") || REL::Module::IsVR())
			return;
		if (!Util::Runtime::In(Util::Runtime::kSeAe)) {
			logger::info("[ChainHookTest] runtime {} is not {}: no chain test hooks", REL::Module::get().version().string(), Util::Runtime::Names(Util::Runtime::kSeAe));
			return;
		}
		stl::write_thunk_call<FadeUpdate>(REL::RelocationID(18972, 19384).address() + 0xE4);
		stl::write_vfunc<0x2, RegisterPass>(RE::VTABLE_BSBatchRenderer[0]);
		stl::detour_thunk<FadeOnVisible>(REL::RelocationID(98848, 105485));
		stl::write_thunk_call<RenderScene>(REL::RelocationID(35556, 36555).address() + REL::Relocate(0x2DC, 0x4C8));
		stl::write_thunk_call<JobThreadInit>(REL::RelocationID(35548, 36547).address() + REL::Relocate(0x642, 0x9B2));
		stl::write_thunk_call<Notify>(REL::RelocationID(68008, 69376).address() + REL::Relocate(0xDF, 0x1F3));
		logger::info(
			"[ChainHookTest] test hooks before CS's own: the fade update call, BSBatchRenderer::RegisterPass's slot, BSFadeNode::OnVisible's entry, "
			"Main::DrawFrame's RenderScene call, the JobThread init call and Submit's dispatch call");
		::Testing::RegisterExitReport([] {
			logger::info(
				"[ChainHookTest] test hook calls: fade update {}, RegisterPass {}, BSFadeNode::OnVisible {}, RenderScene {}, JobThread init {}, Submit's dispatch {}",
				g_fadeUpdates.load(), g_registerPasses.load(), g_fadeOnVisibles.load(), g_renderScenes.load(), g_jobThreadInits.load(), g_notifies.load());
		});
	}
#else
	void Install() {}
#endif
}
