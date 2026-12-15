#include "SubsurfaceScattering.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/SideEffects.h"

#include "../I18n/I18n.h"
#include "Deferred.h"
#include "Features/SubsurfaceScattering/ORGSubsurfaceScattering.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "ShaderCache.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.sss."

SubsurfaceScattering::SubsurfaceScattering()
{
	settings.EnableCharacterLighting.Bind(CS::SettingRegistry::Declare("SubsurfaceScattering.EnableCharacterLighting"));
	settings.CharacterLightingStrength.Bind(CS::SettingRegistry::Declare("SubsurfaceScattering.CharacterLightingStrength"));
	settings.SSMode.Bind(CS::SettingRegistry::Declare("SubsurfaceScattering.SSMode"));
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
	// Native: the frame camera's projection. Elsewhere the engine's camera state.
	const float proj00 = Snapshot::FrameCamera::Owned() ? Snapshot::FrameCamera::Main().GetCameraProj().m[0][0] :
	                                                      CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData().cameraData.getEye().projMat.m[0][0];

	blurCBData.SSSS_FOVY = atan(1.0f / proj00) * 2.0f * (180.0f / 3.14159265359f);

	blurCBData.BaseProfile = float4{ settings.BaseProfile.BlurRadius, settings.BaseProfile.Thickness, 0, 0 };
	blurCBData.HumanProfile = float4{ settings.HumanProfile.BlurRadius, settings.HumanProfile.Thickness, 0, 0 };

	blurCBData.BurleySamples = settings.BurleySamples;
	// Burley always does full albedo removal/reapply; scatter mode only applies to Separable SSS.
	blurCBData.ScatterMode = (a_mode == 0) ? (uint)std::clamp(settings.ScatterMode, (int)kPreScatter, (int)kPreAndPostScatter) : (uint)kPostScatter;

	blurCBData.MeanFreePathBase = settings.MeanFreePathBase;
	blurCBData.MeanFreePathHuman = settings.MeanFreePathHuman;
	// The whole render area. The D3D11 dispatch sets its rectangle's corner after this; the graph dispatches the whole area.
	blurCBData.DispatchOrigin[0] = 0;
	blurCBData.DispatchOrigin[1] = 0;
	return blurCBData;
}

void SubsurfaceScattering::SkinBounds::Add(RE::BSGeometry* a_geometry)
{
	if (fullScreen)
		return;

	const auto& bound = a_geometry->worldBound;
	if (a_geometry->GetFlags().any(RE::NiAVObject::Flag::kFixedBound) || !(bound.radius > 0.0f) || !std::isfinite(bound.radius + bound.center.x + bound.center.y + bound.center.z)) {
		fullScreen = true;
		return;
	}

	spheres.push_back(bound);
}

float SubsurfaceScattering::GetDispatchPadding() const
{
	if (settings.SSMode != 0)
		return 0.0f;

	// SSSS_FOVY is horizontal: reach is exact in x and scales by height/width in y
	const auto* graphicsState = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
	const float aspect = std::max(1.0f, (float)graphicsState->screenHeight / (float)graphicsState->screenWidth);
	const float blur = std::max(settings.BaseProfile.BlurRadius, settings.HumanProfile.BlurRadius);
	return 2.0f * kKernelRange * blur * aspect;
}

Util::ScreenRect SubsurfaceScattering::GetDispatchRect() const
{
	const auto* graphicsState = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
	const auto size = Util::ConvertToDynamic({ (float)graphicsState->screenWidth, (float)graphicsState->screenHeight }, true);
	// Skin marked drawn without bounds (Drawcall Limit Fix's indirect draws) takes the whole render area too.
	if (skinBounds.fullScreen || skinBounds.spheres.empty() || REL::Module::IsVR())
		return { 0, 0, (uint)std::ceil(size.x), (uint)std::ceil(size.y) };

	Util::ScreenRect rect;
	const float pad = GetDispatchPadding();
	for (const auto& sphere : skinBounds.spheres) {
		const float radius = sphere.radius + pad;
		rect.Include(Util::ProjectBoxToScreenRect({ sphere.center.x, sphere.center.y, sphere.center.z }, { radius, radius, radius }, size));
	}
	return rect;
}

void SubsurfaceScattering::DrawSSS()
{
	// The render graph ran the passes at the DeferredPasses anchor, just before this.
	if (ORGSubsurfaceScattering::Get().AfterDeferredPasses()) {
		validMaterials = false;
		return;
	}

	// Outside graph mode only: in graph mode the port is active from setup, so the check above returned.
	if (!validMaterials)
		return;
	validMaterials = false;

	const auto rect = GetDispatchRect();
	if (rect.Empty())
		return;

	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "Subsurface Scattering");

	const Util::DispatchCount dispatchCount{ (rect.Width() + 7) / 8, (rect.Height() + 7) / 8 };

	auto blurConstants = BuildBlurConstants(settings.SSMode.Get());
	blurConstants.DispatchOrigin[0] = rect.left;
	blurConstants.DispatchOrigin[1] = rect.top;
	blurCB->Update(blurConstants);

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto context = globals::d3d::context;

	{
		ID3D11Buffer* buffer[1] = { blurCB->CB() };
		context->CSSetConstantBuffers(1, 1, buffer);
		context->CSSetSamplers(0, 1, &globals::deferred->pointSampler);

		auto main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

		auto mask = renderer->GetRuntimeData().renderTargets[MASKS];
		auto albedo = renderer->GetRuntimeData().renderTargets[ALBEDO];
		auto normal = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];

		// Engine target fields can be tripwire handles: DXVK takes the wrapped objects.
		using RenderGraph::Engine::Tripwire::Unwrap;
		ID3D11ShaderResourceView* views[5];
		views[0] = Unwrap(main.SRV);
		views[1] = Util::GetCurrentSceneDepthSRV(true);
		views[2] = Unwrap(mask.SRV);
		views[3] = Unwrap(albedo.SRV);
		views[4] = Unwrap(normal.SRV);

		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		// Pre-pass: remove albedo from diffuse, write to diffuseNoAlbedoTex
		{
			CS_GPU_ZONE(globals::state->tracyCtx, "Subsurface Scattering - Prepass");

			ID3D11UnorderedAccessView* uav = diffuseNoAlbedoTex->uav.get();
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

			auto shader = GetComputeShaderPrepass();
			context->CSSetShader(shader, nullptr, 0);

			context->Dispatch(dispatchCount.x, dispatchCount.y, 1);

			uav = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		}

		// Swap color input to pre-processed texture
		views[0] = diffuseNoAlbedoTex->srv.get();
		context->CSSetShaderResources(0, 1, views);

		if (settings.SSMode.Get() == 0) {
			// Horizontal pass: diffuseNoAlbedoTex -> blurHorizontalTemp
			{
				CS_GPU_ZONE(globals::state->tracyCtx, "Subsurface Scattering - Horizontal");

				ID3D11UnorderedAccessView* uav = blurHorizontalTemp->uav.get();
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

				auto shader = GetComputeShaderHorizontalBlur();
				context->CSSetShader(shader, nullptr, 0);

				globals::profiler->BeginPass("SubsurfaceScattering::HorizontalBlur");
				context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
				globals::profiler->EndPass();

				uav = nullptr;
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			}

			// Vertical pass: blurHorizontalTemp -> main
			{
				CS_GPU_ZONE(globals::state->tracyCtx, "Subsurface Scattering - Vertical");

				views[0] = blurHorizontalTemp->srv.get();
				context->CSSetShaderResources(0, 1, views);

				ID3D11UnorderedAccessView* uavs[1] = { Unwrap(main.UAV) };
				context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

				auto shader = GetComputeShaderVerticalBlur();
				context->CSSetShader(shader, nullptr, 0);

				globals::profiler->BeginPass("SubsurfaceScattering::VerticalBlur");
				context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
				globals::profiler->EndPass();
			}
		} else if (settings.SSMode.Get() == 1) {
			// Burley pass: diffuseNoAlbedoTex -> main (SSS pixels only)
			{
				CS_GPU_ZONE(globals::state->tracyCtx, "Subsurface Scattering - Burley");

				ID3D11UnorderedAccessView* uavs[1] = { Unwrap(main.UAV) };
				context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

				auto shader = GetComputeShaderBurley();
				context->CSSetShader(shader, nullptr, 0);

				globals::profiler->BeginPass("SubsurfaceScattering::Burley");
				context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
				globals::profiler->EndPass();
			}
		}
	}

	ID3D11Buffer* buffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &buffer);

	ID3D11SamplerState* nullSampler = nullptr;
	context->CSSetSamplers(0, 1, &nullSampler);

	ID3D11ShaderResourceView* views[5]{ nullptr, nullptr, nullptr, nullptr, nullptr };
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);

	ID3D11UnorderedAccessView* uavs[1]{ nullptr };
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

	ID3D11ComputeShader* shader = nullptr;
	context->CSSetShader(shader, nullptr, 0);
}

void SubsurfaceScattering::SetupResources()
{
	// The D3D11 path's resources only outside graph mode. In graph mode a failed setup is fatal.
	if (!ORGSubsurfaceScattering::On()) {
		EnsureD3D11Resources();
		return;
	}
	auto main = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC texDesc{};
	REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	(void)ORGSubsurfaceScattering::Get().Setup(texDesc);
}

void SubsurfaceScattering::EnsureD3D11Resources()
{
	if (!blurCB) {
		blurCB = new ConstantBuffer(ConstantBufferDesc<BlurCB>(), "SSS::BlurCB");
	}

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);

	if (!blurHorizontalTemp || !diffuseNoAlbedoTex) {
		auto main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

		D3D11_TEXTURE2D_DESC texDesc{};
		REX::W32::AsReal(main.texture)->GetDesc(&texDesc);

		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		REX::W32::AsReal(main.SRV)->GetDesc(&srvDesc);

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		REX::W32::AsReal(main.UAV)->GetDesc(&uavDesc);

		blurHorizontalTemp = new Texture2D(texDesc, "SSS::BlurHorizontalTemp");
		blurHorizontalTemp->CreateSRV(srvDesc);
		blurHorizontalTemp->CreateUAV(uavDesc);

		diffuseNoAlbedoTex = new Texture2D(texDesc, "SSS::DiffuseNoAlbedo");
		diffuseNoAlbedoTex->CreateSRV(srvDesc);
		diffuseNoAlbedoTex->CreateUAV(uavDesc);
	}
}

void SubsurfaceScattering::ApplyCharacterLight(bool a_enabled, float a_strength)
{
	auto shaderManager = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);
	shaderManager->characterLightEnabled = globals::shaderCache->IsEnabled() ? a_enabled : true;
	if (shaderManager->characterLightEnabled) {
		if (CharacterLightingStrengthOriginal == -1.0f) {
			CharacterLightingStrengthOriginal = shaderManager->characterLightParams[2];
		}
		shaderManager->characterLightParams[2] = a_strength * CharacterLightingStrengthOriginal;
	}
}

void SubsurfaceScattering::Reset()
{
	// Each frame collects the faces it draws (BSLightingShader_SetupSkin).
	skinBounds.Clear();

	// Native writes the character light on the game side (Snapshot/SideEffects).
	if (!Snapshot::SideEffects::Installed())
		ApplyCharacterLight(settings.EnableCharacterLighting.Get() != 0, settings.CharacterLightingStrength.Get());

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

void SubsurfaceScattering::ClearShaderCache()
{
	// The render graph's programs reload with every live pipeline (RenderGraphRuntime::RequestShaderReload).
	if (prepassSS) {
		prepassSS->Release();
		prepassSS = nullptr;
	}
	if (prepassBurleySS) {
		prepassBurleySS->Release();
		prepassBurleySS = nullptr;
	}
	if (horizontalSSBlur) {
		horizontalSSBlur->Release();
		horizontalSSBlur = nullptr;
	}
	if (verticalSSBlur) {
		verticalSSBlur->Release();
		verticalSSBlur = nullptr;
	}
	if (burleySS) {
		burleySS->Release();
		burleySS = nullptr;
	}
}

ID3D11ComputeShader* SubsurfaceScattering::GetComputeShaderPrepass()
{
	if (settings.SSMode.Get() == 1) {
		if (!prepassBurleySS)
			prepassBurleySS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\SubsurfaceScattering\\DiffuseExtractionCS.hlsl", { { "BURLEY", "" } }, "cs_5_0");
		return prepassBurleySS;
	}
	if (!prepassSS) {
		logger::debug("Compiling prepassSS");
		prepassSS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\SubsurfaceScattering\\DiffuseExtractionCS.hlsl", {}, "cs_5_0");
	}
	return prepassSS;
}

ID3D11ComputeShader* SubsurfaceScattering::GetComputeShaderHorizontalBlur()
{
	if (!horizontalSSBlur) {
		logger::debug("Compiling horizontalSSBlur");
		horizontalSSBlur = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\SubsurfaceScattering\\SeparableSSSCS.hlsl", { { "HORIZONTAL", "" } }, "cs_5_0");
	}
	return horizontalSSBlur;
}

ID3D11ComputeShader* SubsurfaceScattering::GetComputeShaderVerticalBlur()
{
	if (!verticalSSBlur) {
		logger::debug("Compiling verticalSSBlur");
		verticalSSBlur = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\SubsurfaceScattering\\SeparableSSSCS.hlsl", {}, "cs_5_0");
	}
	return verticalSSBlur;
}

ID3D11ComputeShader* SubsurfaceScattering::GetComputeShaderBurley()
{
	if (!burleySS) {
		logger::debug("Compiling burleySS");
		burleySS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\SubsurfaceScattering\\SeparableSSSCS.hlsl", { { "BURLEY", "" } }, "cs_5_0");
	}
	return burleySS;
}

void SubsurfaceScattering::DataLoaded()
{
	auto form = RE::TESForm::LookupByEditorID("IsBeastRace");
	isBeastRaceKeyword = form ? form->As<RE::BGSKeyword>() : nullptr;
	if (!isBeastRaceKeyword) {
		logger::warn("IsBeastRace keyword is unavailable; using the default SSS skin classification");
	}
}

void SubsurfaceScattering::PostPostLoad()
{
	Hooks::Install();
}

void SubsurfaceScattering::BSLightingShader_SetupSkin(RE::BSRenderPass* a_pass)
{
	auto deferred = globals::deferred;
	auto state = globals::state;

	if (deferred->deferredPass) {
		// Same predicate as the shader's mask write
		const auto technique = SIE::ShaderCache::GetLightingPassTechnique(a_pass->passEnum);
		if (technique == SIE::ShaderCache::LightingShaderTechniques::Facegen || technique == SIE::ShaderCache::LightingShaderTechniques::FacegenRGBTint)
			skinBounds.Add(a_pass->geometry);

		if (a_pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kFace, RE::BSShaderProperty::EShaderPropertyFlag::kFaceGenRGBTint)) {
			bool isBeastRace = true;

			auto geometry = a_pass->geometry;
			if (isBeastRaceKeyword)
				if (auto userData = geometry->GetUserData())
					if (auto actor = userData->As<RE::Actor>())
						if (auto race = actor->GetRace())
							isBeastRace = race->HasKeyword(isBeastRaceKeyword);

			validMaterials = true;

			if (isBeastRace)
				state->permutationData.ExtraShaderDescriptor |= (uint)State::ExtraShaderDescriptors::IsBeastRace;
			else
				state->permutationData.ExtraShaderDescriptor &= ~(uint)State::ExtraShaderDescriptors::IsBeastRace;
		}
	}
}

void SubsurfaceScattering::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::subsurfaceScattering.BSLightingShader_SetupSkin(Pass);
	func(This, Pass, RenderFlags);
}

#undef I18N_KEY_PREFIX
