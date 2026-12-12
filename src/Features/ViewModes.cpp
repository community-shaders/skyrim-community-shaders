#include "ViewModes.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.view_modes."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ViewModes::Settings,
	WatchedFeatures,
	ImageView,
	MarkerViews,
	Opacity,
	MarkProblemsOnly,
	ShowMarkerLabels,
	MarkerMaxDistance)

namespace
{
	constexpr const wchar_t* kTextureViewShader = L"Data\\Shaders\\ViewModes\\TextureViewCS.hlsl";
	/** @brief SRV, constant buffer and sampler slots saved around a pass; passes bind inside these. */
	constexpr UINT kSavedSRVs = 8;
	constexpr UINT kSavedCBs = 2;

	/** @brief Opens a fixed, input-free window in the bottom-left corner for the legends. */
	bool BeginLegendWindow(const char* a_id)
	{
		const float margin = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * Util::GetUIScale();
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowPos(ImVec2(margin, display.y - margin), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
		ImGui::SetNextWindowBgAlpha(0.85f);
		constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
		                                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
		                                    ImGuiWindowFlags_NoMouseInputs;
		return ImGui::Begin(a_id, nullptr, kFlags);
	}

	/** @brief Views that change the whole image; only one is on at a time. */
	bool IsImageKind(ViewMode::Kind a_kind)
	{
		return a_kind == ViewMode::Kind::Texture || a_kind == ViewMode::Kind::ScreenPass || a_kind == ViewMode::Kind::Draw;
	}

	/** @brief What the texture view shader can do with an SRV format. */
	struct FormatInfo
	{
		uint32_t channels = 4;
		bool integer = false;
	};

	FormatInfo GetFormatInfo(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_A8_UNORM:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
			return { 1, false };
		case DXGI_FORMAT_R32_UINT:
		case DXGI_FORMAT_R32_SINT:
		case DXGI_FORMAT_R16_UINT:
		case DXGI_FORMAT_R16_SINT:
		case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8_SINT:
		case DXGI_FORMAT_R32G32_UINT:
		case DXGI_FORMAT_R32G32_SINT:
		case DXGI_FORMAT_R16G16_UINT:
		case DXGI_FORMAT_R16G16_SINT:
		case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8_SINT:
		case DXGI_FORMAT_R32G32B32A32_UINT:
		case DXGI_FORMAT_R32G32B32A32_SINT:
		case DXGI_FORMAT_R16G16B16A16_UINT:
		case DXGI_FORMAT_R16G16B16A16_SINT:
		case DXGI_FORMAT_R8G8B8A8_UINT:
		case DXGI_FORMAT_R8G8B8A8_SINT:
		case DXGI_FORMAT_R10G10B10A2_UINT:
			return { 1, true };
		default:
			return {};
		}
	}

	/** @brief Value printed under a gradient: whole numbers without decimals, small ranges with enough to tell apart. */
	std::string FormatValue(float a_value)
	{
		// Whole numbers and anything past 100 read best without decimals or exponents (1130, not 1.13e+03).
		if (std::abs(a_value) >= 100.0f || std::abs(a_value - std::round(a_value)) < 1e-4f)
			return std::format("{:.0f}", a_value);
		return std::format("{:.3g}", a_value);
	}
}

namespace ViewMode
{
	Definition MakeTextureView(std::string a_id, std::string a_name, std::string a_description, std::function<ID3D11ShaderResourceView*()> a_getTexture, Extent a_extent, std::string a_group)
	{
		Definition view;
		view.id = std::move(a_id);
		view.name = std::move(a_name);
		view.description = std::move(a_description);
		view.group = std::move(a_group);
		view.kind = Kind::Texture;
		view.texture.getSource = [getTexture = std::move(a_getTexture), a_extent]() -> TextureSource {
			auto* srv = getTexture ? getTexture() : nullptr;
			if (!srv)
				return {};
			return { srv, a_extent == Extent::Screen ? DynamicResolutionUV() : float2{ 1.0f, 1.0f } };
		};
		return view;
	}

	Definition MakePanelView(std::string a_id, std::string a_name, std::string a_description, std::function<void()> a_draw, std::string a_group)
	{
		Definition view;
		view.id = std::move(a_id);
		view.name = std::move(a_name);
		view.description = std::move(a_description);
		view.group = std::move(a_group);
		view.kind = Kind::Panel;
		view.panel.draw = std::move(a_draw);
		return view;
	}

	float2 DynamicResolutionUV()
	{
		const float2 screenSize{ static_cast<float>(globals::game::graphicsState->screenWidth), static_cast<float>(globals::game::graphicsState->screenHeight) };
		const float2 renderSize = Util::ConvertToDynamic(screenSize);
		return { renderSize.x / screenSize.x, renderSize.y / screenSize.y };
	}

	ImVec4 TurboColor(float a_x)
	{
		const float x = std::clamp(a_x, 0.0f, 1.0f);
		const float x2 = x * x, x3 = x2 * x, x4 = x2 * x2, x5 = x4 * x;
		const float r = 0.13572138f + 4.61539260f * x - 42.66032258f * x2 + 132.13108234f * x3 - 152.94239396f * x4 + 59.28637943f * x5;
		const float g = 0.09140261f + 2.19418839f * x + 4.84296658f * x2 - 14.18503333f * x3 + 4.27729857f * x4 + 2.82956604f * x5;
		const float b = 0.10667330f + 12.64194608f * x - 60.58204836f * x2 + 110.36276771f * x3 - 89.90310912f * x4 + 27.34824973f * x5;
		return ImVec4(std::clamp(r, 0.0f, 1.0f), std::clamp(g, 0.0f, 1.0f), std::clamp(b, 0.0f, 1.0f), 1.0f);
	}

	void DrawLegendSwatch(const ImVec4& a_color, const char* a_label)
	{
		const float size = ImGui::GetTextLineHeight();
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + size, pos.y + size), ImGui::GetColorU32(a_color));
		ImGui::Dummy(ImVec2(size, size));
		ImGui::SameLine();
		ImGui::TextUnformatted(a_label);
	}

	void DrawGradientLegend(const char* a_title, bool a_turbo, const std::string& a_min, const std::string& a_mid, const std::string& a_max)
	{
		if (a_title && *a_title)
			ImGui::TextUnformatted(a_title);

		// Drawn as strips so it shows the same curve the shaders use.
		const float width = 16.0f * ImGui::GetFontSize();
		const float height = ImGui::GetTextLineHeight();
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		auto* drawList = ImGui::GetWindowDrawList();
		constexpr int kStrips = 32;
		auto colorAt = [a_turbo](float x) { return ImGui::GetColorU32(a_turbo ? TurboColor(x) : ImVec4(x, x, x, 1.0f)); };
		for (int i = 0; i < kStrips; i++) {
			const float x0 = origin.x + width * i / kStrips;
			const float x1 = origin.x + width * (i + 1) / kStrips;
			const ImU32 left = colorAt(static_cast<float>(i) / kStrips);
			const ImU32 right = colorAt(static_cast<float>(i + 1) / kStrips);
			drawList->AddRectFilledMultiColor(ImVec2(x0, origin.y), ImVec2(x1, origin.y + height), left, right, right, left);
		}
		ImGui::Dummy(ImVec2(width, height));

		// Labels are placed against the gradient's own edges.
		const std::string* labels[] = { &a_min, &a_mid, &a_max };
		const float anchors[] = { 0.0f, 0.5f, 1.0f };
		const float rowY = ImGui::GetCursorScreenPos().y;
		for (size_t i = 0; i < std::size(labels); i++) {
			if (labels[i]->empty())
				continue;
			const float textWidth = ImGui::CalcTextSize(labels[i]->c_str()).x;
			ImGui::SetCursorScreenPos(ImVec2(origin.x + std::clamp(width * anchors[i] - textWidth * anchors[i], 0.0f, width - textWidth), rowY));
			ImGui::TextUnformatted(labels[i]->c_str());
		}
		ImGui::SetCursorScreenPos(ImVec2(origin.x, rowY));
		ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight()));
	}
}

void ViewModes::SetupResources()
{
	frameCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<FrameCB>(), "ViewModes::FrameCB");
	textureCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<TextureCB>(), "ViewModes::TextureCB");
	gbufferCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<GBufferCB>(), "ViewModes::GBufferCB");
	cascadeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CascadeCB>(), "ViewModes::CascadeCB");

	D3D11_SAMPLER_DESC samplerDesc{
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.ComparisonFunc = D3D11_COMPARISON_NEVER,
		.MaxLOD = D3D11_FLOAT32_MAX,
	};
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "ViewModes::LinearSampler");
}

void ViewModes::Prepass()
{
	mainViewProjInverse = globals::game::frameBufferCached.GetCameraViewProjInverse();
	mainViewInverse = globals::game::frameBufferCached.GetCameraViewInverse();
	mainNear = *globals::game::cameraNear;
	mainFar = *globals::game::cameraFar;
}

void ViewModes::ClearShaderCache()
{
	// Shaders compile again on next use.
	shaders.clear();
	failedShaders.clear();
}

void ViewModes::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ViewModes::LoadSettings(json& o_json)
{
	settings = o_json;
	// Keys for features or views that no longer exist are left in place and ignored, so a feature
	// that fails to load one session keeps its views for the next.
	settings.Opacity = std::clamp(settings.Opacity, 0.0f, 1.0f);
	settings.MarkerMaxDistance = std::max(settings.MarkerMaxDistance, 0.0f);
}

void ViewModes::RestoreDefaultSettings()
{
	settings = {};
}

std::vector<ViewMode::Definition> ViewModes::GetViewModes()
{
	struct Entry
	{
		GBufferView view;
		const char* id;
		std::string name;
		std::string description;
	};
	const Entry entries[] = {
		{ GBufferView::Albedo, "albedo", T(TKEY("view_albedo"), "Albedo"),
			T(TKEY("view_albedo_description"), "Surface colour without lighting, after vertex colour. Look for textures far brighter or darker than their surroundings.") },
		{ GBufferView::Normals, "normals", T(TKEY("view_normals"), "Normals"),
			T(TKEY("view_normals_description"), "World-space surface direction after normal maps: red +X (east), green +Y (north), blue +Z (up). Inverted or seamed normal maps stand out as wrong colours.") },
		{ GBufferView::Roughness, "roughness", T(TKEY("view_roughness"), "Roughness"),
			T(TKEY("view_roughness_description"), "Black is mirror-smooth, white is fully rough. A gloss map saved inverted shows as the opposite of the material.") },
		{ GBufferView::Motion, "motion_vectors", T(TKEY("view_motion_vectors"), "Motion Vectors"),
			T(TKEY("view_motion_vectors_description"), "How far each pixel moved since the last frame. Moving things that stay grey have no motion vectors and will ghost under TAA and upscalers.") },
		{ GBufferView::VertexAO, "vertex_ao", T(TKEY("view_vertex_ao"), "Vertex AO"),
			T(TKEY("view_vertex_ao_description"), "Ambient occlusion baked into mesh vertex colours. Dark is occluded.") },
		{ GBufferView::SkinMask, "skin_mask", T(TKEY("view_skin_mask"), "Skin Mask"),
			T(TKEY("view_skin_mask_description"), "Where subsurface scattering treats the surface as skin. White is full skin.") },
	};

	std::vector<ViewMode::Definition> views;
	const std::string gbuffer = T(TKEY("group_gbuffer"), "G-Buffer");
	for (const auto& entry : entries) {
		ViewMode::Definition view;
		view.id = entry.id;
		view.name = entry.name;
		view.description = entry.description;
		view.group = gbuffer;
		view.kind = ViewMode::Kind::ScreenPass;
		view.pass.shaderPath = L"Data\\Shaders\\ViewModes\\GBufferCS.hlsl";
		const GBufferView mode = entry.view;
		view.pass.bind = [this, mode](ID3D11DeviceContext* a_context) { return BindGBufferView(a_context, mode); };

		switch (mode) {
		case GBufferView::Albedo:
			view.pass.drawLegend = []() {
				ImGui::TextUnformatted(T(TKEY("view_albedo_legend"), "Surface colour, unlit"));
				ViewMode::DrawLegendSwatch(ViewMode::kSkyColor, T(TKEY("legend_sky"), "Sky"));
			};
			break;
		case GBufferView::Normals:
			view.pass.drawLegend = []() {
				ImGui::TextUnformatted(T(TKEY("view_normals_legend"), "Surface direction (world)"));
				ViewMode::DrawLegendSwatch(ImVec4(1.0f, 0.5f, 0.5f, 1.0f), T(TKEY("legend_east"), "+X east"));
				ViewMode::DrawLegendSwatch(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), T(TKEY("legend_north"), "+Y north"));
				ViewMode::DrawLegendSwatch(ImVec4(0.5f, 0.5f, 1.0f, 1.0f), T(TKEY("legend_up"), "+Z up"));
			};
			break;
		case GBufferView::Roughness:
			view.pass.drawLegend = []() { ViewMode::DrawGradientLegend(T(TKEY("view_roughness"), "Roughness"), false, T(TKEY("legend_smooth"), "Smooth"), "", T(TKEY("legend_rough"), "Rough")); };
			break;
		case GBufferView::Motion:
			view.pass.drawLegend = [this]() {
				ViewMode::DrawGradientLegend(T(TKEY("view_motion_legend"), "Pixels moved since last frame"), true, "0", FormatValue(motionScaleMax * 0.5f), FormatValue(motionScaleMax) + "+");
				ViewMode::DrawLegendSwatch(ViewMode::kNoDataColor, T(TKEY("legend_still"), "Not moving"));
			};
			view.drawOptions = [this]() {
				ImGui::SliderFloat(T(TKEY("view_motion_scale"), "Scale Top (pixels)"), &motionScaleMax, 1.0f, 256.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			};
			break;
		case GBufferView::VertexAO:
			view.pass.drawLegend = []() { ViewMode::DrawGradientLegend(T(TKEY("view_vertex_ao"), "Vertex AO"), false, T(TKEY("legend_occluded"), "Occluded"), "", T(TKEY("legend_open"), "Open")); };
			break;
		case GBufferView::SkinMask:
			view.pass.drawLegend = []() { ViewMode::DrawGradientLegend(T(TKEY("view_skin_mask"), "Skin Mask"), false, T(TKEY("legend_not_skin"), "Not skin"), "", T(TKEY("legend_skin"), "Skin")); };
			break;
		}
		views.push_back(std::move(view));
	}

	{
		ViewMode::Definition view;
		view.id = "shadow_cascades";
		view.name = T(TKEY("view_shadow_cascades"), "Shadow Cascades");
		view.description = T(TKEY("view_shadow_cascades_description"),
			"Which sun shadow cascade covers each surface, with a line at each border. Each cascade further out has blurrier shadows; a shadow that pops or sharpens as you walk is crossing a border. Red has no sun shadow at all.");
		view.group = T(TKEY("group_shadows"), "Shadows");
		view.kind = ViewMode::Kind::ScreenPass;
		view.pass.shaderPath = L"Data\\Shaders\\ViewModes\\ShadowCascadesCS.hlsl";
		view.pass.bind = [this](ID3D11DeviceContext* a_context) { return BindCascadeView(a_context); };
		view.pass.drawLegend = [this]() { DrawCascadeLegend(); };
		views.push_back(std::move(view));
	}
	return views;
}

bool ViewModes::BindCascadeView(ID3D11DeviceContext* a_context)
{
	auto* shadowSceneNode = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
	auto* sun = shadowSceneNode ? shadowSceneNode->GetRuntimeData().sunShadowDirLight : nullptr;
	if (!sun || Util::IsInterior())
		return false;

	// The same values the engine's shadow mask pass selects cascades with.
	const auto& data = sun->GetShadowDirectionalLightRuntimeData();
	CascadeCB cb{};
	for (int i = 0; i < 3; i++) {
		cb.EndSplitDistances[i] = data.endSplitDistances[i];
		cb.StartSplitDistances[i] = data.startSplitDistances[i];
	}
	cb.CascadeCount = std::min(sun->shadowMapCount, 3u);
	if (cb.CascadeCount == 0)
		return false;
	lastCascades = cb;
	cascadeCB->Update(&cb, sizeof(cb));

	ID3D11Buffer* buffer = cascadeCB->CB();
	a_context->CSSetConstantBuffers(1, 1, &buffer);
	return true;
}

void ViewModes::DrawCascadeLegend() const
{
	// Mirror CascadeColors in ViewModes/ShadowCascadesCS.hlsl.
	static constexpr ImVec4 kColors[] = { { 0.20f, 0.55f, 1.00f, 1.0f }, { 0.25f, 0.85f, 0.35f, 1.0f }, { 1.00f, 0.70f, 0.15f, 1.0f } };
	static constexpr ImVec4 kNoShadow{ 0.85f, 0.15f, 0.15f, 1.0f };

	ImGui::TextUnformatted(T(TKEY("view_shadow_cascades_legend"), "Sun shadow cascade (view distance)"));
	const auto* i18n = I18n::GetSingleton();
	float start = 0.0f;
	for (uint32_t i = 0; i < lastCascades.CascadeCount; i++) {
		const float end = lastCascades.EndSplitDistances[i];
		const auto label = i18n->Format(TKEY("legend_cascade"), { { "index", std::to_string(i) }, { "start", FormatValue(start) }, { "end", FormatValue(end) } }, "Cascade {index}: {start} - {end} units");
		ViewMode::DrawLegendSwatch(kColors[i], label.c_str());
		start = end;
	}
	if (lastCascades.CascadeCount >= 2) {
		const auto blend = i18n->Format(TKEY("legend_cascade_blend"), { { "start", FormatValue(lastCascades.StartSplitDistances[1]) }, { "end", FormatValue(lastCascades.EndSplitDistances[0]) } }, "0 and 1 blend from {start} to {end}");
		ImGui::TextDisabled("%s", blend.c_str());
	}
	ViewMode::DrawLegendSwatch(kNoShadow, T(TKEY("legend_no_sun_shadow"), "No sun shadow"));
	ViewMode::DrawLegendSwatch(ViewMode::kSkyColor, T(TKEY("legend_sky"), "Sky"));
}

bool ViewModes::BindGBufferView(ID3D11DeviceContext* a_context, GBufferView a_view)
{
	RE::RENDER_TARGET target = RE::RENDER_TARGET::kMOTION_VECTOR;
	switch (a_view) {
	case GBufferView::Albedo:
		target = ALBEDO;
		break;
	case GBufferView::Normals:
	case GBufferView::Roughness:
		target = NORMALROUGHNESS;
		break;
	case GBufferView::Motion:
		target = RE::RENDER_TARGET::kMOTION_VECTOR;
		break;
	case GBufferView::VertexAO:
		target = MASKS2;
		break;
	case GBufferView::SkinMask:
		target = MASKS;
		break;
	}
	auto* srv = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[target].SRV);
	if (!srv)
		return false;

	GBufferCB data{};
	data.CameraViewInverse = mainViewInverse;
	data.Mode = static_cast<uint32_t>(a_view);
	data.MotionScaleMax = motionScaleMax;
	gbufferCB->Update(&data, sizeof(data));

	ID3D11Buffer* cb = gbufferCB->CB();
	a_context->CSSetShaderResources(1, 1, &srv);
	a_context->CSSetConstantBuffers(1, 1, &cb);
	return true;
}

std::string ViewModes::MakeKey(Feature* a_feature, const std::string& a_id)
{
	return a_feature->GetShortName() + "/" + a_id;
}

std::optional<ViewModes::ResolvedView> ViewModes::Resolve(const std::string& a_key)
{
	const auto slash = a_key.find('/');
	if (slash == std::string::npos)
		return std::nullopt;
	auto* feature = Feature::FindFeatureByShortName(a_key.substr(0, slash));
	if (!feature)
		return std::nullopt;
	const std::string id = a_key.substr(slash + 1);
	for (auto& definition : feature->GetViewModes()) {
		if (definition.id == id)
			return ResolvedView{ feature, std::move(definition) };
	}
	return std::nullopt;
}

ID3D11ComputeShader* ViewModes::GetShader(const std::wstring& a_path)
{
	if (auto it = shaders.find(a_path); it != shaders.end())
		return it->second.get();
	if (failedShaders.contains(a_path))
		return nullptr;

	winrt::com_ptr<ID3D11ComputeShader> shader;
	if (auto* compiled = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path.c_str(), {}, "cs_5_0")))
		shader.attach(compiled);
	if (!shader) {
		logger::warn("[View Modes] {} failed to compile; views using it are unavailable", stl::utf16_to_utf8(a_path).value_or("<shader>"));
		failedShaders.insert(a_path);
		return nullptr;
	}
	return shaders.emplace(a_path, std::move(shader)).first->second.get();
}

void ViewModes::EnsureOverlayTexture(uint32_t a_width, uint32_t a_height)
{
	if (overlayTexture && overlayTexture->desc.Width == a_width && overlayTexture->desc.Height == a_height)
		return;

	D3D11_TEXTURE2D_DESC texDesc{
		.Width = a_width,
		.Height = a_height,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
		.SampleDesc = { 1, 0 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
		.Format = texDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 },
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{
		.Format = texDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 },
	};
	overlayTexture = eastl::make_unique<Texture2D>(texDesc, "ViewModes::Overlay");
	overlayTexture->CreateSRV(srvDesc);
	overlayTexture->CreateUAV(uavDesc);
}

bool ViewModes::RunPass(ID3D11ComputeShader* a_shader, const std::function<bool(ID3D11DeviceContext*)>& a_bind)
{
	if (!a_shader || !a_bind)
		return false;

	auto depthSRV = reinterpret_cast<ID3D11ShaderResourceView*>(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
	if (!depthSRV)
		return false;

	const float2 screenSize{ static_cast<float>(globals::game::graphicsState->screenWidth), static_cast<float>(globals::game::graphicsState->screenHeight) };
	const float2 renderSize = Util::ConvertToDynamic(screenSize);
	EnsureOverlayTexture(static_cast<uint32_t>(screenSize.x), static_cast<uint32_t>(screenSize.y));

	FrameCB frame{};
	frame.CameraViewProjInverse = mainViewProjInverse;
	frame.CameraNear = mainNear;
	frame.CameraFar = mainFar;
	frame.Opacity = settings.Opacity;
	frame.RenderSize[0] = static_cast<uint32_t>(renderSize.x);
	frame.RenderSize[1] = static_cast<uint32_t>(renderSize.y);
	frameCB->Update(&frame, sizeof(frame));

	auto context = globals::d3d::context;

	// This runs at present time, between frames: save what is bound and put it back after.
	// The depth buffer is unbound as a target first, or D3D would refuse it as a shader input.
	winrt::com_ptr<ID3D11ComputeShader> oldShader;
	context->CSGetShader(oldShader.put(), nullptr, nullptr);
	std::array<ID3D11ShaderResourceView*, kSavedSRVs> oldSRVs{};
	context->CSGetShaderResources(0, kSavedSRVs, oldSRVs.data());
	ID3D11UnorderedAccessView* oldUAV = nullptr;
	context->CSGetUnorderedAccessViews(0, 1, &oldUAV);
	std::array<ID3D11Buffer*, kSavedCBs> oldCBs{};
	context->CSGetConstantBuffers(0, kSavedCBs, oldCBs.data());
	ID3D11SamplerState* oldSampler = nullptr;
	context->CSGetSamplers(0, 1, &oldSampler);
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> oldRTVs{};
	ID3D11DepthStencilView* oldDSV = nullptr;
	context->OMGetRenderTargets(static_cast<UINT>(oldRTVs.size()), oldRTVs.data(), &oldDSV);
	context->OMSetRenderTargets(0, nullptr, nullptr);

	ID3D11UnorderedAccessView* uav = overlayTexture->uav.get();
	ID3D11Buffer* cb = frameCB->CB();
	context->CSSetShader(a_shader, nullptr, 0);
	context->CSSetShaderResources(0, 1, &depthSRV);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetConstantBuffers(0, 1, &cb);

	const bool ran = a_bind(context);
	if (ran)
		context->Dispatch((frame.RenderSize[0] + 7) / 8, (frame.RenderSize[1] + 7) / 8, 1);

	context->CSSetShader(oldShader.get(), nullptr, 0);
	context->CSSetShaderResources(0, kSavedSRVs, oldSRVs.data());
	context->CSSetUnorderedAccessViews(0, 1, &oldUAV, nullptr);
	context->CSSetConstantBuffers(0, kSavedCBs, oldCBs.data());
	context->CSSetSamplers(0, 1, &oldSampler);
	context->OMSetRenderTargets(static_cast<UINT>(oldRTVs.size()), oldRTVs.data(), oldDSV);
	for (auto* view : oldSRVs)
		if (view)
			view->Release();
	for (auto* view : oldRTVs)
		if (view)
			view->Release();
	for (auto* buffer : oldCBs)
		if (buffer)
			buffer->Release();
	if (oldUAV)
		oldUAV->Release();
	if (oldSampler)
		oldSampler->Release();
	if (oldDSV)
		oldDSV->Release();
	return ran;
}

ViewModes::DrawViewData ViewModes::GetCommonBufferData() const
{
	DrawViewData data{};
	if (loaded && !settings.ImageView.empty())
		data.DrawView = static_cast<uint32_t>(activeDrawView);
	return data;
}

bool ViewModes::DrawImageView(const ResolvedView& a_view)
{
	const auto& definition = a_view.definition;
	bool ran = false;

	// The game's shaders draw a per-draw view themselves; there is nothing to overlay.
	if (definition.kind == ViewMode::Kind::Draw) {
		activeDrawView = definition.draw.view;
		return true;
	}

	if (definition.kind == ViewMode::Kind::Texture) {
		const auto& texture = definition.texture;
		const ViewMode::TextureSource source = texture.getSource ? texture.getSource() : ViewMode::TextureSource{};
		if (!source.srv) {
			imageViewProblem = T(TKEY("problem_no_texture"), "Nothing to show: the feature has no data for this view right now (is it enabled?).");
			return false;
		}
		const auto key = MakeKey(a_view.feature, definition.id);
		const auto range = textureRanges.contains(key) ? textureRanges[key] : std::pair{ texture.rangeMin, texture.rangeMax };

		// The texture view shader reads a filterable Texture2D; anything else would show garbage.
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		source.srv->GetDesc(&srvDesc);
		const FormatInfo format = GetFormatInfo(srvDesc.Format);
		if (srvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || format.integer) {
			imageViewProblem = T(TKEY("problem_texture_type"), "This texture is not a 2D colour texture (an array, volume, cube or integer format), so it cannot be shown full screen.");
			return false;
		}
		auto channels = texture.channels;
		if (channels == ViewMode::Channels::RGB && format.channels == 1)
			channels = ViewMode::Channels::R;
		displayedChannels[key] = channels;

		TextureCB params{};
		params.Channels = static_cast<uint32_t>(channels);
		params.Encoding = static_cast<uint32_t>(texture.encoding);
		params.RangeMin = range.first;
		params.RangeMax = range.second;
		params.UvMax[0] = source.uvMax.x;
		params.UvMax[1] = source.uvMax.y;
		params.Invert = texture.invert ? 1u : 0u;
		textureCB->Update(&params, sizeof(params));

		ran = RunPass(GetShader(kTextureViewShader), [&](ID3D11DeviceContext* a_context) {
			ID3D11ShaderResourceView* srv = source.srv;
			ID3D11Buffer* cb = textureCB->CB();
			ID3D11SamplerState* sampler = linearSampler.get();
			a_context->CSSetShaderResources(1, 1, &srv);
			a_context->CSSetConstantBuffers(1, 1, &cb);
			a_context->CSSetSamplers(0, 1, &sampler);
			return true;
		});
	} else {
		auto* shader = GetShader(definition.pass.shaderPath);
		if (!shader) {
			imageViewProblem = T(TKEY("problem_shader"), "This view's shader failed to compile; see the log.");
			return false;
		}
		ran = RunPass(shader, definition.pass.bind);
	}

	if (!ran) {
		imageViewProblem = T(TKEY("problem_not_ready"), "Nothing to show: the feature's data is not ready this frame.");
		return false;
	}

	const float2 uvMax = ViewMode::DynamicResolutionUV();
	ImGui::GetBackgroundDrawList()->AddImage(reinterpret_cast<ImTextureID>(overlayTexture->srv.get()), ImVec2(0.0f, 0.0f), ImGui::GetIO().DisplaySize,
		ImVec2(0.0f, 0.0f), ImVec2(uvMax.x, uvMax.y), ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)));
	return true;
}

void ViewModes::DrawMarkerView(const ResolvedView& a_view)
{
	const auto& markersView = a_view.definition.markers;
	if (!markersView.collect)
		return;
	auto* camera = RE::Main::WorldRootCamera();
	if (!camera)
		return;

	std::vector<ViewMode::Marker> markers;
	markersView.collect(markers);

	const RE::NiPoint3 eye = Util::GetEyePosition();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	auto* drawList = ImGui::GetBackgroundDrawList();
	const float scale = Util::GetUIScale();
	const float radius = 6.0f * scale;
	const ImU32 outline = ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.9f));

	for (const auto& marker : markers) {
		if (marker.position.GetDistance(eye) > settings.MarkerMaxDistance)
			continue;
		if (settings.MarkProblemsOnly && !marker.problem)
			continue;

		float x = 0.0f, y = 0.0f, z = 0.0f;
		if (!camera->WorldPtToScreenPt3(marker.position, x, y, z, 1e-5f) || z <= 0.0f)
			continue;
		// WorldPtToScreenPt3 has its origin at the bottom left; ImGui at the top left.
		const ImVec2 point(x * display.x, (1.0f - y) * display.y);
		if (point.x < 0.0f || point.y < 0.0f || point.x > display.x || point.y > display.y)
			continue;

		const ImU32 color = ImGui::GetColorU32(marker.color);
		if (marker.shape == ViewMode::MarkerShape::Diamond) {
			const float r = radius * 1.3f;
			const ImVec2 top(point.x, point.y - r), right(point.x + r, point.y), bottom(point.x, point.y + r), left(point.x - r, point.y);
			drawList->AddQuadFilled(top, right, bottom, left, color);
			drawList->AddQuad(top, right, bottom, left, outline, 1.5f * scale);
		} else {
			drawList->AddCircleFilled(point, radius, color);
			drawList->AddCircle(point, radius, outline, 0, 1.5f * scale);
		}

		if (!settings.ShowMarkerLabels || marker.label.empty())
			continue;
		const ImVec2 textPos(point.x + radius * 2.0f, point.y - ImGui::GetTextLineHeight());
		drawList->AddText(ImVec2(textPos.x + scale, textPos.y + scale), outline, marker.label.c_str());
		drawList->AddText(textPos, color, marker.label.c_str());
	}
}

void ViewModes::DrawViewLegend(const std::string& a_key, const ViewMode::Definition& a_definition)
{
	switch (a_definition.kind) {
	case ViewMode::Kind::Texture:
		{
			const auto& texture = a_definition.texture;
			const auto range = textureRanges.contains(a_key) ? textureRanges[a_key] : std::pair{ texture.rangeMin, texture.rangeMax };
			const std::string title = texture.valueLabel.empty() ? a_definition.name : texture.valueLabel;
			const auto shown = displayedChannels.contains(a_key) ? displayedChannels[a_key] : texture.channels;
			if (texture.encoding == ViewMode::Encoding::Heatmap || shown != ViewMode::Channels::RGB) {
				const float lo = texture.invert ? range.second : range.first;
				const float hi = texture.invert ? range.first : range.second;
				ViewMode::DrawGradientLegend(title.c_str(), texture.encoding == ViewMode::Encoding::Heatmap, FormatValue(lo), FormatValue((lo + hi) * 0.5f), FormatValue(hi));
			} else {
				ImGui::TextUnformatted(title.c_str());
			}
			break;
		}
	case ViewMode::Kind::Draw:
		if (a_definition.draw.drawLegend)
			a_definition.draw.drawLegend();
		else
			ImGui::TextUnformatted(a_definition.name.c_str());
		break;
	case ViewMode::Kind::ScreenPass:
		if (a_definition.pass.drawLegend)
			a_definition.pass.drawLegend();
		else
			ImGui::TextUnformatted(a_definition.name.c_str());
		break;
	case ViewMode::Kind::Markers:
		ImGui::TextUnformatted(a_definition.name.c_str());
		for (const auto& entry : a_definition.markers.legend)
			ViewMode::DrawLegendSwatch(entry.color, entry.label.c_str());
		break;
	default:
		break;
	}
}

void ViewModes::DrawLegendWindow(const std::vector<std::pair<std::string, ResolvedView>>& a_views)
{
	// While the menu is open the legends are drawn in the View Modes page instead, so they never cover the menu.
	if (globals::menu->IsOpen() || (a_views.empty() && imageViewProblem.empty()))
		return;
	if (BeginLegendWindow("##ViewModesLegend")) {
		bool first = true;
		for (const auto& [key, view] : a_views) {
			if (!first)
				ImGui::Separator();
			first = false;
			if (IsImageKind(view.definition.kind) && !imageViewProblem.empty()) {
				ImGui::TextUnformatted(view.definition.name.c_str());
				Util::Text::Warning("%s", imageViewProblem.c_str());
				continue;
			}
			DrawViewLegend(key, view.definition);
		}
	}
	ImGui::End();
}

void ViewModes::DrawOverlay()
{
	std::vector<std::pair<std::string, ResolvedView>> active;
	imageViewProblem.clear();
	activeDrawView = ViewMode::DrawView::None;

	if (!settings.ImageView.empty()) {
		if (auto view = Resolve(settings.ImageView); view && IsImageKind(view->definition.kind)) {
			if (view->definition.onActive)
				view->definition.onActive();
			DrawImageView(*view);
			active.emplace_back(settings.ImageView, std::move(*view));
		}
	}
	for (const auto& key : settings.MarkerViews) {
		if (auto view = Resolve(key); view && view->definition.kind == ViewMode::Kind::Markers) {
			if (view->definition.onActive)
				view->definition.onActive();
			DrawMarkerView(*view);
			active.emplace_back(key, std::move(*view));
		}
	}

	DrawLegendWindow(active);
}

void ViewModes::DrawDefinitionList(Feature* a_feature, const std::vector<ViewMode::Definition>& a_definitions)
{
	const std::string* group = nullptr;
	for (const auto& definition : a_definitions) {
		if (!definition.group.empty() && (!group || *group != definition.group)) {
			ImGui::Spacing();
			ImGui::TextDisabled("%s", definition.group.c_str());
		}
		group = &definition.group;
		DrawDefinitionRow(a_feature, definition);
	}
}

void ViewModes::DrawDefinitionRow(Feature* a_feature, const ViewMode::Definition& a_definition)
{
	const auto key = MakeKey(a_feature, a_definition.id);
	ImGui::PushID(key.c_str());

	if (a_definition.kind == ViewMode::Kind::Panel) {
		if (ImGui::TreeNodeEx(a_definition.name.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth)) {
			if (a_definition.onActive)
				a_definition.onActive();
			if (a_definition.panel.draw)
				a_definition.panel.draw();
			ImGui::TreePop();
		}
		if (!a_definition.description.empty())
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", a_definition.description.c_str());
		ImGui::PopID();
		return;
	}

	bool active = false;
	if (IsImageKind(a_definition.kind)) {
		active = settings.ImageView == key;
		// Only one image view can be shown, so turning one on replaces the other.
		if (ImGui::Checkbox(a_definition.name.c_str(), &active))
			settings.ImageView = active ? key : std::string{};
	} else {
		auto it = std::ranges::find(settings.MarkerViews, key);
		active = it != settings.MarkerViews.end();
		if (ImGui::Checkbox(a_definition.name.c_str(), &active)) {
			if (active)
				settings.MarkerViews.push_back(key);
			else
				settings.MarkerViews.erase(it);
		}
	}
	if (!a_definition.description.empty())
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_definition.description.c_str());

	if (active) {
		ImGui::Indent();
		if (a_definition.kind == ViewMode::Kind::Texture) {
			auto& range = textureRanges.try_emplace(key, a_definition.texture.rangeMin, a_definition.texture.rangeMax).first->second;
			ImGui::DragFloatRange2(T(TKEY("texture_range"), "Range"), &range.first, &range.second, 0.01f * std::max(std::abs(a_definition.texture.rangeMax - a_definition.texture.rangeMin), 0.01f), 0.0f, 0.0f, "%.3g", "%.3g");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("texture_range_tooltip"), "Values mapped to the ends of the scale. Narrow it to see small differences."));
		}
		if (a_definition.drawOptions)
			a_definition.drawOptions();
		ImGui::Spacing();
		if (IsImageKind(a_definition.kind) && !imageViewProblem.empty())
			Util::Text::Warning("%s", imageViewProblem.c_str());
		DrawViewLegend(key, a_definition);
		ImGui::Unindent();
		ImGui::Spacing();
	}
	ImGui::PopID();
}

void ViewModes::DrawFeatureViews(Feature* a_feature)
{
	// Views are not scene settings, so they stay out of a page a Scene Manager replica is borrowing.
	if (a_feature == this || SceneWidgetInterceptor::IsArmed())
		return;
	const auto views = a_feature->GetViewModes();
	if (views.empty())
		return;

	ImGui::PushID("##FeatureViews");
	ImGui::SeparatorText(T(TKEY("debug_views"), "View Modes"));
	if (!loaded) {
		ImGui::TextWrapped("%s", T(TKEY("debug_views_unloaded"), "Turn on View Modes (Utility, Load at Boot) and restart to see these views on screen."));
	} else {
		DrawDefinitionList(a_feature, views);
	}
	ImGui::PopID();
}

void ViewModes::DrawSettings()
{
	// The image view may sit on a tab that is not open, so it can always be turned off from here.
	if (!settings.ImageView.empty()) {
		const auto view = Resolve(settings.ImageView);
		ImGui::Text(T(TKEY("showing"), "Showing: %s"), view ? view->definition.name.c_str() : settings.ImageView.c_str());
		ImGui::SameLine();
		if (Util::Button(T(TKEY("turn_off"), "Turn Off")))
			settings.ImageView.clear();
	}

	ImGui::SliderFloat(T(TKEY("opacity"), "Opacity"), &settings.Opacity, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("opacity_tooltip"), "How much the full-screen view covers the game image."));
	if (!settings.MarkerViews.empty()) {
		ImGui::Checkbox(T(TKEY("mark_problems_only"), "Problems Only"), &settings.MarkProblemsOnly);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("mark_problems_only_tooltip"), "Draws only markers their feature flags as a problem."));
		ImGui::Checkbox(T(TKEY("show_marker_labels"), "Show Labels"), &settings.ShowMarkerLabels);
		ImGui::SliderFloat(T(TKEY("marker_max_distance"), "Max Distance"), &settings.MarkerMaxDistance, 256.0f, 16384.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	}
	ImGui::Spacing();

	// A tab label gets a * while one of its views is on, so an active view on a closed tab is easy to find.
	auto tabLabel = [this](const std::string& a_name, const std::string& a_shortName) {
		const std::string prefix = a_shortName + "/";
		const bool active = settings.ImageView.starts_with(prefix) ||
		                    std::ranges::any_of(settings.MarkerViews, [&](const std::string& key) { return key.starts_with(prefix); });
		// The ## suffix keeps the tab's ID stable while the * comes and goes.
		return (active ? a_name + " *" : a_name) + "###" + a_shortName;  // i18n-ignore: tab ID
	};

	if (!ImGui::BeginTabBar("##ViewModesTabs", ImGuiTabBarFlags_Reorderable | ImGuiTabBarFlags_FittingPolicyScroll))
		return;

	// View Modes' own views (the G-buffer) belong to no feature, so their tab is always there.
	if (ImGui::BeginTabItem(tabLabel(T(TKEY("scene_buffers"), "Scene Buffers"), GetShortName()).c_str(), nullptr, ImGuiTabItemFlags_NoReorder | ImGuiTabItemFlags_Leading)) {
		DrawDefinitionList(this, GetViewModes());
		ImGui::EndTabItem();
	}

	std::optional<std::string> unwatch;
	for (const auto& shortName : settings.WatchedFeatures) {
		auto* feature = Feature::FindFeatureByShortName(shortName);
		bool open = true;
		const ImGuiTabItemFlags flags = selectTab == shortName ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
		if (ImGui::BeginTabItem(tabLabel(feature ? feature->GetDisplayName() : shortName, shortName).c_str(), &open, flags)) {
			if (!feature) {
				Util::Text::Warning("%s", T(TKEY("feature_not_loaded"), "This feature is not loaded."));
			} else {
				DrawDefinitionList(feature, feature->GetViewModes());
			}
			ImGui::EndTabItem();
		}
		if (!open)
			unwatch = shortName;
	}
	selectTab.clear();

	// The + tab adds a feature that defines views; its tab opens on the next frame.
	if (ImGui::TabItemButton("+##WatchFeature", ImGuiTabItemFlags_Trailing | ImGuiTabItemFlags_NoTooltip))  // i18n-ignore: symbol
		ImGui::OpenPopup("##WatchFeaturePopup");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("watch_feature_tooltip"), "Watch a feature: adds a tab with the views and panels it defines."));
	if (ImGui::BeginPopup("##WatchFeaturePopup")) {
		bool any = false;
		for (auto* feature : Feature::GetFeatureList()) {
			if (feature == this || !feature->loaded || feature->GetViewModes().empty())
				continue;
			any = true;
			const auto shortName = feature->GetShortName();
			const bool watched = std::ranges::find(settings.WatchedFeatures, shortName) != settings.WatchedFeatures.end();
			if (ImGui::Selectable(feature->GetDisplayName().c_str(), watched, watched ? ImGuiSelectableFlags_Disabled : 0)) {
				settings.WatchedFeatures.push_back(shortName);
				selectTab = shortName;
			}
		}
		if (!any)
			ImGui::TextUnformatted(T(TKEY("no_features"), "No other loaded feature defines any views."));
		ImGui::EndPopup();
	}

	ImGui::EndTabBar();

	if (unwatch) {
		const std::string prefix = *unwatch + "/";
		std::erase(settings.WatchedFeatures, *unwatch);
		if (settings.ImageView.starts_with(prefix))
			settings.ImageView.clear();
		std::erase_if(settings.MarkerViews, [&](const std::string& key) { return key.starts_with(prefix); });
	}
}
