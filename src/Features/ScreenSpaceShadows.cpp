#include "ScreenSpaceShadows.h"

#include "Features/LightLimitFix.h"
#include "Features/TerrainBlending.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"

#define I18N_KEY_PREFIX "feature.screen_space_shadows."

#pragma warning(push)
#pragma warning(disable: 4838 4244)
#include "ScreenSpaceShadows/bend_sss_cpu.h"
#pragma warning(pop)

using RE::RENDER_TARGETS;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::BendSettings,
	Enable,
	SampleCount,
	SurfaceThickness,
	BilinearThreshold,
	ShadowContrast)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::LocalContactSettings,
	LocalContactEnable,
	LocalContactQuality,
	LocalContactLengthScale,
	LocalContactThicknessScale,
	LocalContactStrength,
	LocalContactTemporalBlend)

void ScreenSpaceShadows::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable"), "Enable"), (bool*)&bendSettings.Enable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Enable screen-space contact shadows from the sun/moon direction."));

	ImGui::SliderInt(T(TKEY("sample_count"), "Sample Count Multiplier"), (int*)&bendSettings.SampleCount, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("sample_count_tooltip"), "Multiplier for shadow ray sample count. Higher values increase shadow reach at the cost of performance. Adapts to render resolution."));

	ImGui::SliderFloat(T(TKEY("surface_thickness"), "Surface Thickness"), &bendSettings.SurfaceThickness, 0.005f, 0.05f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("surface_thickness_tooltip"), "Assumed thickness of surfaces for shadow detection. Lower values produce thinner, more precise shadows."));

	ImGui::SliderFloat(T(TKEY("bilinear_threshold"), "Bilinear Threshold"), &bendSettings.BilinearThreshold, 0.02f, 1.0f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("bilinear_threshold_tooltip"), "Depth threshold for edge detection during bilinear interpolation. Higher values smooth more aggressively across edges."));

	ImGui::SliderFloat(T(TKEY("shadow_contrast"), "Shadow Contrast"), &bendSettings.ShadowContrast, 0.0f, 4.0f);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("shadow_contrast_tooltip"), "Contrast boost for the shadow transition. Higher values produce harder shadow edges."));

	ImGui::SeparatorText(T(TKEY("local_contact_header"), "Local Light Contact Shadows"));
	ImGui::Checkbox(T(TKEY("local_contact_enable"), "Enable Local Light Contact Shadows"), &localContact.LocalContactEnable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("local_contact_enable_tooltip"), "Traces the depth buffer toward nearby lights to darken them with small contact detail. Needs Light Limit Fix. Costs GPU time."));
	{
		Util::DisableGuard disable(!localContact.LocalContactEnable);
		const char* qualities[] = { T(TKEY("local_contact_quality_low"), "Low"), T(TKEY("local_contact_quality_medium"), "Medium"), T(TKEY("local_contact_quality_high"), "High") };
		ImGui::Combo(T(TKEY("local_contact_quality"), "Quality"), &localContact.LocalContactQuality, qualities, 3);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_quality_tooltip"), "Low traces one randomly chosen light per pixel at half resolution and blends frames together to hide the noise. Medium traces every significant light, which needs no blending and is stable in motion. High does the same at full resolution for sharper shadows, at a much higher GPU cost."));
		ImGui::SliderFloat(T(TKEY("local_contact_length"), "Trace Length Scale"), &localContact.LocalContactLengthScale, 0.1f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_length_tooltip"), "Scales how far each ray travels toward the light. The base is the light's radius, so large lights reach farther; rays always stop short of the light."));
		ImGui::SliderFloat(T(TKEY("local_contact_thickness"), "Thickness Scale"), &localContact.LocalContactThicknessScale, 0.1f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_thickness_tooltip"), "Scales the assumed occluder thickness. The base grows with distance from the camera, since depth precision drops with range. Lower values let rays pass behind thin objects."));
		ImGui::SliderFloat(T(TKEY("local_contact_strength"), "Strength"), &localContact.LocalContactStrength, 0.0f, 1.0f);
		Util::DisableGuard disableBlend(localContact.LocalContactQuality > 0);
		ImGui::SliderFloat(T(TKEY("local_contact_temporal_blend"), "Temporal Blend"), &localContact.LocalContactTemporalBlend, 0.0f, 0.95f);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_temporal_blend_tooltip"), "Low quality only. Maximum weight of the previous frame. Newly revealed areas start lower and ramp up to it. Higher is smoother but reacts slower."));
	}
}

void ScreenSpaceShadows::InvalidateRaymarchShaders()
{
	pendingRaymarchShaders.Cancel();
	raymarchShaders.clear();
}

void ScreenSpaceShadows::ClearShaderCache()
{
	raymarchInvalidateRequested = true;
	localContactInvalidateRequested = true;
}

bool ScreenSpaceShadows::LocalContactShadersReady()
{
	const int quality = std::clamp(localContact.LocalContactQuality, 0, 2);
	const bool qualityChanged = quality != localContactBuiltQuality;
	if (qualityChanged) {
		localContactBuiltQuality = quality;
		CreateLocalContactTextures();
	}
	if (localContactInvalidateRequested.exchange(false) || qualityChanged) {
		pendingLocalContactShader.Cancel();
		localContactShader = nullptr;
		localContactTemporalShader = nullptr;
		localContactBlurShader = nullptr;
		localContactFailureGeneration = UINT64_MAX;
	}
	pendingLocalContactShader.Publish();
	if (pendingLocalContactShader.Pending())
		return false;
	if (localContactShader && (localContactTemporalShader || localContactBuiltQuality > 0) && localContactBlurShader)
		return true;

	// Nothing queued and a shader missing: first use, an invalidation, or a failed compile. Retry a failure only
	// after the compile failure memo has been cleared (any shader or include edit); otherwise the pass stays off.
	const auto failureGeneration = Util::GetShaderCompileFailureGeneration();
	if (failureGeneration != localContactFailureGeneration) {
		localContactFailureGeneration = failureGeneration;
		Util::AsyncShaderSet::Defines defines;
		// TERRAIN_BLENDING switches DepthTexture to R32_FLOAT, as in GetComputeRaymarch.
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		if (localContactBuiltQuality > 0)
			defines.push_back({ "DETERMINISTIC", "" });
		if (localContactBuiltQuality == 2)
			defines.push_back({ "FULL_RES", "" });
		static constexpr auto path = L"Data\\Shaders\\ScreenSpaceShadows\\LocalContactCS.hlsl";
		pendingLocalContactShader.Add(localContactShader, path, defines);
		if (localContactBuiltQuality == 0)
			pendingLocalContactShader.Add(localContactTemporalShader, path, defines, "Temporal");
		pendingLocalContactShader.Add(localContactBlurShader, path, std::move(defines), "Blur");
	}
	return false;
}

bool ScreenSpaceShadows::DrawLocalContactShadows()
{
	ZoneScopedS(8);
	TracyD3D11Zone(globals::state->tracyCtx, "SSS - Local Contact");

	auto context = globals::d3d::context;
	auto& llf = globals::features::lightLimitFix;
	if (!LocalContactShadersReady() || !llf.loaded || !llf.lights || !llf.lightIndexList || !llf.lightGrid)
		return false;

	const bool accumulate = localContactBuiltQuality == 0;
	const uint32_t current = !accumulate ? 0u : localContactCurrent ^ 1u;
	auto* output = localContactTextures[current].get();

	float2 renderSize = Util::ConvertToDynamic(float2{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight });
	const uint32_t divisor = localContactBuiltQuality == 2 ? 1u : 2u;
	const uint32_t sizeX = std::min(((uint32_t)renderSize.x + divisor - 1u) / divisor, localContactSize[0]);
	const uint32_t sizeY = std::min(((uint32_t)renderSize.y + divisor - 1u) / divisor, localContactSize[1]);

	static constexpr uint32_t steps[3] = { 8, 12, 20 };
	LocalContactCB data{};
	data.FullSize[0] = (float)globals::game::graphicsState->screenWidth;
	data.FullSize[1] = (float)globals::game::graphicsState->screenHeight;
	data.OutputSize[0] = (float)sizeX;
	data.OutputSize[1] = (float)sizeY;
	data.StepCount = steps[std::clamp(localContact.LocalContactQuality, 0, 2)];
	data.LengthScale = localContact.LocalContactLengthScale;
	data.ThicknessScale = localContact.LocalContactThicknessScale;
	data.Strength = localContact.LocalContactStrength;
	data.TemporalBlend = localContact.LocalContactTemporalBlend;
	data.HistoryValid = localContactHistoryValid ? 1u : 0u;
	localContactCB->Update(data);

	globals::profiler->BeginPass("ScreenSpaceShadows::LocalContact");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("SSS - Local Contact");

	ID3D11Buffer* frameBuffer = *globals::game::perFrame.get();
	context->CSSetConstantBuffers(12, 1, &frameBuffer);
	ID3D11Buffer* sharedBuffers[2]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	auto* buffer = localContactCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);

	// Low: main traces into the blurred texture, which is free until Blur, and Temporal accumulates it into
	// output. Medium and High: main traces straight into output.
	const uint32_t groupsX = (sizeX + 7) / 8, groupsY = (sizeY + 7) / 8;
	ID3D11ShaderResourceView* nullViews[3]{};
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(0, 1, &depthSRV);
	ID3D11ShaderResourceView* lightViews[3]{ llf.lights->srv.get(), llf.lightIndexList->srv.get(), llf.lightGrid->srv.get() };
	context->CSSetShaderResources(35, 3, lightViews);
	ID3D11UnorderedAccessView* scratchUAV = localContactBlurred->uav.get();
	auto* uav = output->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, accumulate ? &scratchUAV : &uav, nullptr);
	context->CSSetShader(localContactShader.get(), nullptr, 0);
	context->Dispatch(groupsX, groupsY, 1);
	context->CSSetShaderResources(35, 3, nullViews);

	if (accumulate) {
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		ID3D11ShaderResourceView* temporalViews[2]{ localContactTextures[localContactCurrent]->srv.get(), localContactBlurred->srv.get() };
		context->CSSetShaderResources(1, 2, temporalViews);
		context->CSSetShader(localContactTemporalShader.get(), nullptr, 0);
		context->Dispatch(groupsX, groupsY, 1);
	}

	context->CSSetShaderResources(0, 3, nullViews);
	context->CSSetUnorderedAccessViews(0, 1, &scratchUAV, nullptr);
	auto* accumulatedSRV = output->srv.get();
	context->CSSetShaderResources(2, 1, &accumulatedSRV);
	context->CSSetShader(localContactBlurShader.get(), nullptr, 0);
	context->Dispatch(groupsX, groupsY, 1);
	context->CSSetShaderResources(2, 1, nullViews);
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullBuffer);

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
	globals::profiler->EndPass();

	localContactCurrent = current;
	localContactHistoryValid = true;
	return true;
}

void ScreenSpaceShadows::CreateLocalContactTextures()
{
	// Occlusion and view depth, plus the history length at Low quality (see LocalContactCS.hlsl).
	const uint32_t divisor = localContactBuiltQuality == 2 ? 1u : 2u;
	D3D11_TEXTURE2D_DESC texDesc = screenSpaceShadowsTexture->desc;
	texDesc.Width = localContactSize[0] = (texDesc.Width + divisor - 1u) / divisor;
	texDesc.Height = localContactSize[1] = (texDesc.Height + divisor - 1u) / divisor;
	texDesc.Format = localContactBuiltQuality == 0 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D };
	srvDesc.Texture2D.MipLevels = 1;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D };

	auto create = [&](const char* name) {
		auto texture = std::make_unique<Texture2D>(texDesc, name);
		texture->CreateSRV(srvDesc);
		texture->CreateUAV(uavDesc);
		return texture;
	};
	localContactTextures[0] = create("SSS::LocalContact A");
	localContactTextures[1] = localContactBuiltQuality == 0 ? create("SSS::LocalContact B") : nullptr;
	localContactBlurred = create("SSS::LocalContact Blurred");
	localContactCurrent = 0;
	localContactHistoryValid = false;
}

uint ScreenSpaceShadows::GetScaledSampleCount()
{
	float2 renderSize = Util::ConvertToDynamic(float2{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight });

	// Scale sample count based on both dimensions relative to 1920x1080 reference
	float2 referenceRes = { 1920.0f, 1080.0f };
	float referenceArea = referenceRes.x * referenceRes.y;
	float currentArea = renderSize.x * renderSize.y;
	float areaScale = std::sqrt(currentArea / referenceArea);
	uint scaledSampleCount = static_cast<uint>(std::round(std::clamp(bendSettings.SampleCount, 1u, 4u) * 60 * areaScale));

	// Quantize to steps of 8 to prevent frequent recompilation from small DRS oscillations
	scaledSampleCount = ((scaledSampleCount + 7u) / 8u) * 8u;
	scaledSampleCount = std::max(scaledSampleCount, 8u);

	return scaledSampleCount;
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarch()
{
	if (raymarchInvalidateRequested.exchange(false))
		InvalidateRaymarchShaders();
	pendingRaymarchShaders.Publish();
	// With nothing queued, a null variant is a failed compile. Retry those once the compile failure
	// memo has been cleared, which the file watcher does on any shader or include edit.
	if (!pendingRaymarchShaders.Pending()) {
		const auto failureGeneration = Util::GetShaderCompileFailureGeneration();
		if (failureGeneration != raymarchFailureGeneration) {
			raymarchFailureGeneration = failureGeneration;
			std::erase_if(raymarchShaders, [](const auto& entry) { return !entry.second; });
		}
	}
	const uint scaledSampleCount = GetScaledSampleCount();
	const auto [slot, inserted] = raymarchShaders.try_emplace(scaledSampleCount);
	if (inserted) {
		const auto& sampleCount = raymarchSampleCountText.try_emplace(scaledSampleCount, std::format("{}", scaledSampleCount)).first->second;
		Util::AsyncShaderSet::Defines defines{ { "SAMPLE_COUNT", sampleCount.c_str() } };
		// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
		// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		pendingRaymarchShaders.Add(slot->second, L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", std::move(defines));
	}
	if (slot->second)
		return slot->second.get();

	ID3D11ComputeShader* closest = nullptr;
	uint distance = UINT_MAX;
	for (const auto& [count, shader] : raymarchShaders) {
		const uint delta = count > scaledSampleCount ? count - scaledSampleCount : scaledSampleCount - count;
		if (shader && delta < distance) {
			closest = shader.get();
			distance = delta;
		}
	}
	return closest;
}

void ScreenSpaceShadows::DrawShadows()
{
	ZoneScopedS(8);
	TracyD3D11Zone(globals::state->tracyCtx, "Screen Space Shadows");

	auto context = globals::d3d::context;

	auto accumulator = *globals::game::currentAccumulator.get();
	auto dirLight = skyrim_cast<RE::NiDirectionalLight*>(accumulator->GetRuntimeData().activeShadowSceneNode->GetRuntimeData().sunLight->light.get());

	auto* raymarch = GetComputeRaymarch();
	if (!raymarch)
		return;

	auto& directionNi = dirLight->GetWorldDirection();
	float3 light = { directionNi.x, directionNi.y, directionNi.z };
	light.Normalize();
	float4 lightProjection = float4(-light.x, -light.y, -light.z, 0.0f);

	// Helper lambda to calculate light projection
	auto CalculateLightProjection = [&]() -> std::array<float, 4> {
		auto viewProjMat = globals::game::frameBufferCached.GetCameraViewProj().Transpose();
		auto projectedLight = DirectX::SimpleMath::Vector4::Transform(lightProjection, viewProjMat);
		return { projectedLight.x, projectedLight.y, projectedLight.z, projectedLight.w };
	};

	auto lightProjectionF = CalculateLightProjection();

	float2 renderSize = Util::ConvertToDynamic(float2{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight });
	int viewportSize[2] = { (int)renderSize.x, (int)renderSize.y };

	int minRenderBounds[2] = { 0, 0 };
	int maxRenderBounds[2] = { viewportSize[0], viewportSize[1] };

	// Setup common render state.
	// SSS always uses 24/32-bit depth, never the R16_UNORM half-precision path.
	// With TerrainBlending loaded the SRV is R32_FLOAT (blendedDepthTexture);
	// without it, the game's kPOST_ZPREPASS_COPY (R24_UNORM_X8_TYPELESS).
	// The shader's DepthTexture declaration is conditional on TERRAIN_BLENDING:
	// `<float>` for the R32_FLOAT path, `<unorm float>` for the R24_UNORM path.
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(0, 1, &depthSRV);

	auto uav = screenSpaceShadowsTexture->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->CSSetSamplers(0, 1, &pointBorderSampler);

	auto buffer = raymarchCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);

	auto viewport = globals::game::graphicsState;

	float2 dynamicRes = { viewport->GetRuntimeData().dynamicResolutionWidthRatio, viewport->GetRuntimeData().dynamicResolutionHeightRatio };

	// Shared dispatch logic
	auto Dispatch = [&](ID3D11ComputeShader* shader, const float* lightProj,
						float invTexSizeX, float invTexSizeY) {
		globals::profiler->BeginPass("ScreenSpaceShadows::RayMarch");

		if (globals::state->frameAnnotations) {
			globals::state->BeginPerfEvent("SSS - Ray March");
		}

		context->CSSetShader(shader, nullptr, 0);

		auto dispatchList = Bend::BuildDispatchList(const_cast<float*>(lightProj), viewportSize, minRenderBounds, maxRenderBounds);

		for (int i = 0; i < dispatchList.DispatchCount; i++) {
			auto dispatchData = dispatchList.Dispatch[i];

			{
				TracyD3D11Zone(globals::state->tracyCtx, "SSS - Dispatch CB");

				RaymarchCB data{};
				data.LightCoordinate[0] = dispatchList.LightCoordinate_Shader[0];
				data.LightCoordinate[1] = dispatchList.LightCoordinate_Shader[1];
				data.LightCoordinate[2] = dispatchList.LightCoordinate_Shader[2];
				data.LightCoordinate[3] = dispatchList.LightCoordinate_Shader[3];

				data.WaveOffset[0] = dispatchData.WaveOffset_Shader[0];
				data.WaveOffset[1] = dispatchData.WaveOffset_Shader[1];

				data.FarDepthValue = 1.0f;
				data.NearDepthValue = 0.0f;

				data.DynamicRes = dynamicRes;

				data.InvDepthTextureSize[0] = invTexSizeX;
				data.InvDepthTextureSize[1] = invTexSizeY;

				data.settings = bendSettings;

				raymarchCB->Update(data);
			}

			{
				TracyD3D11Zone(globals::state->tracyCtx, "SSS - Dispatch Sweep");
				context->Dispatch(dispatchData.WaveCount[0], dispatchData.WaveCount[1], dispatchData.WaveCount[2]);
			}
		}

		if (globals::state->frameAnnotations) {
			globals::state->EndPerfEvent();
		}

		globals::profiler->EndPass();
	};

	float InvTexSizeX = 1.0f / (float)viewportSize[0];
	float InvTexSizeY = 1.0f / (float)viewportSize[1];

	Dispatch(raymarch, lightProjectionF.data(), InvTexSizeX, InvTexSizeY);

	ID3D11ShaderResourceView* views[1]{ nullptr };
	context->CSSetShaderResources(0, 1, views);

	ID3D11UnorderedAccessView* uavs[1]{ nullptr };
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11SamplerState* sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);

	buffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &buffer);
}

void ScreenSpaceShadows::PostPrepass()
{
	auto context = globals::d3d::context;

	float white[4] = { 1, 1, 1, 1 };
	globals::profiler->BeginPass("ScreenSpaceShadows::Clear");
	context->ClearUnorderedAccessViewFloat(screenSpaceShadowsTexture->uav.get(), white);
	globals::profiler->EndPass();

	if (auto sky = globals::game::sky)
		if (bendSettings.Enable && sky->mode.get() == RE::Sky::Mode::kFull) {
			DrawShadows();
		}

	auto view = screenSpaceShadowsTexture->srv.get();
	context->PSSetShaderResources(45, 1, &view);

	// Unbound while off: GetLocalContactShadow sees zero dimensions and skips its loads.
	const bool localContactDrawn = localContact.LocalContactEnable && DrawLocalContactShadows();
	if (!localContactDrawn)
		localContactHistoryValid = false;
	ID3D11ShaderResourceView* localView = localContactDrawn ? localContactBlurred->srv.get() : nullptr;
	context->PSSetShaderResources(46, 1, &localView);
}

void ScreenSpaceShadows::LoadSettings(json& o_json)
{
	bendSettings = o_json;
	localContact = o_json;
	// Malformed or hand-edited values: keep every setting in its slider range (a blend of 1 would freeze the history).
	localContact.LocalContactQuality = std::clamp(localContact.LocalContactQuality, 0, 2);
	localContact.LocalContactLengthScale = std::clamp(localContact.LocalContactLengthScale, 0.1f, 4.0f);
	localContact.LocalContactThicknessScale = std::clamp(localContact.LocalContactThicknessScale, 0.1f, 4.0f);
	localContact.LocalContactStrength = std::clamp(localContact.LocalContactStrength, 0.0f, 1.0f);
	localContact.LocalContactTemporalBlend = std::clamp(localContact.LocalContactTemporalBlend, 0.0f, 0.95f);
}

void ScreenSpaceShadows::SaveSettings(json& o_json)
{
	o_json = bendSettings;
	o_json.update(json(localContact));
}

void ScreenSpaceShadows::RestoreDefaultSettings()
{
	bendSettings = {};
	localContact = {};
}

bool ScreenSpaceShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

void ScreenSpaceShadows::SetupResources()
{
	raymarchCB = new ConstantBuffer(ConstantBufferDesc<RaymarchCB>(), "SSS::RaymarchCB");
	localContactCB = new ConstantBuffer(ConstantBufferDesc<LocalContactCB>(), "SSS::LocalContactCB");

	{
		auto device = globals::d3d::device;

		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		samplerDesc.BorderColor[0] = 1.0f;
		samplerDesc.BorderColor[1] = 1.0f;
		samplerDesc.BorderColor[2] = 1.0f;
		samplerDesc.BorderColor[3] = 1.0f;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &pointBorderSampler));
		Util::SetResourceName(pointBorderSampler, "SSS::PointBorderSampler");
	}

	{
		auto renderer = globals::game::renderer;
		auto shadowMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};

		REX::W32::AsReal(shadowMask.texture)->GetDesc(&texDesc);
		REX::W32::AsReal(shadowMask.SRV)->GetDesc(&srvDesc);

		// Store normal front-facing visibility and the reversed depth-offset
		// visibility used by back-facing SSS/transmission receivers.
		texDesc.Format = DXGI_FORMAT_R8G8_UNORM;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		srvDesc.Format = texDesc.Format;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};
		screenSpaceShadowsTexture = new Texture2D(texDesc, "SSS::ShadowTexture");
		screenSpaceShadowsTexture->CreateSRV(srvDesc);
		screenSpaceShadowsTexture->CreateUAV(uavDesc);
	}
}
#undef I18N_KEY_PREFIX
