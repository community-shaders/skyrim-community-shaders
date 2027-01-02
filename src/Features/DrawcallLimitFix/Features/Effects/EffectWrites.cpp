// Reports effect controller updates and material rewrites to Core, on whichever thread runs the engine's update.

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <array>
#include <cstddef>
#include <cstring>

namespace DCLF::Features::Effects
{
	namespace
	{
		constexpr std::size_t kEffectBaseAlpha = 0x54;  // baseColor.alpha, read by the shading

		/** @brief The base colour and its scale. The shading reads the alpha, and a particle light the rest. */
		struct EffectColour
		{
			std::array<float, 4> lit{};  // the colour and its scale
			float alpha = 0.0f;
		};
		EffectColour EffectColourOf(const RE::BSShaderMaterial* a_material)
		{
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(a_material);  // lifetime-ok: the property the controller updates holds it
			if (!material)
				return {};
			const auto& colour = material->baseColor;
			return { { colour.red, colour.green, colour.blue, material->baseColorScale }, colour.alpha };
		}

		// The float controller (AE 108415) writes the colour's scale, the falloff, the alpha or a texture transform, the colour controller (AE 108432)
		// the colour's rgb. A frame patch owns all of them (kEffectFrameVariables and the texture transforms), so the material's record follows only a
		// swap and an alpha that crosses 1, which makes the object a blended one or an opaque one.
		// scratch[0] is the property, [1] the material, the rest the colour.
		void OnEffectController(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			static_assert(2 * sizeof(std::uintptr_t) + sizeof(EffectColour) <= SWF_SCRATCH_WORDS * sizeof(std::uintptr_t));
			if (SceneWriter::IsPre(a_event)) {
				auto* property = static_cast<RE::BSShaderProperty*>(SceneWriter::Arg<RE::NiTimeController*>(a_event, 0)->target);
				auto* material = property ? property->material : nullptr;
				const auto before = EffectColourOf(material);
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(property);
				a_scratch[1] = reinterpret_cast<std::uintptr_t>(material);
				std::memcpy(&a_scratch[2], &before, sizeof(before));
				return;
			}
			auto* property = reinterpret_cast<RE::BSShaderProperty*>(a_scratch[0]);  // lifetime-ok: the controller's target, across its own update
			if (!property)
				return;
			EffectColour before;
			std::memcpy(&before, &a_scratch[2], sizeof(before));
			// The old material of a swap is not read: the swap may have released it.
			const bool swapped = reinterpret_cast<std::uintptr_t>(property->material) != a_scratch[1];
			const auto after = swapped ? before : EffectColourOf(property->material);
			if (property->material && (swapped || (before.alpha < 1.0f) != (after.alpha < 1.0f)))
				Api::NoteMaterialWritten(property->material);
			if (swapped || after.alpha != before.alpha || (after.lit != before.lit && EffectLights(*property)))
				Api::NotePropertyShading(property);
		}

		// SetMaterialAlpha (slot 0x31, AE 106898) stores baseColor.alpha inline. Decal fades and BSShaderUtil::SetMaterialAlpha (an effect shader's
		// addons, any subtree fade) call it. scratch[0] is the material, [1] the alpha.
		void OnEffectSetMaterialAlpha(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = SceneWriter::Arg<RE::BSShaderProperty*>(a_event, 0);
			auto* material = property ? property->material : nullptr;
			std::uint32_t alpha = 0;
			if (material)
				std::memcpy(&alpha, reinterpret_cast<const std::byte*>(material) + kEffectBaseAlpha, sizeof(alpha));
			if (SceneWriter::IsPre(a_event)) {
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(material);
				a_scratch[1] = alpha;
				return;
			}
			if (!material)
				return;
			if (reinterpret_cast<std::uintptr_t>(material) == a_scratch[0] && alpha == a_scratch[1])
				return;
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] effect writes: first effect material alpha write");
			Api::NoteMaterialWritten(material);
			Api::NotePropertyShading(property);
		}

		// AE 107511 rewrites the material in place.
		void OnEffectCopyMembers(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			Api::NoteMaterialWritten(SceneWriter::Arg<RE::BSShaderMaterial*>(a_event, 0));
		}
	}

	void InstallWrites()
	{
		// Installed whatever the toggle.
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE, &OnEffectController);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_COLOR_CONTROLLER_UPDATE, &OnEffectController);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_MATERIAL_COPY_MEMBERS, &OnEffectCopyMembers, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_SET_MATERIAL_ALPHA, &OnEffectSetMaterialAlpha);
		logger::info("[DCLF] effect write hooks subscribed: the effect controllers, material and material alpha");
	}
}
