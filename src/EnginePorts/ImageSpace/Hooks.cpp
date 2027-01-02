// The ImageSpace detours, and what other plugins changed of the ImageSpace effects.

#include "EnginePorts/ImageSpace/Hooks.h"
#include "Compat/Compat.h"
#include "Compat/LocalMapEnhanced.h"
#include "Compat/LocalMapUpgrade.h"
#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/ForeignHooks/ForeignHooks.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/MainTick.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/**
		* @brief The render targets that Render leaves in the shadow state: the effect's first texture (ImageSpaceEffect +0x48 -> ImageSpaceTexture
		* +0x8), and nothing else bound. The Scaleform displays and the end-of-frame copies read them later.
		*/
		void KeepRenderTargets(const RE::ImageSpaceEffect& a_effect)
		{
			const auto* const* textures = *reinterpret_cast<RE::ImageSpaceTexture* const* const*>(reinterpret_cast<const std::byte*>(&a_effect) + 0x48);
			if (textures && textures[0])
				NativePost::KeepTargets(static_cast<std::int32_t>(textures[0]->renderTarget));
		}

		/** @brief False, with an error, off the render owner, before CS's setup or after the graph's end. */
		bool CanTake(std::string_view a_effect)
		{
			if (Usable())
				return true;
			const char* when = !IS().on                       ? "before the ImageSpace steps are set up" :
			                   !FrameAnchors::IsRenderOwner() ? "off the render thread" :
			                   IS().flushing                  ? "while the steps run" :
			                                                    "with the render graph off";
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
				fmt::format("the engine draws {} {}; nothing is drawn", a_effect, when));
			return false;
		}

		bool CanTake(const RE::BSImagespaceShader* a_shader)
		{
			return CanTake(a_shader && a_shader->name ? a_shader->name : "an unnamed ImageSpace shader");
		}

		/**
		* @brief BSImagespaceShader::Render (100950 / 107732). The engine's own call comes from RenderEffect, which CS replaces, and from functions
		* CS replaces too.
		*/
		struct ShaderRender
		{
			static void thunk(void* a_effect, void*, void*)
			{
				// The ImageSpaceEffect base sits at +0x90 of a BSImagespaceShader in SE and AE.
				const auto* effect = static_cast<const RE::ImageSpaceEffect*>(a_effect);
				const auto* shader = static_cast<const RE::BSImagespaceShader*>(effect);
				if (!CanTake(shader))
					return;
				KeepRenderTargets(*effect);
				for (std::size_t i = 0; i < kEffects.size(); ++i)
					if (kEffects[i].rastersNothing && ShaderOf(i) == shader)
						return;
				NoPassDraw(shader, false, "a draw outside every CS step");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief The explicit-target Render (100951 / 107733), whose this is the BSImagespaceShader itself. Only a plugin's call reaches it, since CS
		* replaces every engine function that calls it.
		*/
		struct ExplicitRender
		{
			static void thunk(RE::BSImagespaceShader* a_shader, void*)
			{
				if (CanTake(a_shader))
					NoPassDraw(a_shader, false, "a draw into targets its caller set");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief DispatchComputeShader (100952 / 107734). Reached only by a plugin's call, as ExplicitRender. */
		struct DispatchComputeShader
		{
			static void thunk(RE::BSImagespaceShader* a_shader, std::uint32_t, std::uint32_t, std::uint32_t)
			{
				if (CanTake(a_shader))
					NoPassDraw(a_shader, true, "a dispatch outside every CS step");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::atomic<bool (*)(const void*)> g_foreignLocalMap{ nullptr };

		/**
		* @brief A RenderEffect call. The engine's body only puts the call's textures in the effect and calls its Render. Only a plugin's call comes
		* here with another effect than ISCopy. a_view is the texture form's.
		*/
		void TakeEffectCall(std::uint32_t a_index, std::int32_t a_source, std::int32_t a_destination, ID3D11ShaderResourceView* a_view = nullptr)
		{
			const auto info = std::ranges::find_if(kEffects, [&](const EffectInfo& a_info) { return !a_info.own && RE::ImageSpaceManager::GetCurrentIndex(a_info.id) == a_index; });
			const bool known = info != kEffects.end();
			const auto name = known ? std::string(info->effectName) : fmt::format("ImageSpace effect {}", a_index);
			if (!CanTake(name))
				return;
			NativePost::KeepTargets(a_destination);
			if (known && info->rastersNothing)
				return;
			if (known && info->id == Effects::ISCopy) {
				EnterScope();
				if (!StageMenuCopy(a_source, a_destination, a_view))
					Scaleform::NoteEffectHeldBack();
				LeaveScope();
				return;
			}
			if (known && info->id == Effects::ISLocalMap && a_source == RE::RENDER_TARGET::kLOCAL_MAP_SWAP && a_destination == RE::RENDER_TARGET::kLOCAL_MAP) {
				const auto map = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes()).colours[RE::RENDER_TARGET::kLOCAL_MAP];
				LocalMapEffect({ .texel = { 1.0f / static_cast<float>((std::max)(map.width, 1u)), 1.0f / static_cast<float>((std::max)(map.height, 1u)) }, .look = MapMenuLook() });
				return;
			}
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
				fmt::format("RenderEffect of {} from rt{} into rt{} has no CS pass; it draws nothing", name, a_source, a_destination));
		}

		/** @brief ImageSpaceManager::RenderEffect (99025 / 105676). */
		struct RenderEffect
		{
			static void thunk(void*, std::uint32_t a_effect, std::uint64_t a_source, std::uint64_t a_destination, void*)
			{
				if (const auto take = g_foreignLocalMap.load(std::memory_order_acquire);
					take && a_effect == RE::ImageSpaceManager::GetCurrentIndex(Effects::ISLocalMap) && take(_ReturnAddress()))
					return;
				Scaleform::NoteOtherUiWork("an ImageSpace effect");
				TakeEffectCall(a_effect, static_cast<std::int32_t>(a_source), static_cast<std::int32_t>(a_destination));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief RenderEffect's texture form (99029 / 105680). BookMenu::PreDisplay copies the page texture into each kBOOK_TEXT target with it. */
		struct RenderTextureEffect
		{
			static void thunk(void*, std::uint32_t a_effect, const RE::NiTexture* a_texture, std::uint64_t a_destination, void*)
			{
				Scaleform::NoteOtherUiWork("an ImageSpace texture effect");
				// The renderer's texture (NiSourceTexture +0x48), whose view is at +0x10.
				const auto* renderer = a_texture ? *reinterpret_cast<const std::byte* const*>(reinterpret_cast<const std::byte*>(a_texture) + 0x48) : nullptr;
				auto* view = renderer ? Tripwire::Unwrap(*reinterpret_cast<ID3D11ShaderResourceView* const*>(renderer + 0x10)) : nullptr;
				TakeEffectCall(a_effect, kLoadedSource, static_cast<std::int32_t>(a_destination), view);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A function whose engine calls must reach CS's hook, and its first bytes with that hook in place. */
		struct HookedEntry
		{
			REL::RelocationID id;
			std::array<std::uint8_t, 16> code{};

			std::uintptr_t Address() const { return id.address(); }
		};

		std::array<HookedEntry, 5>& HookedEntries()
		{
			static std::array<HookedEntry, 5> entries{ {
				{ REL::RelocationID(100950, 107732) },  // BSImagespaceShader::Render
				{ REL::RelocationID(100951, 107733) },  // its explicit-target form
				{ REL::RelocationID(100952, 107734) },  // DispatchComputeShader
				{ REL::RelocationID(99025, 105676) },   // ImageSpaceManager::RenderEffect
				{ REL::RelocationID(99029, 105680) },   // its texture form
			} };
			return entries;
		}

		bool IsOtherPlugins(std::uintptr_t a_address)
		{
			const auto target = CodeCheck::FollowJumps(a_address);
			return !CodeCheck::IsGameCode(target) && !CodeCheck::IsOwnCode(target);
		}

		void SaveHookedEntries()
		{
			for (auto& entry : HookedEntries())
				std::memcpy(entry.code.data(), reinterpret_cast<const void*>(entry.Address()), entry.code.size());
		}

		/**
		* @brief The virtual functions of the effects and their shaders that only the replaced draws call: the effect's Render and UpdateParams, and the
		* shader's setup and restore of technique, material and geometry. CS calls an effect's Setup and IsActive.
		*/
		void ScanEffectTables(ForeignHooks::Scan& a_scan)
		{
			auto* manager = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton());
			if (!manager)
				return;
			std::vector<const std::uintptr_t*> seen;
			const auto check = [&](const void* a_object, std::string_view a_what, std::initializer_list<std::pair<std::uint32_t, const char*>> a_slots) {
				if (!a_object)
					return;
				const auto* table = *static_cast<const std::uintptr_t* const*>(a_object);
				if (std::ranges::find(seen, table) != seen.end())
					return;
				seen.push_back(table);
				for (const auto& [slot, part] : a_slots)
					a_scan.Slot(table + slot, NeverRun::Area::ImageEffects, fmt::format("{}: {}", a_what, part), fmt::format("vtable slot {}", slot));
			};
			const auto checkEffect = [&](const RE::ImageSpaceEffect* a_effect, std::string_view a_what) { check(a_effect, a_what, { { 1u, "Render" }, { 7u, "UpdateParams" } }); };
			constexpr std::array<std::pair<std::uint32_t, const char*>, 10> kContainers{ {
				{ Slot::kWorldMap, "the world map's blur" },
				{ Slot::kRefraction, "refraction" },
				{ Slot::kFxaa, "FXAA" },
				{ Slot::kDepthOfField, "the depth of field" },
				{ Slot::kRadialBlur, "the radial blur" },
				{ Slot::kFullScreenBlur, "the full-screen blur" },
				{ Slot::kGetHit, "the hit effect" },
				{ Slot::kFirstBlur, "the blurs of the hit effect" },
				{ Slot::kFirstBloomBlur, "the bloom" },
				{ Slot::kHdr, "the HDR effect" },
			} };
			for (const auto& [index, what] : kContainers)
				if (index < manager->effects.free_idx())
					checkEffect(manager->effects[static_cast<std::uint16_t>(index)], what);
			// Not ShaderOf: the render thread fills its cache.
			for (const auto& effect : kEffects) {
				const auto* shader = effect.own ? nullptr : ManagerShader(effect.id);
				checkEffect(shader, effect.effectName);
				check(shader, effect.effectName, { { 2u, "SetupTechnique" }, { 3u, "RestoreTechnique" }, { 4u, "SetupMaterial" }, { 5u, "RestoreMaterial" }, { 6u, "SetupGeometry" }, { 7u, "RestoreGeometry" } });
			}
		}

		/** @brief Main thread. The engine's shaders are CS's handles; one a plugin made is not. */
		bool HasPluginShader(const RE::ImageSpaceManager& a_manager, std::size_t a_effect)
		{
			const std::uint32_t index = RE::ImageSpaceManager::GetCurrentIndex(kEffects[a_effect].id);
			if (index >= a_manager.effects.free_idx() || index >= a_manager.effects.capacity())
				return false;
			const auto* effect = static_cast<const RE::BSImagespaceShader*>(a_manager.effects[static_cast<decltype(a_manager.effects)::size_type>(index)]);
			const auto* pixel = effect ? NativeSteps::PixelShaderOf(*effect) : nullptr;
			return pixel && pixel->shader && !Tripwire::IsHandle(pixel->shader);
		}

		/** @brief Main thread. Logs once each effect whose pixel shader a plugin replaced. */
		void CheckReplacedShaders()
		{
			CS_ENGINE_READ_MARK(ImageSpace);
			static std::array<bool, kEffects.size()> s_logged{};
			auto* manager = RE::ImageSpaceManager::GetSingleton();
			if (!manager)
				return;
			// The local map follows the mod that replaced its shader. Local Map Upgrade's look comes in a message, which may be missing.
			const bool followed = !Compat::IsLoaded(Compat::Mod::LocalMapUpgrade) || Compat::LocalMapUpgrade::Heard();
			for (std::size_t i = 0; i < kEffects.size(); ++i) {
				if (kEffects[i].own || s_logged[i] || (kEffects[i].id == Effects::ISLocalMap && followed) || !HasPluginShader(*manager, i))
					continue;
				s_logged[i] = true;
				logger::warn("[ORG] image effects: a plugin replaced the pixel shader of {}; Community Shaders draws the effect with its own shader, so the plugin's has no effect",
					kEffects[i].effectName);
			}
		}

		/** @brief A plugin can replace a shader at any time. Only the log depends on this check. */
		void ReplacedShadersTick()
		{
			constexpr std::uint32_t kTicks = 600;
			static std::uint32_t s_tick = 0;
			if (s_tick++ % kTicks == 0)
				CheckReplacedShaders();
		}

		/**
		* @brief Puts CS's hook back over other hooks on the entries, where an engine call has to reach it. The engine's own bodies draw through
		* D3D11, which has no device here, so a hook that calls them draws nothing.
		*/
		void RestoreHooks()
		{
			for (const auto& entry : HookedEntries()) {
				const auto address = entry.Address();
				if (!IsOtherPlugins(address))
					continue;
				logger::warn("[ORG] image effects: Community Shaders' hook goes back over the one {} has at id {}, which no longer runs", CodeCheck::ModuleName(address), entry.id.id());
				REL::safe_write(address, entry.code.data(), entry.code.size());
			}
		}
	}

	void RestoreHooksOnce()
	{
		static const bool s_restored = [] {
			ForeignHooks::CheckLoadedWorld();  // before the hooks it looks for go
			RestoreHooks();
			return true;
		}();
		(void)s_restored;
	}

	void Install()
	{
		// Their addresses are resolved at startup.
		(void)NativePost::G();
		(void)NativePost::WG();
		Snapshot::RegisterCapture(&NativePost::CaptureBlock);
		Snapshot::RegisterFirstFramesCapture(&NativePost::CaptureFirstFrames);
		NativePost::InstallScreenshots();
		stl::detour_thunk<ShaderRender>(REL::RelocationID(100950, 107732));
		stl::detour_thunk<ExplicitRender>(REL::RelocationID(100951, 107733));
		stl::detour_thunk<DispatchComputeShader>(REL::RelocationID(100952, 107734));
		stl::detour_thunk<RenderEffect>(REL::RelocationID(99025, 105676));
		stl::detour_thunk<RenderTextureEffect>(REL::RelocationID(99029, 105680));
		if (!ShaderRender::func.address() || !ExplicitRender::func.address() || !DispatchComputeShader::func.address() || !RenderEffect::func.address() || !RenderTextureEffect::func.address())
			RenderGraph::Fatal("ImageSpace", "a hook could not be installed");
		SaveHookedEntries();
		ForeignHooks::AddSource(&ScanEffectTables);
		MainTick::Add("the ImageSpace shader check", &ReplacedShadersTick);
		logger::info(
			"[ORG] ImageSpace: hooks installed (BSImagespaceShader::Render and its explicit-target form, DispatchComputeShader, "
			"RenderEffect and its texture form)");
	}

	Compat::LocalMapLook ReadLocalMapLook()
	{
		if (Compat::IsLoaded(Compat::Mod::LocalMapUpgrade))
			return Compat::LocalMapUpgrade::Read();
		CS_ENGINE_READ_MARK(ImageSpace);
		static constexpr auto kLocalMap = static_cast<std::size_t>(std::ranges::find(kEffects, Effects::ISLocalMap, &EffectInfo::id) - kEffects.begin());
		static_assert(kLocalMap < kEffects.size());
		const auto* manager = RE::ImageSpaceManager::GetSingleton();
		const bool replaced = manager && HasPluginShader(*manager, kLocalMap);
		const bool enhanced = replaced && Compat::IsLoaded(Compat::Mod::LocalMapEnhanced);
		static bool s_replaced = false;
		if (std::exchange(s_replaced, replaced) != replaced)
			logger::info("[Compat] local map: {}", !replaced ? "no plugin's shader; the game's own map is drawn" :
												   enhanced  ? "Local Map Enhanced's colours are on; Community Shaders draws its look" :
															   "a plugin replaced its shader; Community Shaders draws the map in the scene's colours");
		if (!replaced)
			return {};
		return enhanced ? Compat::LocalMapEnhanced::Read() : Compat::LocalMapLook{ .colour = true };
	}

	void SetForeignLocalMap(bool (*a_take)(const void* a_caller))
	{
		g_foreignLocalMap.store(a_take, std::memory_order_release);
	}

	void RenderWorldImageSpace()
	{
		if (!NativePost::ManagerBase())
			RenderGraph::Fatal("ImageSpace", "Main::RenderWorld's ImageSpace calls: no ImageSpace manager");
		const auto* world = SnapshotWorld();
		if (!world)
			RenderGraph::Fatal("ImageSpace", "Main::RenderWorld's ImageSpace calls: the snapshot has no ImageSpace block");
		if (!NativePost::HasWorld("RenderSSAO"))
			return;
		NativePost::RunSsao(false);
		if (!WorldCompositeDraws(*world))
			return;
		// The engine's other choice here, the snow pass, needs bEnableImprovedSnow, which CS keeps off.
		NativePost::StageScope({ NativePost::SnowCopyStep() });
		NativePost::RunSsao(true);
	}
}
