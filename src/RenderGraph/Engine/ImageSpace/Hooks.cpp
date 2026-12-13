// The engine functions ImageSpace detours in graph mode, and the check for other mods' hooks on them.

#include "RenderGraph/Engine/ImageSpace/Hooks.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/Scaleform/Scaleform.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/** @brief BSImagespaceShader::Render (100950 / 107732). */
		struct ShaderRender
		{
			static void thunk(void* a_effect, void* a_quad, void* a_param)
			{
				if (!a_effect || !Usable()) {
					func(a_effect, a_quad, a_param);
					return;
				}
				// The ImageSpaceEffect base sits at +0x90 of a BSImagespaceShader in SE and AE.
				const auto* effect = static_cast<const RE::ImageSpaceEffect*>(a_effect);
				const auto* shader = static_cast<const RE::BSImagespaceShader*>(effect);
				const bool covered = EffectOf(shader) >= 0;
				EngineCall(shader, [&] {
					const bool scoped = InScope(shader, [&] {
						WithEffect(shader, false, covered ? Ineligible(a_quad, kEffects[static_cast<std::size_t>(EffectOf(shader))].geometry) : std::string_view{},
							[&] { RenderOrNative(shader, a_param, a_quad, [&] { func(a_effect, a_quad, a_param); }); });
					});
					if (!scoped)
						func(a_effect, a_quad, a_param);
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The explicit-target Render (100951 / 107733). Its this is the BSImagespaceShader itself. */
		struct ExplicitRender
		{
			static void thunk(RE::BSImagespaceShader* a_shader, void* a_geometry)
			{
				if (!a_shader || !Usable()) {
					func(a_shader, a_geometry);
					return;
				}
				const bool covered = EffectOf(a_shader) >= 0;
				EngineCall(a_shader, [&] {
					const bool scoped = InScope(a_shader, [&] {
						WithEffect(a_shader, false, covered ? IneligibleExplicit(a_geometry, kEffects[static_cast<std::size_t>(EffectOf(a_shader))].geometry) : std::string_view{},
							[&] { RenderOrNative(a_shader, nullptr, a_geometry, [&] { func(a_shader, a_geometry); }, true); });
					});
					if (!scoped)
						func(a_shader, a_geometry);
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSImagespaceShader::DispatchComputeShader (100952 / 107734). Taken at DispatchCSShader. */
		struct DispatchComputeShader
		{
			static void thunk(RE::BSImagespaceShader* a_shader, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
			{
				if (!a_shader || !Usable()) {
					func(a_shader, a_x, a_y, a_z);
					return;
				}
				EngineCall(a_shader, [&] {
					const bool scoped = InScope(a_shader, [&] {
						WithEffect(a_shader, true, IneligibleDispatch(), [&] { DispatchOrNative(a_shader, { a_x, a_y, a_z }, [&] { func(a_shader, a_x, a_y, a_z); }); });
					});
					if (!scoped)
						func(a_shader, a_x, a_y, a_z);
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief ImageSpaceEffectHDR::Render (100465 / 107183). */
		struct HDRRender
		{
			static void thunk(void* a_effect, void* a_quad, void* a_param)
			{
				// The HDR effect runs the luminance chain the shape counts. Its change is an event.
				HdrFamily(a_effect, [&] {
					if (Usable() && Frame::PostChain::LuminanceLevels() != RaisedShape().luminanceLevels)
						RaiseShape("ImageSpace: the HDR effect's luminance chain changed");
					EnterScope(ScopeKind::HDR);
					{
						const ChainHdrGuard chain;
						const MenuHdrGuard menu;
						func(a_effect, a_quad, a_param);
						LeaveScope();
					}
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Render of the full-screen blur and get-hit effects, vtable slot 1. Their draws are the slot's inner steps. */
		template <std::int32_t Slot>
		struct SlotEffectRender
		{
			static void thunk(void* a_effect, void* a_quad, void* a_param)
			{
				const ChainSlotGuard chain(Slot);
				func(a_effect, a_quad, a_param);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief ImageSpaceManager::RenderPreTonemapComposites (99024 / 105675). */
		struct PreTonemapComposites
		{
			static void thunk(void* a_manager, std::uintptr_t a_source, std::uintptr_t a_destination)
			{
				CompositesFamily([&] {
					EnterScope(ScopeKind::Composites);
					{
						const ChainCompositesGuard chain;
						func(a_manager, a_source, a_destination);
						LeaveScope();
					}
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief RenderSSAO (100520 / 107245): native (NativeWorld.cpp), or the engine's. Its this is the SAO helper at ImageSpaceManager+0x1c8. */
		struct RenderSSAO
		{
			/** @brief One call; a_composite is the second, the composite into kMAIN. */
			static std::uint64_t Run(void* a_helper, std::int32_t a_source, std::uint64_t a_destination, bool a_composite)
			{
				if (Usable() && EngineSaoLevels() != RaisedShape().saoLevels)
					RaiseShape("ImageSpace: RenderSSAO's level count changed");
				IS().snowWindow = false;
				std::uint64_t result = 0;
				if (NativePost::WorldNative(NativePost::Family::kSsao))
					result = NativePost::RunSsao(a_helper, a_composite, a_destination);
				else {
					if (IS().on)
						++NativePost::R().engine[5];
					EnterScope(ScopeKind::SSAO);
					const WorldScopeGuard guard(a_composite ? WorldScope::SsaoComposite : WorldScope::Ssao);
					result = func(a_helper, a_source, a_destination);
					LeaveScope();
				}
				IS().snowWindow = !a_composite;
				return result;
			}

			static std::uint64_t thunk(void* a_helper, std::int32_t a_source, std::uint64_t a_destination)
			{
				return Run(a_helper, a_source, a_destination, SsaoComposite());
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

		/** @brief The screen-space reflections pass (100428 / 107146): native (NativeWorld.cpp), or the engine's. */
		struct RenderReflections
		{
			static void thunk()
			{
				if (NativePost::WorldNative(NativePost::Family::kReflections)) {
					NativePost::RunReflections();
					return;
				}
				if (IS().on)
					++NativePost::R().engine[4];
				EnterScope(ScopeKind::Reflections);
				const WorldScopeGuard guard(WorldScope::Reflections);
				func();
				LeaveScope();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief The water blend (100550 / 107285), from the accumulator's RenderPostResolve: native (NativeWorld.cpp), or the engine's,
		* whose ISWaterBlend draw is a world step (InScope). Its this is the blend object at ImageSpaceManager+0x200.
		*/
		struct WaterBlend
		{
			static std::int32_t thunk(void* a_blend, std::int32_t a_source, std::int32_t a_destination)
			{
				if (NativePost::WorldNative(NativePost::Family::kWaterBlend))
					return NativePost::RunWaterBlend(a_blend, a_source, a_destination);
				if (IS().on)
					++NativePost::R().engine[6];
				return func(a_blend, a_source, a_destination);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The water displacement update (31385 / 32176). Its this is the water system. */
		struct WaterDisplacement
		{
			static void thunk(void* a_system)
			{
				// The water update reads the displacement pair, the flow map and the timer the shape holds. Their change is an event.
				if (Usable()) {
					const auto raised = RaisedShape();
					auto water = raised;
					WaterShapeNow(water);
					if (!(water == raised))
						RaiseShape("ImageSpace: the water update's textures or timer changed");
				}
				EnterScope(ScopeKind::Water);
				{
					const WaterUpdateGuard water;
					func(a_system);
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

		/** @brief DrawTriShape (75477 / 77263). Any draw other than the current effect's runs the batch first. */
		struct DrawTriShape
		{
			static void thunk(void* a_renderer, void* a_shape, std::uint32_t a_start, std::uint32_t a_triangles)
			{
				auto& state = IS();
				if (state.on && !state.flushing && FrameAnchors::IsRenderOwner()) {
					// Only the manager's quad is an effect's draw. Other shapes in the scope go to the engine and must not reach TakeDraw.
					// DrawTriShape gets the renderer data, not the geometry, so compare against the quads' renderer data.
					const auto* manager = CS_ENGINE_READ(ImageSpace, CapturePoint, RE::ImageSpaceManager::GetSingleton());
					const auto* base = reinterpret_cast<const std::byte*>(manager);
					const auto rendererDataOf = [&](std::size_t a_offset) -> const void* {
						auto* geometry = manager ? *reinterpret_cast<RE::BSGeometry* const*>(base + a_offset) : nullptr;
						return geometry ? geometry->GetGeometryRuntimeData().rendererData : nullptr;
					};
					const bool quad = a_shape && (a_shape == rendererDataOf(0x48) || a_shape == rendererDataOf(0x50));
					const bool geometry = a_shape && state.current && kEffects[state.current->effect].geometry;
					state.drawShape = a_shape;
					state.drawStart = a_start;
					state.drawTriangles = a_triangles;
					// The underwater mask draws several shapes in one call. One whose pass is already batched starts a new run.
					if ((quad || geometry) && state.scopeDepth > 0 && state.current && state.current->eligible && !state.current->compute &&
						(!state.current->drew || geometry)) {
						// TakeDraw applies state before DrawTriShape would, so set this shape's vertex description first.
						// Otherwise the input layout uses the previous draw's. VertexDesc is at +0x10 of BSGraphics::TriShape.
						const auto shapeDesc = *reinterpret_cast<const std::uint64_t*>(static_cast<const std::byte*>(a_shape) + 0x10);
						auto& shadow = CS_ENGINE_READ(ShadowState, CapturePoint, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
						if (shadow.vertexDesc != shapeDesc) {
							shadow.vertexDesc = shapeDesc;
							shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
						}
						if (TakeDraw())
							return;
					} else if ((quad || geometry) && state.current && !state.current->compute) {
						NoPassDraw(state.current->shader, false, state.current->covered ? state.lastRefusal.empty() ? "not taken" : state.lastRefusal.c_str() : "an effect CS does not cover");
						return;
					} else
						Flush();
				}
				// What CS did not take is the engine's own draw.
				func(a_renderer, a_shape, a_start, a_triangles);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief A family whose container or effect vtable slot holds another mod's hook stays on the
		* engine path, with one log line naming it. Checked once, at the first frame with the ImageSpace manager. Render owner.
		*/
		void CheckForeignHooks()
		{
			using namespace NativePost;
			using CodeCheck::FollowJumps;
			using CodeCheck::InModule;
			using CodeCheck::OwnModule;
			auto& config = Settings();
			auto* manager = CS_ENGINE_READ(ImageSpace, CapturePoint, RE::ImageSpaceManager::GetSingleton());
			const auto effect = [&](std::uint32_t a_index) -> const void* {
				return manager && a_index < manager->effects.free_idx() ? manager->effects[static_cast<std::uint16_t>(a_index)] : nullptr;
			};
			const auto check = [&](std::uint8_t a_family, std::string a_why) {
				if (a_why.empty())
					return;
				config.foreign |= a_family;
				logger::warn("[ORG] native post chain: {}; that family stays on the engine path", a_why);
			};
			check(Family::kHdr, ForeignAt("ImageSpaceEffectHDR::Render (AE 107183)", REL::RelocationID(100465, 107183).address(), HDRRender::func.address()));
			check(Family::kHdr, ForeignSlot("the HDR effect", effect(0x1e), 7, REL::RelocationID(100467, 107185).address()));
			for (std::uint32_t r = 0; r < 7; ++r)
				check(Family::kHdr, ForeignSlot(fmt::format("the bloom blur effect {}", r), effect(0x17 + r), 7, REL::RelocationID(101560, 108558).address()));
			check(Family::kComposites, ForeignAt("RenderPreTonemapComposites (AE 105675)", REL::RelocationID(99024, 105675).address(), PreTonemapComposites::func.address()));
			check(Family::kEof, ForeignAt("RenderEndOfFrameEffects (AE 105674)", REL::RelocationID(99023, 105674).address(), 0));
			check(Family::kPost, ForeignAt("RenderWorldPostProcess (AE 107148)", REL::RelocationID(100430, 107148).address(), 0));
			check(Family::kReflections, ForeignAt("the reflections pass (AE 107146)", REL::RelocationID(100428, 107146).address(), RenderReflections::func.address()));
			check(Family::kSsao, ForeignAt("RenderSSAO (AE 107245)", REL::RelocationID(100520, 107245).address(), RenderSSAO::func.address()));
			check(Family::kWaterBlend, ForeignAt("the water blend (AE 107285)", REL::RelocationID(100550, 107285).address(), WaterBlend::func.address()));
			// The tonemap call site inside RenderEndOfFrameEffects is CS's: the native end-of-frame effects run its work themselves.
			// SE has two: the HDR form (+0x1EA) and the copy (+0x230).
			for (const auto offset : REL::Module::IsAE() ? std::vector<std::uintptr_t>{ 0x178 } : std::vector<std::uintptr_t>{ 0x1EA, 0x230 }) {
				const auto site = REL::RelocationID(99023, 105674).address() + offset;
				const auto target = FollowJumps(site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1));
				if (!InModule(target, OwnModule()))
					check(Family::kEof, fmt::format("the HDR effect's call site in RenderEndOfFrameEffects leads to {:#x}, outside Community Shaders", target));
			}
			// The slot effects CS stages natively: Render (slot 1) and UpdateParams (slot 7) must be the game's or CS's (Legacy Graphics
			// Compatibility wraps the depth of field's Render).
			const auto foreignSlot = [&](std::uint32_t a_slot, std::string a_why) {
				config.foreignSlots |= static_cast<std::uint8_t>(1u << a_slot);
				logger::warn("[ORG] native post chain: {}; the engine's RenderEffect draws end-of-frame slot {}", a_why, a_slot);
			};
			// The full-screen blur's and get hit's Render hold CS's slot guard, which calls the code it replaced.
			for (const auto& [slot, replaced] : { std::pair{ 6u, SlotEffectRender<6>::func.address() }, std::pair{ 7u, SlotEffectRender<7>::func.address() } })
				if (const auto target = FollowJumps(replaced); replaced && !InModule(target, GetModuleHandleW(nullptr)) && !InModule(target, OwnModule()))
					foreignSlot(slot, fmt::format("its Render under CS's guard leads to {:#x}, another module", target));
			// Their blurs (effects 9 to 15) must keep the engine's UpdateParams.
			for (std::uint32_t r = 0; r < 7; ++r)
				if (const auto why = ForeignSlot(fmt::format("the slot blur effect {}", r), effect(9 + r), 7, REL::RelocationID(101560, 108558).address()); !why.empty()) {
					foreignSlot(6, why);
					foreignSlot(7, why);
				}
			for (const std::uint32_t slot : { 1u, 3u, 5u, 6u, 7u }) {
				const auto* object = effect(slot);
				if (!object)
					continue;
				const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(object);
				for (const std::uint32_t entry : { 1u, 7u }) {
					const auto target = FollowJumps(vtable[entry]);
					if (InModule(target, GetModuleHandleW(nullptr)) || InModule(target, OwnModule()))
						continue;
					config.foreignSlots |= static_cast<std::uint8_t>(1u << slot);
					logger::warn("[ORG] native post chain: end-of-frame slot {}'s vtable entry {} leads to {:#x}, another module; the engine's RenderEffect draws it", slot,
						entry, target);
				}
			}
			// A family inside a foreign one cannot be native while the outer one stages it.
			if (config.foreign & Family::kHdr)
				config.foreign |= Family::kEof | Family::kPost;
			if (config.foreign & (Family::kEof | Family::kComposites))
				config.foreign |= Family::kPost;
			logger::info("[ORG] native post chain: foreign hook check done (families on the engine path for a foreign hook: {:#x})", config.foreign);
		}

		/** @brief DispatchCSShader (75532 / 77329). Any other engine dispatch runs the batch first. */
		struct DispatchCSShader
		{
			static void thunk(void* a_renderer, void* a_shader, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
			{
				auto& state = IS();
				if (state.on && !state.flushing && FrameAnchors::IsRenderOwner()) {
					if (state.scopeDepth > 0 && state.current && state.current->eligible && state.current->compute && !state.current->drew) {
						if (TakeDispatch(a_x, a_y, a_z))
							return;
					} else if (state.current && state.current->compute) {
						NoPassDraw(state.current->shader, true, state.current->covered ? "not taken" : "an effect CS does not cover");
						return;
					} else
						Flush();
				}
				// What CS did not take is the engine's own dispatch.
				func(a_renderer, a_shader, a_x, a_y, a_z);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool& SsaoComposite()
	{
		static REL::Relocation<bool*> composite{ REL::RelocationID(528126, 415071) };
		return *composite.get();
	}

	void InstallSlotHooks()
	{
		static const bool s_hooked = [] {
			REL::Relocation<std::uintptr_t> fullBlur{ RE::VTABLE_ImageSpaceEffectFullScreenBlur[0] };
			REL::Relocation<std::uintptr_t> getHit{ RE::VTABLE_ImageSpaceEffectGetHit[0] };
			SlotEffectRender<6>::func = fullBlur.write_vfunc(1, SlotEffectRender<6>::thunk);
			SlotEffectRender<7>::func = getHit.write_vfunc(1, SlotEffectRender<7>::thunk);
			return true;
		}();
		(void)s_hooked;
	}

	void NativePost::CheckForeignHooksOnce()
	{
		static const bool s_checked = [] {
			CheckForeignHooks();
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
		stl::detour_thunk<HDRRender>(REL::RelocationID(100465, 107183));
		stl::detour_thunk<PreTonemapComposites>(REL::RelocationID(99024, 105675));
		stl::detour_thunk<ExplicitRender>(REL::RelocationID(100951, 107733));
		stl::detour_thunk<DispatchComputeShader>(REL::RelocationID(100952, 107734));
		stl::detour_thunk<RenderSSAO>(REL::RelocationID(100520, 107245));
		stl::detour_thunk<RenderReflections>(REL::RelocationID(100428, 107146));
		stl::detour_thunk<RenderSaoCs>(REL::RelocationID(100526, 107252));
		stl::detour_thunk<WaterBlend>(REL::RelocationID(100550, 107285));
		stl::detour_thunk<WaterDisplacement>(REL::RelocationID(31385, 32176));
		stl::detour_thunk<DrawTriShape>(REL::RelocationID(75477, 77263));
		stl::detour_thunk<DispatchCSShader>(REL::RelocationID(75532, 77329));
		stl::detour_thunk<RenderEffect>(REL::RelocationID(99025, 105676));
		stl::detour_thunk<RenderTextureEffect>(REL::RelocationID(99029, 105680));
		auto& state = IS();
		state.installed = ShaderRender::func.address() && HDRRender::func.address() && PreTonemapComposites::func.address() && ExplicitRender::func.address() &&
		                  DispatchComputeShader::func.address() && RenderSSAO::func.address() && RenderReflections::func.address() && RenderSaoCs::func.address() && WaterBlend::func.address() && WaterDisplacement::func.address() &&
		                  DrawTriShape::func.address() && DispatchCSShader::func.address() && RenderEffect::func.address() &&
		                  RenderTextureEffect::func.address();
		if (!state.installed)
			RenderGraph::Fatal("ImageSpace", "a hook could not be installed");
		logger::info(
			"[ORG] ImageSpace: hooks installed (BSImagespaceShader::Render and its explicit-target form, DispatchComputeShader, the HDR effect, the pre-tonemap "
			"composites, RenderSSAO, the reflections pass, the compute SAO, the water blend, the water's displacement update, DrawTriShape, DispatchCSShader, RenderEffect and its texture form)");
	}

	void RenderWorldImageSpace()
	{
		const auto base = NativePost::ManagerBase();
		if (!base)
			RenderGraph::Fatal("ImageSpace", "Main::RenderWorld's ImageSpace calls: no ImageSpace manager");
		const auto& w = NativePost::WG();
		auto* const helper = NativePost::Field<void*>(base, 0x1c8);
		SsaoComposite() = false;
		RenderSSAO::Run(helper, 1, 1, false);
		// The snow pass with improved snow on and its helper active (Main::RenderWorld, SE 100424 / AE 107142), else the copy of kMAIN
		// into kSNOW_SWAP at the render target manager's size.
		// The switches are the snapshot's (the description at Begin reads the same).
		const auto* world = SnapshotWorld();
		if (!world)
			RenderGraph::Fatal("ImageSpace", "Main::RenderWorld's ImageSpace calls: the snapshot has no ImageSpace block");
		const auto snow = NativePost::Field<std::uintptr_t>(base, 0x1e8);
		if (world->improvedSnow && world->snowOn && snow) {
			// No test scene reaches the snow pass: it stays the engine's function, whose draw the ImageSpace detours take.
			static const REL::Relocation<void (*)(std::uintptr_t, std::int32_t, std::int32_t)> renderSnow{ REL::RelocationID(100537, 107267) };
			renderSnow(snow, 1, 0x71);
		} else if (NativePost::WorldNative(NativePost::Family::kSsao)) {
			NativePost::StageScope(ScopeKind::Effect, { NativePost::SnowCopyStep() });
		}
		SsaoComposite() = true;
		// The composite reads whether the reflections ran (415072), which Main::RenderWorld copies from their helper.
		*w.saoReflections = world->ssrOn;
		RenderSSAO::Run(helper, 0x71, 1, true);
	}
}
