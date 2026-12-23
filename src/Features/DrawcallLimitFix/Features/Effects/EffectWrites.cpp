// Hooks for effect controller updates and effect material rewrites. Each write is reported to Core so it can recapture the material
// or resample the shading. Runs on whichever thread runs the engine's update.

#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/MaterialWrites.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "RenderGraph/Fatal.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <vector>

namespace DCLF::Features::Effects
{
	namespace
	{
		// The controller's type field at +0x50 says which member it writes.
		std::uint32_t ControllerType(const RE::NiTimeController* a_controller)
		{
			return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(a_controller) + 0x50);
		}

		// What an effect controller can write in BSEffectShaderMaterial: the texture transforms, the falloff, the base colour, and past the
		// textures the base colour's scale at +0x6C (the float controller's type 0, "Emissive Multiple").
		constexpr std::size_t kEffectWrittenFirst = 0x0c, kEffectWrittenEnd = 0x70;
		constexpr std::size_t kEffectBaseAlpha = 0x54;  // baseColor.alpha, read by the shading
		using EffectWritten = std::array<std::byte, kEffectWrittenEnd - kEffectWrittenFirst>;
		EffectWritten EffectWrittenOf(const RE::BSShaderMaterial* a_material)
		{
			EffectWritten out{};
			if (a_material)
				std::memcpy(out.data(), reinterpret_cast<const std::byte*>(a_material) + kEffectWrittenFirst, out.size());
			return out;
		}
		// The base colour and its scale (+0x6c, past the bytes above), which a particle light follows.
		std::array<float, 4> EffectColourOf(const RE::BSShaderMaterial* a_material)
		{
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(a_material);  // lifetime-ok: the property the controller updates holds it
			if (!material)
				return {};
			return { material->baseColor.red, material->baseColor.green, material->baseColor.blue, material->baseColorScale };
		}
		// Kept on a per-thread stack because updates can nest and the bytes outgrow the event's scratch.
		struct Update
		{
			RE::BSShaderProperty* property;
			RE::BSShaderMaterial* material;
			EffectWritten before;
			bool propertyColour;
			bool captured;  // the Effect class was on at PRE
			std::array<float, 4> colour;
		};
		thread_local std::vector<Update> updates;

		// A colour controller of any other type writes a property colour (table 0x1435ef2e8), so the shading is resampled.
		void EffectControllerUpdate(const SWF_EventHeader* a_event, bool a_propertyColour)
		{
			if (SceneWriter::IsPre(a_event)) {
				// No effect record exists while the toggle is off, so nothing is captured.
				auto* controller = SceneWriter::Arg<RE::NiTimeController*>(a_event, 0);
				auto* property = static_cast<RE::BSShaderProperty*>(controller->target);
				auto* material = property ? property->material : nullptr;
				const bool captured = Extensions::ObjectClassOn(Api::ObjectClass::Effect);
				updates.push_back({ property, material, captured ? EffectWrittenOf(material) : EffectWritten{}, a_propertyColour, captured,
					captured ? EffectColourOf(material) : std::array<float, 4>{} });
				return;
			}
			const Update update = updates.back();
			updates.pop_back();
			auto* property = update.property;
			auto* material = update.material;
			if (!update.captured || !property)
				return;
			// Bytes a feature patches every frame belong to the frame, not the record, so a write confined to them captures nothing.
			// A swapped material is always captured, and the old one is not read: the swap may have released it.
			const auto& before = update.before;
			const bool swapped = property->material != material;
			if (swapped)
				material = nullptr;
			const auto after = material ? EffectWrittenOf(material) : EffectWritten{};
			const bool moved = material && (Extensions::FrameVSVariablePatched() ?
												   Extensions::DifferOutsideFrameSpans(kMaterialKindEffect, before.data(), after.data(), kEffectWrittenFirst, kEffectWrittenEnd) :
												   std::memcmp(after.data(), before.data(), after.size()) != 0);
			if ((swapped || moved) && property->material)
				Api::NoteMaterialWritten(property->material);
			// The shading reads only the base colour's alpha from these bytes, and the whole colour with its scale for an effect that lights.
			const auto alpha = kEffectBaseAlpha - kEffectWrittenFirst;
			if (swapped || update.propertyColour || (material && std::memcmp(after.data() + alpha, before.data() + alpha, sizeof(float)) != 0) ||
				(material && EffectColourOf(material) != update.colour && EffectLights(*property)))
				Api::NotePropertyShading(property);
		}

		void OnEffectFloatController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			EffectControllerUpdate(a_event, false);
		}

		void OnEffectColorController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			EffectControllerUpdate(a_event, SceneWriter::IsPre(a_event) && ControllerType(SceneWriter::Arg<RE::NiTimeController*>(a_event, 0)) != 0);
		}

		// BSEffectShaderProperty::SetMaterialAlpha (slot 0x31, AE 106898) stores baseColor.alpha (+0x54) inline. Decal fades and
		// BSShaderUtil::SetMaterialAlpha (an effect shader's addons, any subtree fade) call it. scratch[0] is the material, [1] the alpha.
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
			if (!material || !Extensions::ObjectClassOn(Api::ObjectClass::Effect))
				return;
			if (reinterpret_cast<std::uintptr_t>(material) == a_scratch[0] && alpha == a_scratch[1])
				return;
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] effect writes: first effect material alpha write");
			Api::NoteMaterialWritten(material);
			Api::NotePropertyShading(property);
		}

		// BSEffectShaderMaterial::CopyMembers (0x1414e9cf0) rewrites the material in place.
		void OnEffectCopyMembers(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			Api::NoteMaterialWritten(SceneWriter::Arg<RE::BSShaderMaterial*>(a_event, 0));
		}
	}

	void InstallWrites()
	{
		// Installed whatever the toggle.
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE, &OnEffectFloatController);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_COLOR_CONTROLLER_UPDATE, &OnEffectColorController);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_MATERIAL_COPY_MEMBERS, &OnEffectCopyMembers, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_SET_MATERIAL_ALPHA, &OnEffectSetMaterialAlpha);
		logger::info("[DCLF] effect write hooks subscribed: the effect controllers, material and material alpha");
	}
}
