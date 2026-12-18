#include "LUT.h"

#include "Features/PostProcessing.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

#include "CSEditor/SceneManager/CustomSceneControls.h"
#include "Presets/UnifiedPresetCatalog.h"

#include <DDSTextureLoader.h>
#include <DirectXTex.h>

#include "I18n/I18n.h"
#include <algorithm>
#include <cctype>
#include <format>
#include <imgui_stdlib.h>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LUT::Settings,
	LutPath,
	InputMin,
	InputMax,
	Strength,
	Mapping)

namespace
{
	std::string GetLowercaseExtension(const std::filesystem::path& path)
	{
		return Util::ToLower(path.extension().string());
	}

	/** @brief Load/Clear acting on the feature's own LUT, as the main menu shows it. */
	void DrawBaseLutControls(LUT& lut)
	{
		const bool loadClicked = Util::Button(T("feature.post_processing.lut.load", "Load"));
		if (loadClicked)
			lut.ReadTexture(lut.tempPath);
		ImGui::SameLine();
		const bool clearClicked = Util::Button(T("feature.post_processing.lut.clear", "Clear"));
		if (clearClicked) {
			lut.Clear();
			lut.tempPath = "";
		}
		if (loadClicked || clearClicked)
			CustomSceneControls::RecordLutBaselineEdit(lut);
		if (!lut.errMsg.empty()) {
			ImGui::SameLine();
			Util::Text::Error("%s", lut.errMsg.c_str());
		}

		if (lut.LutType == -1)
			ImGui::TextDisabled("%s", T("feature.post_processing.lut.loaded_texture_none", "Loaded Texture: None"));
		else
			ImGui::TextDisabled(T("feature.post_processing.lut.loaded_texture", "Loaded Texture: %s"), lut.settings.LutPath.c_str());
	}
}

void LUT::DrawSettings()
{
	ImGui::SeparatorText(T("feature.post_processing.lut.section_texture", "Texture"));
	ImGui::InputText(T("feature.post_processing.lut.lut_texture_path", "LUT Texture Path"), &tempPath);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.lut.relative_path_starts_from_game_executable_directory_supports", "Relative path starts from game executable directory. Supports dds/bmp/png format."));

	const bool editingScene = CustomSceneControls::DrawLutSceneControls(*this);
	if (!editingScene)
		DrawBaseLutControls(*this);

	{
		// The format rules only matter while authoring a LUT, so they stay folded away
		const auto formats = std::format("{}\n\n- {}\n- {}\n- {}",
			T("feature.post_processing.lut.relative_path_starts_from_game_executable_directory_supports", "Relative path starts from game executable directory. Supports dds/bmp/png format."),
			T("feature.post_processing.lut.1d_lut_n_x_1_sized_images", "1D LUT: N x 1 sized images."),
			T("feature.post_processing.lut.3d_lut_in_2d_format_n_r_x", "3D LUT in 2D format: N (R) x N (G) sized images, stacked horizontally along blue axis."),
			T("feature.post_processing.lut.3d_lut_3d_dds_only", "3D LUT: 3D dds only."));
		Util::Explainer(T("feature.post_processing.lut.supported_formats", "Supported Formats"), formats.c_str());
	}

	ImGui::SeparatorText(T("feature.post_processing.lut.section_mapping", "Mapping"));
	// An inactive scene can use a 1D LUT even when the live texture is a strip or volume.
	if (editingScene)
		ImGui::TextDisabled("%s", T("feature.post_processing.lut.1d_lut_n_x_1_sized_images", "1D LUT: N x 1 sized images."));
	if ((editingScene || LutType == 0) && ImGui::BeginTable("##1d", 2)) {
		ImGui::TableNextColumn();
		ImGui::RadioButton(T("feature.post_processing.lut.map_luma", "Map Luma"), &settings.Mapping, 0);
		ImGui::TableNextColumn();
		ImGui::RadioButton(T("feature.post_processing.lut.map_per_channel", "Map Per Channel"), &settings.Mapping, 1);
		ImGui::EndTable();
	}
	ImGui::InputFloat3(T("feature.post_processing.lut.input_min", "Input Min"), &settings.InputMin.x);
	ImGui::InputFloat3(T("feature.post_processing.lut.input_max", "Input Max"), &settings.InputMax.x);
	ImGui::SliderFloat(T("feature.post_processing.lut.strength", "Strength"), &settings.Strength, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.lut.strength_tooltip", "Mix between the ungraded image (0) and the full LUT result (1)."));
}

void LUT::RestoreDefaultSettings()
{
	settings = {};
	tempPath = {};
	Clear();
}

void LUT::LoadSettings(json& o_json)
{
	const auto previousPath = settings.LutPath;
	settings = o_json;
	settings.Mapping = std::clamp(settings.Mapping, 0, 1);
	if (settings.LutPath != previousPath)
		tempPath = settings.LutPath;
}

void LUT::UpdateTexture()
{
	// Scene blends reload every frame, so only hit the disk when the path or the packs it resolves against change.
	const auto& catalog = UnifiedPresetCatalog::GetSingleton();
	if (settings.LutPath == attemptedPath && catalog.GetActivePackId() == attemptedPackId && catalog.GetEnabledScenePackIds() == attemptedScenePackIds)
		return;
	try {
		if (settings.LutPath.empty())
			Clear();
		else
			ReadTexture(settings.LutPath);
	} catch (const std::exception& e) {
		logger::warn("Failed to load LUT settings: {}", e.what());
	}
}

void LUT::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LUT::SetupResources()
{
	if (!settings.LutPath.empty())
		ReadTexture(settings.LutPath);

	logger::debug("Creating buffers...");
	{
		lutCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<LUTCB>());
	}

	CompileRasterShaders();
}

std::string LUT::ValidateLutFile(const std::filesystem::path& resolvedPath)
{
	const auto extension = GetLowercaseExtension(resolvedPath);
	if (extension != ".dds" && extension != ".png" && extension != ".bmp")
		return I18n::GetSingleton()->Format(
			"feature.post_processing.lut.invalid_extension",
			{ { "extension", resolvedPath.extension().string() } },
			"Invalid extension: {extension}! Only dds/png/bmp are supported.");
	std::error_code ec;
	if (!std::filesystem::exists(resolvedPath, ec))
		return T("feature.post_processing.lut.file_does_not_exist", "The file does not exist.");
	return {};
}

void LUT::ReadTexture(std::string requestedPath)
{
	auto device = globals::d3d::device;
	auto& catalog = UnifiedPresetCatalog::GetSingleton();

	Clear();
	// Kept even when loading fails, so a scene entry's path still matches what the feature reports.
	settings.LutPath = attemptedPath = requestedPath;
	attemptedPackId = catalog.GetActivePackId();
	attemptedScenePackIds = catalog.GetEnabledScenePackIds();

	const auto path = catalog.ResolveActivePackPath(requestedPath);
	errMsg = ValidateLutFile(path);
	if (!errMsg.empty()) {
		logger::warn("LUT '{}': {}", requestedPath, errMsg);
		return;
	}
	const auto extension = GetLowercaseExtension(path);

	if (extension == ".dds") {
		ID3D11Resource* pRsrc = nullptr;
		ID3D11ShaderResourceView* pSrv = nullptr;
		try {
			DX::ThrowIfFailed(DirectX::CreateDDSTextureFromFile(device, path.c_str(), &pRsrc, &pSrv));
			Util::SetResourceName(pRsrc, "PostProcessing::LUT");
		} catch (std::runtime_error& e) {
			errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.failed_to_create_texture",
				{ { "error", e.what() } },
				"Failed to create texture! Error: {error}");
			logger::warn("Failed to create texture! Error: {}", e.what());
			return;
		}

		D3D11_RESOURCE_DIMENSION texType;
		pRsrc->GetType(&texType);
		if (texType == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
			texLUT2D = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pRsrc));
			texLUT2D->srv.attach(pSrv);
			LutType = texLUT2D->desc.Height == 1 ? 0 : 2;
		} else if (texType == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
			texLUT3D = eastl::make_unique<Texture3D>(reinterpret_cast<ID3D11Texture3D*>(pRsrc));
			texLUT3D->srv.attach(pSrv);
			LutType = 3;
		} else {
			pSrv->Release();
			pRsrc->Release();
			errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.invalid_texture_dimension",
				{ { "dimension", std::string(magic_enum::enum_name(texType)) } },
				"Invalid texture dimension: {dimension}! Only 2D/3D textures are supported.");
			logger::warn("Invalid texture dimension: {}! Only 2D/3D textures are supported.", magic_enum::enum_name(texType));
			return;
		}
	} else {
		DirectX::ScratchImage image;
		try {
			DX::ThrowIfFailed(DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_NONE, nullptr, image));
		} catch (std::runtime_error& e) {
			errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.failed_to_create_texture",
				{ { "error", e.what() } },
				"Failed to create texture! Error: {error}");
			logger::warn("Failed to create texture! Error: {}", e.what());
			return;
		}

		ID3D11Resource* pRsrc = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), &pRsrc));
			Util::SetResourceName(pRsrc, "PostProcessing::LUT");
		} catch (std::runtime_error& e) {
			errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.failed_to_create_texture",
				{ { "error", e.what() } },
				"Failed to create texture! Error: {error}");
			logger::warn("Failed to create texture! Error: {}", e.what());
			return;
		}

		texLUT2D = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pRsrc));

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texLUT2D->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 1 }
		};
		texLUT2D->CreateSRV(srvDesc);

		LutType = texLUT2D->desc.Height == 1 ? 0 : 2;
	}
}

void LUT::ClearShaderCache()
{
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&lutPS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto shader : shaderPtrs)
			if ((*shader)) {
				(*shader)->Release();
				shader->detach();
			}
	}

	globals::shaderCache->ReloadShaderSources();
	CompileRasterShaders();
}

void LUT::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &lutPS, "lut.ps.hlsl" },
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\LUT", {}, shaderInfos);
}

LUT::LUTCB LUT::Constants() const
{
	return {
		.InputMin = settings.InputMin,
		.Strength = settings.Strength,
		.InputMax = settings.InputMax,
		.LutType = LutType == 0 ? settings.Mapping : LutType
	};
}

void LUT::Draw(TextureInfo& inout_tex)
{
	if (LutType == -1)
		return;

	if (!owner || !owner->GetFullscreenVS())
		return;
	if (!AllShadersReady({ &lutPS }))
		return;

	auto* texOutput = owner->GetColorTarget(inout_tex.tex);
	if (!texOutput)
		return;

	globals::profiler->BeginPass("PostProcessing::LUT");
	auto context = globals::d3d::context;

	float2 res = { (float)texOutput->desc.Width, (float)texOutput->desc.Height };
	res = Util::ConvertToDynamic(res);

	lutCB->Update(Constants());

	{
		PostProcessingRaster::RasterPass pass(context);

		ID3D11ShaderResourceView* srv[3] = {
			inout_tex.srv,
			LutType == 3 ? nullptr : texLUT2D->srv.get(),
			LutType == 3 ? texLUT3D->srv.get() : nullptr
		};

		ID3D11Buffer* cb = lutCB->CB();

		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetShaderResources(0, 3, srv);
		pass.SetTargets({ texOutput->rtv.get() }, res.x, res.y);
		pass.SetShaders(owner->GetFullscreenVS(), lutPS.get());
		pass.Draw();

		// clean up
		std::fill(srv, srv + 3, nullptr);
		cb = nullptr;
		context->PSSetShaderResources(0, 3, srv);
		context->PSSetConstantBuffers(1, 1, &cb);
	}

	inout_tex = { texOutput->resource.get(), texOutput->srv.get() };
	globals::profiler->EndPass();
}
