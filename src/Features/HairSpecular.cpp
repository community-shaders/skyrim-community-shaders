#include "HairSpecular.h"

#include "../I18n/I18n.h"
#include "Utils/D3D.h"
#include "Utils/Serialize.h"
#include <DirectXTex.h>

#define I18N_KEY_PREFIX "feature.hair_specular."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HairSpecular::Settings,
	Enabled,
	HairGlossiness,
	SpecularMult,
	DiffuseMult,
	EnableTangentShift,
	PrimaryTangentShift,
	SecondaryTangentShift,
	HairSaturation,
	SpecularIndirectMult,
	DiffuseIndirectMult,
	BaseColorMult,
	Transmission,
	EnableSelfShadow,
	SelfShadowStrength,
	SelfShadowExponent,
	SelfShadowScale,
	HairMode)

void HairSpecular::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), (bool*)&settings.Enabled);
	ImGui::Combo(T(TKEY("hair_mode"), "Hair Mode"), (int*)&settings.HairMode, "Kajiya-Kay\0Marschner\0");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("hair_mode_tooltip"),
							  "Select the hair shading model to use.\n"
							  "Kajiya-Kay is an empirical model that simulates hair specular highlights.\n"
							  "Marschner is a more physically-based model that simulates hair light interaction.\n"
							  "Both models are anisotropic and support tangent-based shading.\n"
							  "Without self-shadowing, Marschner may look overly bright because of transmission.\n"));
	}
	ImGui::Spacing();
	ImGui::SliderFloat(T(TKEY("glossiness"), "Glossiness"), &settings.HairGlossiness, 0.0f, settings.HairMode == 0 ? 256.0f : 100.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("glossiness_tooltip"),
							  "Controls the glossiness of the hair.\n"
							  "Glossiness in Kajiya-Kay mode maps to the specular exponent.\n"
							  "In Marschner mode, it controls the roughness of the hair surface.\n"));
	}
	ImGui::SliderFloat(T(TKEY("specular_multiplier"), "Specular Multiplier"), &settings.SpecularMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("diffuse_multiplier"), "Diffuse Multiplier"), &settings.DiffuseMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("indirect_specular_multiplier"), "Indirect Specular Multiplier"), &settings.SpecularIndirectMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("indirect_diffuse_multiplier"), "Indirect Diffuse Multiplier"), &settings.DiffuseIndirectMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("hair_base_color_multiplier"), "Hair Base Color Multiplier"), &settings.BaseColorMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("hair_saturation"), "Hair Saturation"), &settings.HairSaturation, 0.0f, 5.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("transmission"), "Transmission"), &settings.Transmission, 0.0f, 1.0f, "%.2f");
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_tangent_shift"), "Enable Tangent Shift"), (bool*)&settings.EnableTangentShift);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tangent_shift_tooltip"),
							  "Enables the use of a tangent shift texture to vary specular highlights across hair strands.\n"
							  "Result may vary based on the hair model used.\n"));
	}
	if (settings.HairMode == 0) {
		ImGui::SliderFloat(T(TKEY("primary_tangent_shift"), "Primary Specular Tangent Shift"), &settings.PrimaryTangentShift, -1.0f, 1.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("secondary_tangent_shift"), "Secondary Specular Tangent Shift"), &settings.SecondaryTangentShift, -1.0f, 1.0f, "%.2f");
	}
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_self_shadow"), "Enable Screen-Space Self Shadow"), (bool*)&settings.EnableSelfShadow);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_self_shadow_tooltip"),
							  "Enables screen-space self-shadowing for hair.\n"
							  "Marschner hair model might have overly bright transmission without self-shadowing.\n"));
	}
	ImGui::SliderFloat(T(TKEY("self_shadow_strength"), "Self Shadow Strength"), &settings.SelfShadowStrength, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("self_shadow_exponent"), "Self Shadow Exponent"), &settings.SelfShadowExponent, 0.01f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("self_shadow_scale"), "Self Shadow Scale"), &settings.SelfShadowScale, 0.0f, 10.0f, "%.2f");
}

void HairSpecular::LoadSettings(json& o_json)
{
	settings = o_json;
	const Settings defaults{};
	settings.HairMode = std::min(settings.HairMode, 1u);
	settings.HairGlossiness = Util::ClampFinite(settings.HairGlossiness, defaults.HairGlossiness, 0.0f, 256.0f);
	settings.SelfShadowExponent = Util::ClampFinite(settings.SelfShadowExponent, defaults.SelfShadowExponent, 0.01f, 10.0f);
	settings.SelfShadowScale = Util::ClampFinite(settings.SelfShadowScale, defaults.SelfShadowScale, 0.0f, 10.0f);
}

void HairSpecular::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HairSpecular::RestoreDefaultSettings()
{
	settings = {};
}

void HairSpecular::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("Loading Hair Tangent Shift Texture...");
	{
		DirectX::ScratchImage image;
		try {
			std::filesystem::path path = "Data\\Shaders\\Hair\\TangentShift.dds";

			DX::ThrowIfFailed(LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		ID3D11Resource* pResource = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device,
				image.GetImages(), image.GetImageCount(),
				image.GetMetadata(), &pResource));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		texTangentShift = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pResource), "HairSpecular::TangentShift");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texTangentShift->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 10 }
		};
		texTangentShift->CreateSRV(srvDesc);
	}
}

void HairSpecular::Prepass()
{
	auto context = globals::d3d::context;

	if (texTangentShift) {
		ID3D11ShaderResourceView* srv = texTangentShift->srv.get();
		context->PSSetShaderResources(73, 1, &srv);
	}
}

void HairSpecular::PostPostLoad()
{
	Hooks::Install();
}

void HairSpecular::Hooks::BSLightingShaderProperty_PostLinkObject::thunk(RE::BSLightingShaderProperty* a_property, RE::NiStream& a_stream)
{
	func(a_property, a_stream);
	// Extra data is linked by now; the shader property's own flags pick the hair technique.
	if (!a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kHairTint))
		return;

	const auto* extra = a_property->GetExtraData(NormalFlowMarker);
	if (!extra)
		return;

	const auto* marker = netimmerse_cast<const RE::NiIntegerExtraData*>(extra);
	if (!marker) {
		logger::warn("[HairSpecular] {} has {} extra data that is not an NiIntegerExtraData", a_stream.inputFilePath, NormalFlowMarker);
		return;
	}
	if (marker->value != 0)
		a_property->flags.set(NormalFlowFlag);
}

#undef I18N_KEY_PREFIX