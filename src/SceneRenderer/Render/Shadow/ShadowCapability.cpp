// Shadow phase readiness on the render thread. It holds the rasterizer state catalog, the view placements and per-slot readiness.

#include "EngineFixes/ShadowmapCascadeRasterizerFix.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Shadow/ShadowEpochs.h"
#include "Snapshot/EngineReads.h"

#include <OpenRenderGraph/Host/HostOptions.h>

namespace SceneRenderer
{
	void ShadowEngine::BuildShadowCatalog()
	{
		// The engine's table is filled once the renderer is up; until then the catalog waits.
		auto& table = EngineRasterStates();
		std::vector<D3D11_RASTERIZER_DESC> engine, cascades;
		for (std::uint32_t bias = 0; bias < 12; ++bias) {
			// Use the cull mode 1 entry, else 0. Wireframe entries are skipped.
			// ShadowRasterStateId reports a depth clip it cannot express.
			auto* entry = table[0][1][bias][0] ? table[0][1][bias][0] : table[0][0][bias][0];
			if (!entry)
				continue;
			D3D11_RASTERIZER_DESC desc{};
			entry->GetDesc(&desc);
			if (desc.FillMode != D3D11_FILL_SOLID)
				continue;
			engine.push_back(desc);
			// Cascades draw with ShadowmapCascadeRasterizerFix's clones, each with its own bias.
			for (std::uint32_t cascade = 0; cascade < ShadowmapRasterizerFix::maxCascades; ++cascade) {
				auto clone = desc;
				ShadowmapRasterizerFix::CascadeRasterDesc(clone, cascade);
				cascades.push_back(clone);
			}
		}
		if (engine.empty())
			return;
		auto& pipelines = DrawPipelines::Get();
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			const std::uint32_t renderMode = IsOcclusionMode(m) ? kOcclusionRenderMode : kFirstShadowMode + m;
			auto& states = readyStates[m];
			const auto add = [&](const D3D11_RASTERIZER_DESC& a_desc) {
				if (const std::uint32_t id = pipelines.ShadowRasterStateId(a_desc, renderMode)) {
					states.Add(id, false);
					// Only the sun's views have the volumetric class.
					if (m == kSunShadowMode)
						states.Add(id, true);
				}
			};
			for (const auto& desc : engine)
				add(desc);
			if (m == kSunShadowMode)
				for (const auto& desc : cascades)
					add(desc);
		}
		shadowCatalogBuilt = true;
		logger::info("[DCLF] shadow rasterizer state catalog: {} states ({} engine entries, {} cascade clones); sun {}, paraboloid {}, occlusion {}",
			pipelines.ShadowRasterStateCount(), engine.size(), cascades.size(), readyStates[kSunShadowMode].All().size(), readyStates[kParabolicShadowMode].All().size(),
			readyStates[kFirstOcclusionMode].All().size());
	}

	namespace
	{
		/** @brief Whether a placement's casters clip at windows: a sun cascade's (target 0) or its volumetric copy's (target 2). */
		bool SunWindowClips(const Draws::ShadowViewLayout& a_placement)
		{
			return a_placement.modeIndex == kSunShadowMode && (a_placement.target == 0 || a_placement.target == 2);
		}
	}

	bool ShadowEngine::BuildShadowPlacements()
	{
		auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		auto* plain = renderer ? EngineRasterStates()[0][1][0][0] : nullptr;
		if (!plain)
			return false;
		// Cascade c draws into slice c with its clone. Every other view uses depth bias mode 0.
		const std::uint32_t plainState = EngineRasterStateId(0, 1, 0, 0, kFirstShadowMode + kSunShadowMode);
		(void)EngineRasterStateId(0, 1, 0, 0, kFirstShadowMode + kParabolicShadowMode);
		const std::uint32_t unclampedState = EngineRasterStateId(0, 1, 0, 0, kFirstShadowMode + kPlainShadowMode);
		const auto cascadeState = [&](std::uint32_t a_cascade) {
			D3D11_RASTERIZER_DESC desc{};
			plain->GetDesc(&desc);
			ShadowmapRasterizerFix::CascadeRasterDesc(desc, a_cascade);
			return DrawPipelines::Get().ShadowRasterStateId(desc, kFirstShadowMode + kSunShadowMode);
		};
		std::vector<ShadowViewLayout> placements;
		const auto add = [&](std::uint32_t a_mode, std::uint32_t a_target, std::uint32_t a_slice, std::uint32_t a_y, std::uint32_t a_width, std::uint32_t a_height,
							 std::uint32_t a_state) {
			placements.push_back({ kFirstShadowViewSlot + static_cast<std::uint32_t>(placements.size()), a_mode, a_target, a_slice, 0u, a_y, a_width, a_height, a_state });
		};
		using T = RE::RENDER_TARGETS_DEPTHSTENCIL;
		for (const auto [index, target] : { std::pair{ 0u, T::kSHADOWMAPS_ESRAM }, std::pair{ 1u, T::kSHADOWMAPS }, std::pair{ 2u, T::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM } }) {
			auto* texture = renderer->GetDepthStencilData().depthStencils[target].texture;
			if (!texture)
				continue;
			// Import before any view draws into it.
			(void)ImportShadowDepth(index, target);
			D3D11_TEXTURE2D_DESC desc{};
			REX::W32::AsReal(texture)->GetDesc(&desc);
			for (std::uint32_t slice = 0; slice < desc.ArraySize; ++slice) {
				if (index == 0) {
					add(kSunShadowMode, index, slice, 0, desc.Width, desc.Height, cascadeState(slice));
				} else if (index == 2) {
					add(kSunShadowMode, index, slice, 0, desc.Width, desc.Height, plainState);
				} else {
					// A spot light gets a clamped and a plain placement. Plain is for lights whose near clip leaves casters in front, as in Window Shadows Ultimate.
					// A point light's paraboloid pair takes the two halves.
					add(kSunShadowMode, index, slice, 0, desc.Width, desc.Height, plainState);
					add(kPlainShadowMode, index, slice, 0, desc.Width, desc.Height, unclampedState);
					add(kParabolicShadowMode, index, slice, 0, desc.Width, desc.Height / 2, plainState);
					add(kParabolicShadowMode, index, slice, desc.Height / 2, desc.Width, desc.Height / 2, plainState);
				}
			}
		}
		if (placements.empty() || !plainState || !unclampedState)
			return false;
		// The new placements start on the plain states.
		ApplyCasterStates({});
		shadowPlacements = std::move(placements);
		placementStates.clear();
		casterTwins.clear();
		twoSidedStates.clear();
		// Only a feature with caster clip textures ever clips, and only one with a culling rule stops the culling. Without them no twin exists.
		const bool clips = !Extensions::SunCasterClipIds().empty();
		const bool unculls = Extensions::HasCasterCullingRule();
		for (const auto& placement : shadowPlacements) {
			placementStates.push_back(placement.rasterState);
			auto twins = std::ranges::find_if(casterTwins,
				[&](const CasterStateTwins& a_twins) { return a_twins.mode == placement.modeIndex && a_twins.plain == placement.rasterState; });
			if (twins == casterTwins.end())
				twins = casterTwins.insert(twins, { .mode = placement.modeIndex, .plain = placement.rasterState });
			(clips && SunWindowClips(placement) ? twins->clipClasses : twins->others) |= placement.target == 2 ? 2u : 1u;
		}
		const auto unculledTwin = [&](std::uint32_t a_state) {
			const std::uint32_t twin = unculls && a_state ? DrawPipelines::Get().ShadowTwoSidedTwin(a_state) : 0u;
			// Modes share states.
			if (const std::pair entry{ twin, a_state }; twin && std::ranges::find(twoSidedStates, entry) == twoSidedStates.end())
				twoSidedStates.push_back(entry);
			return twin;
		};
		for (auto& twins : casterTwins) {
			twins.clip = twins.clipClasses ? DrawPipelines::Get().ShadowWindowClipTwin(twins.plain) : 0u;
			twins.unculled = unculledTwin(twins.plain);
			twins.clipUnculled = unculledTwin(twins.clip);
		}
		std::erase_if(casterTwins, [](const CasterStateTwins& a_twins) { return !a_twins.clip && !a_twins.unculled; });
		if (shadow)
			ShareDrawArgs(*shadow, shadowPlacements);
		// The next revision reserves the latch and slots for these placements.
		shadowHost.PostRevisionInputs();
		logger::info("[DCLF] shadow view placements: {} (slots {} to {})", shadowPlacements.size(), shadowPlacements.front().slot, shadowPlacements.back().slot);
		return true;
	}

	bool ShadowEngine::ApplyCasterStates(const CasterStates& a_states)
	{
		if (a_states == casterStates)
			return false;
		const auto before = std::exchange(casterStates, a_states);
		if (before.windowClip != a_states.windowClip || before.unculledReady != a_states.unculledReady)
			sunWindowReadyLogged = false;
		for (std::size_t p = 0; p < shadowPlacements.size(); ++p) {
			auto& placement = shadowPlacements[p];
			const auto twins = std::ranges::find_if(casterTwins,
				[&](const CasterStateTwins& a_twins) { return a_twins.mode == placement.modeIndex && a_twins.plain == placementStates[p]; });
			if (twins == casterTwins.end())
				continue;
			const bool clip = a_states.windowClip && twins->clip && SunWindowClips(placement);
			const std::uint32_t culled = clip ? twins->clip : twins->plain;
			const std::uint32_t unculled = clip ? twins->clipUnculled : twins->unculled;
			placement.rasterState = a_states.unculled && unculled ? unculled : culled;
		}
		// The catalog follows, so the shadow build makes and waits for the pipelines of the states the views draw with now. The unculled
		// twins join it beside the culled states, so a change between the two finds both built.
		std::string changed;
		for (const auto& twins : casterTwins) {
			auto& states = readyStates[twins.mode];
			std::uint32_t held = 0;
			for (const std::uint32_t state : { twins.plain, twins.clip, twins.unculled, twins.clipUnculled })
				held |= state ? states.Remove(state) : 0u;
			const auto add = [&](std::uint32_t a_state, std::uint32_t a_classes) {
				for (std::uint32_t c = 0; c < 2; ++c)
					if (a_state && (a_classes & (1u << c)))
						states.Add(a_state, c != 0);
			};
			const bool clip = a_states.windowClip && twins.clip;
			add(twins.plain, clip ? held & twins.others : held);
			if (clip)
				add(twins.clip, held & twins.clipClasses);
			if (a_states.unculledReady) {
				add(twins.unculled, held & (clip ? twins.others : twins.others | twins.clipClasses));
				if (clip)
					add(twins.clipUnculled, held & twins.clipClasses);
			}
			changed += fmt::format("{}{}", changed.empty() ? "" : ", ", twins.plain);
		}
		logger::info("[DCLF] the shadow views draw their casters {}{}{} (states {})", a_states.unculled ? "without culling" : "with the engine's culling",
			a_states.unculledReady && !a_states.unculled ? ", the unculled pipelines ready" : "", a_states.windowClip ? ", the sun's clipped at windows" : "", changed);
		shadowHost.PostRevisionInputs();
		return true;
	}

	std::uint32_t IndirectDraws::SunWindowCastersWaiting() const { return impl ? impl->shadowEngine->sunWindowWaits : 0u; }

	std::size_t ShadowEngine::PlacementOf(const PendingView& a_view) const
	{
		// Prefer the placement for the view's mode, since a light slice has two. Falling back to any placement is a defect.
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

	void ShadowEngine::NoteCapability(bool a_defect, std::string a_cause)
	{
		++capabilityStats.changes;
		if (a_defect) {
			++capabilityStats.defects;
			logger::warn("[DCLF] shadow capability changed: {} <- PHASES", a_cause);
		} else {
			logger::info("[DCLF] shadow capability: {}", a_cause);
		}
		capabilityStats.lastCause = std::move(a_cause);
	}

	void IndirectDraws::UpdateShadowCapability()
	{
		// Scene side only. The frame's shadow epochs read readyModes instead.
		auto& i = *impl->shadowEngine;
		std::uint8_t phases = 0;
		if (DrawPipelines::Get().Enabled() && TicketUtilityShader() && i.SetupShadow()) {
			if (!i.shadowCatalogBuilt) {
				i.BuildShadowCatalog();
				if (i.shadowCatalogBuilt) {
					// The pipelines' format is the depth-stencil view's, not the typeless texture's.
					if (auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer))
						if (auto* view = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].views[0]) {
							D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
							REX::W32::AsReal(view)->GetDesc(&desc);
							i.shadowTargetFormat = desc.Format;
						}
					// Caster modes are sun, spot (clamped) and point (paraboloid). No view uses the plain mode.
					i.readyModes[kSunShadowMode] = i.readyModes[kParabolicShadowMode] = true;
					i.NoteCapability(false, "the casters' modes and the catalog set up");
				}
			}
			// Before the placements' imports: a later one would rebuild the graph mid-play.
			if (i.shadowCatalogBuilt && !i.occlusionPlaced)
				i.PlaceOcclusionMaps();
			if (i.shadowCatalogBuilt && i.shadowPlacements.empty() && i.BuildShadowPlacements())
				i.NoteCapability(false, fmt::format("{} shadow view placements set up", i.shadowPlacements.size()));
			if (i.shadowCatalogBuilt && !i.shadowPlacements.empty() && i.shadowTargetFormat != DXGI_FORMAT_UNKNOWN) {
				const auto& phaseOfMode = Extensions::ShadowViewsSet().phaseOfMode;
				for (std::uint32_t m = 0; m < kFirstOcclusionMode; ++m)
					phases |= i.readyModes[m] ? phaseOfMode[m] : 0;
				for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
					phases |= i.readyModes[OcclusionModeOf(v)] && i.occlusion[v].dsvFormat != DXGI_FORMAT_UNKNOWN && Extensions::OcclusionOn(v) ?
					              phaseOfMode[OcclusionModeOf(v)] :
					              0;
			}
		}
		// The inputs that later builds and the scene lane's shadow lookups resolve against.
		auto& views = i.lastShadow;
		views.known = phases != 0;
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			views.modes[m] = phases && i.readyModes[m] && (!IsOcclusionMode(m) || Extensions::OcclusionOn(OcclusionOfMode(m)));
			views.rasterStates[m] = views.modes[m] ? i.readyStates[m] : ModeRasterStates{};
		}
		views.dsvFormat = i.shadowTargetFormat;
		i.shadowCapability.store(phases, std::memory_order_release);
	}

	std::uint8_t IndirectDraws::ShadowCapability() const
	{
		return impl->shadowEngine->shadowCapability.load(std::memory_order_acquire);
	}

	bool IndirectDraws::PhaseReady(const void* a_tables, const Lookups& a_lookups, std::uint32_t a_slot, std::uint8_t a_phase, std::uint32_t* a_why) const
	{
		auto no = [a_why](std::uint32_t a_reason) {
			if (a_why)
				*a_why = a_reason;
			return false;
		};
		const auto& tables = *static_cast<const SceneTables*>(a_tables);
		const auto& lookups = a_lookups;
		// A LodTechniques view's phase needs its slot's forward pipeline.
		if (a_phase & Extensions::Views().lodPhases)
			return impl->LodPhaseReady(a_phase, tables, a_slot) || no(8);
		if (a_slot >= tables.objects.size() || a_slot >= tables.shadowTechnique.size())
			return no(7);
		const auto& object = tables.objects[a_slot];
		if (object.geometryIndex >= tables.geometries.size())
			return no(7);
		// A slot past the scene buffers has no input until they grow.
		if (!FitsScene(&tables, a_slot, true))
			return no(12);
		// Use the lookups' immutable inputs, not the render thread's readyModes, which grow over time. With none yet, the caster waits.
		const auto* inputs = static_cast<const ShadowLookupInputs*>(lookups.shadowInputs.get());
		if (!inputs)
			return no(7);
		// Fade is culled on the GPU, so nothing waits for the engine's cull. As in BuildKeptShadow, each state of the object's class
		// in the phase's modes needs its pipeline, and an alpha-tested technique needs its diffuse imported.
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			if (Extensions::ShadowViewsSet().phaseOfMode[m] != a_phase || !inputs->modes[m])
				continue;
			const std::uint32_t technique = ModeTechnique(tables, m, a_slot);
			if (!technique)
				continue;
			const auto& states = inputs->rasterStates[m].Of(VolumetricClass(m, object.flags));
			if (states.empty())
				continue;
			const ShadowPipelineKey key{ BaseTechnique(tables, m, a_slot), (object.flags & kObjectTwoSided) ? kRasterTwoSided : 0u,
				VertexLayoutOf(tables.geometries[object.geometryIndex].vertexDesc) };
			const auto slot = lookups.shadowSlots.find(key);
			if (slot == lookups.shadowSlots.end())
				return no(7);
			for (const std::uint32_t state : states)
				if (lookups.ShadowMapPipeline(m, state, slot->second) == Lookups::kNone)
					return no(7);
			if (technique & 0x80) {
				auto* diffuse = a_slot < tables.shadowDiffuse.size() ? tables.shadowDiffuse[a_slot] : nullptr;
				const auto texture = diffuse ? lookups.shadowTextures.find(diffuse) : lookups.shadowTextures.end();
				if (texture == lookups.shadowTextures.end() || texture->second == Lookups::kNone)
					return no(13);
			}
		}
		return true;
	}
}
