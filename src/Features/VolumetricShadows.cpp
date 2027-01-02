#include "VolumetricShadows.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "Utils/GameThread.h"
#include "Utils/UI.h"
#include "VolumetricShadows/VolumetricShadowsPasses.h"

#define I18N_KEY_PREFIX "feature.volumetric_shadows."

namespace
{
	/**
	 * @brief The engine's focus target limit (AE 414621, SE 527699). A CRT initializer copies iNumFocusShadow:Display here before WinMain,
	 * so the INI setting is never read again. The focus target loop (AE 36589, SE 35583, on the game thread) adds at most this many
	 * targets each frame, and every focus shadow reader goes by their count.
	 */
	std::uint32_t& FocusTargetLimit()
	{
		static REL::Relocation<std::uint32_t*> limit{ REL::RelocationID(527699, 414621) };
		return *limit.get();
	}
}

void VolumetricShadows::SetupResources()
{
	VolumetricShadowsPasses::Get().Setup();
}

void VolumetricShadows::DrawSettings()
{
	if (ImGui::Checkbox(T(TKEY("focus_shadows"), "Focus Shadows"), &settings.FocusShadows))
		ApplyFocusShadows();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("focus_shadows_tooltip"),
							  "Gives the player and nearby actors their own high-resolution shadow maps, so their shadows stay sharp.\n"
							  "When off, they cast shadows from the regular shadow maps only. Applies immediately."));
	}
}

void VolumetricShadows::LoadSettings(json& o_json)
{
	settings = {};
	if (o_json.is_object())
		if (const auto it = o_json.find("FocusShadows"); it != o_json.end() && it->is_boolean())
			settings.FocusShadows = it->get<bool>();
	ApplyFocusShadows();
}

void VolumetricShadows::SaveSettings(json& o_json)
{
	o_json["FocusShadows"] = settings.FocusShadows;
}

void VolumetricShadows::RestoreDefaultSettings()
{
	settings = {};
	ApplyFocusShadows();
}

void VolumetricShadows::DataLoaded()
{
	engineFocusLimit = FocusTargetLimit();
	logger::info("[VolumetricShadows] engine focus target limit {}, focus shadows {}", *engineFocusLimit, settings.FocusShadows ? "on" : "off");
	ApplyFocusShadows();
}

void VolumetricShadows::ApplyFocusShadows() const
{
	if (!engineFocusLimit)
		return;
	const std::uint32_t limit = settings.FocusShadows ? *engineFocusLimit : 0u;
	GameThread::Write("Volumetric Shadows: the focus target limit", [limit] { FocusTargetLimit() = limit; });
}

struct CreateDepthStencil_VolumetricLighting
{
	static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
	{
		RE::BSGraphics::DepthStencilTargetProperties properties = *a_properties;
		a_properties->height = 1024;
		a_properties->width = 1024;
		func(This, a_target, &properties);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void VolumetricShadows::PostPostLoad()
{
	stl::write_thunk_call<CreateDepthStencil_VolumetricLighting>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x9DC, 0x9DC));
}

bool VolumetricShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

#undef I18N_KEY_PREFIX
