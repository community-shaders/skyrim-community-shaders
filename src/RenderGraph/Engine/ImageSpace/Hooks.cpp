// The engine functions ImageSpace detours in graph mode, and the check for other plugins' hooks on ImageSpace effects.

#include "RenderGraph/Engine/ImageSpace/Hooks.h"
#include "EngineZones.h"
#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Engine/Scaleform/Scaleform.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/**
		* @brief Whether CS can take a draw of a_effect now. Off the render owner, before CS's setup or after the graph's end it can't: that is
		* an error, and nothing is drawn.
		*/
		bool CanTake(const RE::BSImagespaceShader* a_effect)
		{
			if (Usable())
				return true;
			const char* when = !IS().on                       ? "before the ImageSpace steps are set up" :
			                   !FrameAnchors::IsRenderOwner() ? "off the render thread" :
			                   IS().flushing                  ? "while the steps run" :
			                                                    "with the render graph off";
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
				fmt::format("the engine draws {} {}; nothing is drawn", a_effect ? typeid(*a_effect).name() : "no effect", when));
			return false;
		}

		/** @brief BSImagespaceShader::Render (100950 / 107732). */
		struct ShaderRender
		{
			static void thunk(void* a_effect, void* a_quad, void* a_param)
			{
				// The ImageSpaceEffect base sits at +0x90 of a BSImagespaceShader in SE and AE.
				const auto* effect = static_cast<const RE::ImageSpaceEffect*>(a_effect);
				const auto* shader = static_cast<const RE::BSImagespaceShader*>(effect);
				if (!CanTake(shader))
					return;
				const bool covered = EffectOf(shader) >= 0;
				InScope(shader, [&] {
					WithEffect(shader, false, covered ? Ineligible(a_quad, kEffects[static_cast<std::size_t>(EffectOf(shader))].geometry) : std::string_view{},
						[&] { RenderStep(shader, a_param, a_quad); });
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The explicit-target Render (100951 / 107733). Its this is the BSImagespaceShader itself. */
		struct ExplicitRender
		{
			static void thunk(RE::BSImagespaceShader* a_shader, void* a_geometry)
			{
				if (!CanTake(a_shader))
					return;
				const bool covered = EffectOf(a_shader) >= 0;
				InScope(a_shader, [&] {
					WithEffect(a_shader, false, covered ? IneligibleExplicit(a_geometry, kEffects[static_cast<std::size_t>(EffectOf(a_shader))].geometry) : std::string_view{},
						[&] { RenderStep(a_shader, nullptr, a_geometry, true); });
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSImagespaceShader::DispatchComputeShader (100952 / 107734). */
		struct DispatchComputeShader
		{
			static void thunk(RE::BSImagespaceShader* a_shader, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
			{
				if (!CanTake(a_shader))
					return;
				InScope(a_shader, [&] { WithEffect(a_shader, true, IneligibleDispatch(), [&] { DispatchStep(a_shader, { a_x, a_y, a_z }); }); });
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief The compute SAO (100526 / 107252). Main::Draw calls it after the world render, before RenderWorldPostProcess, when
		* its helper's flag is set (bSAO_CS_Enable:Display or ToggleSAOCS). Its this is the helper at ImageSpaceManager+0x1d0.
		*/
		struct RenderSaoCs
		{
			static void thunk(void* a_helper, void* a_camera)
			{
				EnterScope(ScopeKind::SaoCs);
				{
					const SaoCsGuard guard(a_helper);
					func(a_helper, a_camera);
					LeaveScope();
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief ImageSpaceManager::RenderEffect (99025 / 105676). */
		struct RenderEffect
		{
			static void thunk(void* a_manager, std::uint32_t a_effect, std::uint64_t a_source, std::uint64_t a_destination, std::uint64_t a_param)
			{
				Scaleform::NoteOtherUiWork("an ImageSpace effect");
				const MenuEffectCall call(a_effect, static_cast<std::int32_t>(a_source), static_cast<std::int32_t>(a_destination));
				func(a_manager, a_effect, a_source, a_destination, a_param);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief RenderEffect's texture form (99029 / 105680): a loaded texture into a target. BookMenu::PreDisplay copies the page
		* texture into each kBOOK_TEXT target with it; the call is a book page step (MenuSteps.cpp).
		*/
		struct RenderTextureEffect
		{
			static void thunk(void* a_manager, std::uint32_t a_effect, void* a_texture, std::uint64_t a_destination, std::uint64_t a_param)
			{
				Scaleform::NoteOtherUiWork("an ImageSpace texture effect");
				const MenuEffectCall call(a_effect, kLoadedSource, static_cast<std::int32_t>(a_destination));
				func(a_manager, a_effect, a_texture, a_destination, a_param);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief DrawTriShape (75477 / 77263). An engine draw runs the batch first. */
		struct DrawTriShape
		{
			static void thunk(void* a_renderer, void* a_shape, std::uint32_t a_start, std::uint32_t a_triangles)
			{
				if (const auto& state = IS(); state.on && !state.flushing && FrameAnchors::IsRenderOwner())
					Flush();
				func(a_renderer, a_shape, a_start, a_triangles);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief DispatchCSShader (75532 / 77329). An engine dispatch runs the batch first. */
		struct DispatchCSShader
		{
			static void thunk(void* a_renderer, void* a_shader, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
			{
				if (const auto& state = IS(); state.on && !state.flushing && FrameAnchors::IsRenderOwner())
					Flush();
				func(a_renderer, a_shader, a_x, a_y, a_z);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A function the engine still calls in graph mode whose call must reach CS's hook, and its first bytes with CS's hook in place. */
		struct HookedEntry
		{
			REL::RelocationID id;
			const char* what;
			std::uintptr_t (*original)();  // what CS's hook calls on to, null when it doesn't
			std::array<std::uint8_t, 16> code{};

			std::uintptr_t Address() const { return id.address(); }
		};

		std::array<HookedEntry, 6>& HookedEntries()
		{
			static std::array<HookedEntry, 6> entries{ {
				{ REL::RelocationID(100950, 107732), "an ImageSpace effect's draw (BSImagespaceShader::Render)", nullptr },
				{ REL::RelocationID(100951, 107733), "an ImageSpace effect's draw into targets its caller set", nullptr },
				{ REL::RelocationID(100952, 107734), "an ImageSpace effect's compute dispatch", nullptr },
				{ REL::RelocationID(100526, 107252), "the compute ambient occlusion", [] { return RenderSaoCs::func.address(); } },
				{ REL::RelocationID(99025, 105676), "ImageSpaceManager::RenderEffect", [] { return RenderEffect::func.address(); } },
				{ REL::RelocationID(99029, 105680), "ImageSpaceManager::RenderEffect's texture form (a book's pages)", [] { return RenderTextureEffect::func.address(); } },
			} };
			return entries;
		}

		/** @brief Whether the code at a_address leads out of the game and of Community Shaders. */
		bool IsOtherPlugins(std::uintptr_t a_address)
		{
			const auto target = CodeCheck::FollowJumps(a_address);
			return !CodeCheck::InModule(target, GetModuleHandleW(nullptr)) && !CodeCheck::InModule(target, CodeCheck::OwnModule());
		}

		void SaveHookedEntries()
		{
			for (auto& entry : HookedEntries())
				std::memcpy(entry.code.data(), reinterpret_cast<const void*>(entry.Address()), entry.code.size());
		}

		void LogReplaced(std::string_view a_what, std::uintptr_t a_hook)
		{
			logger::warn("[ORG] image effects: {} has a hook on {}; Community Shaders draws its own version, so that hook does not run", CodeCheck::ModuleName(a_hook),
				a_what);
		}

		/** @brief The engine functions CS's post chain and world passes stand in for, and the calls inside them that plugins hook. */
		void CheckReplacedFunctions()
		{
			struct Replaced
			{
				REL::RelocationID id;
				const char* what;
			};
			const std::array<Replaced, 7> functions{ {
				{ REL::RelocationID(100430, 107148), "the world's post-processing (RenderWorldPostProcess)" },
				{ REL::RelocationID(99024, 105675), "the volumetric lighting composite (RenderPreTonemapComposites)" },
				{ REL::RelocationID(99023, 105674), "the end-of-frame effects (RenderEndOfFrameEffects)" },
				{ REL::RelocationID(100465, 107183), "the HDR effect: eye adaptation, bloom and tonemap" },
				{ REL::RelocationID(100428, 107146), "the screen-space reflections" },
				{ REL::RelocationID(100520, 107245), "the ambient occlusion (RenderSSAO)" },
				{ REL::RelocationID(100550, 107285), "the water blend" },
			} };
			for (const auto& function : functions)
				if (const auto address = function.id.address(); IsOtherPlugins(address))
					LogReplaced(function.what, address);
			const auto call = [](std::uintptr_t a_site, const char* a_what) {
				if (*reinterpret_cast<const std::uint8_t*>(a_site) != 0xE8)
					return;
				if (const auto target = EngineZones::CallTarget(a_site); IsOtherPlugins(target))
					LogReplaced(a_what, target);
			};
			call(REL::RelocationID(100430, 107148).address() + REL::Relocate(0x1F0, 0x1E7), "the world's call of the end-of-frame effects");
			call(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x1EA, 0x178), "the tonemap's call in the end-of-frame effects");
			if (REL::Module::IsSE())
				call(REL::RelocationID(99023, 105674).address() + 0x230, "the copy that stands in for the tonemap with HDR off");
		}

		/** @brief The effects' Render and UpdateParams (vtable slots 1 and 7). */
		void CheckEffectTables()
		{
			auto* manager = CS_ENGINE_READ(ImageSpace, RecordTime, RE::ImageSpaceManager::GetSingleton());
			if (!manager)
				return;
			std::vector<const std::uintptr_t*> seen;
			const auto check = [&](const RE::ImageSpaceEffect* a_effect, std::string_view a_what) {
				if (!a_effect)
					return;
				const auto* table = *reinterpret_cast<const std::uintptr_t* const*>(a_effect);
				if (std::ranges::find(seen, table) != seen.end())
					return;
				seen.push_back(table);
				for (const auto& [slot, part] : { std::pair{ 1u, "draw" }, std::pair{ 7u, "parameters" } })
					if (IsOtherPlugins(table[slot]))
						LogReplaced(fmt::format("{} ({})", a_what, part), table[slot]);
			};
			constexpr std::array<std::pair<std::uint16_t, const char*>, 10> kContainers{ { { 0, "the world map's blur" }, { 1, "refraction" }, { 2, "FXAA" },
				{ 3, "the depth of field" }, { 5, "the radial blur" }, { 6, "the full-screen blur" }, { 7, "the hit effect" }, { 9, "the blurs of the hit effect" },
				{ 0x17, "the bloom" }, { 0x1e, "the HDR effect" } } };
			for (const auto& [index, what] : kContainers)
				if (index < manager->effects.free_idx())
					check(manager->effects[index], what);
			for (std::size_t i = 0; i < kEffects.size(); ++i)
				check(ShaderOf(i), kEffects[i].effectName);
		}

		/**
		* @brief Puts CS's hook back where an engine call still has to reach it: the entries other code was laid over, and the Render of the copy
		* effect, which the engine's menu copies draw with.
		*/
		void RestoreHooks()
		{
			for (const auto& entry : HookedEntries()) {
				const auto address = entry.Address();
				if (IsOtherPlugins(address)) {
					logger::warn("[ORG] image effects: {} has a hook on {}, over Community Shaders' own; Community Shaders' is put back, so that hook no longer runs",
						CodeCheck::ModuleName(address), entry.what);
					REL::safe_write(address, entry.code.data(), entry.code.size());
				}
				// The detour's copy of the function's first instructions lies in no module. It starts with a jump only when another hook was there.
				if (const auto original = entry.original ? entry.original() : 0; original && CodeCheck::FollowJumps(original) != original && IsOtherPlugins(original))
					logger::warn("[ORG] image effects: {} had hooked {} before Community Shaders, whose hook calls on through it; what that hook leaves out is missing",
						CodeCheck::ModuleName(original), entry.what);
			}
			const auto copy = EffectNamed("ISCopy");
			const RE::ImageSpaceEffect* effect = copy >= 0 ? ShaderOf(static_cast<std::size_t>(copy)) : nullptr;
			if (!effect)
				return;
			const auto slot = *reinterpret_cast<const std::uintptr_t*>(effect) + sizeof(std::uintptr_t);
			if (IsOtherPlugins(*reinterpret_cast<const std::uintptr_t*>(slot))) {
				const auto render = REL::RelocationID(100950, 107732).address();
				REL::safe_write(slot, &render, sizeof(render));
			}
		}
	}

	void CheckOtherPluginsHooksOnce()
	{
		static const bool s_checked = [] {
			CheckReplacedFunctions();
			CheckEffectTables();
			RestoreHooks();
			logger::info("[ORG] image effects: checked for other plugins' hooks");
			return true;
		}();
		(void)s_checked;
	}

	void Install()
	{
		if (!Engine::GraphMode())
			return;
		NativePost::ResolveGlobals();
		NativePost::ResolveWorldGlobals();
		Snapshot::RegisterCapture(&NativePost::CaptureBlock);
		Snapshot::RegisterFirstFramesCapture(&NativePost::CaptureFirstFrames);
		NativePost::InstallScreenshots();
		stl::detour_thunk<ShaderRender>(REL::RelocationID(100950, 107732));
		stl::detour_thunk<ExplicitRender>(REL::RelocationID(100951, 107733));
		stl::detour_thunk<DispatchComputeShader>(REL::RelocationID(100952, 107734));
		stl::detour_thunk<RenderSaoCs>(REL::RelocationID(100526, 107252));
		stl::detour_thunk<DrawTriShape>(REL::RelocationID(75477, 77263));
		stl::detour_thunk<DispatchCSShader>(REL::RelocationID(75532, 77329));
		stl::detour_thunk<RenderEffect>(REL::RelocationID(99025, 105676));
		stl::detour_thunk<RenderTextureEffect>(REL::RelocationID(99029, 105680));
		auto& state = IS();
		state.installed = ShaderRender::func.address() && ExplicitRender::func.address() && DispatchComputeShader::func.address() && RenderSaoCs::func.address() &&
		                  DrawTriShape::func.address() && DispatchCSShader::func.address() && RenderEffect::func.address() &&
		                  RenderTextureEffect::func.address();
		if (!state.installed)
			RenderGraph::Fatal("ImageSpace", "a hook could not be installed");
		SaveHookedEntries();
		logger::info(
			"[ORG] ImageSpace: hooks installed (BSImagespaceShader::Render and its explicit-target form, DispatchComputeShader, the compute SAO, DrawTriShape, "
			"DispatchCSShader, RenderEffect and its texture form)");
	}

	void RenderWorldImageSpace()
	{
		if (!NativePost::ManagerBase())
			RenderGraph::Fatal("ImageSpace", "Main::RenderWorld's ImageSpace calls: no ImageSpace manager");
		const auto* world = SnapshotWorld();
		if (!world)
			RenderGraph::Fatal("ImageSpace", "Main::RenderWorld's ImageSpace calls: the snapshot has no ImageSpace block");
		if (Usable() && EngineSaoLevels() != RaisedShape().saoLevels)
			RaiseShape("ImageSpace: RenderSSAO's level count changed");
		if (!NativePost::HasWorld("RenderSSAO"))
			return;
		NativePost::RunSsao(false);
		if (!WorldCompositeDraws(*world))
			return;
		// The copy of kMAIN into kSNOW_SWAP at the render target manager's size (Main::RenderWorld, SE 100424 / AE 107142). The engine's
		// other choice there, the snow pass, needs bEnableImprovedSnow, which CS keeps off.
		NativePost::StageScope(ScopeKind::Effect, { NativePost::SnowCopyStep() });
		// The composite reads whether the reflections ran (415072), which Main::RenderWorld copies from their helper.
		*NativePost::WG().saoReflections = world->ssrOn;
		NativePost::RunSsao(true);
	}
}
