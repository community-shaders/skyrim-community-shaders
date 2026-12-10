// How an engine ImageSpace draw or dispatch reaches a step: the effect scopes the hooks open, the shape the steps register for, and
// each draw's native or captured route.

#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/StepSource.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "Globals.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "Utils/Logging.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/** @brief The engine's ImageSpace shape now. Render owner. */
		Frame::Vars::ImageSpaceShape EngineShapeNow()
		{
			Frame::Vars::ImageSpaceShape shape;
			if (!CS_ENGINE_READ(ImageSpace, RecordTime, RE::ImageSpaceManager::GetSingleton()))
				return shape;
			shape.luminanceLevels = Frame::PostChain::LuminanceLevels();
			shape.saoLevels = EngineSaoLevels();
			WaterShapeNow(shape);
			// The manager makes some effects after the first lookups, and each one it makes can take its pass.
			for (std::size_t i = 0; i < kEffects.size(); ++i)
				shape.effects += ShaderOf(i) ? 1u : 0u;
			// A pass needs its blend state when its build makes it.
			for (const auto blend : kShapeBlends) {
				D3D11_BLEND_DESC desc{};
				shape.states += BlendDescOf(blend, desc) ? 1u : 0u;
			}
			return shape;
		}

		/**
		* @brief Why the current effect's draw stays the capture's, or null when it can be staged without the engine's (NativeSteps): a
		* covered, eligible draw of a step. Geometry, loaded-texture and no-raster steps stay the capture's, except the lens flare sprites,
		* the wading ripples and the tint masks, which the native path makes whole; so does the image-based flares' compute downsample.
		*/
		const char* NativeStepNow()
		{
			const auto& state = IS();
			if (!state.current || !state.current->covered)
				return "an effect CS does not cover";
			if (!state.current->eligible)
				return "a draw the capture refuses";
			const auto& info = kEffects[state.current->effect];
			// The lens flare sprites and the wading ripples are geometry steps the native path makes whole (BuildSprite, BuildShape).
			const bool sprite = info.id == Effects::ISLensFlare;
			const bool ripple = info.id == Effects::ISWaterDisplacementWadingRipple;
			// The tint masks (ISAlphaBlend) are loaded textures the native path reads from the effect's texture list.
			const bool masks = info.id == Effects::ISAlphaBlend;
			if (!sprite && !ripple && !masks && (info.geometry || info.rastersNothing || info.latched || info.vertexStage))
				return "a geometry, loaded-texture or no-raster step";
			using E = Effects;
			switch (info.id) {
			case E::ISDownsampleCS:
				return "an image-based flare dispatch";
			default:
				break;
			}
			// TakeDraw's order: a lens flare first, then the start, world and post chain steps. A menu step is what is left.
			// TakeDispatch's order: the compute SAO first. Its views and the flow copies' are set in the shadow state by their callers,
			// before the call, so a native dispatch still finds them there.
			if (state.current->compute && SaoCsStepNow())
				return nullptr;
			if (!state.current->compute && LensFlareStepNow(state.current->effect))
				return nullptr;
			if (sprite)
				return "a lens flare outside the post chain";
			if (StartStepScope() != WorldScope::None || WorldStepScope() != WorldScope::None || ChainStepNow() || MenuStepNow(state.current->effect))
				return nullptr;
			return "outside every step";
		}

		/**
		* @brief The shadow state base Render (AE 0x1414f88b0) leaves behind, without its draw: the effect's output (its first texture,
		* ImageSpaceEffect +0x48 -> ImageSpaceTexture +0x8) as render target 0 (77456), the other targets and the depth target unbound.
		* Later engine and CS code reads the current target (the Scaleform displays, the end-of-frame copies), so a native step keeps it.
		*/
		void KeepRenderTargets(const RE::BSImagespaceShader* a_shader)
		{
			const auto* effect = static_cast<const RE::ImageSpaceEffect*>(a_shader);
			const auto* const* textures = *reinterpret_cast<RE::ImageSpaceTexture* const* const*>(reinterpret_cast<const std::byte*>(effect) + 0x48);
			if (!textures || !textures[0])
				return;
			auto& shadow = CS_ENGINE_READ(ShadowState, RecordTime, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
			const auto output = textures[0]->renderTarget;
			bool changed = shadow.renderTargets[0] != output || shadow.setRenderTargetMode[0] != RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
			shadow.renderTargets[0] = output;
			shadow.setRenderTargetMode[0] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
			for (std::uint32_t i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				changed |= shadow.renderTargets[i] != RE::RENDER_TARGET::kNONE || shadow.setRenderTargetMode[i] != RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
				shadow.renderTargets[i] = RE::RENDER_TARGET::kNONE;
				shadow.setRenderTargetMode[i] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
			}
			if (shadow.depthStencil != static_cast<std::uint32_t>(-1)) {
				shadow.depthStencil = static_cast<std::uint32_t>(-1);
				changed = true;
			}
			if (changed) {
				shadow.cubeMapRenderTarget = static_cast<std::uint32_t>(-1);
				shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
			}
		}
	}

	void WaterShapeNow(Frame::Vars::ImageSpaceShape& a_shape)
	{
		a_shape.displacementSize = 0;
		if (auto* displacement = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kWATER_DISPLACEMENT].texture) {
			D3D11_TEXTURE2D_DESC desc{};
			displacement->GetDesc(&desc);
			a_shape.displacementSize = desc.Width;
		}
		a_shape.flowCopySize = 0;
		if (auto* flow = FlowCopyTexture()) {
			D3D11_TEXTURE2D_DESC desc{};
			flow->GetDesc(&desc);
			a_shape.flowCopySize = desc.Width;
		}
		a_shape.flowMap = reinterpret_cast<std::uint64_t>(FlowMapTexture());
		a_shape.heightmapSteps = HeightmapStepBound();
	}

	void RaiseShape(std::string_view a_writer)
	{
		const auto shape = EngineShapeNow();
		if (!Frame::Vars::Set(Frame::Vars::EngineImageSpace(), shape, a_writer))
			return;
		logger::info("[ORG] ImageSpace: the engine's shape changed ({}): luminance {}, SAO {}, displacement {}, flow copies {}, effects {}, states {}, "
					 "heightmap steps {}",
			a_writer, shape.luminanceLevels, shape.saoLevels, shape.displacementSize, shape.flowCopySize, shape.effects, shape.states, shape.heightmapSteps);
		// The composites' programs build from the first shape with their effects, not from their first revision.
		WantMenuPrograms(shape);
	}

	Frame::Vars::ImageSpaceShape RaisedShape()
	{
		return Frame::Vars::Written(Frame::Vars::EngineImageSpace());
	}

	void DeclareSteps()
	{
		DeclareWorldSteps();
		DeclareChainSteps();
		DeclareStartSteps();
		DeclareMenuSteps();
	}

	void NoPassDraw(const RE::BSImagespaceShader* a_shader, bool a_compute, std::string_view a_why)
	{
		const auto& shadow = CS_ENGINE_READ(ShadowState, RecordTime, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
		std::string inputs;
		for (std::uint32_t slot = 0; slot < kMaxSlots; ++slot) {
			auto* view = a_compute ? shadow.CSTexture[slot] : shadow.PSTexture[slot];
			if (!view)
				continue;
			const auto input = InputOfView(view);
			inputs += fmt::format("{}t{} {}", inputs.empty() ? "" : ", ", slot, input >= 0 ? NameForLog(input) : std::string("a loaded texture"));
		}
		const char* name = a_shader && a_shader->name ? a_shader->name : "an unnamed ImageSpace shader";
		Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
			fmt::format("{} {} has no CS pass ({}; {} rt{}, reads {}); it draws nothing", name, a_compute ? "dispatch" : "draw", a_why, a_compute ? "u0 of" : "into",
				a_compute ? TargetOfUav(shadow.CSUAV[0]) : static_cast<std::int32_t>(shadow.renderTargets[0]), inputs.empty() ? std::string("nothing") : inputs));
	}

	bool TakeDraw()
	{
		auto& state = IS();
		auto& scope = *state.current;
		scope.drew = true;
		const auto& effect = kEffects[scope.effect];
		++state.drawIndex;
		static REL::Relocation<void (*)(bool)> setDirtyStates{ REL::RelocationID(75580, 77386) };
		if (effect.rastersNothing) {
			// Apply the draw's state to D3D11 after the pending batch. It may include a clear at the bind.
			Flush();
			setDirtyStates(false);
			++state.taken;
			return true;
		}
		if (LensFlareStepNow(scope.effect))
			return TakeLensFlareStep(scope.effect);
		if (StartStepScope() != WorldScope::None)
			return TakeStartStep(scope.effect, false, {});
		if (const auto world = WorldStepScope(); world != WorldScope::None)
			return TakeWorldStep(world, scope.effect, false, {});
		if (ChainStepNow())
			return TakeChainStep(scope.effect, false, {});
		if (MenuStepNow(scope.effect))
			return TakeMenuStep(scope.effect, false, {});
		NoPassDraw(scope.shader, false, "outside every CS step");
		return true;
	}

	bool TakeDispatch(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
	{
		auto& state = IS();
		auto& scope = *state.current;
		scope.drew = true;
		++state.drawIndex;
		if (a_x == 0 || a_y == 0 || a_z == 0)
			return true;  // the engine's call would do nothing either
		if (SaoCsStepNow())
			return TakeSaoCsStep(scope.effect, { a_x, a_y, a_z });
		if (StartStepScope() != WorldScope::None)
			return TakeStartStep(scope.effect, true, { a_x, a_y, a_z });
		if (const auto world = WorldStepScope(); world != WorldScope::None)
			return TakeWorldStep(world, scope.effect, true, { a_x, a_y, a_z });
		if (ChainStepNow())
			return TakeChainStep(scope.effect, true, { a_x, a_y, a_z });
		if (MenuStepNow(scope.effect))
			return TakeMenuStep(scope.effect, true, { a_x, a_y, a_z });
		NoPassDraw(scope.shader, true, "outside every CS step");
		return true;
	}

	std::string_view Ineligible(const void* a_geometry, bool a_geometryEffect)
	{
		if (!Constants::Active())
			return "the engine-constants capture is not active";
		auto* manager = CS_ENGINE_READ(ImageSpace, RecordTime, RE::ImageSpaceManager::GetSingleton());
		if (!manager)
			return "no ImageSpaceManager";
		// When +0x58 is set, RenderEffect draws the dynamic-resolution quad at +0x50 instead of +0x48 (SE 0x141297b40, AE 0x141481ff0).
		// VR's layout differs.
		if (a_geometryEffect)
			return {};
		// The quad itself is refused, not the manager's flag. The upsample draws the full quad while the flag is set and is taken.
		const auto* base = reinterpret_cast<const std::byte*>(manager);
		const auto* full = *reinterpret_cast<void* const*>(base + 0x48);
		const auto* dynamic = *reinterpret_cast<void* const*>(base + 0x50);
		if (a_geometry == full)
			return {};
		if (a_geometry == dynamic)
			return "dynamic resolution's quad";
		return "a geometry other than the full-screen quad";
	}

	std::string_view IneligibleExplicit(const void* a_geometry, bool a_geometryEffect)
	{
		if (!Constants::Active())
			return "the engine-constants capture is not active";
		auto* manager = CS_ENGINE_READ(ImageSpace, RecordTime, RE::ImageSpaceManager::GetSingleton());
		if (!manager)
			return "no ImageSpaceManager";
		if (a_geometryEffect)
			return {};
		const auto* quad = *reinterpret_cast<void* const*>(reinterpret_cast<const std::byte*>(manager) + 0x48);
		if (a_geometry && a_geometry != quad)
			return "a geometry other than the full-screen quad";
		return {};
	}

	std::string_view IneligibleDispatch()
	{
		if (!Constants::Active())
			return "the engine-constants capture is not active";
		return {};
	}

	void EnterScope(ScopeKind a_scope)
	{
		if (!Usable())
			return;
		BeginFrame();
		auto& state = IS();
		if (state.scopeDepth++ == 0) {
			state.scope = static_cast<std::uint32_t>(a_scope);
			state.drawIndex = 0;
		}
	}

	void LeaveScope()
	{
		auto& state = IS();
		if (state.scopeDepth == 0)
			return;
		// A lens flare scope leaves its batch for the next flush, so the frame's sprites run in one pass. The composites' scope,
		// next in RenderWorldPostProcess, runs it. So does any engine draw or dispatch CS does not take.
		// The compute SAO's scope leaves its batch the same way. It runs before RenderWorldPostProcess, where the sun stage may
		// still be open, and its steps belong to the post stage.
		const auto open = state.scope == static_cast<std::uint32_t>(ScopeKind::LensFlare) || state.scope == static_cast<std::uint32_t>(ScopeKind::SaoCs);
		if (--state.scopeDepth == 0 && FrameAnchors::IsRenderOwner() && !open)
			Flush();
	}

	void RenderOrNative(const RE::BSImagespaceShader* a_shader, const void* a_param, const void* a_geometry, const std::function<void()>& a_render,
		bool a_explicit)
	{
		auto& native = NativeSteps::Get();
		native.sprite = {};
		if (const char* why = NativeStepNow()) {
			if (IS().current) {
				static Util::ReasonLog s_capture("[ORG] ImageSpace native: a draw is captured");
				s_capture.Report(fmt::format("{}: {}", kEffects[IS().current->effect].effectName, why));
			}
			a_render();
			return;
		}
		const auto id = kEffects[IS().current->effect].id;
		const char* why = a_explicit ? NativeSteps::BoundRows(native.rows) : NativeSteps::BuildRows(*a_shader, a_param, native.rows);
		if (!why && id == Effects::ISLensFlare)
			why = NativeSteps::BuildSprite(*a_shader, a_param, a_geometry, native.sprite);
		else if (!why && id == Effects::ISWaterDisplacementWadingRipple)
			why = NativeSteps::BuildShape(a_geometry, native.sprite);
		if (why) {
			++native.declined;
			static Util::ReasonLog s_declined("[ORG] ImageSpace native: a step stays the capture's");
			s_declined.Report(why, kEffects[IS().current->effect].effectName);
			a_render();
			return;
		}
		native.effect = IS().current->effect;
		native.shader = a_shader;
		// Base Render (AE 0x1414f88b0) runs the shader's PreRender before its draw and PostRender after; an effect's own work can
		// live there (nested steps take their own draws in the engine's order).
		auto* shader = const_cast<RE::BSImagespaceShader*>(a_shader);
		// The explicit Render (AE 0x1414f8b00) sets no target: its caller did.
		if (!a_explicit)
			KeepRenderTargets(a_shader);
		shader->PreRender();
		{
			const ArmedStep armed(IS().current->effect, native.shader, false, false, a_explicit);
			TakeDraw();
		}
		shader->PostRender();
		static std::array<bool, kEffects.size()> s_logged{};
		if (!std::exchange(s_logged[native.effect], true)) {
			const auto* param = static_cast<const std::byte*>(a_param);
			const bool clear = param && *reinterpret_cast<const bool*>(param + 0xC);
			const float* colour = param ? reinterpret_cast<const float*>(param + 0x10) : nullptr;
			logger::info("[ORG] ImageSpace native: first {} staged natively (clear {}{}, keeps viewport {}, param {})", kEffects[native.effect].effectName, clear,
				clear ? fmt::format(" to {} {} {} {}", colour[0], colour[1], colour[2], colour[3]) : std::string(),
				*(reinterpret_cast<const bool*>(a_shader) + 0x90 + 0x88), a_param != nullptr);
		}
	}

	void DispatchOrNative(RE::BSImagespaceShader* a_shader, std::array<std::uint32_t, 3> a_groups, const std::function<void()>& a_dispatch)
	{
		auto& native = NativeSteps::Get();
		if (NativeStepNow()) {
			a_dispatch();
			return;
		}
		native.effect = IS().current->effect;
		a_shader->PreRender();
		{
			const ArmedStep armed(native.effect, native.shader);
			TakeDispatch(a_groups[0], a_groups[1], a_groups[2]);
		}
		a_shader->PostRender();
	}
}
