#include "DynamicCubemaps.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include <DDSTextureLoader.h>
#include <DirectXTex.h>
#include <cassert>

#include "Deferred.h"
#include "DynamicCubemaps/ORGDynamicCubemaps.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/GpuBlock.h"
#include "Utils/Serialize.h"

DynamicCubemaps::DynamicCubemaps()
{
	settings.EnabledSSR.Bind(CS::SettingRegistry::Declare("DynamicCubemaps.EnabledSSR"));
}

namespace
{
	using CubemapsCpu = DynamicCubemaps::Settings;
	using CubemapsGpu = DynamicCubemaps::GpuSettings;

	using CubemapsGpuBlock = CS::GpuBlock<CubemapsGpu,
		CS::GpuField<&CubemapsCpu::EnabledCreator, &CubemapsGpu::EnabledCreator>,
		CS::GpuField<&CubemapsCpu::EnabledSSR, &CubemapsGpu::EnabledSSR>,
		CS::GpuColour<&CubemapsCpu::CubemapColor, &CubemapsGpu::CubemapColor>>;
}

DynamicCubemaps::GpuSettings DynamicCubemaps::GetCommonBufferData() const
{
	return CubemapsGpuBlock::Fill(settings, [](float* a_colour) { globals::features::linearLighting.SRGBToWorking(a_colour); });
}

#define I18N_KEY_PREFIX "feature.dynamic_cubemaps."

constexpr auto MIPLEVELS = 9;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	DynamicCubemaps::Settings,
	EnabledSSR,
	EnabledCreator);

std::vector<std::pair<std::string_view, std::string_view>> DynamicCubemaps::GetShaderDefineOptions()
{
	std::vector<std::pair<std::string_view, std::string_view>> result;
	if (settings.EnabledSSR.Get()) {
		result.push_back({ "ENABLESSR", "" });
	}

	return result;
}

void DynamicCubemaps::DrawSettings()
{
	recompileFlag |= Util::Checkbox(T(TKEY("enable_ssr"), "Enable Screen Space Reflections"), settings.EnabledSSR);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_ssr_tooltip"), "Enable Screen Space Reflections on Water"));
	}

	ImGui::SeparatorText(T(TKEY("dynamic_cubemap_creator"), "Dynamic Cubemap Creator"));
	ImGui::Text("%s", T(TKEY("creator_info"), "You must enable creator mode by adding the shader define CREATOR"));
	ImGui::Checkbox(T(TKEY("enable_creator"), "Enable Creator"), reinterpret_cast<bool*>(&settings.EnabledCreator));
	if (settings.EnabledCreator) {
		ImGui::ColorEdit3(T(TKEY("color"), "Color"), reinterpret_cast<float*>(&settings.CubemapColor));
		ImGui::SliderFloat(T(TKEY("roughness"), "Roughness"), &settings.CubemapColor.w, 0.0f, 1.0f, "%.2f");
		if (Util::Button(T(TKEY("export"), "Export"))) {
			auto device = globals::d3d::device;
			auto context = globals::d3d::context;

			D3D11_TEXTURE2D_DESC texDesc{};
			texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			texDesc.Height = 1;
			texDesc.Width = 1;
			texDesc.ArraySize = 6;
			texDesc.MipLevels = 1;
			texDesc.SampleDesc.Count = 1;
			texDesc.Usage = D3D11_USAGE_DEFAULT;
			texDesc.BindFlags = 0;
			texDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

			D3D11_SUBRESOURCE_DATA subresourceData[6];

			struct PixelData
			{
				uint8_t r, g, b, a;
			};

			static PixelData colorPixel{};

			colorPixel = { (uint8_t)((settings.CubemapColor.x * 255.0f) + 0.5f),
				(uint8_t)((settings.CubemapColor.y * 255.0f) + 0.5f),
				(uint8_t)((settings.CubemapColor.z * 255.0f) + 0.5f),
				std::min((uint8_t)254u, (uint8_t)((settings.CubemapColor.w * 255.0f) + 0.5f)) };

			static PixelData emptyPixel{};

			subresourceData[0].pSysMem = &colorPixel;
			subresourceData[0].SysMemPitch = sizeof(PixelData);
			subresourceData[0].SysMemSlicePitch = sizeof(PixelData);

			for (uint i = 1; i < 6; i++) {
				subresourceData[i].pSysMem = &emptyPixel;
				subresourceData[i].SysMemPitch = sizeof(PixelData);
				subresourceData[i].SysMemSlicePitch = sizeof(PixelData);
			}

			winrt::com_ptr<ID3D11Texture2D> tempTexture;
			DirectX::ScratchImage image;

			try {
				DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, subresourceData, tempTexture.put()));
				DX::ThrowIfFailed(CaptureTexture(device, context, tempTexture.get(), image));

				if (std::filesystem::create_directories(defaultDynamicCubeMapSavePath)) {
					logger::info("Missing DynamicCubeMap Creator directory created: {}", defaultDynamicCubeMapSavePath);
				}

				std::filesystem::path DynamicCubeMapSavePath = defaultDynamicCubeMapSavePath;
				std::filesystem::path filename(std::format("R{:03d}G{:03d}B{:03d}A{:03d}.dds", colorPixel.r, colorPixel.g, colorPixel.b, colorPixel.a));
				DynamicCubeMapSavePath /= filename;

				if (std::filesystem::exists(DynamicCubeMapSavePath)) {
					logger::info("DynamicCubeMap Creator file for {} already exists, skipping.", filename.string());
				} else {
					DX::ThrowIfFailed(SaveToDDSFile(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, DynamicCubeMapSavePath.c_str()));
					logger::info("DynamicCubeMap Creator file for {} written", filename.string());
				}

			} catch (const std::exception& e) {
				logger::error("Failed in DynamicCubeMap Creator file: {} {}", defaultDynamicCubeMapSavePath, e.what());
			}

			image.Release();
		}
	}
}

void DynamicCubemaps::LoadSettings(json& o_json)
{
	settings = o_json;
	if (auto it = o_json.find("CubemapColor"); it != o_json.end() && it->is_array() && it->size() == 4) {
		auto& color = settings.CubemapColor;
		it->get_to(color);
		color.x = std::clamp(color.x, 0.0f, 1.0f);
		color.y = std::clamp(color.y, 0.0f, 1.0f);
		color.z = std::clamp(color.z, 0.0f, 1.0f);
		color.w = std::clamp(color.w, 0.0f, 1.0f);
	}
	recompileFlag = true;
}

void DynamicCubemaps::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["CubemapColor"] = settings.CubemapColor;
}

void DynamicCubemaps::RestoreDefaultSettings()
{
	settings = {};
	recompileFlag = true;
}

void DynamicCubemaps::DataLoaded()
{
	MenuOpenCloseEventHandler::Register();
}

RE::BSEventNotifyControl MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	// When entering a new cell, reset the capture
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME) {
		if (!a_event->opening) {
			auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			dynamicCubemaps.resetCapture[0] = true;
			dynamicCubemaps.resetCapture[1] = true;
		}
	}
	return RE::BSEventNotifyControl::kContinue;
}

bool MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = CS_ENGINE_READ(UI, Other, globals::game::ui);

	if (!ui) {
		logger::error("UI event source not found");
		return false;
	}

	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);

	logger::info("Registered {}", typeid(singleton).name());

	return true;
}

void DynamicCubemaps::ClearShaderCache()
{
	resetCapture[0] = resetCapture[1] = true;
	cubemapValid[0] = cubemapValid[1] = false;
	nextTask = NextTask::kCaptureInferAndIrradianceA;
	ORGDynamicCubemaps::Get().ClearShaderCache();
	if (detectCaptureLightingCS) {
		detectCaptureLightingCS->Release();
		detectCaptureLightingCS = nullptr;
	}
	if (updateCubemapCS) {
		updateCubemapCS->Release();
		updateCubemapCS = nullptr;
	}
	if (updateCubemapReflectionsCS) {
		updateCubemapReflectionsCS->Release();
		updateCubemapReflectionsCS = nullptr;
	}
	if (updateCubemapFakeReflectionsCS) {
		updateCubemapFakeReflectionsCS->Release();
		updateCubemapFakeReflectionsCS = nullptr;
	}
	if (inferCubemapCS) {
		inferCubemapCS->Release();
		inferCubemapCS = nullptr;
	}
	if (inferCubemapReflectionsCS) {
		inferCubemapReflectionsCS->Release();
		inferCubemapReflectionsCS = nullptr;
	}
	if (inferCubemapFakeReflectionsCS) {
		inferCubemapFakeReflectionsCS->Release();
		inferCubemapFakeReflectionsCS = nullptr;
	}
	if (specularIrradianceCS) {
		specularIrradianceCS->Release();
		specularIrradianceCS = nullptr;
	}
	if (bc6hEncodeCS) {
		bc6hEncodeCS->Release();
		bc6hEncodeCS = nullptr;
	}
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderDetectLighting()
{
	if (!detectCaptureLightingCS) {
		logger::debug("Compiling DetectCaptureLightingCS");
		detectCaptureLightingCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\DetectCaptureLightingCS.hlsl", {}, "cs_5_0"));
	}
	return detectCaptureLightingCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdate()
{
	if (!updateCubemapCS) {
		logger::debug("Compiling UpdateCubemapCS");
		updateCubemapCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", {}, "cs_5_0"));
	}
	return updateCubemapCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdateReflections()
{
	if (!updateCubemapReflectionsCS) {
		logger::debug("Compiling UpdateCubemapCS REFLECTIONS");
		updateCubemapReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", { { "REFLECTIONS", "" } }, "cs_5_0"));
	}
	return updateCubemapReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdateFakeReflections()
{
	if (!updateCubemapFakeReflectionsCS) {
		logger::debug("Compiling UpdateCubemapCS FAKEREFLECTIONS");
		updateCubemapFakeReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", { { "FAKEREFLECTIONS", "" } }, "cs_5_0"));
	}
	return updateCubemapFakeReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrence()
{
	if (!inferCubemapCS) {
		logger::debug("Compiling InferCubemapCS");
		inferCubemapCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", {}, "cs_5_0"));
	}
	return inferCubemapCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrenceReflections()
{
	if (!inferCubemapReflectionsCS) {
		logger::debug("Compiling InferCubemapCS REFLECTIONS");
		inferCubemapReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", { { "REFLECTIONS", "" } }, "cs_5_0"));
	}
	return inferCubemapReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrenceFakeReflections()
{
	if (!inferCubemapFakeReflectionsCS) {
		logger::debug("Compiling InferCubemapCS FAKEREFLECTIONS");
		inferCubemapFakeReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", { { "FAKEREFLECTIONS", "" } }, "cs_5_0"));
	}
	return inferCubemapFakeReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderSpecularIrradiance()
{
	if (!specularIrradianceCS) {
		logger::debug("Compiling SpecularIrradianceCS");
		specularIrradianceCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\SpecularIrradianceCS.hlsl", {}, "cs_5_0"));
	}
	return specularIrradianceCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderBC6HEncode()
{
	if (!bc6hEncodeCS) {
		logger::debug("Compiling BC6HEncodeCS");
		bc6hEncodeCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\BC6HEncodeCS.hlsl", {}, "cs_5_0"));
	}
	return bc6hEncodeCS;
}

DynamicCubemaps::UpdateCubemapCB DynamicCubemaps::NextCaptureConstants(bool a_reflections)
{
	const uint index = a_reflections ? 1 : 0;

	UpdateCubemapCB updateData{};

	updateData.CameraPreviousPosAdjust = cameraPreviousPosAdjust[index];
	updateData.CaptureIndex = index;
	// Game time: a repeated snapshot adds nothing to the capture's blend, a dropped one adds all its time.
	updateData.CaptureDeltaTime = std::max(0.0f, globals::state->Timer() - previousCaptureTime[index]);
	updateData.ResetCapture = resetCapture[index].exchange(false);
	previousCaptureTime[index] = globals::state->Timer();

	auto eyePosition = Util::GetEyePosition();

	cameraPreviousPosAdjust[index] = float3{ eyePosition.x, eyePosition.y, eyePosition.z };
	return updateData;
}

void DynamicCubemaps::UpdateCubemapCapture(bool a_reflections)
{
	auto renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);
	auto context = globals::d3d::context;

	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto& main = renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];

	// Engine target fields can be tripwire handles: DXVK takes the wrapped objects.
	ID3D11ShaderResourceView* srvs[2] = { RenderGraph::Engine::Tripwire::Unwrap(depth.depthSRV), RenderGraph::Engine::Tripwire::Unwrap(main.SRV) };
	context->CSSetShaderResources(0, 2, srvs);

	ID3D11UnorderedAccessView* uavs[4];
	if (a_reflections) {
		uavs[0] = envCaptureReflectionsTexture->uav.get();
		uavs[1] = envCaptureRawReflectionsTexture->uav.get();
		uavs[2] = envCapturePositionReflectionsTexture->uav.get();
	} else {
		uavs[0] = envCaptureTexture->uav.get();
		uavs[1] = envCaptureRawTexture->uav.get();
		uavs[2] = envCapturePositionTexture->uav.get();
	}

	uavs[3] = captureLightingState->UAV();
	context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);

	updateCubemapCB->Update(NextCaptureConstants(a_reflections));

	ID3D11Buffer* buffer = updateCubemapCB->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);

	context->CSSetShader(GetComputeShaderDetectLighting(), nullptr, 0);
	globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::DetectLightingReflections" : "DynamicCubemaps::DetectLighting");
	context->Dispatch(1, 1, 1);
	globals::profiler->EndPass();

	context->CSSetShader(a_reflections ? (fakeReflections ? GetComputeShaderUpdateFakeReflections() : GetComputeShaderUpdateReflections()) : GetComputeShaderUpdate(), nullptr, 0);

	globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::CaptureReflections" : "DynamicCubemaps::Capture");
	context->Dispatch((uint32_t)std::ceil(envCaptureTexture->desc.Width / 8.0f), (uint32_t)std::ceil(envCaptureTexture->desc.Height / 8.0f), 6);
	globals::profiler->EndPass();

	uavs[0] = nullptr;
	uavs[1] = nullptr;
	uavs[2] = nullptr;
	uavs[3] = nullptr;
	context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	context->CSSetShaderResources(0, 2, srvs);

	buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &buffer);

	context->CSSetShader(nullptr, nullptr, 0);
}

/**
 * @brief Infers local reflection information from captured cubemap data.
 *
 * @param a_reflections If true, infers from the reflections capture; otherwise from the base capture.
 */
void DynamicCubemaps::Inferrence(bool a_reflections)
{
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto context = globals::d3d::context;

	// Infer local reflection information
	ID3D11UnorderedAccessView* uav = envInferredTexture->uav.get();

	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::CaptureMipsReflections" : "DynamicCubemaps::CaptureMips");
	context->GenerateMips((a_reflections ? envCaptureReflectionsTexture : envCaptureTexture)->srv.get());
	globals::profiler->EndPass();

	auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	ID3D11ShaderResourceView* srvs[3] = { (a_reflections ? envCaptureReflectionsTexture : envCaptureTexture)->srv.get(), RenderGraph::Engine::Tripwire::Unwrap(cubemap.SRV), defaultCubemap };
	context->CSSetShaderResources(0, 3, srvs);

	context->CSSetSamplers(0, 1, &computeSampler);

	context->CSSetShader(a_reflections ? (fakeReflections ? GetComputeShaderInferrenceFakeReflections() : GetComputeShaderInferrenceReflections()) : GetComputeShaderInferrence(), nullptr, 0);

	globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::InferReflections" : "DynamicCubemaps::Infer");
	context->Dispatch((uint32_t)std::ceil(envCaptureTexture->desc.Width / 8.0f), (uint32_t)std::ceil(envCaptureTexture->desc.Height / 8.0f), 6);
	globals::profiler->EndPass();

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	srvs[2] = nullptr;
	context->CSSetShaderResources(0, 3, srvs);

	uav = nullptr;

	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->CSSetShader(nullptr, 0, 0);

	ID3D11SamplerState* sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);
}

/**
 * @brief Computes pre-filtered specular environment maps for a specified mip range.
 *
 * When `a_doSetup` is true, copies inferred cubemap faces and regenerates mipmaps before filtering.
 *
 * @param a_reflections If true, processes reflections texture; otherwise, base texture.
 * @param a_startLevel Starting mip level for filtering (inclusive).
 * @param a_endLevel Ending mip level for filtering (exclusive).
 * @param a_doSetup If true, performs face copying and mipmap generation before filtering.
 */
void DynamicCubemaps::Irradiance(bool a_reflections, uint32_t a_startLevel, uint32_t a_endLevel, bool a_doSetup)
{
	auto context = globals::d3d::context;

	if (a_doSetup) {
		globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::PrepareIrradianceReflections" : "DynamicCubemaps::PrepareIrradiance");
		for (uint face = 0; face < 6; face++) {
			uint srcSubresourceIndex = D3D11CalcSubresource(0, face, MIPLEVELS);
			context->CopySubresourceRegion(envFilteredTexture->resource.get(), D3D11CalcSubresource(0, face, MIPLEVELS), 0, 0, 0, envInferredTexture->resource.get(), srcSubresourceIndex, nullptr);
		}

		auto srv = envInferredTexture->srv.get();
		context->GenerateMips(srv);
		globals::profiler->EndPass();
	}

	// Compute pre-filtered specular environment map for the requested mip range.
	{
		auto srv = envInferredTexture->srv.get();
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetSamplers(0, 1, &computeSampler);
		context->CSSetShader(GetComputeShaderSpecularIrradiance(), nullptr, 0);

		ID3D11Buffer* buffer = spmapCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		float const delta_roughness = 1.0f / std::max(float(MIPLEVELS - 1), 1.0f);

		// Advance size to match a_startLevel.
		std::uint32_t size = std::max(envTexture->desc.Width, envTexture->desc.Height) / 2;
		for (uint32_t i = 1; i < a_startLevel; i++)
			size /= 2;

		// Suffix: A = level 1, BA = levels 2..N-1, BB = last level.
		static constexpr std::string_view passNames[2][3] = {
			{ "DynamicCubemaps::IrradianceA", "DynamicCubemaps::IrradianceBA", "DynamicCubemaps::IrradianceBB" },
			{ "DynamicCubemaps::IrradianceReflectionsA", "DynamicCubemaps::IrradianceReflectionsBA", "DynamicCubemaps::IrradianceReflectionsBB" }
		};
		const uint32_t suffix = (a_startLevel == 1) ? 0u : (a_endLevel == MIPLEVELS) ? 2u :
		                                                                               1u;
		globals::profiler->BeginPass(passNames[a_reflections ? 1 : 0][suffix]);
		for (std::uint32_t level = a_startLevel; level < a_endLevel; level++, size /= 2) {
			const UINT numGroups = (UINT)std::max(1u, (size + 7u) / 8u);

			const SpecularMapFilterSettingsCB spmapConstants = { level * delta_roughness };
			spmapCB->Update(spmapConstants);

			auto uav = uavArray[level - 1];

			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->Dispatch(numGroups, numGroups, 6);
		}
		globals::profiler->EndPass();
	}

	ID3D11ShaderResourceView* nullSRV = { nullptr };
	ID3D11SamplerState* nullSampler = { nullptr };
	ID3D11Buffer* nullBuffer = { nullptr };
	ID3D11UnorderedAccessView* nullUAV = { nullptr };

	context->CSSetShaderResources(0, 1, &nullSRV);
	context->CSSetSamplers(0, 1, &nullSampler);
	context->CSSetShader(nullptr, 0, 0);
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
}

void DynamicCubemaps::CompressToBC6H(bool a_reflections)
{
	auto context = globals::d3d::context;

	auto shader = GetComputeShaderBC6HEncode();
	if (!shader) {
		logger::error("BC6HEncodeCS failed to compile; BC6H compression disabled");
		return;
	}

	auto* srcSRV = envFilteredTextureArraySRV;

	context->CSSetShader(shader, nullptr, 0);
	context->CSSetShaderResources(0, 1, &srcSRV);

	ID3D11Buffer* cb = bc6hEncodeCB->CB();
	context->CSSetConstantBuffers(0, 1, &cb);

	std::uint32_t mipDim = std::max(envTexture->desc.Width, envTexture->desc.Height);

	globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::BC6HReflections" : "DynamicCubemaps::BC6H");
	for (std::uint32_t level = 0; level < bc6hMipLevels; ++level) {
		std::uint32_t srcWidth = std::max(1u, mipDim >> level);
		std::uint32_t srcHeight = std::max(1u, mipDim >> level);
		std::uint32_t blocksX = std::max(1u, srcWidth / 4);
		std::uint32_t blocksY = std::max(1u, srcHeight / 4);

		BC6HEncodeCB cbData{};
		cbData.TextureSizeInBlocksX = blocksX;
		cbData.TextureSizeInBlocksY = blocksY;
		cbData.MipLevel = level;
		bc6hEncodeCB->Update(cbData);

		context->CSSetUnorderedAccessViews(0, 1, &bc6hScratchUAVs[level], nullptr);

		std::uint32_t dispatchX = std::max(1u, (blocksX + 7) / 8);
		std::uint32_t dispatchY = std::max(1u, (blocksY + 7) / 8);
		context->Dispatch(dispatchX, dispatchY, 6);
	}
	globals::profiler->EndPass();

	{
		ID3D11ShaderResourceView* nullSRV = nullptr;
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetShaderResources(0, 1, &nullSRV);
		context->CSSetConstantBuffers(0, 1, &nullBuffer);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	globals::profiler->BeginPass(a_reflections ? "DynamicCubemaps::PublishReflections" : "DynamicCubemaps::Publish");
	auto dst = a_reflections ? envReflectionsTextureBC6H : envTextureBC6H;
	for (std::uint32_t level = 0; level < bc6hMipLevels; ++level) {
		for (std::uint32_t face = 0; face < 6; ++face) {
			const bool tail = level >= bc6hScratchMipLevels;
			ID3D11Resource* src = tail ? bc6hTailScratchTexture->resource.get() : bc6hScratchTexture->resource.get();
			UINT srcSubresource = tail ? D3D11CalcSubresource(0, (level - bc6hScratchMipLevels) * 6 + face, 1) : D3D11CalcSubresource(level, face, bc6hScratchMipLevels);
			context->CopySubresourceRegion(dst->resource.get(), D3D11CalcSubresource(level, face, bc6hMipLevels), 0, 0, 0, src, srcSubresource, nullptr);
		}
	}
	context->CopyResource((a_reflections ? envReflectionsTexture : envTexture)->resource.get(), envFilteredTexture->resource.get());
	cubemapValid[a_reflections ? 1 : 0] = true;
	globals::profiler->EndPass();
}

void DynamicCubemaps::BeginUpdate()
{
	// Reset capture when game time jumps (wait menu, timescale changes, console commands)
	if (const auto& snapshot = Snapshot::Current()) {
		float currentHoursPassed = snapshot->gameDaysPassed * 24.0f;
		float hoursPassedDiff = std::abs(currentHoursPassed - previousHoursPassed);
		previousHoursPassed = currentHoursPassed;

		if (hoursPassedDiff >= 0.01f) {  // ~36 seconds game time
			resetCapture[0] = true;
			resetCapture[1] = true;
		}
	}

	if (recompileFlag) {
		logger::debug("Recompiling for Dynamic Cubemaps");
		auto shaderCache = globals::shaderCache;
		if (!shaderCache->Clear("Data//Shaders//ISReflectionsRayTracing.hlsl"))
			// if can't find specific hlsl file cache, clear all image space files
			shaderCache->Clear(RE::BSShader::Types::ImageSpace);
		recompileFlag = false;
	}
}

DynamicCubemaps::UpdateStep DynamicCubemaps::NextUpdateStep()
{
	static constexpr uint32_t kIrradianceSplit = 2;
	static constexpr uint32_t kIrradianceSplitB = MIPLEVELS - 1;

	UpdateStep step{};
	switch (nextTask) {
	case NextTask::kCaptureInferAndIrradianceA:
		step = { .reflections = false, .capture = true, .irradianceStart = 1, .irradianceEnd = kIrradianceSplit };
		nextTask = NextTask::kIrradianceBA;
		break;

	case NextTask::kIrradianceBA:
		step = { .reflections = false, .irradianceStart = kIrradianceSplit, .irradianceEnd = kIrradianceSplitB };
		nextTask = NextTask::kIrradianceBBAndBC6H;
		break;

	case NextTask::kIrradianceBBAndBC6H:
		step = { .reflections = false, .irradianceStart = kIrradianceSplitB, .irradianceEnd = MIPLEVELS, .publish = true };
		nextTask = activeReflections ? NextTask::kCaptureInferAndIrradianceA2 : NextTask::kCaptureInferAndIrradianceA;
		break;

	case NextTask::kCaptureInferAndIrradianceA2:
		step = { .reflections = true, .capture = true, .irradianceStart = 1, .irradianceEnd = kIrradianceSplit };
		nextTask = NextTask::kIrradianceBA2;
		break;

	case NextTask::kIrradianceBA2:
		step = { .reflections = true, .irradianceStart = kIrradianceSplit, .irradianceEnd = kIrradianceSplitB };
		nextTask = NextTask::kIrradianceBBAndBC6H2;
		break;

	case NextTask::kIrradianceBBAndBC6H2:
		step = { .reflections = true, .irradianceStart = kIrradianceSplitB, .irradianceEnd = MIPLEVELS, .publish = true };
		nextTask = NextTask::kCaptureInferAndIrradianceA;
		break;
	}
	return step;
}

/**
 * @brief Advances the cubemap update pipeline state machine by one task.
 *
 * Executes the next step in a multi-frame sequence that captures, infers, filters,
 * and compresses environment cubemaps. Resets capture when game time jumps
 * significantly and recompiles shaders if needed. Processes either the base or
 * reflection variant depending on the current task.
 */
void DynamicCubemaps::UpdateCubemap()
{
	// On the render graph the step ran at the DeferredPasses anchor, earlier in this frame (ORGDynamicCubemaps).
	if (ORGDynamicCubemaps::Get().AfterUpdate())
		return;

	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "Cubemap Update");

	BeginUpdate();

	if (!GetComputeShaderDetectLighting() || !GetComputeShaderUpdate() || !GetComputeShaderInferrence() || !GetComputeShaderSpecularIrradiance() || !GetComputeShaderBC6HEncode())
		return;
	if (activeReflections && !(fakeReflections ?
									 (GetComputeShaderUpdateFakeReflections() && GetComputeShaderInferrenceFakeReflections()) :
									 (GetComputeShaderUpdateReflections() && GetComputeShaderInferrenceReflections())))
		return;

	const auto step = NextUpdateStep();
	if (step.capture) {
		UpdateCubemapCapture(step.reflections);
		Inferrence(step.reflections);
	}
	Irradiance(step.reflections, step.irradianceStart, step.irradianceEnd, /*doSetup=*/step.capture);
	if (step.publish)
		CompressToBC6H(step.reflections);
}

void DynamicCubemaps::PostDeferred()
{
	auto context = globals::d3d::context;

	ID3D11ShaderResourceView* views[2] = {
		cubemapValid[activeReflections ? 1 : 0] ? (activeReflections ? envReflectionsTextureBC6H : envTextureBC6H)->srv.get() : nullptr,
		cubemapValid[0] ? envTextureBC6H->srv.get() : nullptr
	};
	boundReflectionsView = views[0];
	boundReflectionsId = !cubemapValid[activeReflections ? 1 : 0] ? std::string_view{} :
	                     activeReflections                       ? ORGDynamicCubemaps::kEnvReflectionsBC6HId :
	                                                               ORGDynamicCubemaps::kEnvBC6HId;
	context->PSSetShaderResources(30, 2, views);
}

namespace
{
	/** @brief A Texture2D over an exported render-graph texture and its SRV, for the readers of the D3D11 path's textures. */
	Texture2D* WrapExported(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_srv)
	{
		a_texture->AddRef();  // the wrapper takes a reference of its own
		auto* wrapper = new Texture2D(a_texture);
		wrapper->srv.copy_from(a_srv);
		return wrapper;
	}
}

void DynamicCubemaps::SetupResources()
{
	GetComputeShaderDetectLighting();
	GetComputeShaderUpdate();
	GetComputeShaderUpdateReflections();
	GetComputeShaderInferrence();
	GetComputeShaderInferrenceReflections();
	GetComputeShaderSpecularIrradiance();
	GetComputeShaderBC6HEncode();

	auto device = globals::d3d::device;

	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &computeSampler));
		Util::SetResourceName(computeSampler, "DynamicCubemaps::ComputeSampler");
	}

	updateCubemapCB = new ConstantBuffer(ConstantBufferDesc<UpdateCubemapCB>(), "DynamicCubemaps::UpdateCubemapCB");
	bc6hEncodeCB = new ConstantBuffer(ConstantBufferDesc<BC6HEncodeCB>(), "DynamicCubemaps::BC6HEncodeCB");
	spmapCB = new ConstantBuffer(ConstantBufferDesc<SpecularMapFilterSettingsCB>(), "DynamicCubemaps::SpmapCB");

	{
		winrt::com_ptr<ID3D11Resource> defaultCubemapResource;
		DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\DynamicCubemaps\\defaultcubemap.dds", defaultCubemapResource.put(), &defaultCubemap);
		Util::SetResourceName(defaultCubemapResource.get(), "DynamicCubemaps::DefaultCubemap");
		Util::SetResourceName(defaultCubemap, "DynamicCubemaps::DefaultCubemap SRV");
	}

	// In graph mode the update runs on the render graph, whose exported textures the readers of the D3D11 path's take.
	auto& graph = ORGDynamicCubemaps::Get();
	if (graph.Setup()) {
		const auto outputs = graph.Exported();
		envTexture = WrapExported(outputs.env, outputs.envSRV);
		envReflectionsTexture = WrapExported(outputs.envReflections, outputs.envReflectionsSRV);
		envTextureBC6H = WrapExported(outputs.bc6h, outputs.bc6hSRV);
		envReflectionsTextureBC6H = WrapExported(outputs.bc6hReflections, outputs.bc6hReflectionsSRV);
		return;
	}
	CreateD3D11Textures();
}

void DynamicCubemaps::CreateD3D11Textures()
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto device = globals::d3d::device;

	auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	{
		D3D11_TEXTURE2D_DESC texDesc;
		REX::W32::AsReal(cubemap.texture)->GetDesc(&texDesc);
		assert(texDesc.Width == (1u << (MIPLEVELS - 1)));

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		REX::W32::AsReal(cubemap.SRV)->GetDesc(&srvDesc);

		texDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;

		// Create additional resources

		texDesc.MipLevels = MIPLEVELS;
		texDesc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
		texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		srvDesc.Format = texDesc.Format;
		srvDesc.TextureCube.MipLevels = MIPLEVELS;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.MipSlice = 0;
		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = texDesc.ArraySize;

		envCaptureTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvCapture");
		envCaptureTexture->CreateSRV(srvDesc);
		envCaptureTexture->CreateUAV(uavDesc);

		envCaptureRawTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvCaptureRaw");
		envCaptureRawTexture->CreateSRV(srvDesc);
		envCaptureRawTexture->CreateUAV(uavDesc);

		envCapturePositionTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvCapturePosition");
		envCapturePositionTexture->CreateSRV(srvDesc);
		envCapturePositionTexture->CreateUAV(uavDesc);

		envCaptureReflectionsTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvCaptureReflections");
		envCaptureReflectionsTexture->CreateSRV(srvDesc);
		envCaptureReflectionsTexture->CreateUAV(uavDesc);

		envCaptureRawReflectionsTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvCaptureRawReflections");
		envCaptureRawReflectionsTexture->CreateSRV(srvDesc);
		envCaptureRawReflectionsTexture->CreateUAV(uavDesc);

		envCapturePositionReflectionsTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvCapturePositionReflections");
		envCapturePositionReflectionsTexture->CreateSRV(srvDesc);
		envCapturePositionReflectionsTexture->CreateUAV(uavDesc);

		texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		envTexture = new Texture2D(texDesc, ORGDynamicCubemaps::kEnvId.data());
		envTexture->CreateSRV(srvDesc);
		envTexture->CreateUAV(uavDesc);

		envReflectionsTexture = new Texture2D(texDesc, ORGDynamicCubemaps::kEnvReflectionsId.data());
		envReflectionsTexture->CreateSRV(srvDesc);
		envReflectionsTexture->CreateUAV(uavDesc);

		envFilteredTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvFiltered");
		envFilteredTexture->CreateSRV(srvDesc);
		envFilteredTexture->CreateUAV(uavDesc);

		const float clear[4]{};
		for (auto* texture : { envTexture, envReflectionsTexture }) {
			globals::d3d::context->ClearUnorderedAccessViewFloat(texture->uav.get(), clear);
			globals::d3d::context->GenerateMips(texture->srv.get());
		}

		// Texture2DArray SRVs used by BC6H encoder (Load() requires array dimension, not TextureCube)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC arraySRVDesc = {};
			arraySRVDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
			arraySRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			arraySRVDesc.Texture2DArray.FirstArraySlice = 0;
			arraySRVDesc.Texture2DArray.ArraySize = 6;
			arraySRVDesc.Texture2DArray.MostDetailedMip = 0;
			arraySRVDesc.Texture2DArray.MipLevels = MIPLEVELS;
			DX::ThrowIfFailed(device->CreateShaderResourceView(envFilteredTexture->resource.get(), &arraySRVDesc, &envFilteredTextureArraySRV));
			Util::SetResourceName(envFilteredTextureArraySRV, "DynamicCubemaps::EnvFiltered ArraySRV");
		}

		envInferredTexture = new Texture2D(texDesc, "DynamicCubemaps::EnvInferred");
		envInferredTexture->CreateSRV(srvDesc);
		envInferredTexture->CreateUAV(uavDesc);

		// BC6H scratch: R32G32B32A32_UINT at quarter-resolution, 6-face array.
		// Encoded directly into here via UAV, then copied per subresource to the BC6H texture.
		// Mips below 4x4 still take one block each, so they are encoded into a 1x1 tail array.
		{
			std::uint32_t scratchBase = std::max(1u, texDesc.Width / 4);
			bc6hMipLevels = std::min<std::uint32_t>(MIPLEVELS, static_cast<std::uint32_t>(std::size(bc6hScratchUAVs)));
			bc6hScratchMipLevels = 0;
			for (std::uint32_t d = scratchBase; d > 0; d >>= 1)
				++bc6hScratchMipLevels;
			bc6hScratchMipLevels = std::min(bc6hScratchMipLevels, bc6hMipLevels);

			D3D11_TEXTURE2D_DESC scratchDesc = {};
			scratchDesc.Width = scratchBase;
			scratchDesc.Height = std::max(1u, texDesc.Height / 4);
			scratchDesc.MipLevels = bc6hScratchMipLevels;
			scratchDesc.ArraySize = 6;
			scratchDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			scratchDesc.SampleDesc.Count = 1;
			scratchDesc.Usage = D3D11_USAGE_DEFAULT;
			scratchDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			scratchDesc.MiscFlags = 0;
			bc6hScratchTexture = new Texture2D(scratchDesc, "DynamicCubemaps::BC6HScratch");

			D3D11_UNORDERED_ACCESS_VIEW_DESC scratchUAVDesc = {};
			scratchUAVDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			scratchUAVDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			scratchUAVDesc.Texture2DArray.FirstArraySlice = 0;
			scratchUAVDesc.Texture2DArray.ArraySize = 6;
			for (std::uint32_t level = 0; level < bc6hScratchMipLevels; ++level) {
				scratchUAVDesc.Texture2DArray.MipSlice = level;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(bc6hScratchTexture->resource.get(), &scratchUAVDesc, &bc6hScratchUAVs[level]));
				Util::SetResourceName(bc6hScratchUAVs[level], "DynamicCubemaps::BC6HScratch UAV mip%u", level);
			}

			if (bc6hMipLevels > bc6hScratchMipLevels) {
				D3D11_TEXTURE2D_DESC tailDesc = scratchDesc;
				tailDesc.Width = 1;
				tailDesc.Height = 1;
				tailDesc.MipLevels = 1;
				tailDesc.ArraySize = 6 * (bc6hMipLevels - bc6hScratchMipLevels);
				bc6hTailScratchTexture = new Texture2D(tailDesc, "DynamicCubemaps::BC6HTailScratch");

				scratchUAVDesc.Texture2DArray.MipSlice = 0;
				for (std::uint32_t level = bc6hScratchMipLevels; level < bc6hMipLevels; ++level) {
					scratchUAVDesc.Texture2DArray.FirstArraySlice = 6 * (level - bc6hScratchMipLevels);
					DX::ThrowIfFailed(device->CreateUnorderedAccessView(bc6hTailScratchTexture->resource.get(), &scratchUAVDesc, &bc6hScratchUAVs[level]));
					Util::SetResourceName(bc6hScratchUAVs[level], "DynamicCubemaps::BC6HTailScratch UAV mip%u", level);
				}
			}
		}

		// BC6H compressed cubemap textures (shader-read-only).
		{
			D3D11_TEXTURE2D_DESC bc6hDesc = {};
			bc6hDesc.Width = texDesc.Width;
			bc6hDesc.Height = texDesc.Height;
			bc6hDesc.MipLevels = bc6hMipLevels;
			bc6hDesc.ArraySize = 6;
			bc6hDesc.Format = DXGI_FORMAT_BC6H_UF16;
			bc6hDesc.SampleDesc.Count = 1;
			bc6hDesc.Usage = D3D11_USAGE_DEFAULT;
			bc6hDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bc6hDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

			D3D11_SHADER_RESOURCE_VIEW_DESC bc6hSRVDesc = {};
			bc6hSRVDesc.Format = DXGI_FORMAT_BC6H_UF16;
			bc6hSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			bc6hSRVDesc.TextureCube.MostDetailedMip = 0;
			bc6hSRVDesc.TextureCube.MipLevels = bc6hMipLevels;

			envTextureBC6H = new Texture2D(bc6hDesc, ORGDynamicCubemaps::kEnvBC6HId.data());
			envTextureBC6H->CreateSRV(bc6hSRVDesc);

			envReflectionsTextureBC6H = new Texture2D(bc6hDesc, ORGDynamicCubemaps::kEnvReflectionsBC6HId.data());
			envReflectionsTextureBC6H->CreateSRV(bc6hSRVDesc);
		}

		captureLightingState = std::make_unique<StructuredBuffer>(StructuredBufferDesc<CaptureLightingState>(uint64_t(1), true, false), 1, "DynamicCubemaps::CaptureLightingState");
		captureLightingState->CreateUAV();
		const UINT clearState[4]{};
		globals::d3d::context->ClearUnorderedAccessViewUint(captureLightingState->UAV(), clearState);
	}

	{
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = envFilteredTexture->desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;

		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = envTexture->desc.ArraySize;

		for (std::uint32_t level = 1; level < MIPLEVELS; ++level) {
			uavDesc.Texture2DArray.MipSlice = level;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(envFilteredTexture->resource.get(), &uavDesc, &uavArray[level - 1]));
			Util::SetResourceName(uavArray[level - 1], "DynamicCubemaps::EnvFiltered UAV mip%u", level);
		}
	}
}

void DynamicCubemaps::Reset()
{
	// The reflection faces set activeReflections, once per snapshot. A repeated render draws none, so it keeps the choice of its
	// snapshot's first render. Otherwise each repeat switched the reflections capture to the fake one (no sky), and the water's
	// reflections flickered between the two cubemaps.
	if (Snapshot::Render().repeat)
		return;
	activeReflections = globals::state->activeReflections;

	// The adopted snapshot's sky: the game state after the update this frame rendered, as the live sky was here.
	fakeReflections = activeReflections && Snapshot::Core().hideSky;

	if (!activeReflections && !Util::IsInterior()) {
		activeReflections = true;
		fakeReflections = true;
	}
}
#undef I18N_KEY_PREFIX
