// The caster verdicts and the frame's shadow view list.

#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "Deferred.h"

#include "RE/B/BSShadowLight.h"

namespace SceneRenderer
{
	namespace
	{
		// Address Library ids.
		constexpr Engine::Offset kShadowFreeMask{ { 391715 }, { 513748 } };  // RenderShadowmap's free target slices
		constexpr Engine::Offset kVolumetricCopy{ { 391108 }, { 513334 } };  // 2 when the cascades take a volumetric lighting copy
		constexpr Engine::Offset kFocusTargetBase{ { 255253 }, { 305513 } };  // the focus views' first slice in target 4

		constexpr std::uint64_t Bit(std::uint32_t a_bit)
		{
			return std::uint64_t(1) << a_bit;
		}
	}

	const char* ShadowRejectName(ShadowReject a_reason)
	{
		constexpr const char* kNames[] = { "eligible", "not-lighting", "decl-0", "faded", "refraction", "alpha-blended", "decal-no-zwrite", "no-cast-shadows", "volumetric-only", "decal-point-light", "layer", "lod" };
		static_assert(std::size(kNames) == static_cast<std::size_t>(ShadowReject::Count));
		const auto index = static_cast<std::size_t>(a_reason);
		return index < std::size(kNames) ? kNames[index] : "?";
	}

	std::uint32_t UtilityShaderDecl(std::uint64_t a_flags)
	{
		// Port of BSLightingShaderProperty::DetermineUtilityShaderDecl (vtable 0x3D, AE 0x1414adf00), since the scene work calls no engine code.
		// It depends on the property's flags alone and is never 0.
		std::uint32_t decl = (a_flags & 0x1000) ? 0x2u : 0x1Au;
		if (a_flags & 0x2)
			decl |= 0x4;
		if (a_flags & 0x20'0000'0000ull)
			decl |= 0x1;
		if (a_flags & (0x4000ull | 0x4000'0000'0000ull))
			decl |= 0x20;
		if (a_flags & 0x2'0000'0000ull)
			decl |= 0x100;
		if (a_flags & 0x2'0000ull)
			decl |= 0x40;
		if (a_flags & 0x2000'0000'0000'0000ull)
			decl |= 1u << 26;
		return decl;
	}

	ShadowReject ShadowCasterReject(const SceneCapture::LeafView& a_leaf)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!lighting || !a_leaf.geometry)
			return ShadowReject::NotLighting;
		return ShadowCasterReject(lighting->flags, a_leaf.Type(), a_leaf.AlphaBlending(), lighting->materialAlpha);
	}

	ShadowReject ShadowCasterReject(std::uint64_t a_flags, std::uint8_t a_type, bool a_blended, float a_materialAlpha)
	{
		if (IsLodObject(a_flags, a_type) || IsLodLand(a_flags, a_type))
			return ShadowReject::Lod;
		const bool decal = (a_flags & (Bit(26) | Bit(27))) != 0;
		const bool decalLike = decal && (a_flags & Bit(18));
		if (decal && !(decalLike && (a_flags & Bit(32)) && a_blended))
			return decalLike ? ShadowReject::DecalNoZWrite : ShadowReject::DecalPointLight;
		// The fade node's share is the GPU's, since a shadow view drops a caster while its root fades.
		if (a_materialAlpha < 1.0f)
			return ShadowReject::Faded;
		if (a_flags & 0x8004ull)
			return ShadowReject::Refraction;
		if (a_blended && !decalLike)
			return ShadowReject::AlphaBlended;
		// ShadowCasterFlagFix drops a non-caster from every shadow map, whatever the shadow global.
		if (!(a_flags & Bit(9)))
			return ShadowReject::NoCastShadows;
		if (UtilityShaderDecl(a_flags) == 0)
			return ShadowReject::DeclZero;
		return ShadowReject::None;
	}

	bool CastsNoShadow(const SceneCapture::LeafView& a_leaf)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!lighting || !a_leaf.geometry)
			return false;
		const std::uint64_t flags = lighting->flags;
		if (IsLodObject(flags, a_leaf.Type()) || IsLodLand(flags, a_leaf.Type()))
			return true;  // Lod
		const bool blended = a_leaf.AlphaBlending();
		const bool decal = (flags & (Bit(26) | Bit(27))) != 0;
		const bool decalLike = decal && (flags & Bit(18));
		if (decal && !(decalLike && (flags & Bit(32)) && blended))
			return true;  // DecalNoZWrite, DecalPointLight
		if (flags & 0x8004ull)
			return true;  // Refraction
		if (blended && !decalLike)
			return true;  // AlphaBlended
		if (!(flags & Bit(9)))
			return true;  // NoCastShadows
		return UtilityShaderDecl(flags) == 0;
	}

	std::uint32_t ShadowUtilityTechnique(const SceneCapture::LeafView& a_leaf)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!lighting || !a_leaf.geometry)
			return 0;
		return ShadowUtilityTechnique(lighting->flags, a_leaf.AlphaTesting());
	}

	std::uint32_t ShadowUtilityTechnique(std::uint64_t a_flags, bool a_alphaTesting)
	{
		std::uint32_t technique = UtilityShaderDecl(a_flags);
		if (a_alphaTesting)
			technique |= 0x80;
		if (a_flags & (Bit(34) | Bit(63)))
			technique |= 0x8000000;
		if (a_flags & (Bit(26) | Bit(27)))
			technique |= 0x20080;
		return technique;
	}

	std::vector<std::uint32_t> AllShadowUtilityTechniques()
	{
		// One flag for each test in UtilityShaderDecl, ShadowUtilityTechnique and ShadowCasterReject. Where a test reads either of two
		// flags, one stands for both. Keep this list in step with those functions. kCastShadows is always set, since without it nothing casts.
		constexpr std::uint64_t kLodLandscape = Bit(33);
		constexpr std::uint64_t kTested[] = { 0x1000, 0x2, Bit(37), 0x4000'0000'0000ull, kLodLandscape, Bit(17), Bit(61), Bit(34), Bit(26), Bit(18), Bit(32),
			0x4, 0x8000 };
		constexpr std::uint32_t kCombinations = 1u << std::size(kTested);
		// The geometry types the LOD rules tell apart.
		constexpr std::uint8_t kTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kTriShape);
		constexpr std::uint8_t kSubIndexTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape);
		std::vector<std::uint32_t> techniques;
		for (std::uint32_t combination = 0; combination < kCombinations; ++combination) {
			std::uint64_t flags = Bit(9);
			for (std::size_t i = 0; i < std::size(kTested); ++i)
				if (combination & (1u << i))
					flags |= kTested[i];
			for (const std::uint8_t type : { kTriShape, kSubIndexTriShape }) {
				// Only terrain LOD chunks carry the LOD landscape flag, and they are BSTriShapes. So no caster has it.
				if ((flags & kLodLandscape) && type != kTriShape)
					continue;
				for (const bool blended : { false, true }) {
					// A faded caster is rejected, so only full alpha casts.
					const auto reject = ShadowCasterReject(flags, type, blended, 1.0f);
					if (reject != ShadowReject::None && reject != ShadowReject::VolumetricOnly)
						continue;
					for (const bool alphaTesting : { false, true })
						techniques.push_back(ShadowUtilityTechnique(flags, alphaTesting));
				}
			}
		}
		std::ranges::sort(techniques);
		const auto [first, last] = std::ranges::unique(techniques);
		techniques.erase(first, last);
		return techniques;
	}

	std::uint32_t ShadowModeBits(std::uint32_t a_renderMode)
	{
		switch (a_renderMode) {
		case 0xC: return 0x2000;  // RenderDepth, the main Z-prepass
		case 0xE: return 0xC000;
		case 0xF: return 0x14000;
		default: return 0x4000;
		}
	}

	static_assert(Extensions::kShadowViewKinds == ShadowViews::kKindCount && static_cast<std::size_t>(ShadowViews::Kind::Directional) == 0 &&
				  static_cast<std::size_t>(ShadowViews::Kind::Frustum) == 1 && static_cast<std::size_t>(ShadowViews::Kind::Parabolic) == 2 &&
				  static_cast<std::size_t>(ShadowViews::Kind::Other) == 3);

	const char* ShadowViews::KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::Directional: return "dir";
		case Kind::Frustum: return "spot";
		case Kind::Parabolic: return "point";
		default: return "other";
		}
	}

	namespace
	{
		ShadowViews& RenderViews()
		{
			static ShadowViews views;
			return views;
		}
	}

	ShadowViews& ShadowViews::Get()
	{
		static ShadowViews gameViews;
		return Scene::FrameView::InGameHalf() ? gameViews : RenderViews();
	}

	const ShadowViews& ShadowViews::Rendered()
	{
		return RenderViews();
	}

	LightSlotFrame& ShadowViews::LightSlots()
	{
		static LightSlotFrame frame;
		return frame;
	}

	void ShadowViews::Clear()
	{
		views.clear();
		captures.clear();
		accumulatorToView.clear();
		valid = false;
		candidates = 0;
		unrecorded = false;
	}

	void ShadowViews::AdoptList(const ShadowViews& a_list)
	{
		views = a_list.views;
		captures.assign(views.size(), 0);
		accumulatorToView = a_list.accumulatorToView;
		valid = a_list.valid;
		candidates = 0;
		unrecorded = false;
		drawable = true;
		for (auto& view : views)
			view.covered = view.drawn = false;
	}

	void ShadowViews::NoteDrawn(std::uint32_t a_id)
	{
		if (a_id < views.size())
			views[a_id].drawn = true;
	}

	void ShadowViews::CoverAdopted()
	{
		// DCLF's views are its candidates within the slots its buffers hold. On a frame whose views are not DCLF's, none is covered.
		const auto& shadowViews = Extensions::ShadowViewsSet();
		for (auto& view : views) {
			const auto source = shadowViews.sourceOf[static_cast<std::size_t>(view.kind)][view.focus ? 1 : 0];
			const bool candidate = !view.dropped && view.renderMode >= kFirstShadowMode && view.renderMode < kFirstShadowMode + kShadowModes &&
			                       (source == Api::ShadowSource::Count || shadowViews.sources[static_cast<std::size_t>(source)].registered);
			const bool wouldCover = candidate && candidates < viewCapacity;
			view.covered = wouldCover && drawable;
			unrecorded = unrecorded || (wouldCover && !drawable);
			candidates += candidate ? 1u : 0u;
		}
	}

	void ShadowViews::AddLightViews(RE::BSShadowLight& a_light, std::uint32_t a_lightIndex, std::uint32_t a_focusCount)
	{
		auto* light = &a_light;
		const std::uint32_t lightIndex = a_lightIndex;
		const Kind kind = light->GetIsDirectionalLight() ? Kind::Directional :
		                  light->GetIsFrustumLight()     ? Kind::Frustum :
		                  light->GetIsParabolicLight()   ? Kind::Parabolic :
		                                                   Kind::Other;
		auto& data = light->GetRuntimeData();
		const auto add = [&](const RE::BSShadowLight::ShadowmapDescriptor& a_descriptor, std::uint32_t a_index, bool a_focus) {
			View view;
			view.light = light;
			view.lightIndex = lightIndex;
			view.kind = kind;
			view.descriptor = a_index;
			view.focus = a_focus;
			auto* accumulator = a_descriptor.shaderAccumulator.get();
			view.accumulator = accumulator;
			const auto* accumulatorData = accumulator ? &accumulator->GetRuntimeData() : nullptr;
			// The selection made every focus descriptor's accumulator before the list is built (PrepareFocusAccumulators).
			view.renderMode = accumulatorData ? static_cast<std::uint32_t>(accumulatorData->renderMode) : 0u;
			view.renderTarget = static_cast<std::uint32_t>(a_descriptor.renderTarget);
			view.slice = a_descriptor.shadowmapIndex;
			static_assert(sizeof(a_descriptor.port) == sizeof(Port));
			std::memcpy(&view.port, &a_descriptor.port, sizeof(view.port));
			view.clear = a_descriptor.clearRenderTarget;
			view.enabled = a_descriptor.isEnabled;
			const auto id = static_cast<std::uint32_t>(views.size());
			if (accumulator)
				accumulatorToView.try_emplace(accumulator, id);
			views.push_back(view);
		};
		for (std::uint32_t d = 0; d < data.shadowmapDescriptors.size(); ++d)
			add(data.shadowmapDescriptors[d], d, false);
		// Render draws focus descriptors 0..count-1.
		for (std::uint32_t d = 0; d < a_focusCount; ++d)
			add(data.focusShadowmapDescriptors[d], d, true);
	}

	void ShadowViews::DropLight(const RE::BSShadowLight* a_light)
	{
		for (auto& view : views)
			if (view.light == a_light)
				view.dropped = true;
	}

	void ShadowViews::MoveSlice(const RE::BSShadowLight* a_light, std::uint32_t a_from, std::uint32_t a_to)
	{
		for (auto& view : views)
			if (view.light == a_light && !view.focus && view.drawTarget == static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS) &&
				view.drawSlice == a_from)
				view.drawSlice = a_to;
	}

	void ShadowViews::Rebuild()
	{
		Clear();
		// The lights in the order they are drawn. If no selection ran this frame there are no views.
		const auto* selection = LightSlots().Current(Scene::FrameView::Get().SceneStep());
		if (!selection)
			return;
		std::uint32_t lightIndex = 0;
		std::vector<const RE::BSShadowLight*> focusAdded;
		for (const auto* selected : selection->slots) {
			auto* light = const_cast<RE::BSShadowLight*>(selected);
			if (!light) {
				++lightIndex;
				continue;
			}
			const bool focusHost = std::find(selection->focusHosts.begin(), selection->focusHosts.end(), light) != selection->focusHosts.end() &&
			                       std::find(focusAdded.begin(), focusAdded.end(), light) == focusAdded.end();
			if (focusHost)
				focusAdded.push_back(light);
			AddLightViews(*light, lightIndex, focusHost ? selection->focusCount : 0u);
			++lightIndex;
		}
		PredictTargets();
		captures.assign(views.size(), 0);
		valid = true;
	}

	void ShadowViews::PredictTargets()
	{
		// Predict the engine's targets. Cascades go to target 2 at their index, after the volumetric copy (target 3) when 0x142033498 is 2.
		// Focus views go to target 4. A descriptor with target -1 gets target 4 and the free mask's lowest bit (RenderShadowmap 0x1414f0cf0).
		// RenderShadowmap binds only for a descriptor that clears, so a point light's hemisphere 1 draws into hemisphere 0's slice.
		using T = RE::RENDER_TARGETS_DEPTHSTENCIL;
		const auto base = REL::Module::get().base();
		std::uint32_t freeMask = *reinterpret_cast<const std::uint32_t*>(base + kShadowFreeMask);
		const bool volumetric = *reinterpret_cast<const std::uint32_t*>(base + kVolumetricCopy) == 2;
		const std::uint32_t focusBase = *reinterpret_cast<const std::uint32_t*>(base + kFocusTargetBase);
		ankerl::unordered_dense::map<const RE::BSShadowLight*, std::uint32_t> firstTarget;
		ankerl::unordered_dense::map<const void*, std::pair<std::uint32_t, std::uint32_t>> given;
		// The target and slice the last clearing draw bound.
		bool bound = false;
		std::uint32_t boundTarget = 0, boundSlice = 0;
		// A light's views repeat per slot it takes, but the engine renders them once, at the first.
		ankerl::unordered_dense::map<const RE::BSShadowLight*, std::uint32_t> firstSlot;
		bool repeat = false;
		const auto draw = [&](View& a_view, bool a_clear) {
			if (repeat)
				return;
			if (!a_clear && bound) {
				a_view.drawTarget = boundTarget;
				a_view.drawSlice = boundSlice;
			}
			bound = true;
			boundTarget = a_view.drawTarget;
			boundSlice = a_view.drawSlice;
		};
		for (auto& view : views) {
			repeat = firstSlot.try_emplace(view.light, view.lightIndex).first->second != view.lightIndex;
			auto& data = const_cast<RE::BSShadowLight*>(view.light)->GetRuntimeData();
			if (view.focus) {
				view.drawTarget = static_cast<std::uint32_t>(T::kSHADOWMAPS);
				view.drawSlice = focusBase + view.descriptor;
				draw(view, true);
				continue;
			}
			if (view.descriptor >= data.shadowmapDescriptors.size())
				continue;
			const auto& descriptor = data.shadowmapDescriptors[view.descriptor];
			if (view.kind == Kind::Directional) {
				view.drawTarget = static_cast<std::uint32_t>(T::kSHADOWMAPS_ESRAM);
				view.drawSlice = view.descriptor;
				view.volumetricCopy = volumetric;
				draw(view, descriptor.clearRenderTarget);
				continue;
			}
			if (view.kind == Kind::Parabolic && view.descriptor == 1) {
				const auto it = firstTarget.find(view.light);
				view.drawTarget = it != firstTarget.end() ? it->second : static_cast<std::uint32_t>(descriptor.renderTarget);
				view.drawSlice = descriptor.shadowmapIndex;
				draw(view, descriptor.clearRenderTarget);
				continue;
			}
			if (const auto it = given.find(&descriptor); it != given.end()) {
				view.drawTarget = it->second.first;
				view.drawSlice = it->second.second;
			} else if (static_cast<std::int32_t>(descriptor.renderTarget) != -1) {
				view.drawTarget = static_cast<std::uint32_t>(descriptor.renderTarget);
				view.drawSlice = descriptor.shadowmapIndex;
			} else {
				std::uint32_t slice = 0;
				if (freeMask) {
					slice = static_cast<std::uint32_t>(std::countr_zero(freeMask));
					freeMask &= ~(1u << slice);
				}
				view.drawTarget = static_cast<std::uint32_t>(T::kSHADOWMAPS);
				view.drawSlice = slice;
				given.emplace(&descriptor, std::make_pair(view.drawTarget, slice));
			}
			if (view.descriptor == 0)
				firstTarget.try_emplace(view.light, view.drawTarget);
			draw(view, descriptor.clearRenderTarget);
		}
	}

	std::uint32_t ShadowViews::ViewOfAccumulator(const void* a_accumulator) const
	{
		const auto it = accumulatorToView.find(a_accumulator);
		return it == accumulatorToView.end() ? ~0u : it->second;
	}
}
