#include "ScreenSpaceShadows.h"
#include "Features/Upscaling/LegacyRenderScale.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/Common.h"
#include "EnginePorts/Engine.h"
#include "Features/ScreenSpaceShadows/ORGScreenSpaceShadows.h"
#include "Features/TerrainBlending.h"
#include "Features/Upscaling.h"
#include "RenderGraph/Frame/Variables.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/GpuBlock.h"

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

ScreenSpaceShadows::ScreenSpaceShadows()
{
	bendSettings.Enable.Bind(CS::SettingRegistry::Declare("ScreenSpaceShadows.Enable"));
	bendSettings.SampleCount.Bind(CS::SettingRegistry::Declare("ScreenSpaceShadows.SampleCount"));
}

namespace
{
	using BendCpu = ScreenSpaceShadows::BendSettings;
	using BendGpu = ScreenSpaceShadows::GpuBendSettings;

	using BendGpuBlock = CS::GpuBlock<BendGpu,
		CS::GpuField<&BendCpu::SurfaceThickness, &BendGpu::SurfaceThickness>,
		CS::GpuField<&BendCpu::BilinearThreshold, &BendGpu::BilinearThreshold>,
		CS::GpuField<&BendCpu::ShadowContrast, &BendGpu::ShadowContrast>,
		CS::GpuField<&BendCpu::Enable, &BendGpu::Enable>,
		CS::GpuField<&BendCpu::SampleCount, &BendGpu::SampleCount>>;
}

ScreenSpaceShadows::GpuBendSettings ScreenSpaceShadows::GetGpuSettings() const
{
	return BendGpuBlock::Fill(bendSettings);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::LocalContactSettings,
	LocalContactEnable,
	LocalContactStrength)

void ScreenSpaceShadows::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable"), bendSettings.Enable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Enable screen-space contact shadows from the sun/moon direction."));

	Util::SliderInt(T(TKEY("sample_count"), "Sample Count Multiplier"), bendSettings.SampleCount, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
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
	const bool localContactUnavailable = RenderGraph::Engine::GraphMode();
	if (localContactUnavailable)
		Util::Text::WrappedDisabled("%s", T(TKEY("local_contact_unavailable"), "Local light contact shadows are not available in this rendering mode yet."));
	Util::DisableGuard disableLocalContact(localContactUnavailable);
	ImGui::Checkbox(T(TKEY("local_contact_enable"), "Enable Local Light Contact Shadows"), &localContact.LocalContactEnable);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("local_contact_enable_tooltip"), "Traces the depth buffer toward nearby lights to darken them with small contact detail. Needs Light Limit Fix. Costs GPU time."));
	{
		Util::DisableGuard disable(!localContact.LocalContactEnable);
		ImGui::SliderFloat(T(TKEY("local_contact_strength"), "Strength"), &localContact.LocalContactStrength, 0.0f, 1.0f);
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
	if (localContactInvalidateRequested.exchange(false)) {
		pendingLocalContactShader.Cancel();
		localContactShader = nullptr;
		localContactFillShader = nullptr;
		localContactBlurShader = nullptr;
		nearestDepth.ClearShaderCache();
		localContactFailureGeneration = UINT64_MAX;
	}
	pendingLocalContactShader.Publish();
	if (pendingLocalContactShader.Pending())
		return false;
	if (localContactShader && localContactFillShader && localContactBlurShader)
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
		static constexpr auto path = L"Data\\Shaders\\ScreenSpaceShadows\\LocalContactCS.hlsl";
		pendingLocalContactShader.Add(localContactShader, path, defines);
		pendingLocalContactShader.Add(localContactFillShader, path, defines, "Fill");
		pendingLocalContactShader.Add(localContactBlurShader, path, std::move(defines), "Blur");
	}
	return false;
}

/** @brief Bounding sphere of an object that is small next to a light's reach, unlike the room around it. */
static const RE::NiBound* GetFixtureBound(RE::TESObjectREFR* a_ref, float a_lightRadius)
{
	auto* root = a_ref ? a_ref->Get3D() : nullptr;
	return root && root->worldBound.radius > 0.0f && root->worldBound.radius < 0.5f * a_lightRadius ? &root->worldBound : nullptr;
}

/** @brief Finds the largest object whose bounding box contains the light. Most lights are separate references, so nothing else links them. */
static RE::ObjectRefHandle FindLightFixture(const RE::NiPoint3& a_position, float a_lightRadius)
{
	auto* tes = CS_ENGINE_READ(TES, RecordTime, RE::TES::GetSingleton());
	// shortcut: searches only the light's own cell, extend to its neighbours if fixtures on exterior cell borders matter
	auto* cell = !tes ? nullptr : tes->interiorCell ? tes->interiorCell :
	                                                  tes->GetCell(a_position);
	if (!cell)
		return {};

	RE::NiPointer<RE::TESObjectREFR> fixture;
	float fixtureRadius = 0.0f;
	cell->ForEachReferenceInRange(a_position, a_lightRadius, [&](RE::TESObjectREFR* a_ref) {
		const auto* bound = GetFixtureBound(a_ref, a_lightRadius);
		if (!bound || bound->radius <= fixtureRadius || a_position.GetDistance(bound->center) > bound->radius)
			return RE::BSContainer::ForEachResult::kContinue;
		auto* base = a_ref->GetObjectReference();
		const auto* model = base ? base->As<RE::TESModel>() : nullptr;
		// Flames, glows and mist enclose lights too but cast no shadow.
		if (!model || !model->GetModel() || _strnicmp(model->GetModel(), "effects\\", 8) == 0)
			return RE::BSContainer::ForEachResult::kContinue;

		const auto local = a_ref->Get3D()->world.Invert() * a_position;
		const auto& [min, max] = base->boundData;
		if (local.x >= min.x && local.x <= max.x && local.y >= min.y && local.y <= max.y && local.z >= min.z && local.z <= max.z) {
			fixture.reset(a_ref);
			fixtureRadius = bound->radius;
		}
		return RE::BSContainer::ForEachResult::kContinue;
	});
	return fixture ? fixture->GetHandle() : RE::ObjectRefHandle{};
}

void ScreenSpaceShadows::UpdateLightFixtures()
{
	static constexpr uint32_t kSearchInterval = 60;  // frames
	const auto& llf = globals::features::lightLimitFix;
	const uint32_t frame = globals::state->frameCount;
	const size_t count = std::min<size_t>(llf.sceneLights.size(), LightLimitFix::MAX_LIGHTS);

	static std::vector<float4> spheres;
	spheres.assign(LightLimitFix::MAX_LIGHTS, float4{});
	for (size_t i = 0; i < count; i++) {
		auto* niLight = llf.sceneLights[i];
		const auto& position = niLight->world.translate;
		const float lightRadius = LLFCommon::RuntimeLightDataExt::Get(niLight)->radius;
		auto& entry = lightFixtures[niLight];
		entry.lastSeenFrame = frame;

		// A known fixture stays while the light is within its sphere, so flicker cannot switch it.
		const auto getBound = [&]() -> const RE::NiBound* {
			const auto* bound = GetFixtureBound(entry.ref.get().get(), lightRadius);
			return bound && position.GetDistance(bound->center) <= bound->radius ? bound : nullptr;
		};
		const auto* bound = getBound();
		if (!bound && frame >= entry.nextSearchFrame) {
			entry.ref = FindLightFixture(position, lightRadius);
			entry.nextSearchFrame = frame + kSearchInterval + static_cast<uint32_t>(i % kSearchInterval);  // spread over frames
			bound = getBound();
		}
		if (bound) {
			const auto center = bound->center - llf.eyePositionCached;
			spheres[i] = float4{ center.x, center.y, center.z, bound->radius };
		}
	}
	std::erase_if(lightFixtures, [&](const auto& a_item) { return a_item.second.lastSeenFrame != frame; });

	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped;
	DX::ThrowIfFailed(context->Map(lightFixtureSpheres->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	memcpy(mapped.pData, spheres.data(), spheres.size() * sizeof(float4));
	context->Unmap(lightFixtureSpheres->resource.get(), 0);
}

bool ScreenSpaceShadows::DrawLocalContactShadows()
{
	ZoneScopedS(8);
	CS_GPU_ZONE(globals::state->tracyCtx, "SSS - Local Contact");

	auto context = globals::d3d::context;
	auto& llf = globals::features::lightLimitFix;
	if (!LocalContactShadersReady() || !llf.loaded || !llf.lights || !llf.lightIndexList || !llf.lightGrid)
		return false;
	if (!nearestDepth.Build(globals::d3d::device, context) || nearestDepth.GetMipCount() < 2)
		return false;

	const auto* graphicsState = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
	const float2 renderSize = Util::RenderSize();
	const uint32_t sizeX = std::min(((uint32_t)renderSize.x + 1u) / 2u, localContactBlurred->desc.Width);
	const uint32_t sizeY = std::min(((uint32_t)renderSize.y + 1u) / 2u, localContactBlurred->desc.Height);

	LocalContactCB data{};
	data.FullSize[0] = (float)graphicsState->screenWidth;
	data.FullSize[1] = (float)graphicsState->screenHeight;
	data.OutputSize[0] = (float)sizeX;
	data.OutputSize[1] = (float)sizeY;
	data.NearestDepthMips = nearestDepth.GetMipCount();
	data.Strength = localContact.LocalContactStrength;
	localContactCB->Update(data);
	UpdateLightFixtures();

	globals::profiler->BeginPass("ScreenSpaceShadows::LocalContact");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("SSS - Local Contact");

	ID3D11Buffer* frameBuffer = *CS_ENGINE_READ(Shaders, RecordTime, globals::game::perFrame.get());
	context->CSSetConstantBuffers(12, 1, &frameBuffer);
	ID3D11Buffer* sharedBuffers[2]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	auto* buffer = localContactCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);

	const uint32_t groupsX = (sizeX + 7) / 8, groupsY = (sizeY + 7) / 8;
	ID3D11ShaderResourceView* nullViews[3]{};
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(0, 1, &depthSRV);
	auto* nearestSRV = nearestDepth.GetSRV();
	context->CSSetShaderResources(2, 1, &nearestSRV);
	auto* fixtureSRV = lightFixtureSpheres->srv.get();
	context->CSSetShaderResources(3, 1, &fixtureSRV);
	ID3D11ShaderResourceView* lightViews[3]{ llf.lights->srv.get(), llf.lightIndexList->srv.get(), llf.lightGrid->srv.get() };
	context->CSSetShaderResources(35, 3, lightViews);
	// The sparse trace covers every other texel per axis, packed in the corner of the blurred texture until the blur
	// overwrites it.
	auto* blurredUAV = localContactBlurred->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &blurredUAV, nullptr);
	context->CSSetShader(localContactShader.get(), nullptr, 0);
	context->Dispatch((groupsX + 1) / 2, (groupsY + 1) / 2, 1);

	auto* filledUAV = localContactFilled->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &filledUAV, nullptr);
	auto* traceSRV = localContactBlurred->srv.get();
	context->CSSetShaderResources(1, 1, &traceSRV);
	context->CSSetShader(localContactFillShader.get(), nullptr, 0);
	context->Dispatch(groupsX, groupsY, 1);
	context->CSSetShaderResources(35, 3, nullViews);
	context->CSSetShaderResources(1, 1, nullViews);

	context->CSSetUnorderedAccessViews(0, 1, &blurredUAV, nullptr);
	ID3D11ShaderResourceView* blurViews[2]{ nullptr, localContactFilled->srv.get() };
	context->CSSetShaderResources(0, 2, blurViews);
	context->CSSetShader(localContactBlurShader.get(), nullptr, 0);
	context->Dispatch(groupsX, groupsY, 1);
	context->CSSetShaderResources(1, 3, nullViews);
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullBuffer);

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
	globals::profiler->EndPass();

	return true;
}

void ScreenSpaceShadows::CreateLocalContactTextures()
{
	// Occlusion and view depth (see LocalContactCS.hlsl).
	D3D11_TEXTURE2D_DESC texDesc = shadowTextureDesc;
	texDesc.Width = (texDesc.Width + 1u) / 2u;
	texDesc.Height = (texDesc.Height + 1u) / 2u;
	texDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D };
	srvDesc.Texture2D.MipLevels = 1;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D };

	auto create = [&](const char* name) {
		auto texture = std::make_unique<Texture2D>(texDesc, name);
		texture->CreateSRV(srvDesc);
		texture->CreateUAV(uavDesc);
		return texture;
	};
	localContactFilled = create("ScreenSpaceShadows::LocalContact Filled");
	localContactBlurred = create("ScreenSpaceShadows::LocalContact Blurred");
}

uint ScreenSpaceShadows::GetScaledSampleCount()
{
	float2 renderSize = Util::RenderSize();
	return ScaleSampleCount(bendSettings.SampleCount, renderSize);
}

uint ScreenSpaceShadows::ScaleSampleCount(uint a_multiplier, float2 a_renderSize)
{
	// Scale sample count based on both dimensions relative to 1920x1080 reference
	float2 referenceRes = { 1920.0f, 1080.0f };
	float referenceArea = referenceRes.x * referenceRes.y;
	float currentArea = a_renderSize.x * a_renderSize.y;
	float areaScale = std::sqrt(currentArea / referenceArea);
	uint scaledSampleCount = static_cast<uint>(std::round(std::clamp(a_multiplier, 1u, 4u) * 60 * areaScale));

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

bool ScreenSpaceShadows::ShouldDraw() const
{
	return bendSettings.Enable && SkyFull();
}

bool ScreenSpaceShadows::SkyFull()
{
	return Snapshot::Core().fullSky;
}

ScreenSpaceShadows::Dispatches ScreenSpaceShadows::BuildDispatches() const
{
	// The world shadow scene's sun, the light the main view's accumulator renders with.
	const auto& direction = Snapshot::Core().dirLightDirection;
	float3 light = { direction.x, direction.y, direction.z };
	light.Normalize();
	float4 lightProjection = float4(-light.x, -light.y, -light.z, 0.0f);

	auto viewProjMat = Snapshot::FrameCamera::Main().GetCameraViewProj().Transpose();
	auto projectedLight = DirectX::SimpleMath::Vector4::Transform(lightProjection, viewProjMat);
	float lightProjectionF[4] = { projectedLight.x, projectedLight.y, projectedLight.z, projectedLight.w };

	float2 renderSize = Util::RenderSize();
	int viewportSize[2] = { (int)renderSize.x, (int)renderSize.y };

	int minRenderBounds[2] = { 0, 0 };
	int maxRenderBounds[2] = { viewportSize[0], viewportSize[1] };

	// The part of the depth texture the render covers. Native mode's world depth is the render size, all of it.
	const float2 dynamicRes = RenderGraph::Frame::Vars::WorldAtRender() ? float2{ 1.0f, 1.0f } : LegacyRenderScale::Configured();

	auto dispatchList = Bend::BuildDispatchList(lightProjectionF, viewportSize, minRenderBounds, maxRenderBounds);

	Dispatches dispatches;
	dispatches.count = static_cast<uint32_t>(std::clamp(dispatchList.DispatchCount, 0, static_cast<int>(Dispatches::kMax)));
	for (uint32_t i = 0; i < dispatches.count; i++) {
		auto& dispatchData = dispatchList.Dispatch[i];
		auto& data = dispatches.constants[i];
		data.LightCoordinate[0] = dispatchList.LightCoordinate_Shader[0];
		data.LightCoordinate[1] = dispatchList.LightCoordinate_Shader[1];
		data.LightCoordinate[2] = dispatchList.LightCoordinate_Shader[2];
		data.LightCoordinate[3] = dispatchList.LightCoordinate_Shader[3];

		data.WaveOffset[0] = dispatchData.WaveOffset_Shader[0];
		data.WaveOffset[1] = dispatchData.WaveOffset_Shader[1];

		data.FarDepthValue = 1.0f;
		data.NearDepthValue = 0.0f;

		data.DynamicRes = dynamicRes;

		data.InvDepthTextureSize[0] = 1.0f / (float)viewportSize[0];
		data.InvDepthTextureSize[1] = 1.0f / (float)viewportSize[1];

		data.settings = GetGpuSettings();

		for (int axis = 0; axis < 3; axis++)
			dispatches.groups[i][axis] = static_cast<uint32_t>(dispatchData.WaveCount[axis]);
	}
	return dispatches;
}

void ScreenSpaceShadows::DrawShadows()
{
	ZoneScopedS(8);
	CS_GPU_ZONE(globals::state->tracyCtx, "Screen Space Shadows");

	auto context = globals::d3d::context;

	auto* raymarch = GetComputeRaymarch();
	if (!raymarch)
		return;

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

	globals::profiler->BeginPass("ScreenSpaceShadows::RayMarch");

	if (globals::state->frameAnnotations) {
		globals::state->BeginPerfEvent("SSS - Ray March");
	}

	context->CSSetShader(raymarch, nullptr, 0);

	const auto dispatches = BuildDispatches();
	for (uint32_t i = 0; i < dispatches.count; i++) {
		{
			CS_GPU_ZONE(globals::state->tracyCtx, "SSS - Dispatch CB");
			raymarchCB->Update(dispatches.constants[i]);
		}

		{
			CS_GPU_ZONE(globals::state->tracyCtx, "SSS - Dispatch Sweep");
			context->Dispatch(dispatches.groups[i][0], dispatches.groups[i][1], dispatches.groups[i][2]);
		}
	}

	if (globals::state->frameAnnotations) {
		globals::state->EndPerfEvent();
	}

	globals::profiler->EndPass();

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

	// The ORG path: its passes run in the Prepass anchor's epoch, right after the features' PostPrepass.
	if (auto* view = ORGScreenSpaceShadows::Get().Prepass()) {
		context->PSSetShaderResources(45, 1, &view);
		return;
	}

	EnsureShadowTexture();

	float white[4] = { 1, 1, 1, 1 };
	globals::profiler->BeginPass("ScreenSpaceShadows::Clear");
	context->ClearUnorderedAccessViewFloat(screenSpaceShadowsTexture->uav.get(), white);
	globals::profiler->EndPass();

	if (ShouldDraw())
		DrawShadows();

	auto view = screenSpaceShadowsTexture->srv.get();
	context->PSSetShaderResources(45, 1, &view);

	// Unbound while off: GetLocalContactShadow sees zero dimensions and skips its loads.
	const bool localContactDrawn = localContact.LocalContactEnable && !RenderGraph::Engine::GraphMode() && DrawLocalContactShadows();
	ID3D11ShaderResourceView* localView = localContactDrawn ? localContactBlurred->srv.get() : nullptr;
	context->PSSetShaderResources(46, 1, &localView);
}

void ScreenSpaceShadows::LoadSettings(json& o_json)
{
	bendSettings = o_json;
	localContact = o_json;
	// Malformed or hand-edited values: keep every setting in its slider range.
	localContact.LocalContactStrength = std::clamp(localContact.LocalContactStrength, 0.0f, 1.0f);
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
	raymarchCB = new ConstantBuffer(ConstantBufferDesc<RaymarchCB>(), "ScreenSpaceShadows::RaymarchCB");
	// Local contact shadows are only drawn in the D3D11 mode.
	if (!RenderGraph::Engine::GraphMode()) {
		nearestDepth.SetupResources();
		localContactCB = new ConstantBuffer(ConstantBufferDesc<LocalContactCB>(), "ScreenSpaceShadows::LocalContactCB");

		{
			D3D11_BUFFER_DESC desc{};
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(float4);
			desc.ByteWidth = sizeof(float4) * LightLimitFix::MAX_LIGHTS;
			lightFixtureSpheres = std::make_unique<Buffer>(desc, nullptr, "ScreenSpaceShadows::LightFixtureSpheres");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.NumElements = LightLimitFix::MAX_LIGHTS;
			lightFixtureSpheres->CreateSRV(srvDesc);
		}
	}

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
		Util::SetResourceName(pointBorderSampler, "ScreenSpaceShadows::PointBorderSampler");
	}

	{
		auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
		auto shadowMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];

		REX::W32::AsReal(shadowMask.texture)->GetDesc(&shadowTextureDesc);
		REX::W32::AsReal(shadowMask.SRV)->GetDesc(&shadowTextureSrvDesc);

		// Store normal front-facing visibility and the reversed depth-offset
		// visibility used by back-facing SSS/transmission receivers.
		shadowTextureDesc.Format = DXGI_FORMAT_R8G8_UNORM;
		shadowTextureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		shadowTextureSrvDesc.Format = shadowTextureDesc.Format;

		// The ORG path's texture has the same description. The D3D11 one is made only when the D3D11 path runs.
		ORGScreenSpaceShadows::Get().Setup(shadowTextureDesc);
		if (!RenderGraph::Engine::GraphMode())
			CreateLocalContactTextures();
	}
}

void ScreenSpaceShadows::EnsureShadowTexture()
{
	if (screenSpaceShadowsTexture)
		return;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = shadowTextureDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 }
	};
	screenSpaceShadowsTexture = new Texture2D(shadowTextureDesc, "ScreenSpaceShadows::ShadowTexture");
	screenSpaceShadowsTexture->CreateSRV(shadowTextureSrvDesc);
	screenSpaceShadowsTexture->CreateUAV(uavDesc);
}
#undef I18N_KEY_PREFIX
