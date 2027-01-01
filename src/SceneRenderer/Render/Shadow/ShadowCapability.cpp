// Shadow readiness on the render thread: the rasterizer states, the view placements and per-slot readiness.

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Shadow/ShadowEpochs.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "Snapshot/EngineReads.h"

namespace SceneRenderer
{
	namespace
	{
		struct DepthBias
		{
			int constant;
			float clamp;
			float slopeScaled;
		};

		/**
		 * @brief By sun cascade, against peter-panning and self-shadowing. The engine draws every cascade with one set of rasterizer states, but
		 * the near one needs a larger constant bias than the far ones, whose texels are larger. ISVolumetricLightingAccumulateCS.hlsl mirrors
		 * the constants.
		 */
		constexpr std::array<DepthBias, 3> kSunDepthBias{ { { 160, 0.015f, 3.2f }, { 100, 0.015f, 3.8f }, { 100, 0.015f, 3.8f } } };

		/** @brief Whether it is a sun cascade's. */
		bool SunWindowClips(const Draws::ShadowViewLayout& a_placement)
		{
			return a_placement.modeIndex == kSunShadowMode && a_placement.target == 0;
		}
	}

	bool ShadowEngine::BuildShadowPlacements()
	{
		auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
		auto* plain = renderer ? EngineRasterStates()[0][1][0][0] : nullptr;
		if (!plain)
			return false;
		// Cascade c draws into slice c with its clone. Other views use depth bias mode 0.
		const std::uint32_t plainState = EngineRasterStateId(0, 1, 0, 0, kFirstShadowMode + kSunShadowMode);
		const std::uint32_t unclampedState = EngineRasterStateId(0, 1, 0, 0, kFirstShadowMode + kPlainShadowMode);
		const auto cascadeState = [&](std::uint32_t a_cascade) {
			D3D11_RASTERIZER_DESC desc{};
			plain->GetDesc(&desc);
			const auto& bias = kSunDepthBias[std::min<std::size_t>(a_cascade, kSunDepthBias.size() - 1)];
			desc.DepthBias = bias.constant;
			desc.DepthBiasClamp = bias.clamp;
			desc.SlopeScaledDepthBias = bias.slopeScaled;
			return DrawPipelines::Get().ShadowRasterStateId(desc, kFirstShadowMode + kSunShadowMode);
		};
		std::vector<ShadowViewLayout> placements;
		const auto add = [&](std::uint32_t a_mode, std::uint32_t a_target, std::uint32_t a_slice, std::uint32_t a_y, std::uint32_t a_width, std::uint32_t a_height,
							 std::uint32_t a_state) {
			placements.push_back({ kFirstShadowViewSlot + static_cast<std::uint32_t>(placements.size()), a_mode, a_target, a_slice, 0u, a_y, a_width, a_height, a_state });
		};
		using T = RE::RENDER_TARGETS_DEPTHSTENCIL;
		for (const auto [index, target] : { std::pair{ 0u, T::kSHADOWMAPS_ESRAM }, std::pair{ 1u, T::kSHADOWMAPS } }) {
			auto* texture = renderer->GetDepthStencilData().depthStencils[target].texture;
			if (!texture)
				continue;
			// Before any view draws into it.
			(void)ImportShadowDepth(index, target);
			D3D11_TEXTURE2D_DESC desc{};
			REX::W32::AsReal(texture)->GetDesc(&desc);
			for (std::uint32_t slice = 0; slice < desc.ArraySize; ++slice) {
				add(kSunShadowMode, index, slice, 0, desc.Width, desc.Height, index == 0 ? cascadeState(slice) : plainState);
				if (index == 1) {
					// Spot lights draw with the plain mode (0xD), focus shadows with the clamped one (0xE), a point light's pair with the two halves.
					add(kPlainShadowMode, index, slice, 0, desc.Width, desc.Height, unclampedState);
					add(kParabolicShadowMode, index, slice, 0, desc.Width, desc.Height / 2, plainState);
					add(kParabolicShadowMode, index, slice, desc.Height / 2, desc.Width, desc.Height / 2, plainState);
				}
			}
		}
		if (placements.empty() || !plainState || !unclampedState)
			return false;
		shadowPlacements = std::move(placements);
		twoSidedStates.clear();
		// Without caster clip textures or a culling rule there are no twins.
		const bool clips = !Extensions::SunCasters().clipIds.empty();
		const bool unculls = Extensions::SunCasters().culling != nullptr;
		const auto unculledTwin = [&](std::uint32_t a_state) {
			const std::uint32_t twin = unculls && a_state ? DrawPipelines::Get().ShadowTwoSidedTwin(a_state) : 0u;
			if (const std::pair entry{ twin, a_state }; twin && std::ranges::find(twoSidedStates, entry) == twoSidedStates.end())
				twoSidedStates.push_back(entry);
			return twin;
		};
		placementStates.clear();
		for (const auto& placement : shadowPlacements) {
			const std::uint32_t plain = placement.rasterState;
			const std::uint32_t clip = clips && SunWindowClips(placement) ? DrawPipelines::Get().ShadowWindowClipTwin(plain) : 0u;
			placementStates.push_back({ .plain = plain, .clip = clip, .unculled = unculledTwin(plain), .clipUnculled = unculledTwin(clip) });
		}
		TakeCasterStates();
		if (shadow)
			ShareDrawArgs(*shadow, shadowPlacements);
		// For the latch and slots of these placements.
		shadowHost.PostRevisionInputs();
		logger::info("[DCLF] shadow view placements: {} (slots {} to {})", shadowPlacements.size(), shadowPlacements.front().slot, shadowPlacements.back().slot);
		return true;
	}

	void ShadowEngine::TakeCasterStates()
	{
		for (std::uint32_t m = 0; m < kFirstOcclusionMode; ++m)
			readyStates[m].clear();
		for (std::size_t p = 0; p < shadowPlacements.size(); ++p) {
			auto& placement = shadowPlacements[p];
			const auto& states = placementStates[p];
			const bool clip = casterStates.windowClip && states.clip;
			const std::uint32_t culled = clip ? states.clip : states.plain;
			const std::uint32_t unculled = clip ? states.clipUnculled : states.unculled;
			placement.rasterState = casterStates.unculled && unculled ? unculled : culled;
			// The unculled twins join beside the culled states, so a change between the two finds both built.
			AddRasterState(readyStates[placement.modeIndex], culled);
			if (casterStates.unculledReady && unculled)
				AddRasterState(readyStates[placement.modeIndex], unculled);
		}
	}

	void ShadowEngine::ApplyCasterStates(const CasterStates& a_states)
	{
		if (a_states == casterStates)
			return;
		const auto before = std::exchange(casterStates, a_states);
		if (before.windowClip != a_states.windowClip || before.unculledReady != a_states.unculledReady)
			sunWindowReadyLogged = false;
		TakeCasterStates();
		logger::info("[DCLF] the shadow views draw their casters {}{}{}", a_states.unculled ? "without culling" : "with the engine's culling",
			a_states.unculledReady && !a_states.unculled ? ", the unculled pipelines ready" : "", a_states.windowClip ? ", the sun's clipped at windows" : "");
		shadowHost.PostRevisionInputs();
	}

	std::uint32_t IndirectDraws::SunWindowCastersWaiting() const { return impl ? impl->shadowEngine->sunWindowWaits : 0u; }

	std::size_t ShadowEngine::PlacementOf(const PendingView& a_view) const
	{
		// A light slice has two placements. Any but the one for the view's mode is a defect.
		std::size_t found = SIZE_MAX;
		for (std::size_t p = 0; p < shadowPlacements.size(); ++p) {
			const auto& placement = shadowPlacements[p];
			if (placement.target == a_view.targetIndex && placement.slice == a_view.slice && placement.x == a_view.x && placement.y == a_view.y &&
				placement.width == a_view.width && placement.height == a_view.height) {
				if (placement.modeIndex == a_view.modeIndex)
					return p;
				if (found == SIZE_MAX)
					found = p;
			}
		}
		return found;
	}

	void IndirectDraws::UpdateShadowCapability()
	{
		auto& i = *impl->shadowEngine;
		std::uint8_t phases = 0;
		if (DrawPipelines::Get().Enabled() && TicketUtilityShader() && i.SetupShadow()) {
			// The depth-stencil view's, not the typeless texture's.
			if (i.shadowTargetFormat == DXGI_FORMAT_UNKNOWN)
				if (auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer))
					if (auto* view = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].views[0]) {
						D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
						REX::W32::AsReal(view)->GetDesc(&desc);
						i.shadowTargetFormat = desc.Format;
					}
			// Before the placements' imports, since a later one would rebuild the graph mid-play.
			if (!i.occlusionPlaced)
				i.PlaceOcclusionMaps();
			if (i.shadowPlacements.empty())
				(void)i.BuildShadowPlacements();
			if (!i.shadowPlacements.empty() && i.shadowTargetFormat != DXGI_FORMAT_UNKNOWN) {
				const auto& phaseOfMode = Extensions::ShadowViewsSet().phaseOfMode;
				for (std::uint32_t m = 0; m < kFirstOcclusionMode; ++m)
					phases |= !i.readyStates[m].empty() ? phaseOfMode[m] : 0;
				for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
					phases |= !i.readyStates[OcclusionModeOf(v)].empty() && i.occlusion[v].dsvFormat != DXGI_FORMAT_UNKNOWN && Extensions::OcclusionOn(v) ?
					              phaseOfMode[OcclusionModeOf(v)] :
					              0;
			}
		}
		// For later builds and the scene lane's shadow lookups.
		auto& views = i.lastShadow;
		views.known = phases != 0;
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			views.modes[m] = phases && !i.readyStates[m].empty() && (!IsOcclusionMode(m) || Extensions::OcclusionOn(OcclusionOfMode(m)));
			views.rasterStates[m] = views.modes[m] ? i.readyStates[m] : ModeRasterStates{};
		}
		views.dsvFormat = i.shadowTargetFormat;
		i.shadowCapability.store(phases, std::memory_order_release);
	}

	std::uint8_t IndirectDraws::ShadowCapability() const
	{
		return impl->shadowEngine->shadowCapability.load(std::memory_order_acquire);
	}

	std::optional<WaitReason> IndirectDraws::PhaseWait(const SceneTables& a_tables, const Lookups& a_lookups, std::uint32_t a_slot, std::uint8_t a_phase) const
	{
		const auto& lookups = a_lookups;
		if (a_slot >= a_tables.objects.size() || a_slot >= a_tables.shadowTechnique.size())
			return WaitReason::ShadowPipelines;
		const auto& object = a_tables.objects[a_slot];
		if (object.geometryIndex >= a_tables.geometries.size())
			return WaitReason::ShadowPipelines;
		// It has no input until the buffers grow.
		if (!FitsScene(a_tables, a_slot, true))
			return WaitReason::PastShadowBuffers;
		// What the lookups were resolved for, not the render thread's states, which can be newer.
		const auto* inputs = static_cast<const ShadowLookupInputs*>(lookups.shadowInputs.get());
		if (!inputs)
			return WaitReason::ShadowPipelines;
		// Fade is culled on the GPU. As in BuildKeptShadow, each state of the object's class in the phase's modes needs its pipeline, and an
		// alpha-tested technique its diffuse.
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			if (Extensions::ShadowViewsSet().phaseOfMode[m] != a_phase || !inputs->modes[m])
				continue;
			const std::uint32_t technique = ModeTechnique(a_tables, m, a_slot);
			if (!technique)
				continue;
			const auto& states = inputs->rasterStates[m];
			if (states.empty())
				continue;
			const ShadowPipelineKey key{ BaseTechnique(a_tables, m, a_slot), (object.flags & kObjectTwoSided) ? kRasterTwoSided : 0u,
				VertexLayoutOf(a_tables.geometries[object.geometryIndex].vertexDesc) };
			const auto slot = lookups.shadowSlots.find(key);
			if (slot == lookups.shadowSlots.end())
				return WaitReason::ShadowPipelines;
			for (const std::uint32_t state : states)
				if (lookups.ShadowMapPipeline(m, state, slot->second) == Lookups::kNone)
					return WaitReason::ShadowPipelines;
			if (technique & 0x80) {
				auto* diffuse = a_slot < a_tables.shadowDiffuse.size() ? a_tables.shadowDiffuse[a_slot] : nullptr;
				const auto texture = diffuse ? lookups.shadowTextures.find(diffuse) : lookups.shadowTextures.end();
				if (texture == lookups.shadowTextures.end() || texture->second == Lookups::kNone)
					return WaitReason::ShadowDiffuse;
			}
		}
		return std::nullopt;
	}
}
