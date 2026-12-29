#include "ScreenSpaceShadows.h"

#include "Deferred.h"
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
	LocalContactStrength,
	LocalContactDistance,
	LocalContactThickness,
	LocalContactHardness)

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

	ImGui::SeparatorText(T(TKEY("local_contact_header"), "Local Light Shadows"));
	ImGui::Checkbox(T(TKEY("local_contact_enable"), "Enable Local Light Shadows"), &localContact.LocalContactEnable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("local_contact_enable_tooltip"), "Traces the depth buffer from each surface towards its two strongest lights, so that nearby objects on the screen shadow lights that have no shadow map. Needs Light Limit Fix. Costs GPU time."));
	{
		Util::DisableGuard disable(!localContact.LocalContactEnable);
		ImGui::SliderFloat(T(TKEY("local_contact_strength"), "Strength"), &localContact.LocalContactStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("local_contact_distance"), "Distance"), &localContact.LocalContactDistance, 0.1f, 3.0f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_distance_tooltip"), "How far from a surface objects can shadow it. The shadows fade over the second half of the distance. Higher values cost more."));
		ImGui::SliderFloat(T(TKEY("local_contact_thickness"), "Thickness"), &localContact.LocalContactThickness, 1.0f, 70.0f, "%.1f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_thickness_tooltip"), "Assumed depth of objects in game units, as the depth buffer only shows their front. Higher values give wider shadows that can reach places the object does not block."));
		ImGui::SliderFloat(T(TKEY("local_contact_hardness"), "Hardness"), &localContact.LocalContactHardness, 0.1f, 10.0f, "%.1f", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("local_contact_hardness_tooltip"), "How quickly light is lost inside an object. Lower values give softer and lighter shadows."));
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

bool ScreenSpaceShadows::LocalContactShaderReady()
{
	if (localContactInvalidateRequested.exchange(false)) {
		pendingLocalContactShader.Cancel();
		localContactShaders = {};
		localContactFailureGeneration = UINT64_MAX;
	}
	pendingLocalContactShader.Publish();
	if (pendingLocalContactShader.Pending())
		return false;
	if (std::ranges::all_of(localContactShaders, [](const auto& shader) { return shader != nullptr; }))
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
		const auto add = [&](LocalContactShader a_shader, std::initializer_list<const char*> a_defines) {
			auto variant = defines;
			for (const char* name : a_defines)
				variant.push_back({ name, "" });
			pendingLocalContactShader.Add(localContactShaders[a_shader], L"Data\\Shaders\\ScreenSpaceShadows\\LocalContactCS.hlsl", std::move(variant));
		};
		add(kDownscaleDepth, { "DOWNSCALE", "FROM_DEPTH" });
		add(kDownscale, { "DOWNSCALE" });
		add(kTraceFarthest, { "FARTHEST" });
		add(kTrace, {});
		add(kTraceFinest, { "FINEST" });
	}
	return false;
}

bool ScreenSpaceShadows::UploadContactLights()
{
	const auto& llf = globals::features::lightLimitFix;
	const auto* camera = RE::Main::WorldRootCamera();
	RE::NiFrustumPlanes frustum{};
	if (camera) {
		auto view = camera->GetRuntimeData2().viewFrustum;
		view.fFar = CONTACT_MAX_DISTANCE;
		Util::ComputeFrustumPlanes(frustum, view, camera->world);
	}

	const bool inView = std::ranges::any_of(llf.contactLights, [&](const auto& light) {
		if (light.intensity <= 0.0f)
			return false;
		const float radius = 1.0f / light.invRadius;
		const RE::NiPoint3 position = llf.eyePositionCached + RE::NiPoint3(light.position.x, light.position.y, light.position.z);
		return !camera || Util::IsSphereInFrustum(frustum, position, radius);
	});
	if (!inView)
		return false;

	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped;
	DX::ThrowIfFailed(context->Map(localContactLights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	std::memcpy(mapped.pData, llf.contactLights.data(), llf.contactLights.size() * sizeof(LightLimitFix::ContactLight));
	context->Unmap(localContactLights->resource.get(), 0);
	return true;
}

bool ScreenSpaceShadows::DrawLocalContactShadows()
{
	ZoneScopedS(8);
	TracyD3D11Zone(globals::state->tracyCtx, "SSS - Local Contact");

	const auto& llf = globals::features::lightLimitFix;
	if (!LocalContactShaderReady() || !llf.loaded)
		return false;

	auto context = globals::d3d::context;
	const auto clear = [&] {
		static constexpr uint kNoLights[4]{ LightLimitFix::NO_CONTACT_LIGHT | LightLimitFix::NO_CONTACT_LIGHT << 10, 0xFFFF0000 };
		context->ClearUnorderedAccessViewUint(localContactTexture->uav.get(), kNoLights);
	};
	if (!UploadContactLights()) {
		// Stays bound, so GetLocalContactFaceShadow does not switch off for the lights that are not traced.
		clear();
		return true;
	}

	const float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	const float2 renderSize = Util::ConvertToDynamic(screenSize);
	const uint32_t sizeX = std::min(((uint32_t)renderSize.x + 1u) / 2u, localContactTexture->desc.Width);
	const uint32_t sizeY = std::min(((uint32_t)renderSize.y + 1u) / 2u, localContactTexture->desc.Height);
	// The last pixels also read the texels next to the part in use, which would hold shadows of a larger render size.
	if (const std::array size{ sizeX, sizeY }; localContactSize != size) {
		localContactSize = size;
		clear();
	}
	LocalContactCB data{
		.FullSize = { screenSize.x, screenSize.y },
		.OutputSize = { (float)sizeX, (float)sizeY },
		.Strength = localContact.LocalContactStrength,
		.Thickness = localContact.LocalContactThickness,
		.Hardness = localContact.LocalContactHardness,
		.Distance = localContact.LocalContactDistance / Util::Units::GAME_UNIT_TO_M
	};

	globals::profiler->BeginPass("ScreenSpaceShadows::LocalContact");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("SSS - Local Contact");

	ID3D11Buffer* frameBuffer = *globals::game::perFrame.get();
	context->CSSetConstantBuffers(12, 1, &frameBuffer);
	ID3D11Buffer* sharedBuffers[2]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	auto* buffer = localContactCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);
	context->CSSetSamplers(0, 1, &globals::deferred->linearSampler);
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(0, 1, &depthSRV);
	ID3D11ShaderResourceView* clusterViews[2]{ llf.lightIndexList->srv.get(), llf.lightGrid->srv.get() };
	context->CSSetShaderResources(36, 2, clusterViews);

	const auto dispatch = [&](LocalContactShader a_shader, uint32_t a_part, ID3D11UnorderedAccessView* a_output) {
		data.Part = a_part;
		localContactCB->Update(data);
		context->CSSetUnorderedAccessViews(0, 1, &a_output, nullptr);
		context->CSSetShader(localContactShaders[a_shader].get(), nullptr, 0);
		const uint32_t texels = 8u << a_part;  // Of the half-resolution output, per group
		context->Dispatch((sizeX + texels - 1) / texels, (sizeY + texels - 1) / texels, 1);
	};

	for (uint32_t mip = 0; mip < CONTACT_PARTS; mip++) {
		// The mip that was written last is still bound as the output.
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		ID3D11ShaderResourceView* source = mip ? localContactDepth.srvs[mip - 1].get() : nullptr;
		context->CSSetShaderResources(1, 1, &source);
		dispatch(mip ? kDownscale : kDownscaleDepth, mip, localContactDepth.uavs[mip].get());
	}
	for (uint32_t part = CONTACT_PARTS; part-- > 0;) {
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		const bool farthest = part == CONTACT_PARTS - 1;
		ID3D11ShaderResourceView* views[3]{ localContactDepth.texture->srv.get(), farthest ? nullptr : localContactParts.srvs[part].get(), localContactLights->srv.get() };
		context->CSSetShaderResources(1, 3, views);
		dispatch(farthest ? kTraceFarthest : part ? kTrace :
													kTraceFinest,
			part, part ? localContactParts.uavs[part - 1].get() : localContactTexture->uav.get());
	}

	ID3D11ShaderResourceView* nullViews[4]{};
	context->CSSetShaderResources(0, 4, nullViews);
	context->CSSetShaderResources(36, 2, nullViews);
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	ID3D11SamplerState* nullSampler = nullptr;
	context->CSSetSamplers(0, 1, &nullSampler);
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullBuffer);

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
	globals::profiler->EndPass();

	return true;
}

void ScreenSpaceShadows::MipTexture::Create(D3D11_TEXTURE2D_DESC a_desc, const char* a_name)
{
	auto* device = globals::d3d::device;
	texture = std::make_unique<Texture2D>(a_desc, a_name);
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = a_desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D };
	srvDesc.Texture2D.MipLevels = a_desc.MipLevels;
	texture->CreateSRV(srvDesc);
	srvDesc.Texture2D.MipLevels = 1;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = a_desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D };
	srvs.resize(a_desc.MipLevels);
	uavs.resize(a_desc.MipLevels);
	for (uint32_t mip = 0; mip < a_desc.MipLevels; mip++) {
		srvDesc.Texture2D.MostDetailedMip = mip;
		uavDesc.Texture2D.MipSlice = mip;
		DX::ThrowIfFailed(device->CreateShaderResourceView(texture->resource.get(), &srvDesc, srvs[mip].put()));
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(texture->resource.get(), &uavDesc, uavs[mip].put()));
		Util::SetResourceName(srvs[mip].get(), "%s SRV mip %u", a_name, mip);
		Util::SetResourceName(uavs[mip].get(), "%s UAV mip %u", a_name, mip);
	}
}

void ScreenSpaceShadows::CreateLocalContactResources()
{
	// Two lights with their visibility, and the view depth (see LocalContactCS.hlsl).
	D3D11_TEXTURE2D_DESC texDesc = screenSpaceShadowsTexture->desc;
	texDesc.Width = (texDesc.Width + 1u) / 2u;
	texDesc.Height = (texDesc.Height + 1u) / 2u;
	texDesc.Format = DXGI_FORMAT_R32G32_UINT;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D };
	srvDesc.Texture2D.MipLevels = 1;
	localContactTexture = std::make_unique<Texture2D>(texDesc, "SSS::LocalContact");
	localContactTexture->CreateSRV(srvDesc);
	localContactTexture->CreateUAV({ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D });

	// Padded, so that the texels of every mip stay aligned with the pixels.
	static constexpr uint32_t kAlign = 1u << (CONTACT_PARTS - 1);
	texDesc.Width = (texDesc.Width + kAlign - 1) / kAlign * kAlign;
	texDesc.Height = (texDesc.Height + kAlign - 1) / kAlign * kAlign;
	texDesc.MipLevels = CONTACT_PARTS;
	texDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
	localContactDepth.Create(texDesc, "SSS::LocalContactDepth");
	texDesc.Width /= 2;
	texDesc.Height /= 2;
	texDesc.MipLevels = CONTACT_PARTS - 1;
	texDesc.Format = DXGI_FORMAT_R32_UINT;
	localContactParts.Create(texDesc, "SSS::LocalContactParts");

	D3D11_BUFFER_DESC bufferDesc{
		.ByteWidth = sizeof(LightLimitFix::ContactLight) * LightLimitFix::MAX_LIGHTS,
		.Usage = D3D11_USAGE_DYNAMIC,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE,
		.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
		.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
		.StructureByteStride = sizeof(LightLimitFix::ContactLight)
	};
	localContactLights = std::make_unique<Buffer>(bufferDesc, nullptr, "SSS::LocalContactLights");
	D3D11_SHADER_RESOURCE_VIEW_DESC bufferViewDesc{ .Format = DXGI_FORMAT_UNKNOWN, .ViewDimension = D3D11_SRV_DIMENSION_BUFFER };
	bufferViewDesc.Buffer.NumElements = LightLimitFix::MAX_LIGHTS;
	localContactLights->CreateSRV(bufferViewDesc);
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
				// Each group shades the texels of two neighbouring rays
				context->Dispatch(dispatchData.WaveCount[0] / 2, dispatchData.WaveCount[1], dispatchData.WaveCount[2]);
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

	// Unbound while off: LoadLocalContact and GetLocalContactFaceShadow see zero dimensions, so no light is shadowed.
	const bool localContactDrawn = localContact.LocalContactEnable && DrawLocalContactShadows();
	ID3D11ShaderResourceView* localView = localContactDrawn ? localContactTexture->srv.get() : nullptr;
	context->PSSetShaderResources(46, 1, &localView);
}

void ScreenSpaceShadows::LoadSettings(json& o_json)
{
	bendSettings = o_json;
	localContact = o_json;
	// Malformed or hand-edited values: keep every setting in its slider range.
	localContact.LocalContactStrength = std::clamp(localContact.LocalContactStrength, 0.0f, 1.0f);
	localContact.LocalContactDistance = std::clamp(localContact.LocalContactDistance, 0.1f, 3.0f);
	localContact.LocalContactThickness = std::clamp(localContact.LocalContactThickness, 1.0f, 70.0f);
	localContact.LocalContactHardness = std::clamp(localContact.LocalContactHardness, 0.1f, 10.0f);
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
		CreateLocalContactResources();
	}
}
#undef I18N_KEY_PREFIX
