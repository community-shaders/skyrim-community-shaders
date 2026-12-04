#pragma once

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief The engine blend states the steps use. The engine fills its blend table after Setup. */
	inline constexpr std::array<std::uint32_t, 5> kShapeBlends{ PackBlend(0, 0, 2, 0), PackBlend(5, 0, 2, 0), PackBlend(1, 0, 2, 0), PackBlend(0, 0, 1, 0),
		PackBlend(0, 0, 5, 0) };

	/** @brief The water's part of the shape, which the water update sees: the displacement pair, the flow map and the heightmap bound. */
	void WaterShapeNow(Frame::Vars::ImageSpaceShape& a_shape);

	/**
	* @brief Render owner. Writes the engine's ImageSpace shape as the EngineImageSpace variable, at an event: Setup, each Begin until
	* the engine has made its manager, the first sight of an effect object (EffectOf), and a hook that sees its part of the shape
	* change (the HDR effect, RenderSSAO, the water update). A change registers the step clients again at the next revision.
	*/
	void RaiseShape(std::string_view a_writer);

	/** @brief The shape the hooks last raised. */
	Frame::Vars::ImageSpaceShape RaisedShape();

	/** @brief Setup. The kept textures and every step client, declared on their variables. A missing engine target is fatal. */
	void DeclareSteps();

	/** @brief An ImageSpace draw with no CS pass in native mode. Fatal in development builds, logged once in release. Draws nothing. */
	void NoPassDraw(const RE::BSImagespaceShader* a_shader, bool a_compute, std::string_view a_why);

	/** @brief True when a CS step takes the draw and the caller should skip the engine's. */
	bool TakeDraw();

	/** @brief True when a CS step takes the dispatch and the caller should skip the engine's. */
	bool TakeDispatch(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z);

	std::string_view Ineligible(const void* a_geometry, bool a_geometryEffect);

	/**
	 * @brief This Render sets neither target nor viewport and applies no manager rectangle. Null geometry means the +0x48 quad. An
	 * effect that draws its own geometry (the underwater mask over each water shape) takes any.
	 */
	std::string_view IneligibleExplicit(const void* a_geometry, bool a_geometryEffect);

	std::string_view IneligibleDispatch();

	/** @brief Passes are ordered by their place in the scope, and the batch runs at its end at the latest. Nested scopes join the outer one. */
	void EnterScope(ScopeKind a_scope);

	void LeaveScope();

	/** @brief The draw is taken when the effect is covered and a_ineligible gives no reason. */
	template <class Call>
	void WithEffect(const RE::BSImagespaceShader* a_shader, bool a_compute, std::string_view a_ineligible, Call&& a_call)
	{
		auto& state = IS();
		const auto index = EffectOf(a_shader);
		EffectScope scope{ .shader = a_shader, .effect = index >= 0 ? static_cast<std::size_t>(index) : 0, .compute = a_compute };
		if (index >= 0 && kEffects[scope.effect].compute == a_compute) {
			scope.covered = true;
			scope.eligible = a_ineligible.empty();
			if (!scope.eligible)
				Refuse(a_ineligible, scope.effect);
		}
		const auto previous = state.current;
		state.current = scope;
		a_call();
		if (state.current->eligible && !state.current->drew)
			state.fallbacks[scope.effect]->Report(a_compute ? "it ran without DispatchCSShader; its dispatches stay the engine's" :
															  "it drew without DrawTriShape; its draws stay the engine's");
		state.current = previous;
	}

	/**
	* @brief Runs a_call in the enclosing scope, or in one of its own outside every scope.
	* False when no scope could be entered, and a_call did not run.
	*/
	template <class Call>
	bool InScope(const RE::BSImagespaceShader* a_shader, Call&& a_call)
	{
		auto& state = IS();
		if (state.scopeDepth > 0) {
			a_call();
			return true;
		}
		const auto index = EffectOf(a_shader);
		const auto id = index >= 0 ? kEffects[static_cast<std::size_t>(index)].id : Effects::ISCopy;
		const bool flowCopy = index >= 0 && id == Effects::ISCopySubRegionCS && FlowCopyBound();
		const bool lensFlare = index >= 0 && (id == Effects::ISLensFlare || id == Effects::ISLensFlareVisibility);
		EnterScope(flowCopy ? ScopeKind::FlowMap : lensFlare ? ScopeKind::LensFlare : ScopeKind::Effect);
		if (state.scopeDepth == 0)
			return false;
		const FlowCopyGuard flow(flowCopy);
		const WorldScope world = index < 0                     ? WorldScope::None :
		                         id == Effects::ISWaterBlend                                                                 ? WorldScope::WaterBlend :
		                         id == Effects::ISSnowSSS || (id == Effects::ISCopySubRegionCS && !flowCopy && state.snowWindow) ? WorldScope::Snow :
		                                                                                                                  WorldScope::None;
		if (world == WorldScope::Snow)
			state.snowWindow = false;
		{
			const WorldScopeGuard guard(world);
			a_call();
			LeaveScope();
		}
		return true;
	}

	template <class Call>
	void EngineCall(const RE::BSImagespaceShader* a_shader, Call&& a_call)
	{
		auto& state = IS();
		state.callShaders.push_back(a_shader);
		a_call();
		state.callShaders.pop_back();
	}

	/**
	* @brief The engine's Render for the current effect, or its native step: the step staged from the param's rows, without the
	* engine's call.
	*/
	void RenderOrNative(const RE::BSImagespaceShader* a_shader, const void* a_param, const void* a_geometry, const std::function<void()>& a_render,
		bool a_explicit = false);

	/**
	* @brief The engine's DispatchComputeShader (AE 0x1414f8be0: PreRender, the compute shader's Dispatch, PostRender), or its native
	* step: the effect wrote its CS b0 rows before the call, and Renderer::DispatchCSShader (AE 0x140e49cb0) only applies state, binds
	* that buffer and dispatches, so the step is staged from the buffer with neither.
	*/
	void DispatchOrNative(RE::BSImagespaceShader* a_shader, std::array<std::uint32_t, 3> a_groups, const std::function<void()>& a_dispatch);
}
