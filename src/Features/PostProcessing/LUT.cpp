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
	Mapping,
	LutBlend)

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
	// Each page keeps its own typed path, refilled when the path stored for that page changes.
	auto [page, stored] = CustomSceneControls::GetLutPage(*this);
	auto& pagePath = pagePaths[page];
	if (pagePath.stored != stored) {
		pagePath.typed = stored;
		pagePath.stored = std::move(stored);
	}
	tempPath = pagePath.typed;

	ImGui::SeparatorText(T("feature.post_processing.lut.section_texture", "Texture"));
	ImGui::InputText(T("feature.post_processing.lut.lut_texture_path", "LUT Texture Path"), &tempPath);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.lut.relative_path_starts_from_game_executable_directory_supports", "Relative path starts from game executable directory. Supports dds/bmp/png format."));

	const bool editingScene = CustomSceneControls::DrawLutSceneControls(*this);
	if (!editingScene)
		DrawBaseLutControls(*this);
	pagePath.typed = tempPath;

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
	pagePaths.clear();
	Clear();
}

void LUT::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.Mapping = std::clamp(settings.Mapping, 0, 1);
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

LUT::LoadedLut LUT::LoadLutFile(const std::string& requestedPath)
{
	auto device = globals::d3d::device;
	LoadedLut loaded;
	const auto path = UnifiedPresetCatalog::GetSingleton().ResolveActivePackPath(requestedPath);
	loaded.error = ValidateLutFile(path);
	if (!loaded.error.empty()) {
		logger::warn("LUT '{}': {}", requestedPath, loaded.error);
		return loaded;
	}
	const auto extension = GetLowercaseExtension(path);
	const auto fail = [&](const char* what) {
		loaded.error = I18n::GetSingleton()->Format(
			"feature.post_processing.lut.failed_to_create_texture",
			{ { "error", what } },
			"Failed to create texture! Error: {error}");
		logger::warn("Failed to create texture! Error: {}", what);
	};

	if (extension == ".dds") {
		ID3D11Resource* pRsrc = nullptr;
		ID3D11ShaderResourceView* pSrv = nullptr;
		try {
			DX::ThrowIfFailed(DirectX::CreateDDSTextureFromFile(device, path.c_str(), &pRsrc, &pSrv));
		} catch (const std::exception& e) {
			fail(e.what());
			return loaded;
		}

		D3D11_RESOURCE_DIMENSION texType;
		pRsrc->GetType(&texType);
		if (texType == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
			loaded.tex2D = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pRsrc));
			loaded.tex2D->srv.attach(pSrv);
			loaded.type = loaded.tex2D->desc.Height == 1 ? 0 : 2;
		} else if (texType == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
			loaded.tex3D = eastl::make_unique<Texture3D>(reinterpret_cast<ID3D11Texture3D*>(pRsrc));
			loaded.tex3D->srv.attach(pSrv);
			loaded.type = 3;
		} else {
			loaded.error = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.invalid_texture_dimension",
				{ { "dimension", std::string(magic_enum::enum_name(texType)) } },
				"Invalid texture dimension: {dimension}! Only 2D/3D textures are supported.");
			logger::warn("Invalid texture dimension: {}! Only 2D/3D textures are supported.", magic_enum::enum_name(texType));
			if (pSrv)
				pSrv->Release();
			pRsrc->Release();
		}
		return loaded;
	}

	DirectX::ScratchImage image;
	try {
		DX::ThrowIfFailed(DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_NONE, nullptr, image));
	} catch (const std::exception& e) {
		fail(e.what());
		return loaded;
	}

	ID3D11Resource* pRsrc = nullptr;
	try {
		DX::ThrowIfFailed(CreateTexture(device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), &pRsrc));
	} catch (const std::exception& e) {
		fail(e.what());
		return loaded;
	}

	loaded.tex2D = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pRsrc));
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = loaded.tex2D->desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = {
			.MostDetailedMip = 0,
			.MipLevels = 1 }
	};
	try {
		loaded.tex2D->CreateSRV(srvDesc);
	} catch (const std::exception& e) {
		loaded.tex2D.reset();
		fail(e.what());
		return loaded;
	}
	loaded.type = loaded.tex2D->desc.Height == 1 ? 0 : 2;
	return loaded;
}

void LUT::ReadTexture(std::string requestedPath)
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();

	Clear();
	// Kept even when loading fails, so a scene entry's path still matches what the feature reports.
	settings.LutPath = attemptedPath = requestedPath;
	attemptedPackId = catalog.GetActivePackId();
	attemptedScenePackIds = catalog.GetEnabledScenePackIds();

	auto loaded = LoadLutFile(requestedPath);
	errMsg = std::move(loaded.error);
	texLUT2D = std::move(loaded.tex2D);
	texLUT3D = std::move(loaded.tex3D);
	LutType = loaded.type;
}

std::vector<LUT::BlendSlot> LUT::ResolveBlendSlots()
{
	const auto& catalog = UnifiedPresetCatalog::GetSingleton();
	if (catalog.GetActivePackId() != blendCachePackId || catalog.GetEnabledScenePackIds() != blendCacheScenePackIds) {
		blendCache.clear();
		blendCachePackId = catalog.GetActivePackId();
		blendCacheScenePackIds = catalog.GetEnabledScenePackIds();
	}

	std::vector<std::pair<std::string, float>> states;
	float total = 0.f;
	for (const auto& state : settings.LutBlend.states) {
		const auto& value = state["value"];
		const float weight = state["weight"].get<float>();
		if (!(weight > 0.f) || !value.contains("Path") || !value["Path"].is_string())
			continue;
		const auto& path = value["Path"].get_ref<const std::string&>();
		if (path.empty())
			continue;
		total += weight;
		// States can repeat a path; together they take one slot.
		if (const auto same = std::ranges::find(states, path, &std::pair<std::string, float>::first); same != states.end())
			same->second += weight;
		else
			states.emplace_back(path, weight);
	}
	if (states.empty())
		return {};

	std::ranges::sort(states, std::greater{}, &std::pair<std::string, float>::second);

	// A LUT that fails to load gives up its slot, and the base LUT takes its weight.
	std::vector<BlendSlot> slots;
	float kept = 0.f;
	for (const auto& [path, weight] : states) {
		if (slots.size() == kBlendSlots)
			break;
		auto it = blendCache.find(path);
		if (it == blendCache.end())
			it = blendCache.emplace(path, LoadLutFile(path)).first;
		kept += weight;
		if (it->second.type >= 0)
			slots.push_back({ &it->second, weight });
	}
	for (auto& slot : slots)
		slot.weight *= std::min(total, 1.f) / kept;
	return slots;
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

	CompileRasterShaders();
}

void LUT::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &lutPS, "lut.ps.hlsl" },
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\LUT", {}, shaderInfos);
}

void LUT::Draw(TextureInfo& inout_tex)
{
	const auto slots = ResolveBlendSlots();
	if (LutType == -1 && slots.empty())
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

	const auto shaderType = [&](int type) { return type == 0 ? settings.Mapping : type; };
	LUTCB data = {
		.InputMin = settings.InputMin,
		.Strength = settings.Strength,
		.InputMax = settings.InputMax,
		.LutType = shaderType(LutType),
		.SlotWeights = { 0.f, 0.f, 0.f, 0.f },
		.SlotTypes = { -1, -1, -1, -1 },
		.BaseWeight = 1.f
	};
	constexpr size_t kSrvCount = 3 + 2 * kBlendSlots;
	ID3D11ShaderResourceView* srv[kSrvCount] = {
		inout_tex.srv,
		texLUT2D ? texLUT2D->srv.get() : nullptr,
		texLUT3D ? texLUT3D->srv.get() : nullptr
	};
	float* weights = &data.SlotWeights.x;
	for (size_t i = 0; i < slots.size(); ++i) {
		weights[i] = slots[i].weight;
		data.SlotTypes[i] = shaderType(slots[i].lut->type);
		data.BaseWeight -= slots[i].weight;
		srv[3 + i] = slots[i].lut->tex2D ? slots[i].lut->tex2D->srv.get() : nullptr;
		srv[3 + kBlendSlots + i] = slots[i].lut->tex3D ? slots[i].lut->tex3D->srv.get() : nullptr;
	}
	data.BaseWeight = std::max(data.BaseWeight, 0.f);
	lutCB->Update(data);

	{
		PostProcessingRaster::RasterPass pass(context, static_cast<UINT>(kSrvCount));

		ID3D11Buffer* cb = lutCB->CB();

		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetShaderResources(0, kSrvCount, srv);
		pass.SetTargets({ texOutput->rtv.get() }, res.x, res.y);
		pass.SetShaders(owner->GetFullscreenVS(), lutPS.get());
		pass.Draw();

		// clean up
		std::fill(srv, srv + kSrvCount, nullptr);
		cb = nullptr;
		context->PSSetShaderResources(0, kSrvCount, srv);
		context->PSSetConstantBuffers(1, 1, &cb);
	}

	inout_tex = { texOutput->resource.get(), texOutput->srv.get() };
	globals::profiler->EndPass();
}
