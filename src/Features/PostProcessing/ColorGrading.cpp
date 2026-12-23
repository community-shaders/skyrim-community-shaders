#include "ColorGrading.h"
#include "Snapshot/EngineReads.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/FileSystem.h"

#include "ColorSpace.h"
#include "Features/HDRDisplay.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "Features/PostProcessing/ORGPostProcessing.h"
#include "OpenDRTIo.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "RenderGraph/Async/Lanes.h"

#include <DDSTextureLoader.h>
#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <imgui_stdlib.h>
#include <set>

#include "IconsFontAwesome5.h"
#include "IconsTabler.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/MenuIcons.h"
#include "Menu/ThemeManager.h"

#define I18N_KEY_PREFIX "feature.post_processing.color_grading."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ColorGrading::DisplayTransformLutState,
	enabled,
	path,
	inputColorSpace,
	outputColorSpace,
	logMode,
	supportsHDR)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ColorGrading::FinishingLutState,
	enabled,
	path,
	strength)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ColorGrading::Settings,
	skipLDR,
	skipLUT,
	slope,
	power,
	cdlOffset,
	lift,
	gamma,
	gain,
	inOutGamma,
	oklchSaturation,
	oklchColorMixer,
	contrast,
	pivot,
	exposureTemperatureTint,
	shadowsGain,
	midtonesGain,
	highlightsGain,
	shadowsHighlightsRange,
	shadowsOffset,
	midtonesOffset,
	highlightsOffset,
	useOpenDrt,
	currentTonemapper,
	tonemapParams,
	gameCinematicBlend,
	gameFadeBlend,
	gameTintBlend,
	useLog,
	logType,
	invertLog,
	enableTonemap,
	enableAutoHDR,
	processColorSpace,
	displayTransformLut,
	finishingLut)

namespace
{
	constexpr float kLutWeightEpsilon = 1e-4f;
	const SceneSettingsManager::SettingIdentity kDisplayTransformLutSetting{ "PostProcessing", { "Color Grading and Tone Mapping", "settings" }, "displayTransformLut" };
	const SceneSettingsManager::SettingIdentity kFinishingLutSetting{ "PostProcessing", { "Color Grading and Tone Mapping", "settings" }, "finishingLut" };

	bool IsSupportedLutExtension(const std::filesystem::path& path)
	{
		const auto ext = Util::ToLower(path.extension().string());
		return ext == ".dds" || ext == ".png" || ext == ".bmp";
	}

	std::string NormalizeRelativeLutPath(std::string path)
	{
		std::replace(path.begin(), path.end(), '\\', '/');
		while (!path.empty() && path.front() == '/')
			path.erase(path.begin());
		return path;
	}

	/** @brief Any thread. A LUT's file: in the LUTs folders, then in the given packs. The LUTs folder's path when there is none. */
	std::filesystem::path ResolveLutFilePath(const std::string& relativePath, const std::string& activePackId, const std::vector<std::string>& scenePackIds)
	{
		const auto normalized = NormalizeRelativeLutPath(relativePath);
		if (normalized.empty())
			return {};
		const auto relFs = Util::PathHelpers::FromUtf8(normalized);
		std::error_code ec;

		for (const auto& root : Util::PathHelpers::GetCommunityShaderScanRoots(Util::PathHelpers::kLutsSubdir)) {
			auto candidate = root / relFs;
			if (std::filesystem::is_regular_file(candidate, ec))
				return candidate;
		}

		auto packLut = UnifiedPresetCatalog::ResolvePackPath(std::format("{}/{}", Util::PathHelpers::kLutsSubdir, normalized), activePackId, scenePackIds);
		if (std::filesystem::is_regular_file(packLut, ec))
			return packLut;

		auto packDirect = UnifiedPresetCatalog::ResolvePackPath(normalized, activePackId, scenePackIds);
		if (std::filesystem::is_regular_file(packDirect, ec))
			return packDirect;

		return Util::PathHelpers::GetLutsPath() / relFs;
	}

	/** @brief ResolveLutFilePath with the packs that are on now. */
	std::filesystem::path ResolveLutFilePath(const std::string& relativePath)
	{
		const auto& catalog = UnifiedPresetCatalog::GetSingleton();
		return ResolveLutFilePath(relativePath, catalog.GetActivePackId(), catalog.GetEnabledScenePackIds());
	}

	std::optional<std::string> TryMakeRelativeToLutRoots(const std::filesystem::path& absolutePath)
	{
		std::error_code ec;
		const auto canonicalTarget = std::filesystem::weakly_canonical(absolutePath, ec);
		const auto target = ec ? absolutePath.lexically_normal() : canonicalTarget;

		auto tryRoot = [&](const std::filesystem::path& root) -> std::optional<std::string> {
			if (root.empty())
				return std::nullopt;
			std::error_code rootEc;
			const auto canonicalRoot = std::filesystem::weakly_canonical(root, rootEc);
			const auto base = rootEc ? root.lexically_normal() : canonicalRoot;
			const auto rel = target.lexically_relative(base);
			if (rel.empty())
				return std::nullopt;
			const auto utf8 = Util::PathHelpers::ToGenericUtf8(rel);
			if (utf8.empty() || utf8.starts_with("..") || rel.is_absolute())
				return std::nullopt;
			return NormalizeRelativeLutPath(utf8);
		};

		for (const auto& root : Util::PathHelpers::GetCommunityShaderScanRoots(Util::PathHelpers::kLutsSubdir)) {
			if (auto rel = tryRoot(root))
				return rel;
		}
		const auto& catalog = UnifiedPresetCatalog::GetSingleton();
		for (const auto& packRoot : catalog.GetActivePackRoots()) {
			if (auto rel = tryRoot(packRoot / Util::PathHelpers::kLutsSubdir))
				return rel;
		}
		return std::nullopt;
	}

	template <typename StateT>
	StateT ExtractDominantState(const nlohmann::json& value)
	{
		StateT state{};
		if (!SceneBlend::IsValid(value) || value["states"].empty())
			return state;
		const auto endpoint = std::max_element(value["states"].begin(), value["states"].end(), [](const auto& lhs, const auto& rhs) {
			return lhs["weight"].template get<float>() < rhs["weight"].template get<float>();
		});
		try {
			state = (*endpoint)["value"].template get<StateT>();
		} catch (const nlohmann::json::exception&) {
		}
		return state;
	}

	template <typename StateT>
	SceneBlend MakeSingleStateBlend(const StateT& state)
	{
		SceneBlend blend;
		blend.states.push_back({ { "value", state }, { "weight", 1.0f } });
		return blend;
	}

	void ClampDisplayLutState(ColorGrading::DisplayTransformLutState& state)
	{
		const int maxSpace = static_cast<int>(getAvailableColorSpaces().size()) - 1;
		state.inputColorSpace = std::clamp(state.inputColorSpace, 0, maxSpace);
		state.outputColorSpace = std::clamp(state.outputColorSpace, 0, maxSpace);
		state.logMode = std::clamp(state.logMode, 0, 3);
		state.path = NormalizeRelativeLutPath(state.path);
	}

	void ClampFinishingLutState(ColorGrading::FinishingLutState& state)
	{
		state.strength = std::clamp(state.strength, 0.0f, 1.0f);
		state.path = NormalizeRelativeLutPath(state.path);
	}

	struct Lut2DLayout
	{
		uint32_t dimX = 0;
		uint32_t dimY = 0;
		uint32_t dimZ = 0;
		uint32_t tilesX = 0;
		uint32_t tilesY = 0;
	};

	std::optional<Lut2DLayout> Detect2DLutLayout(uint32_t width, uint32_t height)
	{
		if (width < 4 || height < 2)
			return std::nullopt;
		// Standard horizontal strip: width = N * slices, height = N (e.g. 256x16, 1024x32, 4096x64).
		if (width > height && width % height == 0) {
			const uint32_t slices = width / height;
			if (slices >= 2)
				return Lut2DLayout{ height, height, slices, slices, 1 };
		}
		// Square tiled 2D LUT (e.g. 512x512 = 8x8 tiles of 64x64).
		if (width == height) {
			const double totalPixels = static_cast<double>(width) * static_cast<double>(height);
			const uint32_t dim = static_cast<uint32_t>(std::lround(std::cbrt(totalPixels)));
			if (dim >= 2 && width % dim == 0) {
				const uint32_t grid = width / dim;
				if (grid * grid == dim)
					return Lut2DLayout{ dim, dim, dim, grid, grid };
			}
		}
		return std::nullopt;
	}

	/** @brief Formats the CPU copy keeps as loaded. Each is a format the D3D11 texture was made in, so both paths sample the same texels. */
	bool KeepsLutVolumeFormat(DXGI_FORMAT format)
	{
		switch (format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			return true;
		default:
			return false;
		}
	}

	/**
	 * @brief Mip 0 of a 3D LUT as ColorGrading::LutVolume. Other formats become RGBA16F, which holds 8- and 10-bit texels
	 *        exactly. Null when the conversion fails.
	 */
	std::shared_ptr<const ColorGrading::LutVolume> CopyLutVolume(const DirectX::ScratchImage& a_source)
	{
		const auto& meta = a_source.GetMetadata();
		DirectX::ScratchImage converted;
		const DirectX::ScratchImage* from = &a_source;
		if (!KeepsLutVolumeFormat(meta.format)) {
			if (FAILED(DirectX::Convert(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R16G16B16A16_FLOAT,
					DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)))
				return nullptr;
			from = &converted;
		}
		const auto& fromMeta = from->GetMetadata();
		const DirectX::Image* first = from->GetImage(0, 0, 0);
		if (!first)
			return nullptr;
		auto volume = std::make_shared<ColorGrading::LutVolume>();
		volume->format = fromMeta.format;
		volume->width = static_cast<uint32_t>(fromMeta.width);
		volume->height = static_cast<uint32_t>(fromMeta.height);
		volume->depth = static_cast<uint32_t>(fromMeta.depth);
		volume->rowPitch = static_cast<uint32_t>(first->rowPitch);
		volume->slicePitch = static_cast<uint32_t>(first->slicePitch);
		volume->bytes.resize(static_cast<size_t>(volume->slicePitch) * volume->depth);
		for (uint32_t z = 0; z < volume->depth; ++z) {
			const DirectX::Image* slice = from->GetImage(0, 0, z);
			if (!slice || slice->slicePitch != volume->slicePitch)
				return nullptr;
			std::memcpy(volume->bytes.data() + static_cast<size_t>(z) * volume->slicePitch, slice->pixels, volume->slicePitch);
		}
		return volume;
	}

	std::array<float4, 3> MatrixToFloat4Rows(const DirectX::SimpleMath::Matrix& mat)
	{
		return {
			float4{ mat(0, 0), mat(0, 1), mat(0, 2), 0.f },
			float4{ mat(1, 0), mat(1, 1), mat(1, 2), 0.f },
			float4{ mat(2, 0), mat(2, 1), mat(2, 2), 0.f }
		};
	}
}

struct ColorGrading::LutLoad
{
	enum class Result
	{
		Unchanged,  // the file the cached volume came from
		Loaded,
		InvalidExtension,
		NotFound,
		DecodeFailed,
		DecompressFailed,
		ConvertFailed,
		Invalid2DSize,
		UnsupportedDimension,
	};

	// What to load. knownPath is the cached volume's file, empty without one.
	std::string relativePath;
	std::string activePackId;
	std::vector<std::string> scenePackIds;
	std::filesystem::path knownPath;
	std::filesystem::file_time_type knownWriteTime{};

	// The lane writes these, then done. The render thread reads them once it sees done.
	Result result = Result::DecodeFailed;
	std::filesystem::path resolvedPath;
	std::filesystem::file_time_type writeTime{};
	std::shared_ptr<const LutVolume> volume;
	bool from2D = false;
	uint32_t imageWidth = 0;
	uint32_t imageHeight = 0;
	std::atomic<bool> done{ false };

	/** @brief Lane. Finds the file and decodes it into volume. */
	Result Run();
	/** @brief Lane. A 2D strip or grid as a volume. */
	Result Unpack2D(const DirectX::ScratchImage& a_image);
};

ColorGrading::LutLoad::Result ColorGrading::LutLoad::Run()
{
	resolvedPath = ResolveLutFilePath(relativePath, activePackId, scenePackIds);
	if (!IsSupportedLutExtension(resolvedPath))
		return Result::InvalidExtension;
	std::error_code ec;
	if (!std::filesystem::is_regular_file(resolvedPath, ec))
		return Result::NotFound;
	writeTime = std::filesystem::last_write_time(resolvedPath, ec);
	if (resolvedPath == knownPath && writeTime == knownWriteTime)
		return Result::Unchanged;

	// WIC needs COM on the thread that decodes. A thread already in another apartment keeps it.
	const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const struct ComScope
	{
		HRESULT result;
		~ComScope()
		{
			if (SUCCEEDED(result))
				CoUninitialize();
		}
	} comScope{ com };

	DirectX::ScratchImage loaded;
	const auto ext = Util::ToLower(resolvedPath.extension().string());
	HRESULT hr = E_FAIL;
	if (ext == ".dds")
		hr = DirectX::LoadFromDDSFile(resolvedPath.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, loaded);
	else
		hr = DirectX::LoadFromWICFile(resolvedPath.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, loaded);
	if (FAILED(hr)) {
		logger::warn("ColorGrading LUT '{}': decode failed (0x{:08X})", relativePath, static_cast<uint32_t>(hr));
		return Result::DecodeFailed;
	}

	// All LUTs are sampled linearly without implicit sRGB EOTF.
	const auto linearFormat = DirectX::MakeLinear(loaded.GetMetadata().format);
	if (linearFormat != loaded.GetMetadata().format)
		loaded.OverrideFormat(linearFormat);

	const auto& meta = loaded.GetMetadata();
	if (meta.dimension == DirectX::TEX_DIMENSION_TEXTURE2D)
		return Unpack2D(loaded);
	if (meta.dimension != DirectX::TEX_DIMENSION_TEXTURE3D)
		return Result::UnsupportedDimension;

	DirectX::ScratchImage uncompressed;
	const DirectX::ScratchImage* source = &loaded;
	if (DirectX::IsCompressed(meta.format)) {
		if (FAILED(DirectX::Decompress(loaded.GetImages(), loaded.GetImageCount(), meta, DXGI_FORMAT_R16G16B16A16_FLOAT, uncompressed)))
			return Result::DecompressFailed;
		source = &uncompressed;
	}
	volume = CopyLutVolume(*source);
	if (!volume) {
		logger::warn("ColorGrading LUT '{}': its texels could not be converted (format {})", relativePath, static_cast<int>(source->GetMetadata().format));
		return Result::DecodeFailed;
	}
	return Result::Loaded;
}

ColorGrading::LutLoad::Result ColorGrading::LutLoad::Unpack2D(const DirectX::ScratchImage& a_image)
{
	const auto& meta = a_image.GetMetadata();
	imageWidth = static_cast<uint32_t>(meta.width);
	imageHeight = static_cast<uint32_t>(meta.height);
	const auto layout = Detect2DLutLayout(imageWidth, imageHeight);
	if (!layout)
		return Result::Invalid2DSize;

	DirectX::ScratchImage unpacked;
	const DirectX::Image* topImage = a_image.GetImage(0, 0, 0);
	if (!topImage)
		return Result::DecodeFailed;

	constexpr DXGI_FORMAT kVolumeFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	HRESULT hr = S_OK;
	if (DirectX::IsCompressed(topImage->format)) {
		hr = DirectX::Decompress(*topImage, kVolumeFormat, unpacked);
	} else if (topImage->format != kVolumeFormat) {
		hr = DirectX::Convert(*topImage, kVolumeFormat, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, unpacked);
	}

	if (FAILED(hr))
		return Result::ConvertFailed;

	const DirectX::Image* srcImg = unpacked.GetImageCount() > 0 ? unpacked.GetImage(0, 0, 0) : topImage;
	const uint32_t dimX = layout->dimX;
	const uint32_t dimY = layout->dimY;
	const uint32_t dimZ = layout->dimZ;
	constexpr size_t kPixelBytes = sizeof(uint16_t) * 4;
	const size_t rowPitch = static_cast<size_t>(dimX) * kPixelBytes;
	const size_t slicePitch = rowPitch * dimY;
	std::vector<uint8_t> volumeBytes(slicePitch * dimZ);

	for (uint32_t z = 0; z < dimZ; ++z) {
		const uint32_t tileX = z % layout->tilesX;
		const uint32_t tileY = z / layout->tilesX;
		const uint32_t srcOffsetX = tileX * dimX;
		const uint32_t srcOffsetY = tileY * dimY;
		for (uint32_t y = 0; y < dimY; ++y) {
			const uint8_t* srcRow = srcImg->pixels + static_cast<size_t>(srcOffsetY + y) * srcImg->rowPitch + static_cast<size_t>(srcOffsetX) * kPixelBytes;
			uint8_t* dstRow = volumeBytes.data() + static_cast<size_t>(z) * slicePitch + static_cast<size_t>(y) * rowPitch;
			std::memcpy(dstRow, srcRow, rowPitch);
		}
	}

	auto made = std::make_shared<LutVolume>();
	made->format = kVolumeFormat;
	made->width = dimX;
	made->height = dimY;
	made->depth = dimZ;
	made->rowPitch = static_cast<uint32_t>(rowPitch);
	made->slicePitch = static_cast<uint32_t>(slicePitch);
	made->bytes = std::move(volumeBytes);
	volume = std::move(made);
	from2D = true;
	return Result::Loaded;
}

template <int num = 1>
bool exposureSlider(float* val)
{
	float tempVal[num];
	for (int i = 0; i < num; i++)
		tempVal[i] = log2(val[i]);

	bool retval;
	if constexpr (num == 1)
		retval = ImGui::SliderFloat(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");
	else if constexpr (num == 2)
		retval = Util::ShiftSlider<2>(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");
	else if constexpr (num == 3)
		retval = Util::ShiftSlider<3>(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");
	else if constexpr (num == 4)
		retval = Util::ShiftSlider<4>(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");

	for (int i = 0; i < num; i++)
		val[i] = exp2(tempVal[i]);

	return retval;
}

void drawHDRStatus()
{
	auto& hdr = globals::features::hdrDisplay;
	if (hdr.loaded && hdr.settings.enableHDR) {
		Icons::Text(Icons::TI(ICON_TI_CHECK));
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		ImGui::TextColored(Util::Colors::GetSuccess(), "%s",
			T("feature.post_processing.color_grading.hdr_output_active", "HDR Output Active"));
		ImGui::Text(T("feature.post_processing.color_grading.paper_white_nits_from_hdr_settings", "Paper White: %.0f nits (from HDR settings)"), static_cast<float>(hdr.settings.hdrPaperWhite));
		ImGui::Text(T("feature.post_processing.color_grading.peak_brightness_nits_from_hdr_settings", "Peak Brightness: %.0f nits (from HDR settings)"), static_cast<float>(hdr.settings.hdrPeakNits));
	} else {
		ImGui::TextColored(Util::Colors::GetDisabled(), "%s", T("feature.post_processing.color_grading.sdr_output_hdr_display_not_enabled", "SDR Output (HDR Display not enabled)"));
	}
}

// Profjack Design
struct TonemapperInfo
{
	std::string_view name;
	std::string_view func_name;
	std::string_view desc;
	int nativeInputSpace;      // color space the tonemapper expects as input
	int nativeOutputSpace;     // color space the tonemapper produces as output
	bool supportsHDR;          // whether this tonemapper supports HDR output
	int nativeInputSpaceHDR;   // input color space index when HDR is active
	int nativeOutputSpaceHDR;  // output color space index when HDR is active

	using CTP = std::array<float4, 2>;
	std::function<void(CTP&)> draw_settings_func;
	CTP default_settings;

	CTP cached_settings;

	static auto& GetTonemappers()
	{
		using f4 = float4;
		static std::vector<TonemapperInfo> tonemappers = {
			{ "Reinhard"sv, "Reinhard"sv,
				T(TKEY("tonemapper.reinhard.description"), "Mapping proposed in \"Photographic Tone Reproduction for Digital Images\" by Reinhard et al. 2002."), 0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Reinhard Extended"sv, "ReinhardExt"sv,
				T(TKEY("tonemapper.reinhard_extended.description"),
					"Extended mapping proposed in \"Photographic Tone Reproduction for Digital Images\" by Reinhard et al. 2002. "
					"An additional user parameter specifies the smallest luminance that is mapped to 1, which allows high luminances to burn out."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("white_point"), "White Point"), &params[0].y, 0.f, 10.f, "%.2f"); },
				{ f4{ 1.f, 2.f, 0.f, 0.f } } },

			{ "Hejl Burgess-Dawson Filmic"sv, "HejlBurgessDawsonFilmic"sv,
				T(TKEY("tonemapper.hejl_burgess_dawson_filmic.description"),
					"Variation of the Hejl and Burgess-Dawson filmic curve done by Graham Aldridge. "
					"See his blog post about \"Approximating Film with Tonemapping\"."),
				0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Aldridge Filmic"sv, "AldridgeFilmic"sv,
				T(TKEY("tonemapper.aldridge_filmic.description"),
					"Variation of the Hejl and Burgess-Dawson filmic curve done by Graham Aldridge. "
					"See his blog post about \"Approximating Film with Tonemapping\"."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("cutoff"), "Cutoff"), &params[0].y, 0.f, .5f, "%.2f"); },
				{ f4{ 1.f, .19f, 0.f, 0.f } } },

			{ "Lottes Filmic/AMD Curve"sv, "LottesFilmic"sv,
				T(TKEY("tonemapper.lottes_filmic.description"),
					"Filmic curve by Timothy Lottes, described in his GDC talk \"Advanced Techniques and Optimization of HDR Color Pipelines\". "
					"Also known as the \"AMD curve\"."),
				0, 0, true, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("contrast"), "Contrast"), &params[0].y, 1.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("shoulder"), "Shoulder"), &params[0].z, 0.01f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("maximum_hdr_value"), "Maximum HDR Value"), &params[0].w, 1.f, 10.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("input_mid_level"), "Input Mid-Level"), &params[1].x, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("output_mid_level"), "Output Mid-Level"), &params[1].y, 0.f, 1.f, "%.2f");
					drawHDRStatus(); },
				{ f4{ 1.f, 1.6f, 0.977f, 8.f }, f4{ 0.18f, 0.267f, 0.f, 0.f } } },

			{ "Day Filmic/Insomniac Curve"sv, "DayFilmic"sv,
				T(TKEY("tonemapper.day_filmic.description"),
					"Filmic curve by Mike Day, described in his document \"An efficient and user-friendly tone mapping operator\". "
					"Also known as the \"Insomniac curve\"."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("black_point"), "Black Point"), &params[0].y, 0.f, 5.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("white_point"), "White Point"), &params[0].z, 0.f, 5.f, "%.2f");

					ImGui::SliderFloat(T(TKEY("cross_over_point"), "Cross-over Point"), &params[0].w, 0.f, 5.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("cross_over_point_tooltip"), "Point where the toe and shoulder are pieced together into a single curve."));
					ImGui::SliderFloat(T(TKEY("shoulder_strength"), "Shoulder Strength"), &params[1].x, 0.f, 1.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("shoulder_strength_tooltip"), "Amount of blending between a straight-line curve and a purely asymptotic curve for the shoulder."));
					ImGui::SliderFloat(T(TKEY("toe_strength"), "Toe Strength"), &params[1].y, 0.f, 1.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("toe_strength_tooltip"), "Amount of blending between a straight-line curve and a purely asymptotic curve for the toe.")); },
				{ f4{ 1.f, 0.f, 2.f, 0.3f }, f4{ 0.8f, 0.7f, 0.f, 0.f } } },

			{ "Uchimura/Grand Turismo Curve"sv, "UchimuraFilmic"sv,
				T(TKEY("tonemapper.uchimura_filmic.description"),
					"Filmic curve by Hajime Uchimura, described in his CEDEC talk \"HDR Theory and Practice\". Characterised by its middle linear section. "
					"Also known as the \"Gran Turismo curve\"."),
				0, 0, true, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("max_brightness"), "Max Brightness"), &params[0].y, 0.01f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("contrast"), "Contrast"), &params[0].z, 0.f, 5.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("linear_section_start"), "Linear Section Start"), &params[0].w, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("linear_section_length"), "Linear Section Length"), &params[1].x, .01f, .99f, "%.2f");
					ImGui::SliderFloat(T(TKEY("black_tightness_shape"), "Black Tightness Shape"), &params[1].y, 1.f, 3.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("black_tightness_offset"), "Black Tightness Offset"), &params[1].z, 0.f, 1.f, "%.2f");
					drawHDRStatus(); },
				{ f4{ 1.f, 1.f, 1.f, .22f }, f4{ 0.4f, 1.33f, 0.f, 0.f } } },

			{ "AgX Minimal"sv, "AgxMinimal"sv,
				T(TKEY("tonemapper.agx_minimal.description"),
					"Minimal version of Troy Sobotka's AgX using a 6th order polynomial approximation. "
					"Originally created by bwrensch, and improved by Troy Sobotka. Internally uses AgX input transform."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("slope"), "Slope"), &params[0].y, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("power"), "Power"), &params[0].z, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("offset"), "Offset"), &params[0].w, -1.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("saturation"), "Saturation"), &params[1].x, 0.f, 2.f, "%.2f"); },
				{ f4{ 1.f, 1.f, 1.f, 0.f }, f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Melon"sv, "MelonTonemap"sv,
				T(TKEY("tonemapper.melon.description"), "Tonemapper designed by TripleMelon to fix the ACES issue of intense colour being shifted."), 0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Kajiya"sv, "KajiyaTonemap"sv,
				T(TKEY("tonemapper.kajiya.description"), "Tonemapper designed by Tomasz Stachowiak/Embark for their real time ray tracing engine Kajiya."), 0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "GT7"sv, "GT7ToneMapping"sv,
				T(TKEY("tonemapper.gt7.description"), "Tonemapper designed for Gran Turismo 7."), 2, 2, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					drawHDRStatus();
				},
				{ f4{ 1.f, 0.f, 1000.f, 0.f } } },

			{ "PsychoV"sv, "PsychoVTonemap"sv,
				T(TKEY("tonemapper.psychov.description"), "PsychoV 35 tonemapper by Carlos Lopez, from RenoDX."),
				0, 0, true, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("highlights"), "Highlights"), &params[0].y, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("shadows"), "Shadows"), &params[0].z, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("contrast"), "Contrast"), &params[0].w, 0.01f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("saturation"), "Saturation"), &params[1].x, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("cone_response"), "Cone Response"), &params[1].y, 0.f, 2.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("cone_response_tooltip"), "Scales the per-cone response contrast."));
					ImGui::SliderFloat(T(TKEY("gamut_compression"), "Gamut Compression"), &params[1].z, 0.f, 1.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("gamut_compression_tooltip"), "0 bypasses gamut mapping; 1 applies the full display-gamut projection."));
					ImGui::SliderFloat(T(TKEY("compression"), "Compression"), &params[1].w, 0.f, 2.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("compression_tooltip"), "Finite-response compression power. 0 selects automatic compression; positive values select a manual power."));
					drawHDRStatus();
				},
				{ f4{ 1.f, 1.f, 1.f, 1.f }, f4{ 1.f, 1.f, 1.f, 1.f } } },

			{ "Neutwo"sv, "NeutwoTonemap"sv,
				T(TKEY("tonemapper.neutwo.description"), "Neutwo tonemapper by Carlos Lopez, from RenoDX."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("clip_point"), "Clip Point"), &params[0].y, 1.f, 100.f, "%.2f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 100.f, 0.f, 0.f } } },

			{ "ACES"sv, "ACESTonemap"sv,
				T(TKEY("tonemapper.aces.description"), "ACES RRT+ODT tonemapper implementation from RenoDX."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("min_luminance"), "Min Luminance"), &params[0].y, 0.0001f, 1.f, "%.4f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 0.0001f, 0.f, 0.f } } },

			{ "Frostbite"sv, "FrostbiteTonemap"sv,
				T(TKEY("tonemapper.frostbite.description"), "Frostbite HDR display mapping implementation from RenoDX, based on EA's Frostbite color grading and display presentation work."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("rolloff_start"), "Rolloff Start"), &params[0].y, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("saturation_boost"), "Saturation Boost"), &params[0].z, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("hue_correction"), "Hue Correction"), &params[0].w, 0.f, 1.f, "%.2f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 0.25f, 0.3f, 0.6f } } },

			{ "Hermite Spline"sv, "HermiteSplineTonemap"sv,
				T(TKEY("tonemapper.hermite_spline.description"), "Hermite spline tonemapper by Musa, from RenoDX."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("white_clip"), "White Clip"), &params[0].y, 1.f, 500.f, "%.2f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 100.f, 0.f, 0.f } } }
		};

		static std::once_flag flag;
		std::call_once(flag,
			[&]() {
				for (auto& t : tonemappers)
					t.cached_settings = t.default_settings;
			});

		return tonemappers;
	}

	static void GetDefaultParams(int& tonemapperType, CTP& params)
	{
		auto& tonemappers = GetTonemappers();
		if (auto it = std::ranges::find_if(tonemappers, [&](TonemapperInfo& x) { return "GT7"sv == x.name; });
			it != tonemappers.end()) {
			tonemapperType = (int)(it - tonemappers.begin());
			params = it->default_settings;
		} else
			logger::error("Somehow, the default settings are invalid. Please contact the author.");
	}
};

void ColorGrading::DrawSettings()
{
	DrawDisplayTransformLutSection();

	const auto displayLutState = ExtractDominantState<DisplayTransformLutState>(settings.displayTransformLut);
	const bool displayLutBypass = !SceneWidgetInterceptor::IsArmed() && activeBuiltinGradingWeight <= kLutWeightEpsilon && !activeDisplayLuts.empty();
	const bool displayLutHint = displayLutBypass || (!SceneWidgetInterceptor::IsArmed() && displayLutState.enabled && !displayLutState.path.empty());

	ImGui::SeparatorText(T(TKEY("color_grading"), "Color Grading"));
	if (displayLutHint) {
		Util::SettingHint(T(TKEY("display_lut_bypass_hint"), "Built-in Color Grading and Tonemapping are bypassed while Display Transform LUT is active."), false);
		ImGui::Spacing();
	}
	{
		Util::DisableGuard bypassGuard(displayLutBypass);
		{
			ImGui::SliderFloat(T(TKEY("input_gamma"), "Input Gamma"), &settings.inOutGamma.z, 0.f, 3.f, "%.3f");
			ImGui::SliderFloat(T(TKEY("output_gamma"), "Output Gamma"), &settings.inOutGamma.w, 0.f, 3.f, "%.3f");

			ImGui::Spacing();
			ImGui::TextDisabled("%s", T(TKEY("pre_tonemapping_settings"), "Pre-Tonemapping Settings"));
			if (ImGui::TreeNode(T(TKEY("exposure_temperature_tint"), "Exposure/Temperature/Tint"))) {
				exposureSlider(&settings.exposureTemperatureTint.x);
				ImGui::SliderFloat(T(TKEY("temperature"), "Temperature"), &settings.exposureTemperatureTint.y, 10.f, 150.f, "%1.f00K");
				ImGui::SliderFloat(T(TKEY("tint"), "Tint"), &settings.exposureTemperatureTint.z, -1.f, 1.f, "%.3f");
				ImGui::TreePop();
			}

			if (ImGui::TreeNode(T(TKEY("asc_cdl"), "ASC CDL"))) {
				Util::ShiftSlider(T(TKEY("slope"), "Slope"), &settings.slope.x, 0.f, 2.f, "%.2f");
				Util::ShiftSlider(T(TKEY("power"), "Power"), &settings.power.x, 0.f, 2.f, "%.2f");
				Util::ShiftSlider(T(TKEY("offset"), "Offset"), &settings.cdlOffset.x, -1.f, 1.f, "%.2f");
				ImGui::TreePop();
			}

			if (ImGui::TreeNode(T(TKEY("oklch_saturation"), "OKLCH Saturation"))) {
				ImGui::SliderFloat(T(TKEY("saturation"), "Saturation"), &settings.oklchSaturation.x, 0.f, 2.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("vibrance"), "Vibrance"), &settings.oklchSaturation.y, 0.f, 3.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("hue_shift"), "Hue Shift"), &settings.oklchSaturation.z, -1.f, 1.f, "%.3f");
				ImGui::TreePop();
			}

			if (ImGui::TreeNode(T(TKEY("oklch_color_mixer"), "OKLCH Color Mixer"))) {
				Util::SettingHint(T(TKEY("oklch_color_mixer_tooltip"), "Adjust brightness, vibrance and hue shift of specific hues in the perceptually uniform OKLCH space."), false);
				constexpr std::array<ImColor, 7> hues = { {
					{ 255, 0, 0 },
					{ 182, 124, 1 },
					{ 87, 159, 0 },
					{ 0, 161, 145 },
					{ 0, 149, 217 },
					{ 133, 100, 255 },
					{ 255, 35, 189 },
				} };
				static int hueId = 0;
				if (ImGui::BeginTable("##HueTable", 7)) {
					for (int i = 0; i < 7; i++) {
						ImGui::TableNextColumn();

						ImGui::PushID(i);
						ImGui::PushStyleColor(ImGuiCol_Text, hues[i].Value);
						{
							Icons::FontGuard font(Icons::Family::FontAwesome);
							ImGui::RadioButton(ICON_FA_SQUARE, &hueId, i);
						}
						ImGui::PopStyleColor();
						ImGui::PopID();
					}
					ImGui::EndTable();
				}
				ImGui::SliderFloat(T(TKEY("hue_shift"), "Hue Shift"), &settings.oklchColorMixer[hueId].x, -1.f, 1.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("vibrance"), "Vibrance"), &settings.oklchColorMixer[hueId].y, 0.f, 3.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("brightness"), "Brightness"), &settings.oklchColorMixer[hueId].z, -1.f, 1.f, "%.3f");
				ImGui::TreePop();
			}

			if (ImGui::TreeNode(T(TKEY("shadows_midtones_highlights"), "Shadows/Midtones/Highlights"))) {
				Util::ShiftSlider(T(TKEY("shadows_gain"), "Shadows Gain"), &settings.shadowsGain.x, 0.f, 2.f, "%.3f");
				Util::ShiftSlider(T(TKEY("shadows_offset"), "Shadows Offset"), &settings.shadowsOffset.x, -0.5f, 0.5f, "%.3f");
				Util::ShiftSlider(T(TKEY("midtones_gain"), "Midtones Gain"), &settings.midtonesGain.x, 0.f, 2.f, "%.3f");
				Util::ShiftSlider(T(TKEY("midtones_offset"), "Midtones Offset"), &settings.midtonesOffset.x, -0.5f, 0.5f, "%.3f");
				Util::ShiftSlider(T(TKEY("highlights_gain"), "Highlights Gain"), &settings.highlightsGain.x, 0.f, 2.f, "%.3f");
				Util::ShiftSlider(T(TKEY("highlights_offset"), "Highlights Offset"), &settings.highlightsOffset.x, -0.5f, 0.5f, "%.3f");
				ImGui::InputFloat2(T(TKEY("shadows_start_end"), "Shadows Start/End"), &settings.shadowsHighlightsRange.x, "%.3f");
				ImGui::InputFloat2(T(TKEY("highlights_start_end"), "Highlights Start/End"), &settings.shadowsHighlightsRange.z, "%.3f");
				ImGui::TreePop();
			}

			if (ImGui::TreeNode(T(TKEY("contrast"), "Contrast"))) {
				Util::ShiftSlider(T(TKEY("contrast"), "Contrast"), &settings.contrast.x, 0.f, 2.f, "%.3f");
				Util::ShiftSlider(T(TKEY("pivot"), "Pivot"), &settings.pivot.x, 0.f, 1.f, "%.3f");
				ImGui::TreePop();
			}

			ImGui::Spacing();
			ImGui::TextDisabled("%s", T(TKEY("post_tonemapping_settings"), "Post-Tonemapping Settings"));
			if (ImGui::TreeNode(T(TKEY("lift_gamma_gain"), "Lift Gamma Gain"))) {
				ImGui::DragFloat4(T(TKEY("lift"), "Lift"), &settings.lift.x, 1e-3f, -1.f, 1.f, "%.3f");
				ImGui::DragFloat4(T(TKEY("gamma"), "Gamma"), &settings.gamma.x, 1e-3f, -1.5f, 1.5f, "%.3f");
				ImGui::DragFloat4(T(TKEY("gain"), "Gain"), &settings.gain.x, 1e-3f, 0.f, 2.f, "%.3f");
				ImGui::TreePop();
			}
		}

		ImGui::SeparatorText(T(TKEY("tonemapping"), "Tonemapping"));
		ImGui::Checkbox(T(TKEY("enable_tonemapping"), "Enable Tonemapping"), &settings.enableTonemap);
		if (settings.enableTonemap) {
			auto& hdrRef = globals::features::hdrDisplay;
			const bool hdrActive = hdrRef.loaded && hdrRef.settings.enableHDR;

			if (ImGui::Checkbox(T(TKEY("use_open_drt"), "Use OpenDRT"), &settings.useOpenDrt))
				recompileFlag = true;

			if (settings.useOpenDrt) {
				ImGui::PushID("OpenDRT");
				OpenDRTDrawSettings(
					settings.odrtConfig,
					hdrActive,
					static_cast<float>(hdrRef.settings.hdrPaperWhite),
					static_cast<float>(hdrRef.settings.hdrPeakNits));
				ImGui::PopID();
			} else {
				auto& tonemappers = TonemapperInfo::GetTonemappers();

				ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
				if (ImGui::BeginCombo(T(TKEY("tonemapper"), "Tonemapper"), tonemappers[tonemapperType].name.data(), ImGuiComboFlags_HeightLargest)) {
					for (int i = 0; i < (int)tonemappers.size(); ++i) {
						ImGui::PushID(i);
						const bool selected = i == tonemapperType;
						const bool supportsHDR = tonemappers[i].supportsHDR;
						const char* tonemapperName = tonemappers[i].name.data();

						const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
						const ImVec2 nameSize = ImGui::CalcTextSize(tonemapperName);
						const float badgeW = Util::MeasureHdrSdrCapabilityPillWidth(supportsHDR);
						const float rowW = nameSize.x + gap + badgeW;

						if (Util::Selectable("##tm", selected, 0, ImVec2(rowW, 0))) {
							tonemappers[tonemapperType].cached_settings = settings.tonemapParams;
							settings.tonemapParams = tonemappers[i].cached_settings;
							tonemapperType = i;
							recompileFlag = true;
						}

						{
							const ImVec2 min = ImGui::GetItemRectMin();
							const float rowH = ImGui::GetItemRectSize().y;
							const float textY = min.y + (rowH - nameSize.y) * 0.5f;
							ImGui::GetWindowDrawList()->AddText(ImVec2(min.x, textY), ImGui::GetColorU32(ImGuiCol_Text), tonemapperName);
							Util::DrawHdrSdrCapabilityPillAt(ImVec2(min.x + nameSize.x + gap, min.y), rowH, supportsHDR);
						}

						if (selected)
							ImGui::SetItemDefaultFocus();

						if (auto _tt = Util::HoverTooltipWrapper())
							ImGui::Text(tonemappers[i].desc.data());
						ImGui::PopID();
					}
					ImGui::EndCombo();
				}
				ImGui::EndDisabled();
				ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
				Util::DrawHdrSdrCapabilityPill(tonemappers[tonemapperType].supportsHDR);
				Util::SettingHint(tonemappers[tonemapperType].desc.data(), false);
				ImGui::Spacing();

				// SDR-only tonemappers need AutoHDR to recover peak highlights on an HDR display.
				if (hdrActive && !tonemappers[tonemapperType].supportsHDR) {
					ImGui::Checkbox(T(TKEY("enable_auto_hdr"), "Enable AutoHDR"), &settings.enableAutoHDR);
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("enable_auto_hdr_tooltip"),
							"This tonemapper outputs SDR (0-1). AutoHDR expands highlights toward your HDR peak brightness. "
							"Disable if you prefer a strictly SDR look on an HDR display."));
					ImGui::Spacing();
				}

				ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
				if (Util::LabeledButton("##ResetTonemapper", Icons::TI(MenuIcons::kRestore), T(TKEY("reset"), "Reset")))
					settings.tonemapParams = tonemappers[tonemapperType].default_settings;
				ImGui::EndDisabled();
				Util::AddTooltip(T(TKEY("reset_tooltip"), "Reset this tonemapper's settings to their defaults."));
				ImGui::Spacing();

				ImGui::PushID(tonemapperType);
				tonemappers[tonemapperType].draw_settings_func(settings.tonemapParams);
				ImGui::PopID();
			}

			// Tonemapping curve visualization (GPU-evaluated, RGB overlay)
			if (ImGui::TreeNode(T(TKEY("curve_preview"), "Curve Preview"))) {
				curveReadbackRequested = true;
				curveReadbackRequestFrame = static_cast<int64_t>(globals::state->frameCount);

				if (settings.skipLUT) {
					ImGui::TextDisabled(T(TKEY("curve_preview_requires_lut"), "Enable LUT generation to see curve preview (uncheck 'Skip LUT')"));
				} else {
					// Determine Y-axis max from data
					float yMax = 1.f;
					if (hdrActive) {
						for (int i = 0; i < CurveSamples; i++) {
							yMax = std::max({ yMax, curveR[i], curveG[i], curveB[i] });
						}
						yMax = std::ceil(yMax * 2.f) / 2.f;  // round up to nearest 0.5
						yMax = std::max(yMax, 1.f);
					}

					// Plot area
					float plotW = ImGui::GetContentRegionAvail().x;
					float plotH = 180.f;
					ImVec2 canvasPos = ImGui::GetCursorScreenPos();
					ImVec2 canvasSize = { plotW, plotH };
					ImGui::InvisibleButton("##curve_canvas", canvasSize);
					bool hovered = ImGui::IsItemHovered();

					auto* dl = ImGui::GetWindowDrawList();

					// Background
					dl->AddRectFilled(canvasPos, { canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y }, ImGui::GetColorU32(IM_COL32(20, 20, 20, 255)));
					dl->AddRect(canvasPos, { canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y }, ImGui::GetColorU32(IM_COL32(80, 80, 80, 255)));

					// Grid lines
					auto gridColor = ImGui::GetColorU32(IM_COL32(50, 50, 50, 255));
					for (int g = 1; g <= 3; g++) {
						float gy = canvasPos.y + canvasSize.y * (1.f - (float)g / 4.f);
						dl->AddLine({ canvasPos.x, gy }, { canvasPos.x + canvasSize.x, gy }, gridColor);
					}
					// Vertical grid at input = 1.0
					{
						float gx = canvasPos.x + canvasSize.x * (1.f / CurveMaxInput);
						dl->AddLine({ gx, canvasPos.y }, { gx, canvasPos.y + canvasSize.y }, gridColor);
					}

					// Identity line (input = output, clamped to plot range)
					{
						float identityEndX = std::min(1.f, yMax) / CurveMaxInput;  // where identity line hits yMax
						float x0 = canvasPos.x;
						float y0 = canvasPos.y + canvasSize.y;
						float x1 = canvasPos.x + canvasSize.x * identityEndX;
						float y1 = canvasPos.y + canvasSize.y * (1.f - std::min(1.f, yMax) / yMax);
						dl->AddLine({ x0, y0 }, { x1, y1 }, ImGui::GetColorU32(IM_COL32(80, 80, 80, 128)));
					}

					// Draw RGB curves
					auto drawCurve = [&](const std::array<float, CurveSamples>& data, ImU32 color) {
						for (int i = 0; i < CurveSamples - 1; i++) {
							float x0 = canvasPos.x + canvasSize.x * ((float)i / (CurveSamples - 1));
							float x1 = canvasPos.x + canvasSize.x * ((float)(i + 1) / (CurveSamples - 1));
							float y0 = canvasPos.y + canvasSize.y * (1.f - std::clamp(data[i] / yMax, 0.f, 1.f));
							float y1 = canvasPos.y + canvasSize.y * (1.f - std::clamp(data[i + 1] / yMax, 0.f, 1.f));
							dl->AddLine({ x0, y0 }, { x1, y1 }, ImGui::GetColorU32(color), 1.5f);
						}
					};

					drawCurve(curveR, IM_COL32(220, 60, 60, 255));
					drawCurve(curveG, IM_COL32(60, 200, 60, 255));
					drawCurve(curveB, IM_COL32(80, 80, 240, 255));

					// Hover tooltip with Pre/Post values
					if (hovered) {
						ImVec2 mousePos = ImGui::GetMousePos();
						float t = std::clamp((mousePos.x - canvasPos.x) / canvasSize.x, 0.f, 1.f);
						int idx = std::clamp((int)(t * (CurveSamples - 1)), 0, CurveSamples - 1);
						float preValue = t * CurveMaxInput;

						// Vertical cursor line
						dl->AddLine({ mousePos.x, canvasPos.y }, { mousePos.x, canvasPos.y + canvasSize.y }, ImGui::GetColorU32(IM_COL32(200, 200, 200, 100)));

						ImGui::BeginTooltip();
						ImGui::Text(T(TKEY("curve_preview_pre"), "Pre:  %.3f"), preValue);
						ImGui::TextColored(ImVec4(0.9f, 0.25f, 0.25f, 1), T(TKEY("curve_preview_post_r"), "Post R: %.3f"), curveR[idx]);
						ImGui::TextColored(ImVec4(0.25f, 0.8f, 0.25f, 1), T(TKEY("curve_preview_post_g"), "Post G: %.3f"), curveG[idx]);
						ImGui::TextColored(ImVec4(0.35f, 0.35f, 0.95f, 1), T(TKEY("curve_preview_post_b"), "Post B: %.3f"), curveB[idx]);
						ImGui::EndTooltip();
					}

					// Axis labels
					ImGui::TextDisabled(T(TKEY("curve_preview_axis"), "Pre: 0 - %.1f (HDR linear)  |  Post: 0 - %.1f%s"), CurveMaxInput, yMax, hdrActive ? T(TKEY("curve_preview_hdr_suffix"), " (HDR)") : "");
				}
				ImGui::TreePop();
			} else {
				curveReadbackRequested = false;
			}
		}
	}

	DrawFinishingLutSection();

	ImGui::SeparatorText(T(TKEY("game_color_grading"), "Game Color Grading"));
	ImGui::SliderFloat3(T(TKEY("cinematic_blend"), "Cinematic Blend"), &settings.gameCinematicBlend.x, 0.f, 1.f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("cinematic_blend_tooltip"), "Saturation, Brightness and Contrast."));
	ImGui::SliderFloat(T(TKEY("fade_blend"), "Fade Blend"), &settings.gameFadeBlend, 0.f, 1.f, "%.3f");
	ImGui::SliderFloat(T(TKEY("tint_blend"), "Tint Blend"), &settings.gameTintBlend, 0.f, 1.f, "%.3f");
	ImGui::SeparatorText(T(TKEY("processing"), "Processing"));
	ImGui::Checkbox(T(TKEY("skip_ldr_color_grading"), "Skip LDR Color Grading"), &settings.skipLDR);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("skip_ldr_color_grading_tooltip"), "Skip color grading after tonemapping. This includes Lift Gamma Gain. Will be automatically skipped with HDR on."));

	ImGui::Checkbox(T(TKEY("skip_lut_direct_color_grading"), "Skip LUT (Direct Color Grading)"), &settings.skipLUT);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("skip_lut_direct_color_grading_tooltip"), "Skip baking color grading into a LUT and apply it directly per-pixel. More accurate but slower."));

	ImGui::Checkbox(T(TKEY("convert_linear_to_log_before_hdr_color_grading"), "Convert Linear to Log Before HDR Color Grading"), &settings.useLog);
	if (settings.useLog) {
		{
			bool invertLog = settings.invertLog;
			if (settings.enableTonemap)
				invertLog = true;
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.invertLog, 1.0f);
			ImGui::BeginDisabled(settings.enableTonemap);
			if (ImGui::Checkbox(T(TKEY("convert_log_to_linear_after_hdr_color_grading"), "Convert Log to Linear After HDR Color Grading"), &invertLog) && !SceneWidgetInterceptor::IsArmed())
				settings.invertLog = invertLog;
			ImGui::EndDisabled();
		}
		const char* logTypes[] = {
			T(TKEY("log_type_acescct"), "ACEScct"),
			T(TKEY("log_type_arrilogc4"), "ARRILogC4"),
			T(TKEY("log_type_sonyslog3"), "SonySLog3"),
		};
		ImGui::Combo(T(TKEY("log_type"), "Log Type"), (int*)&settings.logType, logTypes, IM_ARRAYSIZE(logTypes));
	}

	ImGui::SeparatorText(T(TKEY("color_space_transform"), "Color Space Transform"));
	{
		auto& spaces = getAvailableColorSpaces();
		auto& hdr = globals::features::hdrDisplay;
		const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;

		constexpr int kHDRColorSpace = 2;  // BT2020
		constexpr int kSDRColorSpace = 0;  // sRGB / BT709 gamut
		const int outputColorSpace = hdrEnabled ? kHDRColorSpace : kSDRColorSpace;

		const bool wideGamutActive = globals::features::linearLighting.IsACEScgActive();
		const char* inputSpaceName = wideGamutActive ? spaces[5] : spaces[0];
		ImGui::TextDisabled(T(TKEY("input_color_space"), "Input Color Space: %s (%s)"), inputSpaceName, wideGamutActive ? T(TKEY("input_color_space_auto_detected"), "auto-detected from Linear Lighting ACEScg") : T(TKEY("input_color_space_fixed"), "fixed"));
		ImGui::Combo(T(TKEY("working_color_space"), "Working Color Space"), &settings.processColorSpace, spaces.data(), (int)spaces.size());
		ImGui::TextDisabled(T(TKEY("output_color_space"), "Output Color Space: %s (auto from HDR Display)"), spaces[outputColorSpace]);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("output_color_space_tooltip"), "Output switches automatically: SDR -> sRGB, HDR -> BT2020."));

		UpdateColorSpaceTransforms(hdrEnabled);
	}

	ImGui::Spacing();
	// The export captures the D3D11 textures. On the render graph they are the graph's, so it is not offered.
	const bool onGraph = ORGPostProcessing::Get().IsActive();
	{
		auto _ = Util::DisableGuard(onGraph);
		if (Util::LabeledButton("##SaveLutImages", Icons::TI(MenuIcons::kSave), T(TKEY("save_lut_and_output_image"), "Save LUT and Output Image")))
			saveImagesFlag = !onGraph;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		if (onGraph)
			ImGui::TextUnformatted(T(TKEY("save_not_on_graph"), "Not available while Post Processing runs on the render graph."));
		else
			ImGui::Text(T(TKEY("output_saved_to"), "Output will be saved to: %s"), outputPath.c_str());
	}
}

void ColorGrading::RestoreDefaultSettings()
{
	settings = {};
	TonemapperInfo::GetDefaultParams(tonemapperType, settings.tonemapParams);
	recompileFlag = true;
}

void ColorGrading::ApplyContextualDefaults(json& a_settings) const
{
	auto& tonemappers = TonemapperInfo::GetTonemappers();
	assert(tonemapperType >= 0 && tonemapperType < (int)tonemappers.size());
	a_settings["tonemapParams"] = tonemappers[tonemapperType].default_settings;
}

bool ColorGrading::WantsAutoHDR() const
{
	auto& hdr = globals::features::hdrDisplay;
	if (!hdr.loaded || !hdr.settings.enableHDR)
		return false;
	if (!settings.enableAutoHDR)
		return false;

	if (!activeDisplayLuts.empty()) {
		bool anySdrLut = false;
		for (const auto& slot : activeDisplayLuts)
			anySdrLut |= !slot.supportsHDR;
		if (activeBuiltinGradingWeight <= kLutWeightEpsilon)
			return anySdrLut;
		if (anySdrLut)
			return true;
	}

	if (!settings.enableTonemap || settings.useOpenDrt)
		return false;

	auto& tonemappers = TonemapperInfo::GetTonemappers();
	if (tonemapperType < 0 || tonemapperType >= (int)tonemappers.size())
		return false;

	return !tonemappers[tonemapperType].supportsHDR;
}

void ColorGrading::LoadSettings(json& o_json)
{
	const bool oldUseOpenDrt = settings.useOpenDrt;
	const int oldTonemapperType = tonemapperType;
	// A preset may bring new files under the same paths.
	++lutCheck;

	try {
		settings = o_json;
		auto& spaces = getAvailableColorSpaces();
		settings.processColorSpace = std::clamp(settings.processColorSpace, 0, static_cast<int>(spaces.size()) - 1);

		auto& tonemappers = TonemapperInfo::GetTonemappers();
		if (auto it = std::ranges::find_if(tonemappers, [&](TonemapperInfo& x) { return settings.currentTonemapper == x.name; });
			it != tonemappers.end()) {
			tonemapperType = (int)(it - tonemappers.begin());
			if (it->name == "PsychoV"sv) {
				auto& params = settings.tonemapParams;
				// PsychoV 17 saves only carried exposure; PsychoV 35 divides by contrast.
				if (params[0].w <= 0.f) {
					const float exposure = params[0].x;
					params = it->default_settings;
					params[0].x = exposure;
				}
				// The shader trusts its inputs: hand-edited values past the slider ranges (e.g. Shadows > 2
				// flips a pow() exponent negative) blow up near black, so clamp to the slider ranges.
				params[0].y = std::clamp(params[0].y, 0.f, 2.f);
				params[0].z = std::clamp(params[0].z, 0.f, 2.f);
				params[0].w = std::clamp(params[0].w, 0.01f, 2.f);
				params[1].x = std::clamp(params[1].x, 0.f, 2.f);
				params[1].y = std::clamp(params[1].y, 0.f, 2.f);
				params[1].z = std::clamp(params[1].z, 0.f, 1.f);
				params[1].w = std::clamp(params[1].w, 0.f, 2.f);
			}
		} else {
			TonemapperInfo::GetDefaultParams(tonemapperType, settings.tonemapParams);
		}
	} catch (const json::exception& e) {
		logger::error("Failed to load Color Grading settings: {}", e.what());
		RestoreDefaultSettings();
		return;
	}

	try {
		auto part1 = o_json["ODRT1"].get<OpenDRTSettingsPart1>();
		auto part2 = o_json["ODRT2"].get<OpenDRTSettingsPart2>();
		std::memcpy(&settings.odrtConfig, &part1, sizeof(OpenDRTSettingsPart1));
		std::memcpy(
			reinterpret_cast<char*>(&settings.odrtConfig) + sizeof(OpenDRTSettingsPart1),
			&part2,
			sizeof(OpenDRTSettingsPart2));
	} catch (const json::exception&) {
		settings.odrtConfig = {};
	}

	// Recompiling drops the shaders until the async compile lands, so scene blends must not trigger it.
	recompileFlag = recompileFlag || settings.useOpenDrt != oldUseOpenDrt || tonemapperType != oldTonemapperType;
}

void ColorGrading::SaveSettings(json& o_json)
{
	auto& tonemappers = TonemapperInfo::GetTonemappers();
	settings.currentTonemapper = tonemappers[tonemapperType].name.data();
	o_json = settings;

	OpenDRTSettingsPart1 part1;
	OpenDRTSettingsPart2 part2;
	std::memcpy(&part1, &settings.odrtConfig, sizeof(part1));
	std::memcpy(
		&part2,
		reinterpret_cast<const char*>(&settings.odrtConfig) + sizeof(part1),
		sizeof(part2));
	o_json["ODRT1"] = part1;
	o_json["ODRT2"] = part2;
}

void ColorGrading::UpdateColorSpaceTransforms(bool hdrEnabled)
{
	auto& spaces = getAvailableColorSpaces();
	settings.processColorSpace = std::clamp(settings.processColorSpace, 0, static_cast<int>(spaces.size()) - 1);

	auto& tonemappers = TonemapperInfo::GetTonemappers();

	// Auto-detect input color space: ACEScg when wide gamut mode is active, otherwise sRGB
	const bool wideGamutActive = globals::features::linearLighting.IsACEScgActive();
	const int kInputColorSpace = wideGamutActive ? 5 : 0;  // 5 = ACEScg, 0 = sRGB
	constexpr int kHDRColorSpace = 2;                      // BT2020
	constexpr int kSDRColorSpace = 0;                      // sRGB / BT709 gamut
	const int outputColorSpace = hdrEnabled ? kHDRColorSpace : kSDRColorSpace;
	// OpenDRT consumes XYZ D65 and outputs linear Rec.709 (SDR) or Rec.2020 (HDR).
	// Bypassing tonemapping keeps both intermediate spaces in the working gamut.
	const int tonemapInputSpace =
		!settings.enableTonemap ? settings.processColorSpace :
		settings.useOpenDrt     ? 4 :
								  ((hdrEnabled && tonemappers[tonemapperType].supportsHDR) ?
										  tonemappers[tonemapperType].nativeInputSpaceHDR :
										  tonemappers[tonemapperType].nativeInputSpace);
	const int tonemapOutputSpace =
		!settings.enableTonemap ? settings.processColorSpace :
		settings.useOpenDrt     ? outputColorSpace :
								  ((hdrEnabled && tonemappers[tonemapperType].supportsHDR) ?
										  tonemappers[tonemapperType].nativeOutputSpaceHDR :
										  tonemappers[tonemapperType].nativeOutputSpace);

	auto storeMatrix = [](const DirectX::SimpleMath::Matrix& mat, std::array<float3, 3>& out) {
		out = {
			float3{ mat(0, 0), mat(0, 1), mat(0, 2) },
			float3{ mat(1, 0), mat(1, 1), mat(1, 2) },
			float3{ mat(2, 0), mat(2, 1), mat(2, 2) }
		};
	};

	storeMatrix(getWhiteAdaptedRGBMatrix(kInputColorSpace, settings.processColorSpace), inputToWorkingMatrix);
	storeMatrix(getWhiteAdaptedRGBMatrix(settings.processColorSpace, tonemapInputSpace), workingToTonemapMatrix);
	storeMatrix(getWhiteAdaptedRGBMatrix(tonemapOutputSpace, outputColorSpace), tonemapToOutputMatrix);
}

void ColorGrading::SetupResources()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	logger::debug("Creating buffers...");
	{
		colorCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ColorCB>());
	}

	logger::debug("Creating 2D textures...");
	{
		D3D11_TEXTURE3D_DESC lutTexDesc = {
			.Width = LUTDim,
			.Height = LUTDim,
			.Depth = LUTDim,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};

		D3D11_SHADER_RESOURCE_VIEW_DESC lutSrvDesc = {
			.Format = lutTexDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
			.Texture3D = { .MostDetailedMip = 0, .MipLevels = lutTexDesc.MipLevels }
		};

		D3D11_UNORDERED_ACCESS_VIEW_DESC lutUavDesc = {
			.Format = lutTexDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
			.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = lutTexDesc.Depth }
		};

		texLUT = std::make_unique<Texture3D>(lutTexDesc);
		lutValid = false;
		texLUT->CreateSRV(lutSrvDesc);
		texLUT->CreateUAV(lutUavDesc);
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	}

	// Curve preview textures: 256x1 ramp for GPU-based curve evaluation
	{
		D3D11_TEXTURE2D_DESC curveTexDesc = {
			.Width = CurveSamples,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
		};

		D3D11_SHADER_RESOURCE_VIEW_DESC curveSrvDesc = {
			.Format = curveTexDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};

		D3D11_RENDER_TARGET_VIEW_DESC curveRtvDesc = {
			.Format = curveTexDesc.Format,
			.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		texCurveInput = eastl::make_unique<Texture2D>(curveTexDesc);
		texCurveInput->CreateSRV(curveSrvDesc);

		texCurveOutput = eastl::make_unique<Texture2D>(curveTexDesc);
		texCurveOutput->CreateSRV(curveSrvDesc);
		texCurveOutput->CreateRTV(curveRtvDesc);

		// Fill input with linear ramp [0, CurveMaxInput] in R=G=B
		std::array<DirectX::PackedVector::XMHALF4, CurveSamples> rampData;
		for (int i = 0; i < CurveSamples; i++) {
			float v = (float)i / (float)(CurveSamples - 1) * CurveMaxInput;
			rampData[i] = {
				DirectX::PackedVector::XMConvertFloatToHalf(v),
				DirectX::PackedVector::XMConvertFloatToHalf(v),
				DirectX::PackedVector::XMConvertFloatToHalf(v),
				DirectX::PackedVector::XMConvertFloatToHalf(1.f)
			};
		}
		context->UpdateSubresource(texCurveInput->resource.get(), 0, nullptr, rampData.data(), CurveSamples * sizeof(DirectX::PackedVector::XMHALF4), 0);

		// Staging texture for readback
		D3D11_TEXTURE2D_DESC stagingDesc = curveTexDesc;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.BindFlags = 0;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		device->CreateTexture2D(&stagingDesc, nullptr, curveStaging.put());
	}

	CompileShaders();
}

/** @brief Binds the grading constants to VS slot 1 (the grading VS reads them) and restores the previous buffer on scope exit. */
static auto BindVertexConstants(ID3D11DeviceContext* context, ID3D11Buffer* constants)
{
	// RasterPass does not save VS constant buffers.
	winrt::com_ptr<ID3D11Buffer> previous;
	CS_ENGINE_READ_MARK(BoundState, BoundState);
	context->VSGetConstantBuffers(1, 1, previous.put());
	context->VSSetConstantBuffers(1, 1, &constants);
	return SKSE::stl::scope_exit([context, previous] {
		auto* previousBuffer = previous.get();
		context->VSSetConstantBuffers(1, 1, &previousBuffer);
	});
}

void ColorGrading::ReleaseActiveShaders()
{
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{ &colorgradingPS };
	const auto computeShaderPtrs = std::array{ &lutgenCS };

	std::lock_guard lock(shaderMutex);
	if (colorgradingVS) {
		colorgradingVS->Release();
		colorgradingVS.detach();
	}
	for (auto shader : shaderPtrs)
		if ((*shader)) {
			(*shader)->Release();
			shader->detach();
		}
	for (auto shader : computeShaderPtrs)
		if ((*shader)) {
			(*shader)->Release();
			shader->detach();
		}
}

void ColorGrading::ClearShaderCache()
{
	ReleaseActiveShaders();
	// Explicit "Recompile Shaders" / force path: wipe ColorGrading disk variants so
	// source edits and define changes are rebuilt from scratch.
	globals::shaderCache->ReloadShaderSources();
	CompileShaders();
}

void ColorGrading::ReloadActiveShaders()
{
	ReleaseActiveShaders();
	// Tonemapper / OpenDRT switches only: keep other TONEMAP_FUNC disk variants so
	// returning to a previously used tonemapper is a cache hit instead of a full rebuild.
	CompileShaders();
}

void ColorGrading::CompileShaders()
{
	// The function names are literals, so data() is null-terminated.
	auto tonemapFuncName = TonemapFunctionName().data();

	const std::vector<ComputeShaderCompileInfo> shaderInfos = {
		{ &lutgenCS, "colorgrading.hlsl", { { "TONEMAP_FUNC", tonemapFuncName } }, "CSLUTGen" },
	};

	CompileComputeShadersAsync(L"Data\\Shaders\\PostProcessing\\ColorGrading", shaderInfos);

	// The vertex stage computes the white balance matrix once per draw instead of per pixel.
	const std::vector<VertexShaderCompileInfo> vertexInfos = {
		{ &colorgradingVS, "colorgrading.hlsl", { { "TONEMAP_FUNC", tonemapFuncName } }, "VSColorGrading" },
	};
	const std::vector<PixelShaderCompileInfo> rasterInfos = {
		{ &colorgradingPS, "colorgrading.hlsl", { { "TONEMAP_FUNC", tonemapFuncName } }, "PSColorGrading" },
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\ColorGrading", vertexInfos, rasterInfos);

	recompileFlag = false;
	curveNeedsUpdate = true;  // shader changed, curve must update
}

bool ColorGrading::PrepareDraw()
{
	if (recompileFlag)
		ReloadActiveShaders();

	return owner && AllShadersReady({ &colorgradingVS }) && AllShadersReady({ &colorgradingPS }) && AllShadersReady({ &lutgenCS });
}

ColorGrading::ColorCB ColorGrading::BuildConstants()
{
	auto& pp = globals::features::postProcessing;

	RE::ImageSpaceData imageSpaceData = pp.imageSpaceManager->gameISData;
	auto& hdr = globals::features::hdrDisplay;
	const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;
	UpdateColorSpaceTransforms(hdrEnabled);
	ResolveActiveExternalLuts();

	// Always compute XYZ matrices for white balance
	{
		auto& spaces = getAvailableColorSpaces();
		int wsIdx = std::clamp(settings.processColorSpace, 0, static_cast<int>(spaces.size()) - 1);
		auto storeMatrix = [](const DirectX::SimpleMath::Matrix& mat, std::array<float3, 3>& out) {
			out = {
				float3{ mat(0, 0), mat(0, 1), mat(0, 2) },
				float3{ mat(1, 0), mat(1, 1), mat(1, 2) },
				float3{ mat(2, 0), mat(2, 1), mat(2, 2) }
			};
		};
		storeMatrix(getWhiteAdaptedRGBMatrix(wsIdx, kXYZColorSpace), workingToXYZMatrix);
		storeMatrix(getWhiteAdaptedRGBMatrix(kXYZColorSpace, wsIdx), xyzToWorkingMatrix);
	}

	ColorCB colorCBData = {
		.asccdl = { settings.slope, settings.power, settings.cdlOffset },
		.liftgammagain = { settings.lift, settings.gamma, settings.gain },
		.inOutGamma = settings.inOutGamma,
		.oklchSaturation = settings.oklchSaturation,
		.oklchColorMixer = { settings.oklchColorMixer[0], settings.oklchColorMixer[1], settings.oklchColorMixer[2], settings.oklchColorMixer[3], settings.oklchColorMixer[4], settings.oklchColorMixer[5], settings.oklchColorMixer[6] },
		.contrast = settings.contrast,
		.pivot = settings.pivot,
		.exposureTemperatureTint = settings.exposureTemperatureTint,
		.shadows = settings.shadowsGain,
		.midtones = settings.midtonesGain,
		.highlights = settings.highlightsGain,
		.shadowsHighlightsRange = settings.shadowsHighlightsRange,
		.tonemapParams = { settings.tonemapParams[0], settings.tonemapParams[1] },
		.inputToWorking = { float4{ inputToWorkingMatrix[0].x, inputToWorkingMatrix[0].y, inputToWorkingMatrix[0].z, 0.f }, float4{ inputToWorkingMatrix[1].x, inputToWorkingMatrix[1].y, inputToWorkingMatrix[1].z, 0.f }, float4{ inputToWorkingMatrix[2].x, inputToWorkingMatrix[2].y, inputToWorkingMatrix[2].z, 0.f } },
		.workingToTonemap = { float4{ workingToTonemapMatrix[0].x, workingToTonemapMatrix[0].y, workingToTonemapMatrix[0].z, 0.f }, float4{ workingToTonemapMatrix[1].x, workingToTonemapMatrix[1].y, workingToTonemapMatrix[1].z, 0.f }, float4{ workingToTonemapMatrix[2].x, workingToTonemapMatrix[2].y, workingToTonemapMatrix[2].z, 0.f } },
		.tonemapToOutput = { float4{ tonemapToOutputMatrix[0].x, tonemapToOutputMatrix[0].y, tonemapToOutputMatrix[0].z, 0.f }, float4{ tonemapToOutputMatrix[1].x, tonemapToOutputMatrix[1].y, tonemapToOutputMatrix[1].z, 0.f }, float4{ tonemapToOutputMatrix[2].x, tonemapToOutputMatrix[2].y, tonemapToOutputMatrix[2].z, 0.f } },
		.workingToXYZ = { float4{ workingToXYZMatrix[0].x, workingToXYZMatrix[0].y, workingToXYZMatrix[0].z, 0.f }, float4{ workingToXYZMatrix[1].x, workingToXYZMatrix[1].y, workingToXYZMatrix[1].z, 0.f }, float4{ workingToXYZMatrix[2].x, workingToXYZMatrix[2].y, workingToXYZMatrix[2].z, 0.f } },
		.xyzToWorking = { float4{ xyzToWorkingMatrix[0].x, xyzToWorkingMatrix[0].y, xyzToWorkingMatrix[0].z, 0.f }, float4{ xyzToWorkingMatrix[1].x, xyzToWorkingMatrix[1].y, xyzToWorkingMatrix[1].z, 0.f }, float4{ xyzToWorkingMatrix[2].x, xyzToWorkingMatrix[2].y, xyzToWorkingMatrix[2].z, 0.f } },
		.workingWhitePoint = float4{ 0.3127f, 0.3290f, 0.f, 0.f },  // XYZ matrices are adapted to D65.
		.shadowsOffset = settings.shadowsOffset,
		.midtonesOffset = settings.midtonesOffset,
		.highlightsOffset = settings.highlightsOffset,
		.cinematic = float4{ std::lerp(1.f, imageSpaceData.baseData.cinematic.saturation, settings.gameCinematicBlend.x), std::lerp(1.f, imageSpaceData.baseData.cinematic.brightness, settings.gameCinematicBlend.y), std::lerp(1.f, imageSpaceData.baseData.cinematic.contrast, settings.gameCinematicBlend.z), imageSpaceData.baseAmount },
		.fade = float4{ imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeR], imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeG], imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeB], imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeAmount] * settings.gameFadeBlend },
		.tint = float4{ imageSpaceData.baseData.tint.color.red, imageSpaceData.baseData.tint.color.green, imageSpaceData.baseData.tint.color.blue, imageSpaceData.baseData.tint.amount * settings.gameTintBlend },
		// Tonemappers and their gamut matrices require scene-linear input.
		.logType = settings.useLog ? ((1u << settings.logType) | ((settings.invertLog || settings.enableTonemap) ? (1u << 3u) : 0u)) : 0u,
		.skipLDR = settings.skipLDR,
		.skipLUT = settings.skipLUT,
		.enableTonemap = settings.enableTonemap,
		.enableColorSpaceTransform = true,
		// Auto-populate HDR settings from HDR feature
		.enableHDR = [&]() -> uint {
			return hdrEnabled ? 1u : 0u;
		}(),
		.hdrPeakNits = [&]() -> float {
			return hdrEnabled ? static_cast<float>(hdr.settings.hdrPeakNits) : 1000.f;
		}(),
		.hdrPaperWhiteNits = [&]() -> float {
			return hdrEnabled ? static_cast<float>(hdr.settings.hdrPaperWhite) : 203.f;
		}(),
		.odrtConfig = settings.odrtConfig,
		.builtinGradingWeight = activeBuiltinGradingWeight,
		.displayLutCount = static_cast<uint>(activeDisplayLuts.size()),
		.finishingIdentityWeight = activeFinishingIdentityWeight,
		.finishingLutCount = static_cast<uint>(activeFinishingLuts.size()),
	};

	const auto& spaces = getAvailableColorSpaces();
	const bool wideGamutActive = globals::features::linearLighting.IsACEScgActive();
	const int sceneInputSpace = wideGamutActive ? 5 : 0;
	const int displayOutputSpace = hdrEnabled ? 2 : 0;
	const int lastSpace = static_cast<int>(spaces.size()) - 1;

	for (size_t i = 0; i < activeDisplayLuts.size(); ++i) {
		const auto& slot = activeDisplayLuts[i];
		auto& cbSlot = colorCBData.displayLuts[i];
		const auto inRows = MatrixToFloat4Rows(getWhiteAdaptedRGBMatrix(sceneInputSpace, std::clamp(slot.inputColorSpace, 0, lastSpace)));
		const auto outRows = MatrixToFloat4Rows(getWhiteAdaptedRGBMatrix(std::clamp(slot.outputColorSpace, 0, lastSpace), displayOutputSpace));
		for (int row = 0; row < 3; ++row) {
			cbSlot.inputMatrix[row] = inRows[row];
			cbSlot.outputMatrix[row] = outRows[row];
		}
		cbSlot.dimsAndWeight = float4{ static_cast<float>(slot.width), static_cast<float>(slot.height), static_cast<float>(slot.depth), slot.weight };
		cbSlot.logMode = static_cast<uint>(slot.logMode);
		cbSlot.supportsHDR = slot.supportsHDR ? 1u : 0u;
	}

	for (size_t i = 0; i < activeFinishingLuts.size(); ++i) {
		const auto& slot = activeFinishingLuts[i];
		colorCBData.finishingLuts[i].dimsAndWeight = float4{
			static_cast<float>(slot.width),
			static_cast<float>(slot.height),
			static_cast<float>(slot.depth),
			slot.effectiveWeight
		};
	}

	return colorCBData;
}

std::string_view ColorGrading::TonemapFunctionName(std::uint32_t a_id)
{
	return a_id ? TonemapperInfo::GetTonemappers()[a_id - 1].func_name : "OpenDRTTransform"sv;
}

void ColorGrading::UpdateConstantsAndLUT()
{
	auto context = globals::d3d::context;
	const ColorCB colorCBData = BuildConstants();

	std::array<uint64_t, kMaxExternalLuts * 2> currentExternalVersions = {};
	std::array<ID3D11ShaderResourceView*, kMaxExternalLuts * 2> externalLutSRVs = {};
	for (size_t i = 0; i < activeDisplayLuts.size(); ++i) {
		currentExternalVersions[i] = activeDisplayLuts[i].resourceVersion;
		externalLutSRVs[i] = activeDisplayLuts[i].srv.get();
	}
	for (size_t i = 0; i < activeFinishingLuts.size(); ++i) {
		currentExternalVersions[kMaxExternalLuts + i] = activeFinishingLuts[i].resourceVersion;
		externalLutSRVs[kMaxExternalLuts + i] = activeFinishingLuts[i].srv.get();
	}

	colorCB->Update(colorCBData);

	// Check if curve needs update (CB changed = settings changed)
	const bool externalVersionsChanged = currentExternalVersions != lutExternalVersions;
	if (externalVersionsChanged || memcmp(&colorCBData, prevCurveCB.data(), sizeof(ColorCB)) != 0) {
		curveNeedsUpdate = true;
		memcpy(prevCurveCB.data(), &colorCBData, sizeof(ColorCB));
	}

	// The LUT depends only on ColorCB and the generator shader, so regenerate it only when either changed.
	const uint64_t generation = shaderGeneration.load(std::memory_order_relaxed);
	if (!settings.skipLUT && (!lutValid || lutShader != lutgenCS.get() || lutGeneration != generation || externalVersionsChanged || memcmp(&colorCBData, lutKey.data(), sizeof(ColorCB)) != 0)) {
		const bool hasExternalLuts = !activeDisplayLuts.empty() || !activeFinishingLuts.empty();
		std::array<ID3D11ShaderResourceView*, kMaxExternalLuts * 2> savedCSSRVs = {};
		ID3D11SamplerState* savedCSSampler = nullptr;
		if (hasExternalLuts) {
			context->CSGetShaderResources(2, static_cast<UINT>(savedCSSRVs.size()), savedCSSRVs.data());
			context->CSGetSamplers(0, 1, &savedCSSampler);
		}

		// LUT Gen
		ID3D11Buffer* cb = colorCB->CB();
		context->CSSetConstantBuffers(1, 1, &cb);
		if (hasExternalLuts) {
			ID3D11SamplerState* csSampler = linearSampler.get();
			context->CSSetSamplers(0, 1, &csSampler);
			context->CSSetShaderResources(2, static_cast<UINT>(externalLutSRVs.size()), externalLutSRVs.data());
		}
		ID3D11UnorderedAccessView* uav = texLUT->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(lutgenCS.get(), nullptr, 0);
		context->Dispatch(LUTDim >> 3, LUTDim >> 3, LUTDim >> 3);

		uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		if (hasExternalLuts) {
			context->CSSetShaderResources(2, static_cast<UINT>(savedCSSRVs.size()), savedCSSRVs.data());
			context->CSSetSamplers(0, 1, &savedCSSampler);
			for (auto*& srv : savedCSSRVs) {
				if (srv)
					srv->Release();
			}
			if (savedCSSampler)
				savedCSSampler->Release();
		}
		context->CSSetShader(nullptr, nullptr, 0);
		cb = nullptr;
		context->CSSetConstantBuffers(1, 1, &cb);

		lutValid = lutgenCS.get() != nullptr;
		lutShader = lutgenCS.get();
		lutGeneration = generation;
		lutExternalVersions = currentExternalVersions;
		memcpy(lutKey.data(), &colorCBData, sizeof(ColorCB));
	}
}

void ColorGrading::Draw(TextureInfo& inout_tex)
{
	if (!PrepareDraw())
		return;

	auto* texColor = owner->GetColorTarget(inout_tex.tex, DXGI_FORMAT_R16G16B16A16_FLOAT);
	if (!texColor)
		return;

	auto context = globals::d3d::context;
	auto state = globals::state;
	globals::profiler->BeginPass("PostProcessing::ColorGrading");
	state->BeginPerfEvent("Color Grading and Tonemapping");

	UpdateConstantsAndLUT();

	// Apply Color Grading (via LUT or direct)
	{
		std::array<ID3D11ShaderResourceView*, 2 + kMaxExternalLuts * 2> srvs = {};
		srvs[0] = inout_tex.srv;
		srvs[1] = texLUT->srv.get();
		if (settings.skipLUT) {
			for (size_t i = 0; i < activeDisplayLuts.size(); ++i)
				srvs[2 + i] = activeDisplayLuts[i].srv.get();
			for (size_t i = 0; i < activeFinishingLuts.size(); ++i)
				srvs[2 + kMaxExternalLuts + i] = activeFinishingLuts[i].srv.get();
		}

		const UINT srvCount = settings.skipLUT ? static_cast<UINT>(srvs.size()) : 2u;
		PostProcessingRaster::RasterPass pass(context, srvCount);

		ID3D11Buffer* psCB = colorCB->CB();
		std::array<ID3D11SamplerState*, 1> psSamplers = { linearSampler.get() };
		const auto restoreVertexCB = BindVertexConstants(context, psCB);
		context->PSSetConstantBuffers(1, 1, &psCB);
		context->PSSetSamplers(0, 1, psSamplers.data());
		context->PSSetShaderResources(0, srvCount, srvs.data());
		pass.SetTargets({ texColor->rtv.get() }, (float)texColor->desc.Width, (float)texColor->desc.Height);
		pass.SetShaders(colorgradingVS.get(), colorgradingPS.get());
		pass.Draw();

		// clean up
		srvs.fill(nullptr);
		psCB = nullptr;
		psSamplers.fill(nullptr);
		context->PSSetShaderResources(0, srvCount, srvs.data());
		context->PSSetConstantBuffers(1, 1, &psCB);
		context->PSSetSamplers(0, 1, psSamplers.data());
	}

	inout_tex = { texColor->resource.get(), texColor->srv.get() };
	globals::profiler->EndPass();

	FinishDraw(*texColor);
	state->EndPerfEvent();
}

void ColorGrading::FinishDraw(const Texture2D& colorOutput)
{
	auto context = globals::d3d::context;
	if (saveImagesFlag) {
		saveImagesFlag = false;
		OutputTextures(colorOutput);
	}

	const bool curveReadbackActive =
		curveReadbackRequested &&
		ImGui::GetCurrentContext() &&
		curveReadbackRequestFrame >= static_cast<int64_t>(globals::state->frameCount) - 1;
	if (!curveReadbackActive)
		curveReadbackRequested = false;

	// Debug: evaluate color grading pipeline on a neutral ramp for curve preview
	if (curveReadbackActive && curveNeedsUpdate && texCurveInput && texCurveOutput && colorgradingVS && colorgradingPS) {
		curveNeedsUpdate = false;
		// Render the curve with the same PS on the 256x1 ramp input (same CB, same LUT)
		ID3D11Buffer* curveCB = colorCB->CB();
		std::array<ID3D11SamplerState*, 1> curveSamplers = { linearSampler.get() };
		std::array<ID3D11ShaderResourceView*, 2 + kMaxExternalLuts * 2> curveSRVs = {};
		curveSRVs[0] = texCurveInput->srv.get();
		curveSRVs[1] = texLUT ? texLUT->srv.get() : nullptr;
		if (settings.skipLUT) {
			for (size_t i = 0; i < activeDisplayLuts.size(); ++i)
				curveSRVs[2 + i] = activeDisplayLuts[i].srv.get();
			for (size_t i = 0; i < activeFinishingLuts.size(); ++i)
				curveSRVs[2 + kMaxExternalLuts + i] = activeFinishingLuts[i].srv.get();
		}

		const UINT curveSrvCount = settings.skipLUT ? static_cast<UINT>(curveSRVs.size()) : 2u;
		PostProcessingRaster::RasterPass pass(context, curveSrvCount);

		const auto restoreVertexCB = BindVertexConstants(context, curveCB);
		context->PSSetConstantBuffers(1, 1, &curveCB);
		context->PSSetSamplers(0, 1, curveSamplers.data());
		context->PSSetShaderResources(0, curveSrvCount, curveSRVs.data());
		pass.SetTargets({ texCurveOutput->rtv.get() }, (float)CurveSamples, 1.f);
		pass.SetShaders(colorgradingVS.get(), colorgradingPS.get());
		pass.Draw();

		// Clean up
		curveSRVs.fill(nullptr);
		curveCB = nullptr;
		curveSamplers.fill(nullptr);
		context->PSSetShaderResources(0, curveSrvCount, curveSRVs.data());
		context->PSSetConstantBuffers(1, 1, &curveCB);
		context->PSSetSamplers(0, 1, curveSamplers.data());

		// Readback
		if (curveStaging) {
			context->CopyResource(curveStaging.get(), texCurveOutput->resource.get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(context->Map(curveStaging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				auto* pixels = reinterpret_cast<const uint16_t*>(mapped.pData);
				for (int i = 0; i < CurveSamples; i++) {
					curveR[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 0]);
					curveG[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 1]);
					curveB[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 2]);
				}
				context->Unmap(curveStaging.get(), 0);
			}
		}
	}
}

void ColorGrading::OutputTextures(const Texture2D& colorOutput)
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	DirectX::ScratchImage lutImage;
	DirectX::ScratchImage colorImage;

	if (texLUT->resource) {
		DirectX::CaptureTexture(device, context, texLUT->resource.get(), lutImage);
	}

	DirectX::CaptureTexture(device, context, colorOutput.resource.get(), colorImage);

	if (std::filesystem::create_directories(outputPath)) {
		logger::info("Missing pp directory created: {}", outputPath);
	}

	std::filesystem::path savePath = outputPath;

	std::filesystem::path lutPath = savePath / "PP_ColorGrading_BakedLUT.dds";
	std::filesystem::path colorPath = savePath / "PP_ColorGrading_ColorOutput.dds";

	DX::ThrowIfFailed(SaveToDDSFile(lutImage.GetImages(), lutImage.GetImageCount(), lutImage.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, lutPath.c_str()));
	DX::ThrowIfFailed(SaveToDDSFile(colorImage.GetImages(), colorImage.GetImageCount(), colorImage.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, colorPath.c_str()));
}

void ColorGrading::CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const
{
	const std::filesystem::path lutsDir = Util::PathHelpers::kLutsSubdir;
	for (const auto* setting : { &kDisplayTransformLutSetting, &kFinishingLutSetting }) {
		const auto value = a_settings.find(setting->settingKey);
		if (value == a_settings.end() || !SceneBlend::IsValid(*value))
			continue;
		for (const auto& state : (*value)["states"]) {
			const auto& lut = state["value"];
			const auto it = lut.find("path");
			if (it == lut.end() || !it->is_string())
				continue;
			const auto relative = NormalizeRelativeLutPath(it->get<std::string>());
			if (relative.empty())
				continue;
			const auto source = ResolveLutFilePath(relative);
			const auto dest = lutsDir / Util::PathHelpers::FromUtf8(relative);
			std::error_code ec;
			if (IsSupportedLutExtension(source) && std::filesystem::is_regular_file(source, ec) &&
				Util::IsPathWithinDirectory(lutsDir, dest))
				a_files.emplace(Util::PathHelpers::ToGenericUtf8(dest), source);
			else
				logger::warn("ColorGrading LUT '{}' cannot be added to a preset: no usable file in a LUTs folder", relative);
		}
	}
}

void ColorGrading::RefreshDiscoveredLuts()
{
	discoveredLutPaths.clear();
	lutListDirty = false;
	++lutCheck;

	std::set<std::string> uniquePaths;
	auto scanRoot = [&](const std::filesystem::path& root) {
		std::error_code ec;
		if (!std::filesystem::is_directory(root, ec))
			return;
		std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
		const std::filesystem::recursive_directory_iterator end;
		for (; !ec && it != end; it.increment(ec)) {
			const auto& entry = *it;
			std::error_code fileEc;
			if (!entry.is_regular_file(fileEc) || !IsSupportedLutExtension(entry.path()))
				continue;
			const auto rel = entry.path().lexically_relative(root);
			const auto utf8 = NormalizeRelativeLutPath(Util::PathHelpers::ToGenericUtf8(rel));
			if (!utf8.empty())
				uniquePaths.insert(utf8);
		}
	};

	for (const auto& root : Util::PathHelpers::GetCommunityShaderScanRoots(Util::PathHelpers::kLutsSubdir))
		scanRoot(root);
	const auto& catalog = UnifiedPresetCatalog::GetSingleton();
	for (const auto& packRoot : catalog.GetActivePackRoots())
		scanRoot(packRoot / Util::PathHelpers::kLutsSubdir);

	discoveredLutPaths.assign(uniquePaths.begin(), uniquePaths.end());
}

const ColorGrading::CachedLutTexture* ColorGrading::EnsureLutLoaded(const std::string& relativePath)
{
	const auto normalized = NormalizeRelativeLutPath(relativePath);
	if (normalized.empty())
		return nullptr;

	auto& entry = lutCache[normalized];
	if (entry.pending && entry.pending->done.load(std::memory_order_acquire))
		AdoptLutLoad(entry, normalized);
	if (entry.pending)
		return &entry;

	const auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto& activePackId = catalog.GetActivePackId();
	const auto& scenePackIds = catalog.GetEnabledScenePackIds();
	const auto check = lutCheck.load(std::memory_order_relaxed);
	if (entry.requestedCheck == check && entry.requestedPackId == activePackId && entry.requestedScenePackIds == scenePackIds)
		return &entry;
	entry.requestedCheck = check;
	entry.requestedPackId = activePackId;
	entry.requestedScenePackIds = scenePackIds;

	auto load = std::make_shared<LutLoad>();
	load->relativePath = normalized;
	load->activePackId = activePackId;
	load->scenePackIds = scenePackIds;
	if (entry.volume) {
		load->knownPath = entry.resolvedPath;
		load->knownWriteTime = entry.lastWriteTime;
	}
	entry.pending = load;
	// Lives as long as the process. A job holds only its own load, so the effect may go meanwhile.
	static auto* lane = new RenderGraph::Frame::JobLane<std::shared_ptr<LutLoad>>({ "color grading LUTs", RenderGraph::Frame::Executor::Streaming },
		[](std::shared_ptr<LutLoad>& a_load) {
			try {
				a_load->result = a_load->Run();
			} catch (const std::exception& e) {
				logger::warn("ColorGrading LUT '{}': {}", a_load->relativePath, e.what());
				a_load->result = LutLoad::Result::DecodeFailed;
			}
			a_load->done.store(true, std::memory_order_release);
		});
	lane->Post(std::move(load));
	return &entry;
}

void ColorGrading::AdoptLutLoad(CachedLutTexture& entry, const std::string& name)
{
	const auto load = std::move(entry.pending);
	entry.pending.reset();
	entry.attempted = true;
	using Result = LutLoad::Result;
	if (load->result == Result::Unchanged)
		return;

	entry.texture.reset();
	entry.volume.reset();
	entry.width = entry.height = entry.depth = 0;
	entry.from2D = false;
	entry.error.clear();
	entry.resolvedPath = load->resolvedPath;
	entry.lastWriteTime = load->writeTime;
	switch (load->result) {
	case Result::InvalidExtension:
		entry.error = I18n::GetSingleton()->Format(
			TKEY("lut_invalid_extension"),
			{ { "extension", load->resolvedPath.extension().string() } },
			"Invalid extension: {extension}. Only DDS, PNG and BMP are supported.");
		return;
	case Result::NotFound:
		entry.error = T(TKEY("lut_file_not_found"), "LUT file not found.");
		return;
	case Result::DecodeFailed:
		entry.error = T(TKEY("lut_load_failed"), "Failed to decode LUT texture.");
		return;
	case Result::DecompressFailed:
		entry.error = T(TKEY("lut_decompress_failed"), "Failed to decompress 3D LUT texture.");
		return;
	case Result::ConvertFailed:
		entry.error = T(TKEY("lut_convert_failed"), "Failed to convert 2D LUT to linear volume format.");
		return;
	case Result::Invalid2DSize:
		entry.error = I18n::GetSingleton()->Format(
			TKEY("lut_invalid_2d_dimensions"),
			{ { "width", std::to_string(load->imageWidth) }, { "height", std::to_string(load->imageHeight) } },
			"Unsupported 2D LUT size ({width}x{height}). Expected horizontal strip (N*N x N) or square grid (e.g. 512x512).");
		return;
	case Result::UnsupportedDimension:
		entry.error = T(TKEY("lut_unsupported_dimension"), "Only 2D and 3D LUT textures are supported.");
		return;
	case Result::Unchanged:
	case Result::Loaded:
		break;
	}

	const auto& volume = *load->volume;
	// The graph uploads the volume itself (ORGColorGrading.cpp).
	if (!ORGPostProcessing::Get().IsActive()) {
		auto* device = globals::d3d::device;
		if (!device) {
			entry.error = T(TKEY("lut_device_unavailable"), "Graphics device unavailable.");
			return;
		}
		D3D11_TEXTURE3D_DESC desc{};
		desc.Width = volume.width;
		desc.Height = volume.height;
		desc.Depth = volume.depth;
		desc.MipLevels = 1;
		desc.Format = volume.format;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SUBRESOURCE_DATA initData{};
		initData.pSysMem = volume.bytes.data();
		initData.SysMemPitch = volume.rowPitch;
		initData.SysMemSlicePitch = volume.slicePitch;

		ID3D11Texture3D* rawTex = nullptr;
		const HRESULT hr = device->CreateTexture3D(&desc, &initData, &rawTex);
		if (FAILED(hr) || !rawTex) {
			entry.error = T(TKEY("lut_gpu_create_failed"), "Failed to create 3D LUT GPU texture.");
			return;
		}
		entry.texture = eastl::make_unique<Texture3D>(rawTex);
		Util::SetResourceName(entry.texture->resource.get(), std::format("ColorGrading::LUT::{}", name).c_str());

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = volume.format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		srvDesc.Texture3D.MostDetailedMip = 0;
		srvDesc.Texture3D.MipLevels = 1;
		entry.texture->CreateSRV(srvDesc);
		Util::SetResourceName(entry.texture->srv.get(), std::format("ColorGrading::LUT::{} SRV", name).c_str());
	}

	entry.volume = load->volume;
	entry.width = volume.width;
	entry.height = volume.height;
	entry.depth = volume.depth;
	entry.from2D = load->from2D;
	entry.resourceVersion = nextLutResourceVersion++;
}

void ColorGrading::ResolveActiveExternalLuts()
{
	// While a LUT's first load runs, the last complete set stays, so changing a LUT never shows a frame without one.
	auto lastDisplayLuts = std::exchange(activeDisplayLuts, {});
	auto lastFinishingLuts = std::exchange(activeFinishingLuts, {});
	const float lastBuiltinGradingWeight = std::exchange(activeBuiltinGradingWeight, 1.0f);
	const float lastFinishingIdentityWeight = std::exchange(activeFinishingIdentityWeight, 1.0f);
	bool displayLoading = false;
	bool finishingLoading = false;

	// Display Transform LUTs (mutually exclusive with built-in grading/tonemapping per scene, smoothly blended across transitions).
	if (settings.displayTransformLut.states.is_array()) {
		float totalLutWeight = 0.0f;
		for (const auto& entry : settings.displayTransformLut.states) {
			if (!entry.is_object() || !entry.contains("value") || !entry.contains("weight") || !entry["weight"].is_number())
				continue;
			const float weight = std::max(0.0f, entry["weight"].get<float>());
			if (weight <= kLutWeightEpsilon)
				continue;
			DisplayTransformLutState state{};
			try {
				state = entry["value"].get<DisplayTransformLutState>();
			} catch (const nlohmann::json::exception&) {
				continue;
			}
			ClampDisplayLutState(state);
			if (!state.enabled || state.path.empty())
				continue;
			const auto* loaded = EnsureLutLoaded(state.path);
			displayLoading |= loaded && !loaded->attempted;
			if (!loaded || !loaded->volume)
				continue;

			activeDisplayLuts.push_back({
				.srv = loaded->texture ? loaded->texture->srv : winrt::com_ptr<ID3D11ShaderResourceView>{},
				.width = loaded->width,
				.height = loaded->height,
				.depth = loaded->depth,
				.weight = weight,
				.inputColorSpace = state.inputColorSpace,
				.outputColorSpace = state.outputColorSpace,
				.logMode = state.logMode,
				.supportsHDR = state.supportsHDR,
				.resourceVersion = loaded->resourceVersion,
				.volume = loaded->volume,
			});
			totalLutWeight += weight;
		}

		if (activeDisplayLuts.size() > static_cast<size_t>(kMaxExternalLuts)) {
			std::sort(activeDisplayLuts.begin(), activeDisplayLuts.end(),
				[](const auto& a, const auto& b) { return a.weight > b.weight; });
			activeDisplayLuts.resize(kMaxExternalLuts);
			float keptWeight = 0.0f;
			for (const auto& slot : activeDisplayLuts)
				keptWeight += slot.weight;
			if (keptWeight > kLutWeightEpsilon && totalLutWeight > kLutWeightEpsilon) {
				const float scale = std::min(1.0f, totalLutWeight) / keptWeight;
				for (auto& slot : activeDisplayLuts)
					slot.weight *= scale;
				totalLutWeight = std::min(1.0f, totalLutWeight);
			}
		}

		if (totalLutWeight > 1.0f) {
			for (auto& slot : activeDisplayLuts)
				slot.weight /= totalLutWeight;
			totalLutWeight = 1.0f;
		}
		activeBuiltinGradingWeight = std::max(0.0f, 1.0f - totalLutWeight);
		if (activeBuiltinGradingWeight <= kLutWeightEpsilon)
			activeBuiltinGradingWeight = 0.0f;
	}
	if (displayLoading) {
		activeDisplayLuts = std::move(lastDisplayLuts);
		activeBuiltinGradingWeight = lastBuiltinGradingWeight;
	}

	// Finishing LUTs (applied after tonemapping / display transform, completely independent).
	if (settings.finishingLut.states.is_array()) {
		float totalEffectiveWeight = 0.0f;
		for (const auto& entry : settings.finishingLut.states) {
			if (!entry.is_object() || !entry.contains("value") || !entry.contains("weight") || !entry["weight"].is_number())
				continue;
			const float weight = std::max(0.0f, entry["weight"].get<float>());
			if (weight <= kLutWeightEpsilon)
				continue;
			FinishingLutState state{};
			try {
				state = entry["value"].get<FinishingLutState>();
			} catch (const nlohmann::json::exception&) {
				continue;
			}
			ClampFinishingLutState(state);
			const float effectiveWeight = weight * state.strength;
			if (!state.enabled || state.path.empty() || effectiveWeight <= kLutWeightEpsilon)
				continue;
			const auto* loaded = EnsureLutLoaded(state.path);
			finishingLoading |= loaded && !loaded->attempted;
			if (!loaded || !loaded->volume)
				continue;

			activeFinishingLuts.push_back({
				.srv = loaded->texture ? loaded->texture->srv : winrt::com_ptr<ID3D11ShaderResourceView>{},
				.width = loaded->width,
				.height = loaded->height,
				.depth = loaded->depth,
				.effectiveWeight = effectiveWeight,
				.resourceVersion = loaded->resourceVersion,
				.volume = loaded->volume,
			});
			totalEffectiveWeight += effectiveWeight;
		}

		if (activeFinishingLuts.size() > static_cast<size_t>(kMaxExternalLuts)) {
			std::sort(activeFinishingLuts.begin(), activeFinishingLuts.end(),
				[](const auto& a, const auto& b) { return a.effectiveWeight > b.effectiveWeight; });
			activeFinishingLuts.resize(kMaxExternalLuts);
			float keptWeight = 0.0f;
			for (const auto& slot : activeFinishingLuts)
				keptWeight += slot.effectiveWeight;
			if (keptWeight > kLutWeightEpsilon && totalEffectiveWeight > kLutWeightEpsilon) {
				const float scale = std::min(1.0f, totalEffectiveWeight) / keptWeight;
				for (auto& slot : activeFinishingLuts)
					slot.effectiveWeight *= scale;
				totalEffectiveWeight = std::min(1.0f, totalEffectiveWeight);
			}
		}

		if (totalEffectiveWeight > 1.0f) {
			for (auto& slot : activeFinishingLuts)
				slot.effectiveWeight /= totalEffectiveWeight;
			totalEffectiveWeight = 1.0f;
		}
		activeFinishingIdentityWeight = std::max(0.0f, 1.0f - totalEffectiveWeight);
		if (activeFinishingIdentityWeight <= kLutWeightEpsilon)
			activeFinishingIdentityWeight = 0.0f;
	}
	if (finishingLoading) {
		activeFinishingLuts = std::move(lastFinishingLuts);
		activeFinishingIdentityWeight = lastFinishingIdentityWeight;
	}
}

bool ColorGrading::DrawLutFilePicker(const char* popupId, std::string& path, std::string& filter, std::string& pickerError, bool editable)
{
	bool changed = false;
	const auto& style = ImGui::GetStyle();
	const float btnWidth = Util::IconButtonSize();
	const float spacing = style.ItemInnerSpacing.x;
	const float buttonsTotal = btnWidth * 3.0f + spacing * 3.0f;
	const float comboWidth = std::max(ImGui::GetFontSize() * 10.0f, ImGui::GetContentRegionAvail().x - buttonsTotal);

	const std::string displayLabel = path.empty() ? std::string(T(TKEY("lut_none"), "None")) : path;

	ImGui::BeginDisabled(!editable);
	ImGui::SetNextItemWidth(comboWidth);
	if (ImGui::BeginCombo("##LutCombo", displayLabel.c_str(), ImGuiComboFlags_HeightLarge)) {
		if (lutListDirty)
			RefreshDiscoveredLuts();

		const float refreshBtnW = Util::IconButtonSize();
		ImGui::SetNextItemWidth(std::max(ImGui::GetFontSize() * 8.0f, ImGui::GetContentRegionAvail().x - refreshBtnW - spacing));
		ImGui::InputTextWithHint("##LutFilter", T(TKEY("lut_filter_hint"), "Filter LUTs..."), &filter);
		ImGui::SameLine(0.0f, spacing);
		if (Util::IconButton("##RefreshLuts", Icons::TI(ICON_TI_REFRESH), T(TKEY("lut_refresh_tooltip"), "Rescan the LUTs directory for files.")))
			RefreshDiscoveredLuts();

		ImGui::Separator();
		if (Util::Selectable(T(TKEY("lut_none"), "None"), path.empty())) {
			if (!path.empty()) {
				path.clear();
				pickerError.clear();
				changed = true;
			}
		}

		const auto lowerFilter = Util::ToLower(filter);
		bool anyMatch = false;
		for (const auto& candidate : discoveredLutPaths) {
			if (!lowerFilter.empty() && Util::ToLower(candidate).find(lowerFilter) == std::string::npos)
				continue;
			anyMatch = true;
			const bool selected = (candidate == path);
			if (Util::Selectable(candidate.c_str(), selected)) {
				path = candidate;
				pickerError.clear();
				changed = true;
			}
			if (selected)
				ImGui::SetItemDefaultFocus();
		}

		if (!anyMatch) {
			ImGui::TextDisabled("%s",
				discoveredLutPaths.empty() ?
					T(TKEY("lut_folder_empty"), "No LUT files found in LUTs folder.") :
					T(TKEY("lut_no_filter_matches"), "No LUTs match the filter."));
		}
		ImGui::EndCombo();
	}

	ImGui::SameLine(0.0f, spacing);
	if (Util::IconButton("##BrowseLut", Icons::TI(ICON_TI_FOLDER_OPEN),
			T(TKEY("lut_browse_tooltip"), "Browse for a 2D or 3D LUT file (.dds, .png, .bmp) in the LUTs directory."))) {
		auto initialDir = Util::PathHelpers::GetLutsRealPath();
		Util::FileHelpers::EnsureDirectoryExists(initialDir);
		static constexpr wchar_t kLutFilter[] = L"LUT Textures (*.dds;*.png;*.bmp)\0*.dds;*.png;*.bmp\0All Files (*.*)\0*.*\0";
		const auto dialogResult = Util::ShowFileDialog({
			.filter = kLutFilter,
			.initial = initialDir / "",
			.save = false,
			.multiple = false,
		});
		if (!dialogResult.paths.empty()) {
			if (auto rel = TryMakeRelativeToLutRoots(dialogResult.paths.front())) {
				std::error_code eqEc;
				const auto resolvedChoice = ResolveLutFilePath(*rel);
				if (std::filesystem::equivalent(resolvedChoice, dialogResult.paths.front(), eqEc) && !eqEc) {
					path = *rel;
					pickerError.clear();
					lutListDirty = true;
					++lutCheck;
					changed = true;
				} else {
					pickerError = I18n::GetSingleton()->Format(
						TKEY("lut_shadowed_path_error"),
						{ { "path", *rel } },
						"'{path}' is shadowed by a file with the same relative path in a higher-priority LUTs directory.");
				}
			} else {
				pickerError = T(TKEY("lut_outside_directory_error"),
					"Selected file must be inside Data/SKSE/Plugins/CommunityShaders/LUTs (or the active preset pack's LUTs folder).");
			}
		}
	}

	ImGui::SameLine(0.0f, spacing);
	{
		Util::DisableGuard clearGuard(path.empty());
		if (Util::IconButton("##ClearLut", Icons::TI(ICON_TI_X), T(TKEY("lut_clear_tooltip"), "Clear the selected LUT."))) {
			path.clear();
			pickerError.clear();
			changed = true;
		}
	}
	ImGui::EndDisabled();

	ImGui::SameLine(0.0f, spacing);
	if (Util::IconButton("##OpenLutFolder", Icons::TI(ICON_TI_EXTERNAL_LINK),
			T(TKEY("lut_open_folder_tooltip"), "Open Data/SKSE/Plugins/CommunityShaders/LUTs in Explorer."))) {
		auto realDir = Util::PathHelpers::GetLutsRealPath();
		Util::FileHelpers::EnsureDirectoryExists(realDir);
		Util::FileHelpers::OpenWithShell(realDir);
	}

	if (!pickerError.empty())
		Util::Text::WrappedError("%s", pickerError.c_str());

	if (!path.empty()) {
		const auto* loaded = EnsureLutLoaded(path);
		if (loaded && !loaded->error.empty()) {
			Util::Text::WrappedError("%s", loaded->error.c_str());
		} else if (loaded && !loaded->attempted) {
			ImGui::TextDisabled("%s", T(TKEY("lut_loading"), "Loading the LUT file..."));
		} else if (loaded && loaded->volume) {
			const char* formatTag = loaded->from2D ?
			                            T(TKEY("lut_format_2d"), "2D LUT") :
			                            T(TKEY("lut_format_3d"), "3D LUT");
			ImGui::TextDisabled(T(TKEY("lut_loaded_info"), "%s (%ux%ux%u, linear sampling)"),
				formatTag, loaded->width, loaded->height, loaded->depth);
		}
	}
	(void)popupId;
	return changed;
}

void ColorGrading::DrawDisplayTransformLutSection()
{
	ImGui::PushID("DisplayTransformLut");
	ImGui::SeparatorText(T(TKEY("display_transform_lut"), "Display Transform LUT"));
	Util::SettingHint(
		T(TKEY("display_transform_lut_hint"),
			"Replaces built-in Color Grading and Tonemapping with a 2D or 3D LUT (linear sampling). "
			"Place LUT files in Data/SKSE/Plugins/CommunityShaders/LUTs. Transitions smoothly between scenes, weathers, and built-in grading."),
		false);

	const auto* armed = SceneWidgetInterceptor::GetArmedContext();
	const bool editingScene = armed && !armed->baseline;
	auto* manager = SceneSettingsManager::GetSingleton();

	std::optional<size_t> entryIndex;
	nlohmann::json value = settings.displayTransformLut;
	bool editable = true;

	if (editingScene) {
		entryIndex = manager->FindContextUserEntry(armed->contextId,
			kDisplayTransformLutSetting.featureShortName,
			kDisplayTransformLutSetting.settingPath,
			kDisplayTransformLutSetting.settingKey);
		const auto entries = manager->GetContextEntries(armed->contextId);
		const bool active = entryIndex && *entryIndex < entries.size() && !entries[*entryIndex].deleted;
		if (active) {
			value = entries[*entryIndex].value;
			editable = !entries[*entryIndex].paused;
			if (Util::LabeledButton("##RevertDisplayLut", Icons::TI(MenuIcons::kRestore), T(TKEY("lut_scene_inherit"), "Revert to Inherited"))) {
				manager->RemoveContextSetting(armed->contextId, *entryIndex);
				ImGui::PopID();
				return;
			}
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("lut_scene_overridden"), "Overridden in this scene"));
		} else {
			if (Util::LabeledButton("##OverrideDisplayLut", Icons::TI(ICON_TI_PLUS), T(TKEY("display_lut_scene_override"), "Override Display Transform LUT in this scene"))) {
				if (entryIndex)
					manager->ClearContextTombstone(armed->contextId,
						kDisplayTransformLutSetting.featureShortName,
						kDisplayTransformLutSetting.settingPath,
						kDisplayTransformLutSetting.settingKey);
				manager->AddContextSetting(armed->contextId,
					kDisplayTransformLutSetting.featureShortName,
					kDisplayTransformLutSetting.settingPath,
					kDisplayTransformLutSetting.settingKey);
			}
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("lut_scene_inherited_status"), "Inherited"));
			ImGui::PopID();
			return;
		}
	}

	if (SceneBlend::IsValid(value) && value["states"].size() > 1) {
		std::string summary;
		for (const auto& s : value["states"]) {
			if (!s.is_object() || !s.contains("value") || !s.contains("weight"))
				continue;
			const float w = s["weight"].get<float>();
			if (w <= kLutWeightEpsilon)
				continue;
			DisplayTransformLutState st{};
			try {
				st = s["value"].get<DisplayTransformLutState>();
			} catch (const nlohmann::json::exception&) {
			}
			if (!summary.empty())
				summary += " + ";
			const std::string label = (st.enabled && !st.path.empty()) ? st.path : std::string(T(TKEY("lut_blend_builtin"), "Built-in"));
			summary += std::format("{} ({:.0f}%)", label, w * 100.0f);
		}
		if (!summary.empty())
			ImGui::TextDisabled(T(TKEY("lut_blending_status"), "Blending: %s"), summary.c_str());
	}

	auto state = ExtractDominantState<DisplayTransformLutState>(value);
	ClampDisplayLutState(state);
	bool changed = false;

	ImGui::BeginDisabled(!editable);
	changed |= ImGui::Checkbox(T(TKEY("enable_display_transform_lut"), "Enable Display Transform LUT"), &state.enabled);
	if (state.enabled) {
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		Util::DrawHdrSdrCapabilityPill(state.supportsHDR);
	}
	ImGui::EndDisabled();

	if (state.enabled) {
		ImGui::Indent();
		changed |= DrawLutFilePicker("##DisplayLutPicker", state.path, displayLutFilter, displayLutPickerError, editable);

		ImGui::BeginDisabled(!editable);
		const auto& spaces = getAvailableColorSpaces();
		changed |= ImGui::Combo(T(TKEY("display_lut_input_space"), "Input Color Space"), &state.inputColorSpace, spaces.data(), static_cast<int>(spaces.size()));
		Util::HoverTip(T(TKEY("display_lut_input_space_tooltip"), "Linear RGB color space expected by the LUT before any Log encoding."));

		changed |= ImGui::Combo(T(TKEY("display_lut_output_space"), "Output Color Space"), &state.outputColorSpace, spaces.data(), static_cast<int>(spaces.size()));
		Util::HoverTip(T(TKEY("display_lut_output_space_tooltip"), "RGB color space produced by the LUT. Automatically converted to the display gamut (SDR sRGB / HDR BT2020)."));

		const char* logModes[] = {
			T(TKEY("display_lut_log_none"), "None (Linear)"),
			T(TKEY("log_type_acescct"), "ACEScct"),
			T(TKEY("log_type_arrilogc4"), "ARRILogC4"),
			T(TKEY("log_type_sonyslog3"), "SonySLog3"),
		};
		changed |= ImGui::Combo(T(TKEY("display_lut_log_mode"), "Log Mode"), &state.logMode, logModes, IM_ARRAYSIZE(logModes));
		Util::HoverTip(T(TKEY("display_lut_log_mode_tooltip"), "Log encoding applied to scene linear color before sampling the LUT."));

		changed |= ImGui::Checkbox(T(TKEY("display_lut_supports_hdr"), "Supports HDR Output"), &state.supportsHDR);
		Util::HoverTip(T(TKEY("display_lut_supports_hdr_tooltip"), "Enable if this LUT natively outputs HDR range. When disabled and HDR Display is active, AutoHDR can expand highlights."));

		auto& hdrRef = globals::features::hdrDisplay;
		const bool hdrActive = hdrRef.loaded && hdrRef.settings.enableHDR;
		if (hdrActive && !state.supportsHDR) {
			ImGui::Checkbox(T(TKEY("enable_auto_hdr"), "Enable AutoHDR"), &settings.enableAutoHDR);
			Util::HoverTip(T(TKEY("display_lut_auto_hdr_tooltip"), "This LUT outputs SDR (0-1). AutoHDR expands highlights toward your HDR peak brightness."));
		}
		ImGui::EndDisabled();
		ImGui::Unindent();
	}

	if (changed && editable) {
		ClampDisplayLutState(state);
		const SceneBlend updated = MakeSingleStateBlend(state);
		if (editingScene && entryIndex) {
			const SceneSettingsManager::EntryValueUpdate update{ *entryIndex, updated };
			manager->UpdateContextEntryValues(armed->contextId, { &update, 1 }, true);
		} else {
			settings.displayTransformLut = updated;
			manager->RecordBaselineEdit(kDisplayTransformLutSetting, updated);
		}
	}

	ImGui::PopID();
}

void ColorGrading::DrawFinishingLutSection()
{
	ImGui::PushID("FinishingLut");
	ImGui::SeparatorText(T(TKEY("finishing_lut"), "Finishing LUT"));
	Util::SettingHint(
		T(TKEY("finishing_lut_hint"),
			"Display-referred 2D or 3D LUT applied after Tonemapping (or Display Transform LUT) for final look styling without affecting prior stages."),
		false);

	const auto* armed = SceneWidgetInterceptor::GetArmedContext();
	const bool editingScene = armed && !armed->baseline;
	auto* manager = SceneSettingsManager::GetSingleton();

	std::optional<size_t> entryIndex;
	nlohmann::json value = settings.finishingLut;
	bool editable = true;

	if (editingScene) {
		entryIndex = manager->FindContextUserEntry(armed->contextId,
			kFinishingLutSetting.featureShortName,
			kFinishingLutSetting.settingPath,
			kFinishingLutSetting.settingKey);
		const auto entries = manager->GetContextEntries(armed->contextId);
		const bool active = entryIndex && *entryIndex < entries.size() && !entries[*entryIndex].deleted;
		if (active) {
			value = entries[*entryIndex].value;
			editable = !entries[*entryIndex].paused;
			if (Util::LabeledButton("##RevertFinishingLut", Icons::TI(MenuIcons::kRestore), T(TKEY("lut_scene_inherit"), "Revert to Inherited"))) {
				manager->RemoveContextSetting(armed->contextId, *entryIndex);
				ImGui::PopID();
				return;
			}
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("lut_scene_overridden"), "Overridden in this scene"));
		} else {
			if (Util::LabeledButton("##OverrideFinishingLut", Icons::TI(ICON_TI_PLUS), T(TKEY("finishing_lut_scene_override"), "Override Finishing LUT in this scene"))) {
				if (entryIndex)
					manager->ClearContextTombstone(armed->contextId,
						kFinishingLutSetting.featureShortName,
						kFinishingLutSetting.settingPath,
						kFinishingLutSetting.settingKey);
				manager->AddContextSetting(armed->contextId,
					kFinishingLutSetting.featureShortName,
					kFinishingLutSetting.settingPath,
					kFinishingLutSetting.settingKey);
			}
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("lut_scene_inherited_status"), "Inherited"));
			ImGui::PopID();
			return;
		}
	}

	if (SceneBlend::IsValid(value) && value["states"].size() > 1) {
		std::string summary;
		for (const auto& s : value["states"]) {
			if (!s.is_object() || !s.contains("value") || !s.contains("weight"))
				continue;
			const float w = s["weight"].get<float>();
			if (w <= kLutWeightEpsilon)
				continue;
			FinishingLutState st{};
			try {
				st = s["value"].get<FinishingLutState>();
			} catch (const nlohmann::json::exception&) {
			}
			if (!summary.empty())
				summary += " + ";
			const std::string label = (st.enabled && !st.path.empty()) ? st.path : std::string(T(TKEY("lut_none"), "None"));
			summary += std::format("{} ({:.0f}%)", label, w * 100.0f);
		}
		if (!summary.empty())
			ImGui::TextDisabled(T(TKEY("lut_blending_status"), "Blending: %s"), summary.c_str());
	}

	auto state = ExtractDominantState<FinishingLutState>(value);
	ClampFinishingLutState(state);
	bool changed = false;

	ImGui::BeginDisabled(!editable);
	changed |= ImGui::Checkbox(T(TKEY("enable_finishing_lut"), "Enable Finishing LUT"), &state.enabled);
	ImGui::EndDisabled();

	if (state.enabled) {
		ImGui::Indent();
		changed |= DrawLutFilePicker("##FinishingLutPicker", state.path, finishingLutFilter, finishingLutPickerError, editable);

		ImGui::BeginDisabled(!editable);
		changed |= ImGui::SliderFloat(T(TKEY("finishing_lut_strength"), "Strength"), &state.strength, 0.0f, 1.0f, "%.2f");
		Util::HoverTip(T(TKEY("finishing_lut_strength_tooltip"), "Blend between the post-tonemap image (0) and the full Finishing LUT result (1)."));
		ImGui::EndDisabled();
		ImGui::Unindent();
	}

	if (changed && editable) {
		ClampFinishingLutState(state);
		const SceneBlend updated = MakeSingleStateBlend(state);
		if (editingScene && entryIndex) {
			const SceneSettingsManager::EntryValueUpdate update{ *entryIndex, updated };
			manager->UpdateContextEntryValues(armed->contextId, { &update, 1 }, true);
		} else {
			settings.finishingLut = updated;
			manager->RecordBaselineEdit(kFinishingLutSetting, updated);
		}
	}

	ImGui::PopID();
}

#undef I18N_KEY_PREFIX
