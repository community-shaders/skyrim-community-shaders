#include "SubsurfaceScattering.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "../I18n/I18n.h"
#include "Features/SubsurfaceScattering/SubsurfaceScatteringPasses.h"
#include "ShaderCache.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.sss."

SubsurfaceScattering::SubsurfaceScattering()
{
	CS_BIND_SETTINGS("SubsurfaceScattering", settings, EnableCharacterLighting, CharacterLightingStrength, SSMode);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(SubsurfaceScattering::DiffusionProfile,
	BlurRadius, Thickness, Strength, Falloff)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SubsurfaceScattering::Settings,
	EnableCharacterLighting,
	CharacterLightingStrength,
	SSMode,
	ScatterMode,
	BaseProfile,
	HumanProfile,
	BurleySamples,
	MeanFreePathBase,
	MeanFreePathHuman)

void SubsurfaceScattering::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable_character_lighting"), "Enable Character Lighting"), settings.EnableCharacterLighting);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_character_lighting_tooltip"), "Vanilla feature."));
	}
	if (settings.EnableCharacterLighting.Get()) {
		Util::SliderFloat(T(TKEY("strength"), "Strength"), settings.CharacterLightingStrength, 0, 5, "%.2f");
	}

	Util::RadioButton(T(TKEY("separable_sss"), "Separable SSS"), settings.SSMode, 0);
	ImGui::SameLine();
	Util::RadioButton(T(TKEY("burley"), "Burley"), settings.SSMode, 1);

	if (settings.SSMode.Get() == 0) {
		ImGui::Spacing();
		ImGui::Text("%s", T(TKEY("albedo_handling"), "Albedo Handling"));
		ImGui::RadioButton(T(TKEY("pre_scatter"), "Pre-scatter"), &settings.ScatterMode, kPreScatter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("pre_scatter_tooltip"), "Blur the lit color directly. Fastest, but blurs albedo texture detail along with lighting."));
		}
		ImGui::SameLine();
		ImGui::RadioButton(T(TKEY("post_scatter"), "Post-scatter"), &settings.ScatterMode, kPostScatter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("post_scatter_tooltip"), "Divide out albedo, blur the irradiance, multiply albedo back. Preserves texture detail."));
		}
		ImGui::SameLine();
		ImGui::RadioButton(T(TKEY("pre_and_post_scatter"), "Pre and Post"), &settings.ScatterMode, kPreAndPostScatter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("pre_and_post_scatter_tooltip"), "Split albedo across the blur using sqrt(albedo) on each side. A physically motivated middle ground."));
		}
	}

	if (settings.SSMode.Get() == 0) {
		ImGui::SeparatorText(T(TKEY("base_profile"), "Base Profile"));
		ImGui::PushID("BaseProfile");
		ImGui::SliderFloat(T(TKEY("blur_radius"), "Blur Radius"), &settings.BaseProfile.BlurRadius, 0, 3, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("blur_radius_tooltip"), "Blur radius."));
		}

		ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.BaseProfile.Thickness, 0, 3, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("thickness_tooltip"), "Blur radius relative to depth."));
		}

		updateKernels |= ImGui::ColorEdit3(T(TKEY("strength"), "Strength"), (float*)&settings.BaseProfile.Strength);
		updateKernels |= ImGui::ColorEdit3(T(TKEY("falloff"), "Falloff"), (float*)&settings.BaseProfile.Falloff);
		ImGui::PopID();

		ImGui::SeparatorText(T(TKEY("human_profile"), "Human Profile"));
		ImGui::PushID("HumanProfile");
		ImGui::SliderFloat(T(TKEY("blur_radius"), "Blur Radius"), &settings.HumanProfile.BlurRadius, 0, 3, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("blur_radius_tooltip"), "Blur radius."));
		}

		ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.HumanProfile.Thickness, 0, 3, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("thickness_tooltip"), "Blur radius relative to depth."));
		}

		updateKernels |= ImGui::ColorEdit3(T(TKEY("strength"), "Strength"), (float*)&settings.HumanProfile.Strength);
		updateKernels |= ImGui::ColorEdit3(T(TKEY("falloff"), "Falloff"), (float*)&settings.HumanProfile.Falloff);
		ImGui::PopID();
	} else if (settings.SSMode.Get() == 1) {
		ImGui::SliderInt(T(TKEY("burley_samples"), "Burley Samples"), (int*)&settings.BurleySamples, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SeparatorText(T(TKEY("base_profile"), "Base Profile"));
		ImGui::PushID("BaseProfile");
		ImGui::ColorEdit3(T(TKEY("mean_free_path_color"), "Mean Free Path Color"), (float*)&settings.MeanFreePathBase);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mean_free_path_color_tooltip"), "Controls how far light goes into the subsurface in the red, green, and blue channel. It is scaled by the Mean Free Path Distance."));
		}
		ImGui::SliderFloat(T(TKEY("mean_free_path_distance"), "Mean Free Path Distance"), &settings.MeanFreePathBase.w, 0.01f, 10.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mean_free_path_distance_tooltip"), "Controls the distance that Mean Free Path Color goes into subsurface."));
		}
		ImGui::PopID();

		ImGui::SeparatorText(T(TKEY("human_profile"), "Human Profile"));
		ImGui::PushID("HumanProfile");
		ImGui::ColorEdit3(T(TKEY("mean_free_path_color"), "Mean Free Path Color"), (float*)&settings.MeanFreePathHuman);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mean_free_path_color_tooltip"), "Controls how far light goes into the subsurface in the red, green, and blue channel. It is scaled by the Mean Free Path Distance."));
		}
		ImGui::SliderFloat(T(TKEY("mean_free_path_distance"), "Mean Free Path Distance"), &settings.MeanFreePathHuman.w, 0.01f, 10.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mean_free_path_distance_tooltip"), "Controls the distance that Mean Free Path Color goes into subsurface."));
		}
		ImGui::PopID();
	}
}

float3 SubsurfaceScattering::Gaussian(DiffusionProfile& a_profile, float variance, float r)
{
	/**
     * We use a falloff to modulate the shape of the profile. Big falloffs
     * spreads the shape making it wider, while small falloffs make it
     * narrower.
     */
	float falloff[3] = { a_profile.Falloff.x, a_profile.Falloff.y, a_profile.Falloff.z };
	float g[3];
	for (int i = 0; i < 3; i++) {
		float rr = r / (0.001f + falloff[i]);
		g[i] = exp((-(rr * rr)) / (2.0f * variance)) / (2.0f * 3.14f * variance);
	}
	return float3(g[0], g[1], g[2]);
}

float3 SubsurfaceScattering::Profile(DiffusionProfile& a_profile, float r)
{
	/**
     * We used the red channel of the original skin profile defined in
     * [d'Eon07] for all three channels. We noticed it can be used for green
     * and blue channels (scaled using the falloff parameter) without
     * introducing noticeable differences and allowing for total control over
     * the profile. For example, it allows to create blue SSS gradients, which
     * could be useful in case of rendering blue creatures.
     */
	return  // 0.233f * gaussian(0.0064f, r) + /* We consider this one to be directly bounced light, accounted by the strength parameter (see @STRENGTH) */
		0.100f * Gaussian(a_profile, 0.0484f, r) +
		0.118f * Gaussian(a_profile, 0.187f, r) +
		0.113f * Gaussian(a_profile, 0.567f, r) +
		0.358f * Gaussian(a_profile, 1.99f, r) +
		0.078f * Gaussian(a_profile, 7.41f, r);
}

void SubsurfaceScattering::CalculateKernel(DiffusionProfile& a_profile, Kernel& kernel)
{
	uint nSamples = SSSS_N_SAMPLES;

	const float RANGE = kKernelRange;
	const float EXPONENT = 2.0f;

	// Calculate the offsets:
	float step = 2.0f * RANGE / (nSamples - 1);
	for (uint i = 0; i < nSamples; i++) {
		float o = -RANGE + float(i) * step;
		float sign = o < 0.0f ? -1.0f : 1.0f;
		kernel.Sample[i].w = RANGE * sign * abs(pow(o, EXPONENT)) / pow(RANGE, EXPONENT);
	}

	// Calculate the weights:
	for (uint i = 0; i < nSamples; i++) {
		float w0 = i > 0 ? abs(kernel.Sample[i].w - kernel.Sample[i - 1].w) : 0.0f;
		float w1 = i < nSamples - 1 ? abs(kernel.Sample[i].w - kernel.Sample[i + 1].w) : 0.0f;
		float area = (w0 + w1) / 2.0f;
		float3 t = area * Profile(a_profile, kernel.Sample[i].w);
		kernel.Sample[i].x = t.x;
		kernel.Sample[i].y = t.y;
		kernel.Sample[i].z = t.z;
	}

	// We want the offset 0.0 to come first:
	float4 t = kernel.Sample[nSamples / 2];
	for (uint i = nSamples / 2; i > 0; i--)
		kernel.Sample[i] = kernel.Sample[i - 1];
	kernel.Sample[0] = t;

	// Calculate the sum of the weights, we will need to normalize them below:
	float3 sum = float3(0.0f, 0.0f, 0.0f);
	for (uint i = 0; i < nSamples; i++)
		sum += float3(kernel.Sample[i]);

	// Normalize the weights:
	for (uint i = 0; i < nSamples; i++) {
		kernel.Sample[i].x /= sum.x;
		kernel.Sample[i].y /= sum.y;
		kernel.Sample[i].z /= sum.z;
	}

	// Tweak them using the desired strength. The first one is:
	//     lerp(1.0, kernel[0].rgb, strength)
	kernel.Sample[0].x = (1.0f - a_profile.Strength.x) * 1.0f + a_profile.Strength.x * kernel.Sample[0].x;
	kernel.Sample[0].y = (1.0f - a_profile.Strength.y) * 1.0f + a_profile.Strength.y * kernel.Sample[0].y;
	kernel.Sample[0].z = (1.0f - a_profile.Strength.z) * 1.0f + a_profile.Strength.z * kernel.Sample[0].z;

	// The others:
	//     lerp(0.0, kernel[0].rgb, strength)
	for (uint i = 1; i < nSamples; i++) {
		kernel.Sample[i].x *= a_profile.Strength.x;
		kernel.Sample[i].y *= a_profile.Strength.y;
		kernel.Sample[i].z *= a_profile.Strength.z;
	}
}

SubsurfaceScattering::BlurCB SubsurfaceScattering::BuildBlurConstants(int a_mode)
{
	const float proj00 = Snapshot::FrameCamera::Main().GetCameraProj().m[0][0];

	blurCBData.SSSS_FOVY = atan(1.0f / proj00) * 2.0f * (180.0f / 3.14159265359f);

	blurCBData.BaseProfile = float4{ settings.BaseProfile.BlurRadius, settings.BaseProfile.Thickness, 0, 0 };
	blurCBData.HumanProfile = float4{ settings.HumanProfile.BlurRadius, settings.HumanProfile.Thickness, 0, 0 };

	blurCBData.BurleySamples = settings.BurleySamples;
	// Burley always does full albedo removal/reapply; scatter mode only applies to Separable SSS.
	blurCBData.ScatterMode = (a_mode == 0) ? (uint)std::clamp(settings.ScatterMode, (int)kPreScatter, (int)kPreAndPostScatter) : (uint)kPostScatter;

	blurCBData.MeanFreePathBase = settings.MeanFreePathBase;
	blurCBData.MeanFreePathHuman = settings.MeanFreePathHuman;
	return blurCBData;
}

void SubsurfaceScattering::SkinRects::Add(Util::ScreenRect a_rect, std::size_t a_limit)
{
	if (a_rect.Empty())
		return;
	const auto snap = [](Util::ScreenRect a_in) {
		return Util::ScreenRect{ a_in.left & ~7u, a_in.top & ~7u, (a_in.right + 7u) & ~7u, (a_in.bottom + 7u) & ~7u };
	};
	const auto overlap = [](const Util::ScreenRect& a_a, const Util::ScreenRect& a_b) {
		return a_a.left < a_b.right && a_b.left < a_a.right && a_a.top < a_b.bottom && a_b.top < a_a.bottom;
	};
	const auto area = [](const Util::ScreenRect& a_in) { return static_cast<std::uint64_t>(a_in.Width()) * a_in.Height(); };
	const auto joined = [](Util::ScreenRect a_a, const Util::ScreenRect& a_b) {
		a_a.Include(a_b);
		return a_a;
	};
	auto rect = snap(a_rect);
	for (;;) {
		// A joined rect can overlap others, so it starts again.
		auto other = std::find_if(rects.begin(), rects.begin() + count, [&](const auto& a_in) { return overlap(a_in, rect); });
		if (other == rects.begin() + count) {
			if (count < std::min(a_limit, kMax))
				break;
			const auto growth = [&](const Util::ScreenRect& a_in) { return area(joined(a_in, rect)) - area(a_in); };
			other = std::min_element(rects.begin(), rects.begin() + count, [&](const auto& a_a, const auto& a_b) { return growth(a_a) < growth(a_b); });
		}
		rect.Include(*other);
		*other = rects[--count];
	}
	rects[count++] = rect;
}

SubsurfaceScattering::SkinRects SubsurfaceScattering::FrameSkinRects(int a_mode) const
{
	if (!skinRects)
		return {};
	// Burley reads only skin. The separable blur also reads around it: an offset of its kernel is 2 * offset * radius units wide at the
	// pixel's depth, and longer upwards by the aspect ratio.
	float reach = 0.0f;
	if (a_mode == 0) {
		const float2 size = Util::RenderSize();
		reach = 2.0f * kKernelRange * std::max(std::abs(settings.BaseProfile.BlurRadius), std::abs(settings.HumanProfile.BlurRadius)) * std::max(1.0f, size.y / size.x);
	}
	// One rect for Burley, which rejects samples outside its own: characters close together scatter into each other.
	return skinRects(reach, a_mode == 0 ? SkinRects::kMax : 1);
}

void SubsurfaceScattering::SetupResources()
{
	auto main = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC texDesc{};
	REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	SubsurfaceScatteringPasses::Get().Setup(texDesc);
}

void SubsurfaceScattering::ApplyCharacterLight(bool a_enabled, float a_strength)
{
	auto shaderManager = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
	shaderManager->characterLightEnabled = a_enabled;
	if (shaderManager->characterLightEnabled) {
		if (CharacterLightingStrengthOriginal == -1.0f) {
			CharacterLightingStrengthOriginal = shaderManager->characterLightParams[2];
		}
		shaderManager->characterLightParams[2] = a_strength * CharacterLightingStrengthOriginal;
	}
}

void SubsurfaceScattering::Reset()
{
	if (updateKernels) {
		updateKernels = false;
		CalculateKernel(settings.BaseProfile, blurCBData.BaseKernel);
		CalculateKernel(settings.HumanProfile, blurCBData.HumanKernel);
	}
}

void SubsurfaceScattering::RestoreDefaultSettings()
{
	settings = {};
	updateKernels = true;
}

void SubsurfaceScattering::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.ScatterMode = std::clamp(settings.ScatterMode, (int)kPreScatter, (int)kPreAndPostScatter);
	updateKernels = true;
}

void SubsurfaceScattering::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SubsurfaceScattering::DataLoaded()
{
	auto form = RE::TESForm::LookupByEditorID("IsBeastRace");
	isBeastRaceKeyword = form ? form->As<RE::BGSKeyword>() : nullptr;
	if (!isBeastRaceKeyword) {
		logger::warn("IsBeastRace keyword is unavailable; using the default SSS skin classification");
	}
}

void SubsurfaceScattering::FormsUnloading()
{
	isBeastRaceKeyword = nullptr;
}

void SubsurfaceScattering::FormsReloaded()
{
	DataLoaded();
}

#undef I18N_KEY_PREFIX
