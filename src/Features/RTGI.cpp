#include "RTGI.h"

#include <DDSTextureLoader.h>

#include "CloudShadows.h"
#include "Deferred.h"
#include "Effects11.h"
#include "ExponentialHeightFog.h"
#include "Globals.h"
#include "HairSpecular.h"
#include "I18n/I18n.h"
#include "IBL.h"
#include "LightLimitFix.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "ShaderCache.h"
#include "State.h"
#include "TerrainShadows.h"
#include "TruePBR.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/UI.h"
#include "ViewAtmosphere.h"

#define I18N_KEY_PREFIX "feature.rtgi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RTGI::Settings,
	DiffuseLight,
	Reflections,
	ReflectLoose,
	UpdatesPerSecond,
	Hysteresis,
	SkyIntensity,
	DiffuseBoost,
	SkylightLeaking,
	InteriorSun,
	MultiBounce,
	AmbientOcclusion,
	NormalBias,
	ViewBias,
	SurfaceDistance,
	DebugView,
	LogStatistics)

namespace
{
	constexpr float kUnitsPerMetre = 1.0f / Util::Units::GAME_UNIT_TO_M;

	// State::isMapMenuOpen is only updated once the first frame of the map is drawn
	bool MapIsOpen()
	{
		return globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
	}

	// Mirrors HasSky in Common.hlsli
	bool HasSky()
	{
		const auto* sky = globals::game::sky;
		return !Util::IsInterior() && !(sky && sky->flags.any(RE::Sky::Flags::kHideSky));
	}

	// The shaders repeat these. Mirrors Common.hlsli and DebugCS.hlsl
	constexpr uint kIrradianceTile = 8;
	constexpr uint kDistanceTile = 16;
	constexpr uint kRadianceTexels = 10;
	constexpr uint kBlock = 8;
	constexpr uint kMirrorArea = 4;
	constexpr uint kMirrorTile = 8;
	constexpr uint kMirrorLayers = 2;  // Mirrors MirrorRays.hlsli
	// The arguments for the passes of reflections: per tile, per ray, per area, and for the whole screen. Mirrors MirrorRays.hlsli
	constexpr uint kAreaPasses = 4;
	constexpr uint kDebugMatch = 6;
	constexpr uint kDebugLoose = 13;
	constexpr uint kDebugViews = 14;
	constexpr uint kSceneViews = 32;    // The last one is the far field, which GatherScreen and Reflect bind
	constexpr uint kProbeInfoView = 7;  // The offsets of the probes follow
	constexpr uint kFilteredSkyView = 19;
	constexpr uint kPerProbe = 3 * sizeof(uint);  // Offset of the arguments for a group per updated probe
	constexpr uint kMasksView = 10;               // For the passes of GatherScreen and the debug views. FilterSkyCS has the sky there
	constexpr uint kListView = 11;
	constexpr uint kCacheView = 38;  // The slots, then the light. Only the state for TraceProbesCS.hlsl
	constexpr uint kColorView = 15;
	constexpr uint kReflectorView = 16;
	constexpr uint kCubeMapView = 13;
	constexpr uint kInteriorSuns = 3;
	constexpr float kMostBoost = 4.0f;
	constexpr uint kDepthView = 12;
	constexpr uint kRadianceView = 18;
	constexpr uint kSkyShareView = 22;
	constexpr uint kForwardOcclusionView = 58;  // Mirrors LightOcclusion.hlsli
	constexpr uint kForwardTableView = 32;
	constexpr uint kForwardVolumeView = 34;
	constexpr uint kKeptShadowView = 102;                 // Mirrors LightLimitFix.hlsli
	constexpr uint kHazeView = 63, kCloudHazeView = 110;  // Mirror PhysicalSky/Common.hlsli
	constexpr uint kForwardGridView = 59;
	constexpr uint kForwardView = 50;  // First of kForwardViews
	constexpr uint kForwardViews = 4;
	constexpr uint kForwardFarFieldView = 31;
	constexpr uint kHarmonicsView = 68;  // Mirrors Reflections.hlsli
	constexpr uint kForwardSkyView = 56;
	constexpr uint kIrradianceView = 14;
	constexpr uint kMirrorPixelsView = 42;       // Mirrors MirrorRays.hlsli, like the next
	constexpr uint kMirrorAreasView = 44;        // Their arguments follow
	constexpr uint kReflectionMediumView = 125;  // Mirrors ViewAtmosphere.hlsli
	constexpr uint kTerrainView = 60;            // Mirrors TerrainShadows.hlsli
	constexpr uint kTableView = 30;              // Mirrors ProbeTable in Common.hlsli
	constexpr uint kRayDirectionsView = 43;      // Mirrors RayDirections in Common.hlsli
	constexpr uint kMaxOutputs = 8;
	constexpr uint kCubeFaces = 6;
	constexpr uint kArguments = 4;       // Three group counts, then the number of entries
	constexpr uint kTraceArguments = 6;  // For the trace, and for one group per probe
	constexpr uint kRestartScene = 1;    // Mirrors Restart in Common.hlsli
	constexpr uint kRestartLight = 2;

	int FloorDivide(float a_value, float a_divisor)
	{
		return static_cast<int>(std::floor(a_value / a_divisor));
	}

	uint DivideRoundUp(uint a_value, uint a_divisor)
	{
		return (a_value + a_divisor - 1) / a_divisor;
	}

	// See Harmonics.hlsli
	constexpr uint kLongBands = 4, kShortBands = 2;
	constexpr uint kHarmonics = (kLongBands + 1) * (kLongBands + 1) + (kShortBands + 1) * (kShortBands + 1) - 1;
	constexpr uint kLobes = 512;  // Mirrors LOBES in FitRadianceCS.hlsl
	constexpr float kHarmonicRoughness = 0.5f;
	// The functions that belong to the coefficients. Mirrors HarmonicTerms in Harmonics.hlsli
	std::array<double, kHarmonics> HarmonicTerms(const float3& a_direction, const float3& a_normal, double a_alpha)
	{
		std::array<double, kHarmonics> terms{ 0.282095 };
		const auto addBands = [&](const float3& a_axis, uint a_bands, uint a_first) {
			double cosine = 1.0, sine = 0.0, start = 1.0;  // Powers of x + iy
			for (uint m = 0; m <= a_bands; ++m) {
				double now = start, before = 0.0;
				for (uint l = m; l <= a_bands; ++l) {
					if (l > m)
						before = std::exchange(now, ((2.0 * l - 1.0) * a_axis.z * now - (l + m - 1.0) * before) / (l - m));
					if (l == 0)
						continue;
					double square = (m > 0 ? 2.0 : 1.0) * (2.0 * l + 1.0) / (4.0 * std::numbers::pi);
					for (uint i = l - m + 1; i <= l + m; ++i)
						square /= i;
					const double scaled = std::sqrt(square) * std::exp(-0.5 * l * (l + 1.0) * a_alpha) * now;
					terms[a_first + l * l + l + m] = scaled * cosine;
					if (m > 0)
						terms[a_first + l * l + l - m] = scaled * sine;
				}
				const double next = cosine * a_axis.x - sine * a_axis.y;
				sine = cosine * a_axis.y + sine * a_axis.x;
				cosine = next;
				start *= 2.0 * m + 1.0;
			}
		};
		float3 middle = a_direction + a_normal;
		middle.Normalize();
		addBands(a_direction, kLongBands, 0);
		addBands(middle, kShortBands, (kLongBands + 1) * (kLongBands + 1) - 1);
		return terms;
	}

	// The matrices of FitRadianceCS: how much each texel of a probe's radiance map adds to each of a fixed set of GGX
	// lobes, and how much the logarithm of each lobe's light adds to each coefficient in the least squares solution
	void MakeHarmonicFit(uint a_texels, std::vector<float>& a_lobes, std::vector<float>& a_solution)
	{
		// The lobes fill their five dimensions evenly: two of the normal, two of the view and the roughness. With random ones, or fewer,
		// the light of real scenes fits worse
		const auto place = [](uint a_lobe, int a_dimension) {
			constexpr double kStep = 1.1347241384015194;  // The solution of x^6 = x + 1
			double whole;
			return std::modf(0.5 + (a_lobe + 1.0) * std::pow(kStep, -(a_dimension + 1)), &whole);
		};
		const auto toDirection = [](double a_height, double a_turn) {
			const double z = 1.0 - 2.0 * a_height, around = std::sqrt(1.0 - z * z), turn = 2.0 * std::numbers::pi * a_turn;
			return float3(static_cast<float>(around * std::cos(turn)), static_cast<float>(around * std::sin(turn)), static_cast<float>(z));
		};
		std::vector<std::pair<float3, float>> texels;  // Direction, and size relative to the others
		for (uint i = 0; i < a_texels * a_texels; ++i) {
			const float x = (static_cast<float>(i % a_texels) + 0.5f) / static_cast<float>(a_texels) * 2.0f - 1.0f, y = (static_cast<float>(i / a_texels) + 0.5f) / static_cast<float>(a_texels) * 2.0f - 1.0f;
			float3 direction(x, y, 1.0f - std::abs(x) - std::abs(y));
			const float fold = std::max(-direction.z, 0.0f);
			direction.x += direction.x >= 0.0f ? -fold : fold;
			direction.y += direction.y >= 0.0f ? -fold : fold;
			const float length = direction.Length();
			texels.emplace_back(direction / length, 1.0f / (length * length * length));
		}
		a_lobes.clear();
		std::vector<std::array<double, kHarmonics>> rows;
		constexpr float kLeastAlpha = kHarmonicRoughness * kHarmonicRoughness;
		for (uint i = 0; i < kLobes; ++i) {
			const float alpha = std::lerp(kLeastAlpha, 1.0f, static_cast<float>(place(i, 4))), square = alpha * alpha;
			const float3 up = toDirection(place(i, 0), place(i, 1));
			float3 view = toDirection(place(i, 2), place(i, 3));
			if (view.Dot(up) < 0.0f)
				view = -view;
			const float viewCosine = std::max(view.Dot(up), 0.02f);
			std::vector<float> weights;
			float sum = 0.0f;
			for (const auto& [direction, size] : texels) {
				const float cosine = std::max(direction.Dot(up), 0.0f);
				float3 middle = view + direction;
				middle.Normalize();
				const float slope = middle.Dot(up) * middle.Dot(up) * (square - 1.0f) + 1.0f;
				const float hidden = cosine * std::sqrt(square + (1.0f - square) * viewCosine * viewCosine) + viewCosine * std::sqrt(square + (1.0f - square) * cosine * cosine);
				weights.push_back(size * cosine / (slope * slope * std::max(hidden, 1e-6f)));
				sum += weights.back();
			}
			for (const float weight : weights)
				a_lobes.push_back(weight / sum);
			float3 reflected = 2.0f * view.Dot(up) * up - view;
			rows.push_back(HarmonicTerms(reflected, up, alpha));
		}
		// (A^T A + damping) X = A^T, by elimination
		constexpr double kDamping = 1e-6 * kLobes / kHarmonics;  // Only keeps the matrix solvable
		std::vector<std::vector<double>> system(kHarmonics, std::vector<double>(kHarmonics + kLobes));
		for (uint i = 0; i < kHarmonics; ++i) {
			for (uint j = 0; j < kHarmonics; ++j)
				for (const auto& row : rows)
					system[i][j] += row[i] * row[j];
			system[i][i] += kDamping;
			for (uint j = 0; j < kLobes; ++j)
				system[i][kHarmonics + j] = rows[j][i];
		}
		for (uint i = 0; i < kHarmonics; ++i) {
			const double pivot = system[i][i];  // Positive, as the matrix is positive definite
			for (auto& value : system[i])
				value /= pivot;
			for (uint k = 0; k < kHarmonics; ++k)
				if (const double factor = system[k][i]; k != i)
					for (uint j = i; j < kHarmonics + kLobes; ++j)
						system[k][j] -= factor * system[i][j];
		}
		a_solution.clear();
		for (const auto& row : system)
			for (uint j = 0; j < kLobes; ++j)
				a_solution.push_back(static_cast<float>(row[kHarmonics + j]));
	}

	template <class T>
	std::unique_ptr<StructuredBuffer> MakeBuffer(uint a_count, const char* a_name, bool a_dynamic = false)
	{
		auto buffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<T>(static_cast<std::uint64_t>(a_count), !a_dynamic, a_dynamic), a_count, a_name);
		buffer->CreateSRV();
		if (!a_dynamic)
			buffer->CreateUAV();
		return buffer;
	}

	// The view of the texture itself writes the first mip
	std::unique_ptr<Texture2D> MakeTexture(uint a_width, uint a_height, DXGI_FORMAT a_format, const char* a_name, uint a_mips = 1, uint a_binds = 0)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = a_mips;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | a_binds;
		auto texture = std::make_unique<Texture2D>(desc, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = a_format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = a_mips;
		texture->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = a_format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		texture->CreateUAV(uav);
		return texture;
	}

	// Views that write the mips after the first
	template <std::size_t N>
	void MakeMipViews(const Texture2D& a_texture, std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, N>& a_views, const char* a_name)
	{
		for (UINT mip = 1; mip <= N; ++mip) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = a_texture.desc.Format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uav.Texture2D.MipSlice = mip;
			auto& view = a_views[mip - 1];
			view = nullptr;
			DX::ThrowIfFailed(globals::d3d::device->CreateUnorderedAccessView(a_texture.resource.get(), &uav, view.put()));
			Util::SetResourceName(view.get(), "%s Mip%u UAV", a_name, mip);
		}
	}

	// A cube map whose first mip is written and the others may be generated
	std::unique_ptr<Texture2D> MakeCube(uint a_side, uint a_mips, const char* a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = a_side;
		desc.MipLevels = a_mips;
		desc.ArraySize = kCubeFaces;
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
		desc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS;
		auto texture = std::make_unique<Texture2D>(desc, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = desc.Format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
		srv.TextureCube.MipLevels = a_mips;
		texture->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = desc.Format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uav.Texture2DArray.ArraySize = kCubeFaces;
		texture->CreateUAV(uav);
		return texture;
	}

	std::unique_ptr<Texture3D> MakeVolume(DirectX::XMUINT3 a_size, DXGI_FORMAT a_format, const char* a_name)
	{
		D3D11_TEXTURE3D_DESC desc{};
		desc.Width = a_size.x;
		desc.Height = a_size.y;
		desc.Depth = a_size.z;
		desc.MipLevels = 1;
		desc.Format = a_format;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto texture = std::make_unique<Texture3D>(desc, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = a_format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		srv.Texture3D.MipLevels = 1;
		texture->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = a_format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
		uav.Texture3D.WSize = a_size.z;
		texture->CreateUAV(uav);
		return texture;
	}

	// Indirect dispatch arguments with an entry counter
	std::unique_ptr<Buffer> MakeArguments(uint a_count, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_count * sizeof(uint);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		auto buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_UINT;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_count;
		buffer->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_UINT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = a_count;
		buffer->CreateUAV(uav);
		return buffer;
	}

	void ClearArguments(const Buffer& a_arguments)
	{
		constexpr std::array<uint, kArguments> kNone{ 0, 1, 1, 0 };
		globals::d3d::context->UpdateSubresource(a_arguments.resource.get(), 0, nullptr, kNone.data(), 0, 0);
	}

	winrt::com_ptr<ID3D11Buffer> MakeReadback(uint a_bytes, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_bytes;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		winrt::com_ptr<ID3D11Buffer> buffer;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, buffer.put()));
		Util::SetResourceName(buffer.get(), "%s", a_name);
		return buffer;
	}

	// Typed, as shaders change its entries with atomics and read them in the same pass
	std::unique_ptr<Buffer> MakeTable(uint a_count, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_count * sizeof(uint);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_UINT;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_count;
		buffer->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_UINT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = a_count;
		buffer->CreateUAV(uav);
		return buffer;
	}

	winrt::com_ptr<ID3D11Resource> ResourceOf(ID3D11View* a_view)
	{
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		return resource;
	}

	// Binds from slot 0. Unbinds all outputs first, as they are often the next inputs
	void Bind(std::initializer_list<ID3D11ShaderResourceView*> a_views, std::initializer_list<ID3D11UnorderedAccessView*> a_outputs)
	{
		auto* context = globals::d3d::context;
		std::array<ID3D11UnorderedAccessView*, kMaxOutputs> outputs{};
		context->CSSetUnorderedAccessViews(0, kMaxOutputs, outputs.data(), nullptr);
		if (a_views.size())
			context->CSSetShaderResources(0, static_cast<UINT>(a_views.size()), a_views.begin());
		std::ranges::copy(a_outputs, outputs.begin());
		context->CSSetUnorderedAccessViews(0, kMaxOutputs, outputs.data(), nullptr);
	}

	void ReleaseViews()
	{
		std::array<ID3D11ShaderResourceView*, kSceneViews> views{};
		globals::d3d::context->CSSetShaderResources(0, kSceneViews, views.data());
	}

	void BindSharedConstants()
	{
		ID3D11Buffer* shared[]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		globals::d3d::context->CSSetConstantBuffers(5, ARRAYSIZE(shared), shared);
	}

	// Registers of PhysicalSky's shaders
	void BindSunShades(ID3D11ShaderResourceView* a_air, ID3D11ShaderResourceView* a_cloudMean, ID3D11ShaderResourceView* a_clouds)
	{
		auto* context = globals::d3d::context;
		context->CSSetShaderResources(54, 1, &a_air);
		context->CSSetShaderResources(69, 1, &a_cloudMean);
		context->CSSetShaderResources(112, 1, &a_clouds);
	}

	// Spherical Fibonacci points, sorted so that the rays of a thread group have similar directions
	std::vector<float3> RayDirections(uint a_count)
	{
		std::vector<float3> directions;
		for (uint i = 0; i < a_count; ++i) {
			const float z = 1.0f - (2.0f * static_cast<float>(i) + 1.0f) / static_cast<float>(a_count), around = std::sqrt(1.0f - z * z);
			const float turn = std::fmod(static_cast<float>(i) * std::numbers::phi_v<float>, 1.0f) * DirectX::XM_2PI;
			directions.push_back({ around * std::cos(turn), around * std::sin(turn), z });
		}
		// Half spheres, their quarters and so on
		const auto order = [](const float3& a_direction) {
			std::uint32_t key = 0;
			float3 center{};
			float step = 0.5f;
			for (int level = 0; level < 3; ++level, step *= 0.5f)
				for (auto axis : { &float3::z, &float3::y, &float3::x }) {
					const bool above = a_direction.*axis > center.*axis;
					key = key << 1 | static_cast<std::uint32_t>(above);
					center.*axis += above ? step : -step;
				}
			return key;
		};
		std::ranges::stable_sort(directions, {}, order);
		return directions;
	}
}

void RTGI::DrawSettings()
{
	const char* const problems[]{
		nullptr,
		T(TKEY("problem_lights"), "Not running: needs Light Limit Fix."),
		T(TKEY("problem_card"), "Not running: this graphics card lacks a feature it needs."),
		T(TKEY("problem_memory"), "Not running: out of graphics memory. See the log."),
		T(TKEY("problem_compiling"), "Starts when its shaders are compiled."),
		T(TKEY("problem_shaders"), "Not running: a shader failed to compile. See the log."),
	};
	if (const auto* text = problems[static_cast<std::size_t>(problem)])
		ImGui::TextColored(problem == Problem::kCompiling ? Util::Colors::GetWarning() : Util::Colors::GetError(), "%s", text);
	const auto tooltip = [](const char* a_text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	};
	ImGui::Checkbox(T(TKEY("diffuse_light"), "Diffuse Light"), &settings.DiffuseLight);
	tooltip(T(TKEY("diffuse_light_tooltip"), "Lights surfaces by the light that bounces around them. Without it the game's ambient light and ambient occlusion are used."));
	ImGui::Checkbox(T(TKEY("reflections"), "Reflections"), &settings.Reflections);
	tooltip(T(TKEY("reflections_tooltip"), "Water and shiny surfaces reflect what surrounds them. With Diffuse Light off too, nothing is traced, which is the fastest."));
	{
		auto _ = Util::DisableGuard(!settings.Reflections);
		ImGui::Checkbox(T(TKEY("reflect_loose"), "Characters and Loose Objects in Reflections"), &settings.ReflectLoose);
		tooltip(T(TKEY("reflect_loose_tooltip"), "Smooth surfaces and water also reflect people, creatures and loose objects that are not on screen. The light of the probes never contains them."));
	}

	ImGui::SeparatorText(T(TKEY("light"), "Light"));
	{
		auto _ = Util::DisableGuard(!settings.Reflections);
		ImGui::SliderFloat(T(TKEY("sky_intensity"), "Reflected Sky"), &settings.SkyIntensity, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("sky_intensity_tooltip"), "Brightness of the sky in the reflections of shiny surfaces. Water is not affected."));
	}
	{
		auto _ = Util::DisableGuard(!SwitchedOn());
		ImGui::SliderFloat(T(TKEY("diffuse_boost"), "Diffuse Colour Boost"), &settings.DiffuseBoost, 1.0f, kMostBoost, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("diffuse_boost_tooltip"), "Brightens the colours that light bounces off, so that more of it reaches dark places. Surfaces themselves look the same. 1 is physically correct."));
		ImGui::SliderFloat(T(TKEY("skylight_leaking"), "Skylight Leaking"), &settings.SkylightLeaking, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("skylight_leaking_tooltip"), "Lets a share of the ambient light through walls, so that places without any light do not turn black. Near surfaces it fades, which keeps corners dark. 0 is physically correct."));
		const char* const suns[] = {
			T(TKEY("interior_sun_game"), "As in the Game"),
			T(TKEY("interior_sun_bounced"), "Only Bounced"),
			T(TKEY("interior_sun_shadowed"), "Only Bounced, With Shadows"),
		};
		static_assert(IM_ARRAYSIZE(suns) == kInteriorSuns);
		ImGui::Combo(T(TKEY("interior_sun"), "Directional Light: Interiors"), (int*)&settings.InteriorSun, suns, IM_ARRAYSIZE(suns));
		tooltip(T(TKEY("interior_sun_tooltip"), "Many interiors have a directional light without shadows, which lights every surface from one side. It can be left out there and only light what the probes see, so that it arrives as soft bounced light. With shadows, walls block it, which leaves closed rooms darker and costs extra rays."));
		ImGui::Checkbox(T(TKEY("multi_bounce"), "Multiple Bounces"), &settings.MultiBounce);
		tooltip(T(TKEY("multi_bounce_tooltip"), "Light keeps bouncing between surfaces instead of only once. Costs one more ray for each place that is lit."));
	}
	{
		auto _ = Util::DisableGuard(!settings.DiffuseLight);
		ImGui::Checkbox(T(TKEY("ambient_occlusion"), "Ambient Occlusion"), &settings.AmbientOcclusion);
		tooltip(T(TKEY("ambient_occlusion_tooltip"), "Darkens ambient light, reflections and all lights in corners and creases."));
	}

	ImGui::SeparatorText(T(TKEY("quality"), "Quality"));
	{
		auto _ = Util::DisableGuard(!SwitchedOn());
		constexpr uint kFewest = 500, kMost = 12000;
		ImGui::SliderScalar(T(TKEY("updates_per_second"), "Probe Updates per Second"), ImGuiDataType_U32, &settings.UpdatesPerSecond, &kFewest, &kMost, "%u", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("updates_per_second_tooltip"), "The probes take turns: the one that has waited longest is next. In large scenes each therefore waits longer. New probes are always updated at once. Higher values react faster but cost more."));
		ImGui::SliderFloat(T(TKEY("hysteresis"), "Hysteresis"), &settings.Hysteresis, 0.90f, 0.99f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("hysteresis_tooltip"), "Share of its previous light a probe keeps per 1/60 second, and at least 75 % per update. Higher values are more stable but react more slowly. Places that become much darker follow at once."));
		ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.0f, 1.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("normal_bias_tooltip"), "Offsets probe lookups away from the surface. Raise it if surfaces show dark patches."));
		ImGui::SliderFloat(T(TKEY("view_bias"), "View Bias"), &settings.ViewBias, 0.0f, 2.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("view_bias_tooltip"), "Offsets probe lookups towards the camera, so that surfaces do not shadow themselves. Raise it if dark patches remain with Normal Bias."));
		ImGui::SliderFloat(T(TKEY("surface_distance"), "Probe Surface Distance"), &settings.SurfaceDistance, 0.0f, 0.5f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("surface_distance_tooltip"), "Probes closer to a surface than this move away from it, as they would see little but that surface."));
	}
}

void RTGI::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const std::array<const char*, kDebugViews> views{
		T(TKEY("debug_view_off"), "Off"),
		T(TKEY("debug_view_meshes"), "Traced Scene: Meshes"),
		T(TKEY("debug_view_albedo"), "Traced Scene: Colour"),
		T(TKEY("debug_view_normals"), "Traced Scene: Normals"),
		T(TKEY("debug_view_lighting"), "Traced Scene: Lighting"),
		T(TKEY("debug_view_cost"), "Traced Scene: Ray Cost"),
		T(TKEY("debug_view_match"), "Traced Scene: Match With Screen"),
		T(TKEY("debug_view_irradiance"), "Gathered Light"),
		T(TKEY("debug_view_probes"), "Probes: Light"),
		T(TKEY("debug_view_states"), "Probes: State"),
		T(TKEY("debug_view_screen_colour"), "Screen: Colour"),
		T(TKEY("debug_view_occlusion"), "Screen: Ambient Occlusion"),
		T(TKEY("debug_view_reflection"), "Gathered Reflections"),
		T(TKEY("debug_view_loose"), "Traced Scene: With Characters"),
	};
	int view = static_cast<int>(settings.DebugView);
	if (ImGui::Combo(T(TKEY("debug_view"), "Debug View"), &view, views.data(), static_cast<int>(views.size())))
		settings.DebugView = static_cast<uint>(view);
	if (settings.DebugView) {
		const std::lock_guard lock(shaderMutex);
		const auto state = shaders[kDebug].state;
		if (state == ShaderState::kFailed)
			ImGui::TextColored(Util::Colors::GetError(), "%s", T(TKEY("debug_view_failed"), "The shader of the debug views failed to compile. See the log."));
		else if (state != ShaderState::kReady)
			ImGui::TextColored(Util::Colors::GetWarning(), "%s", T(TKEY("debug_view_compiling"), "Appears when its shader is compiled."));
	}
	ImGui::Checkbox(T(TKEY("log_statistics"), "Log Statistics"), &settings.LogStatistics);
	if (!tracker)
		return;
	const auto& s = tracker->GetStatistics();
	const auto line = [](const char* a_label, const std::string& a_value) { ImGui::Text("%s: %s", a_label, a_value.c_str()); };
	line(T(TKEY("stat_instances"), "Objects (moving)"), std::format("{} ({})", s.placed, s.moving));
	line(T(TKEY("stat_meshes"), "Meshes"), std::format("{}", s.meshes));
	line(T(TKEY("stat_triangles"), "Triangles"), std::format("{}", s.triangles));
	line(T(TKEY("stat_pending"), "Waiting to be built"), std::format("{}", s.pendingMeshes));
	line(T(TKEY("stat_memory"), "Memory"), std::format("{} MB", (s.bytes + fixedBytes) >> 20));
	line(T(TKEY("stat_cpu"), "Scene tracking (peak)"), std::format("{:.2f} ms ({:.2f} ms)", s.cpuMs, s.cpuPeakMs));
	line(T(TKEY("stat_loose"), "Characters and loose objects"), std::format("{}", s.loose));
	line(T(TKEY("stat_posed"), "Posed meshes (CPU time of all that moves)"), std::format("{} ({:.2f} ms)", s.posedMeshes, s.movingMs));
	statisticsWanted = true;
	line(T(TKEY("stat_probes_used"), "Probes in use (visible)"), std::format("{} / {} ({})", heldCount, kProbes, seenCount));
}

#undef I18N_KEY_PREFIX

void RTGI::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.UpdatesPerSecond = std::clamp(settings.UpdatesPerSecond, 500u, 12000u);
	settings.Hysteresis = std::clamp(settings.Hysteresis, 0.90f, 0.99f);
	settings.SkyIntensity = std::clamp(settings.SkyIntensity, 0.0f, 4.0f);
	settings.NormalBias = std::clamp(settings.NormalBias, 0.0f, 1.0f);
	settings.ViewBias = std::clamp(settings.ViewBias, 0.0f, 2.0f);
	settings.SurfaceDistance = std::clamp(settings.SurfaceDistance, 0.0f, 0.5f);
	settings.DiffuseBoost = std::clamp(settings.DiffuseBoost, 1.0f, kMostBoost);
	settings.SkylightLeaking = std::clamp(settings.SkylightLeaking, 0.0f, 1.0f);
	settings.InteriorSun = std::min(settings.InteriorSun, kInteriorSuns - 1);
	settings.DebugView = std::min(settings.DebugView, kDebugViews - 1);
}

void RTGI::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RTGI::RestoreDefaultSettings()
{
	settings = {};
}

std::vector<std::pair<std::string_view, std::string_view>> RTGI::GetShaderDefineOptions()
{
	return { { "ENABLESSR", "" } };  // Water also reflects what is on screen
}

void RTGI::PostPostLoad()
{
	// Before the resources are created, which would only take memory
	if (!globals::features::lightLimitFix.loaded) {
		loaded = false;
		failedLoadedMessage = T("feature.rtgi.problem_lights", "Not running: needs Light Limit Fix.");
		logger::warn("[RTGI] {}", failedLoadedMessage);
		return;
	}
	RTGIScene::SceneTracker::InstallHooks();
}

void RTGI::GameReset()
{
	resetRequested = true;
}

// The probes and RTGI's own ambient occlusion already darken occluded places. The game's ambient occlusion would darken
// them again
void RTGI::UseGameOcclusion(bool a_use)
{
	// Frames are presented before the game has created it
	const auto* manager = globals::game::imageSpaceManager;
	if (!manager)
		return;
	const auto& occlusion = manager->GetRuntimeData().BSImagespaceShaderISSAOBlurH;
	if (!occlusion)
		return;
	if (!a_use) {
		if (!gameOcclusion)
			gameOcclusion = occlusion->enableSAO;
		occlusion->enableSAO = false;
	} else if (gameOcclusion) {
		occlusion->enableSAO = *gameOcclusion;
		gameOcclusion.reset();
	}
}

RTGI::Problem RTGI::FindProblem()
{
	if (!globals::features::lightLimitFix.loaded)
		return Problem::kLights;
	if (!formatsSupported)
		return Problem::kCard;
	if (outOfMemory)
		return Problem::kMemory;
	// Without the others only their own effect is missing
	constexpr std::array kNeeded{ kBake, kBakeLandscape, kReset, kPurgeCache, kRequestNear, kPlace, kSchedule, kSettle, kTrace, kLightCache, kUpdateCache, kResolveRays, kBlendIrradiance, kBlendDistance, kBlendRadiance, kFitRadiance, kMove, kFilterSky, kFarField, kSelectBlocks, kGatherBlocks, kUpscale, kGatherMissed, kGatherVolume };
	Problem found = Problem::kNone;
	for (const auto kernel : kNeeded) {
		if (GetShader(kernel))
			continue;
		const std::lock_guard lock(shaderMutex);
		if (shaders[kernel].state == ShaderState::kFailed)
			return Problem::kShaders;
		found = Problem::kCompiling;
	}
	return found;
}

void RTGI::Reset()
{
	// DrawIrradiance does not run while the shaders are switched off
	const bool enabled = globals::shaderCache->IsEnabled();
	if (!enabled) {
		UseGameOcclusion(true);
		KeepReflectionPass(false);
	}
	if (clearRequested.exchange(false))
		ReleaseShaders();
	waterDrawn = waterTraced = false;
	if (tracker) {
		if (!enabled)
			tracker->Stop();
		tracker->EndFrame();
	}
}

void RTGI::CreatePackedDepth(uint a_width, uint a_height)
{
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = a_width;
	desc.Height = a_height;
	desc.MipLevels = std::clamp(static_cast<uint>(std::bit_width(a_height / 64)), 1u, static_cast<uint>(packedDepthMips.size()));
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32_TYPELESS;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	packedDepth = std::make_unique<Texture2D>(desc, "RTGI::PackedDepth");
	D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_FLOAT;
	srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srv.Texture2D.MipLevels = desc.MipLevels;
	packedDepth->CreateSRV(srv);
	for (uint mip = 0; mip < desc.MipLevels; ++mip) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_UINT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uav.Texture2D.MipSlice = mip;
		DX::ThrowIfFailed(globals::d3d::device->CreateUnorderedAccessView(packedDepth->resource.get(), &uav, packedDepthMips[mip].put()));
		Util::SetResourceName(packedDepthMips[mip].get(), "RTGI::PackedDepth Mip%u UAV", mip);
	}
}

// The game repeats this whenever the size of the screen changes
void RTGI::SetupResources()
{
	ReleaseResources();
	try {
		CreateResources();
	} catch (const std::exception& error) {
		loaded = false;
		failedLoadedMessage = T("feature.rtgi.problem_memory", "Not running: out of graphics memory. See the log.");
		logger::error("[RTGI] {} {}", failedLoadedMessage, error.what());
		ReleaseResources();
		if (tracker)
			tracker->Stop();
		UseGameOcclusion(true);
		KeepReflectionPass(false);
	}
}

void RTGI::ReleaseResources()
{
	for (auto* state : { &clampSampler, &wrapSampler, &borderSampler })
		*state = nullptr;
	constantBuffer.reset();
	for (auto* buffer : { &forwardGrid, &lightCells, &rayDirections, &rays, &traceList, &probeUse, &probeInfo, &probeOffset, &probeCell, &probeAge, &freeProbes, &probeCounts, &requests, &blockPixels, &blockSamples, &missedPixels, &mirrorAreas, &tracedTiles, &debugCounts, &cacheSlots, &cacheFree, &cacheDirect, &cacheIndirect, &cacheState, &cacheUpdates, &cacheLit, &rayCells, &shownRays, &probeHarmonics, &harmonicLobes, &harmonicSolution })
		buffer->reset();
	for (auto* buffer : { &traceArguments, &requestArguments, &missedArguments, &areaArguments, &mirrorArguments, &cacheArguments, &probeTable })
		buffer->reset();
	for (auto* buffer : { &probeReadback, &matchReadback })
		*buffer = nullptr;
	for (auto* texture : { &irradianceAtlas, &distanceAtlas, &radianceAtlas, &skyAtlas, &irradianceTexture, &mirrorDepth, &mirrorSamples, &waterWaves, &waterRanges, &skyTexture, &filteredSky, &farFieldTexture, &packedDepth, &rawOcclusionTexture, &occlusionTexture })
		texture->reset();
	for (auto* textures : { &blurredMirrors, &mirrorReach, &mirrorTrend })
		for (auto& texture : *textures)
			texture.reset();
	for (auto* texture : { &mirrorPixels, &smoothPixels, &mirrorRest, &tracedMirrors, &tracedPixels, &blurredRows })
		texture->reset();
	volumeLight.reset();
	const auto releaseViews = [](auto& a_views) {
		for (auto& view : a_views)
			view = nullptr;
	};
	releaseViews(packedDepthMips);
	releaseViews(filteredSkyMips);
	releaseViews(skyFaces);
	releaseViews(mirrorDepthMips);
	occluderTable = nullptr;
	waterWavesTarget = nullptr;
	fixedBytes = 0;
	// The next resources start empty. The scene stays, as it does not depend on the screen
	restartProbes = wholeFarField = true;
	forwardReady = cellsListed = probesPending = matchPending = false;
	volumeClip = {};
	mirrorFrame = 0;
}

void RTGI::CreateResources()
{
	auto* device = globals::d3d::device;
	// The shaders read these formats from textures they write, which Direct3D 11 leaves optional
	formatsSupported = std::ranges::all_of(std::array{ DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT }, [&](DXGI_FORMAT a_format) {
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ .InFormat = a_format };
		const bool supported = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
		if (!supported)
			logger::error("[RTGI] The graphics card cannot read {} from textures that it writes", magic_enum::enum_name(a_format));
		return supported;
	});
	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, clampSampler.put()));
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, wrapSampler.put()));
	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, borderSampler.put()));
	Util::SetResourceName(clampSampler.get(), "RTGI::ClampSampler");
	Util::SetResourceName(wrapSampler.get(), "RTGI::WrapSampler");
	Util::SetResourceName(borderSampler.get(), "RTGI::BorderSampler");

	constantBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "RTGI::CB");
	forwardGrid = MakeBuffer<ForwardGrid>(1, "RTGI::ForwardGrid", true);
	lightCells = MakeBuffer<uint>(RTGIScene::LightGrid::kMostWords, "RTGI::LightCells", true);
	PlaceLights({});
	auto directions = RayDirections(kPlacingRays);
	directions.append_range(RayDirections(kRaysPerProbe - kPlacingRays));
	directions.append_range(RayDirections(kFewRays));
	rayDirections = MakeBuffer<float3>(kRaysPerProbe + kFewRays, "RTGI::RayDirections", true);
	rayDirections->UpdatePartial(directions.data(), directions.size() * sizeof(directions[0]));
	{
		std::vector<float> lobes, solution;
		MakeHarmonicFit(kRadianceTexels, lobes, solution);
		harmonicLobes = MakeBuffer<float4>(static_cast<uint>(lobes.size()) / 4, "RTGI::HarmonicLobes");
		harmonicLobes->UpdateRange(lobes.data(), 0, lobes.size() * sizeof(lobes[0]));
		harmonicSolution = MakeBuffer<float4>(static_cast<uint>(solution.size()) / 4, "RTGI::HarmonicSolution");
		harmonicSolution->UpdateRange(solution.data(), 0, solution.size() * sizeof(solution[0]));
		static_assert(kHarmonicWords == kHarmonics / 8 * 4 + 1);
		probeHarmonics = MakeBuffer<DirectX::XMUINT4>(kProbes * kHarmonicWords, "RTGI::ProbeHarmonics");
		constexpr uint kNone[4]{};
		globals::d3d::context->ClearUnorderedAccessViewUint(probeHarmonics->UAV(), kNone);
	}
	rays = MakeBuffer<DirectX::XMUINT2>(kMostRays, "RTGI::Rays");
	traceList = MakeBuffer<uint>(kMostRays / kFewRays, "RTGI::TraceList");
	struct CacheUpdate  // Mirrors RadianceCache.hlsli
	{
		float3 position;
		uint normal;
		uint cell;
		uint room;
	};
	rayCells = MakeBuffer<DirectX::XMUINT2>(kMostRays, "RTGI::RayCells");
	shownRays = MakeBuffer<DirectX::XMUINT2>(kMostRays, "RTGI::ShownRays");
	struct CacheSlot  // Mirrors RadianceCache.hlsli
	{
		uint key;
		uint use;
		uint tile;
		uint listed;
	};
	cacheSlots = MakeBuffer<CacheSlot>(kCacheSlots, "RTGI::CacheSlots");
	cacheFree = MakeBuffer<uint>(kCacheTiles + 1, "RTGI::CacheFree");
	cacheDirect = MakeBuffer<uint>(kCacheTiles * kCacheCells, "RTGI::CacheDirect");
	cacheIndirect = MakeBuffer<uint>(kCacheTiles * kCacheTile, "RTGI::CacheIndirect");
	cacheState = MakeBuffer<uint>(kCacheTiles * kCacheTile, "RTGI::CacheState");
	cacheUpdates = MakeBuffer<CacheUpdate>(kMostCacheUpdates, "RTGI::CacheUpdates");
	cacheLit = MakeBuffer<uint>(kCacheSlots, "RTGI::CacheLit");
	cacheArguments = MakeArguments(2 * kArguments, "RTGI::CacheArguments");
	ClearCache();  // The buffers may hold what an earlier device left there
	traceArguments = MakeArguments(kTraceArguments, "RTGI::TraceArguments");
	requests = MakeBuffer<uint>(kMaxRequests, "RTGI::Requests");
	requestArguments = MakeArguments(kArguments, "RTGI::RequestArguments");
	probeTable = MakeTable(kPlaces, "RTGI::ProbeTable");
	probeCell = MakeBuffer<DirectX::XMUINT2>(kProbes, "RTGI::ProbeCell");
	probeInfo = MakeBuffer<uint>(kProbes, "RTGI::ProbeInfo");
	probeOffset = MakeBuffer<uint>(kProbes, "RTGI::ProbeOffset");
	probeUse = MakeBuffer<uint>(kProbes, "RTGI::ProbeUse");
	probeAge = MakeBuffer<float>(kProbes, "RTGI::ProbeAge");
	freeProbes = MakeBuffer<uint>(1 + kProbes, "RTGI::FreeProbes");
	probeCounts = MakeBuffer<uint>(2 * kCounters, "RTGI::ProbeCounts");
	probeReadback = MakeReadback((1 + kCounters) * sizeof(uint), "RTGI::ProbeReadback");
	debugCounts = MakeBuffer<uint>(static_cast<uint>(matchCounts.size()), "RTGI::DebugCounts");
	matchReadback = MakeReadback(static_cast<uint>(sizeof(matchCounts)), "RTGI::MatchReadback");

	constexpr uint tilesX = kTilesAcross, tilesY = kProbes / kTilesAcross;
	irradianceAtlas = MakeTexture(tilesX * kIrradianceTile, tilesY * kIrradianceTile, DXGI_FORMAT_R10G10B10A2_UNORM, "RTGI::IrradianceAtlas");
	distanceAtlas = MakeTexture(tilesX * kDistanceTile, tilesY * kDistanceTile, DXGI_FORMAT_R16G16_FLOAT, "RTGI::DistanceAtlas");
	radianceAtlas = MakeTexture(tilesX * kRadianceTexels, tilesY * kRadianceTexels, DXGI_FORMAT_R11G11B10_FLOAT, "RTGI::RadianceAtlas");
	skyAtlas = MakeTexture(tilesX * kRadianceTexels, tilesY * kRadianceTexels, DXGI_FORMAT_R8_UNORM, "RTGI::SkyAtlas");

	const uint width = globals::game::graphicsState->screenWidth, height = globals::game::graphicsState->screenHeight;
	irradianceTexture = MakeTexture(width, height, DXGI_FORMAT_R11G11B10_FLOAT, "RTGI::Irradiance");
	mirrorDepth = MakeTexture(width, height, DXGI_FORMAT_R32_FLOAT, "RTGI::MirrorDepth", kMirrorDepthMips);
	MakeMipViews(*mirrorDepth, mirrorDepthMips, "RTGI::MirrorDepth");
	const uint areasX = DivideRoundUp(width, kMirrorArea), areasY = DivideRoundUp(height, kMirrorArea), layersX = areasX * kMirrorLayers;
	// Surfaces have a ray per area and layer. Water has one per area
	mirrorSamples = MakeTexture(layersX, areasY, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::MirrorSamples");
	mirrorPixels = MakeTexture(layersX, areasY, DXGI_FORMAT_R32_UINT, "RTGI::MirrorPixels");
	smoothPixels = MakeTexture(layersX, areasY, DXGI_FORMAT_R32_UINT, "RTGI::SmoothPixels");
	constexpr float noMirror[4]{ 0.0f, 0.0f, 0.0f, -1.0f };  // Mirrors NO_MIRROR in MirrorRays.hlsli
	// What the screen does not show is traced with a ray per tile
	const uint tracedX = DivideRoundUp(width, kMirrorTile) * kMirrorLayers, tracedY = DivideRoundUp(height, kMirrorTile);
	mirrorRest = MakeTexture(layersX, areasY, DXGI_FORMAT_R32G32_UINT, "RTGI::MirrorRest");
	tracedMirrors = MakeTexture(tracedX, tracedY, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::TracedMirrors");
	tracedPixels = MakeTexture(tracedX, tracedY, DXGI_FORMAT_R32_UINT, "RTGI::TracedPixels");
	tracedTiles = MakeBuffer<uint>(tracedX * tracedY, "RTGI::TracedTiles");
	mirrorArguments = MakeArguments(kArguments, "RTGI::MirrorArguments");
	blurredRows = MakeTexture(layersX, areasY, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::BlurredRows");
	for (auto& texture : blurredMirrors) {
		texture = MakeTexture(layersX, areasY, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::BlurredMirrors");
		globals::d3d::context->ClearUnorderedAccessViewFloat(texture->uav.get(), noMirror);
	}
	for (auto& texture : mirrorReach)
		texture = MakeTexture(layersX, areasY, DXGI_FORMAT_R16G16_FLOAT, "RTGI::MirrorReach");
	for (auto& texture : mirrorTrend)
		texture = MakeTexture(layersX, areasY, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::MirrorTrend");
	waterRanges = MakeTexture(areasX, areasY, DXGI_FORMAT_R16_FLOAT, "RTGI::WaterRanges");
	waterWaves = MakeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::WaterWaves", 1, D3D11_BIND_RENDER_TARGET);
	DX::ThrowIfFailed(device->CreateRenderTargetView(waterWaves->resource.get(), nullptr, waterWavesTarget.put()));
	Util::SetResourceName(waterWavesTarget.get(), "RTGI::WaterWaves RTV");
	rawOcclusionTexture = MakeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, "RTGI::RawOcclusion");
	occlusionTexture = MakeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, "RTGI::Occlusion");
	CreatePackedDepth(width, height);
	if (const auto result = DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\RTGI\\CORTAO\\OccluderLookup.dds", nullptr, occluderTable.put()); SUCCEEDED(result)) {
		Util::SetResourceName(occluderTable.get(), "RTGI::OccluderLookup SRV");
		Util::SetResourceName(ResourceOf(occluderTable.get()).get(), "RTGI::OccluderLookup");
	} else {
		logger::error("[RTGI] No ambient occlusion: cannot load Shaders/RTGI/CORTAO/OccluderLookup.dds ({:08X})", static_cast<std::uint32_t>(result));
	}
	const uint blocks = DivideRoundUp(width, kBlock) * DivideRoundUp(height, kBlock);
	blockPixels = MakeBuffer<uint>(blocks * 2, "RTGI::BlockPixels");
	struct BlockSample  // Mirrors Screen.hlsli
	{
		float3 root;
		uint normal;
		float3 position;
		float3 slope[3];
	};
	blockSamples = MakeBuffer<BlockSample>(blocks * 2, "RTGI::BlockSamples");
	missedPixels = MakeBuffer<uint>(width * height, "RTGI::MissedPixels");

	missedArguments = MakeArguments(kArguments, "RTGI::MissedArguments");
	areaArguments = MakeArguments(kAreaPasses * kArguments, "RTGI::AreaArguments");
	// Mirrors MirrorRays.hlsli: the areas come first, then the tiles, then the rays
	mirrorAreas = MakeBuffer<uint>((2 + kMirrorLayers) * areasX * areasY, "RTGI::MirrorAreas");
	// Copy of the game's sky cube map with a full mip chain, for prefiltering
	auto& reflections = globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	D3D11_TEXTURE2D_DESC sky{};
	REX::W32::AsReal(reflections.texture)->GetDesc(&sky);
	D3D11_SHADER_RESOURCE_VIEW_DESC skySrv{};
	REX::W32::AsReal(reflections.SRV)->GetDesc(&skySrv);
	sky.MipLevels = 0;
	sky.Usage = D3D11_USAGE_DEFAULT;
	sky.CPUAccessFlags = 0;
	sky.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	sky.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS;
	skyTexture = std::make_unique<Texture2D>(sky, "RTGI::Sky");
	skySrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
	skySrv.TextureCube.MostDetailedMip = 0;
	skySrv.TextureCube.MipLevels = static_cast<UINT>(-1);
	skyTexture->CreateSRV(skySrv);
	skySrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	for (uint face = 0; face < kCubeFaces; ++face) {
		skySrv.Texture2DArray = { 0, static_cast<UINT>(-1), face, 1 };
		DX::ThrowIfFailed(device->CreateShaderResourceView(skyTexture->resource.get(), &skySrv, skyFaces[face].put()));
		Util::SetResourceName(skyFaces[face].get(), "RTGI::Sky Face%u SRV", face);
	}

	constexpr float kBlack[4]{};
	filteredSky = MakeCube(sky.Width, kCubeMips, "RTGI::FilteredSky");
	farFieldTexture = MakeCube(kFarFieldSide, kCubeMips, "RTGI::FarField");
	volumeLight = MakeVolume(kVolume, DXGI_FORMAT_R16G16B16A16_FLOAT, "RTGI::VolumeLight");
	for (uint mip = 0; mip < kCubeMips; ++mip) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uav.Texture2DArray.MipSlice = mip;
		uav.Texture2DArray.ArraySize = kCubeFaces;
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(filteredSky->resource.get(), &uav, filteredSkyMips[mip].put()));
		Util::SetResourceName(filteredSkyMips[mip].get(), "RTGI::FilteredSky Mip%u UAV", mip);
		// A save that loads indoors has no sky to filter
		globals::d3d::context->ClearUnorderedAccessViewFloat(filteredSkyMips[mip].get(), kBlack);
	}

	for (const auto* texture : { &irradianceAtlas, &distanceAtlas, &radianceAtlas, &skyAtlas, &irradianceTexture, &mirrorDepth, &mirrorSamples, &mirrorPixels, &smoothPixels, &blurredRows, &mirrorRest, &tracedMirrors, &tracedPixels, &waterWaves, &waterRanges, &rawOcclusionTexture, &occlusionTexture }) {
		fixedBytes += Util::ResourceBytes((*texture)->resource.get());
		// Read and written every frame. Where video memory runs out, the game's textures give way first
		(*texture)->resource->SetEvictionPriority(DXGI_RESOURCE_PRIORITY_HIGH);
	}
	for (const auto* buffer : { &rays, &rayCells, &shownRays, &cacheSlots, &cacheFree, &cacheDirect, &cacheIndirect, &cacheState, &cacheUpdates, &cacheLit, &blockPixels, &blockSamples, &missedPixels, &mirrorAreas, &tracedTiles, &probeHarmonics, &harmonicLobes, &harmonicSolution })
		fixedBytes += Util::ResourceBytes(ResourceOf((*buffer)->SRV()).get());
	for (const auto* textures : { &blurredMirrors, &mirrorReach, &mirrorTrend })
		for (const auto& texture : *textures)
			fixedBytes += Util::ResourceBytes(texture->resource.get());
	fixedBytes += Util::ResourceBytes(probeTable->resource.get()) + Util::ResourceBytes(packedDepth->resource.get());

	if (!tracker)
		tracker = new RTGIScene::SceneTracker();
}

namespace
{
	// Gives up the old scene before the game loads the next one
	class LoadingScreens final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		explicit LoadingScreens(RTGIScene::SceneTracker& a_tracker) :
			tracker(a_tracker) {}
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME)
				tracker.Leave();
			return RE::BSEventNotifyControl::kContinue;
		}

	private:
		RTGIScene::SceneTracker& tracker;
	};
}

void RTGI::DataLoaded()
{
	if (auto* ui = globals::game::ui; ui && tracker) {
		static LoadingScreens loadingScreens{ *tracker };
		ui->AddEventSink<RE::MenuOpenCloseEvent>(&loadingScreens);
	}
	// Not in SetupResources: the shaders depend on the colour pipeline, which is only chosen after all features are set up
	// The debug views request their own once one is chosen
	for (uint kernel = 0; kernel < kDebug; ++kernel)
		GetShader(static_cast<Kernel>(kernel));
}

void RTGI::ClearShaderCache()
{
	// The file watcher calls this from its own thread
	clearRequested = true;
}

void RTGI::ReleaseShaders()
{
	{
		const std::lock_guard lock(shaderMutex);
		for (auto& shader : shaders) {
			shader.program = shader.finished = nullptr;
			shader.state = ShaderState::kNone;
			++shader.request;
		}
	}
	// The colour pipeline may have changed, which affects the baked colours and the light in the probes
	if (tracker)
		tracker->ForgetColors();
	restartProbes = true;
}

ID3D11ComputeShader* RTGI::GetShader(Kernel a_kernel)
{
	static constexpr std::array<const wchar_t*, kKernelCount> kPaths{
		L"Data\\Shaders\\RTGI\\BakeCS.hlsl",
		L"Data\\Shaders\\RTGI\\BakeCS.hlsl",
		L"Data\\Shaders\\RTGI\\PoseCS.hlsl",
		L"Data\\Shaders\\RTGI\\PoseCS.hlsl",
		L"Data\\Shaders\\RTGI\\ResetProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\PurgeCacheCS.hlsl",
		L"Data\\Shaders\\RTGI\\RequestNearCS.hlsl",
		L"Data\\Shaders\\RTGI\\PlaceProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\ScheduleProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\SettleProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\LightCacheCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpdateCacheCS.hlsl",
		L"Data\\Shaders\\RTGI\\ResolveRaysCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendIrradianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendDistanceCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlendRadianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\FitRadianceCS.hlsl",
		L"Data\\Shaders\\RTGI\\MoveProbesCS.hlsl",
		L"Data\\Shaders\\RTGI\\FilterSkyCS.hlsl",
		L"Data\\Shaders\\RTGI\\FarFieldCS.hlsl",
		L"Data\\Shaders\\RTGI\\SelectBlocksCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherBlocksCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpscaleCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherMissedCS.hlsl",
		L"Data\\Shaders\\RTGI\\GatherVolumeCS.hlsl",
		L"Data\\Shaders\\RTGI\\SelectMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\SelectMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\MirrorDepthCS.hlsl",
		L"Data\\Shaders\\RTGI\\FollowMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\FollowMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\TraceMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\FillMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\FillMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlurMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\BlurMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpscaleMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\UpscaleMirrorsCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionPrepassCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionCS.hlsl",
		L"Data\\Shaders\\RTGI\\OcclusionFilterCS.hlsl",
		L"Data\\Shaders\\RTGI\\DebugCS.hlsl",
	};
	auto& shader = shaders[a_kernel];
	const std::lock_guard lock(shaderMutex);
	if (shader.finished)
		shader.program = std::exchange(shader.finished, nullptr);
	if (shader.state == ShaderState::kNone) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (a_kernel == kBakeLandscape)
			defines.push_back({ "LANDSCAPE", "" });
		if (a_kernel == kRefitNodes)
			defines.push_back({ "REFIT", "" });
		if (std::ranges::contains(std::array{ kSelectWater, kFollowWater, kTraceWater, kFillWater, kCompositeWater }, a_kernel))
			defines.push_back({ "WATER", "" });
		if (a_kernel == kBlurMirrorsDown)
			defines.push_back({ "DOWN", "" });
		if (globals::features::ibl.loaded)
			defines.push_back({ "IBL", "" });
		if (globals::features::terrainShadows.loaded)
			defines.push_back({ "TERRAIN_SHADOWS", "" });
		if (globals::features::cloudShadows.loaded)
			defines.push_back({ "CLOUD_SHADOWS", "" });
		if (globals::features::physicalSky.loaded)
			defines.push_back({ "PHYSICAL_SKY", "" });
		if (globals::features::exponentialHeightFog.loaded)
			defines.push_back({ "EXP_HEIGHT_FOG", "" });
		if (a_kernel == kBake && globals::features::hairSpecular.loaded)
			defines.push_back({ "CS_HAIR", "" });
		// Its colour settings change with the time of day, so hits apply them and the bake does not
		if (globals::features::effects11.IsActive() && a_kernel != kBake && a_kernel != kBakeLandscape)
			defines.push_back({ "EFFECTS11", "" });
		shader.state = ShaderState::kCompiling;
		globals::shaderCache->EnqueueComputeShaderCompile(kPaths[a_kernel], "main", std::move(defines), [this, &shader, request = ++shader.request](ID3D11ComputeShader* a_program) {
			winrt::com_ptr<ID3D11ComputeShader> program;
			program.attach(a_program);
			const std::lock_guard guard(shaderMutex);
			if (shader.request != request)
				return;
			shader.state = program ? ShaderState::kReady : ShaderState::kFailed;
			shader.finished = std::move(program);
		});
	}
	return shader.program.get();
}

namespace
{
	constexpr float kSpacing = 1.5625f * kUnitsPerMetre;  // Between the probes of the finest grid
	constexpr float kCellSize = 4096.0f;
	constexpr int kLoadedCells = 5;  // Cells per side that the last grid covers
}

void RTGI::MoveGrids()
{
	// From anywhere in the middle cell, the last grid reaches the end of the loaded ones. Mirrors GRID_REACH in Common.hlsli
	constexpr int kReach = kGridSide / 2 - 2;
	static_assert((kLoadedCells / 2 + 1) * kCellSize <= kReach * kSpacing * (1u << (kGrids - 1)));
	const auto eye = Util::GetEyePosition();
	gridEye = { eye.x, eye.y, eye.z };
	const auto at = [&](float a_spacing) { return DirectX::XMINT3(FloorDivide(eye.x, a_spacing), FloorDivide(eye.y, a_spacing), FloorDivide(eye.z, a_spacing)); };
	for (uint grid = 0; grid < kGrids; ++grid) {
		constexpr int kBefore = kGridSide / 2 - 1;
		const auto cell = at(kSpacing * static_cast<float>(1u << grid));
		gridBases[grid] = { cell.x - kBefore, cell.y - kBefore, cell.z - kBefore, 0 };
	}
	const auto cell = at(kSpacing);
	nearCorner = { cell.x + 1 - kNearCounts.x / 2, cell.y + 1 - kNearCounts.y / 2, cell.z + 1 - kNearCounts.z / 2 };
}

bool RTGI::LightLeapt()
{
	constexpr float kLeap = 0.25f, kDay = 24.0f;  // Hours
	bool leapt = false;
	if (const auto* calendar = RE::Calendar::GetSingleton()) {
		const float hour = calendar->GetHour();
		const float difference = std::abs(hour - std::exchange(lastHour, hour)), passed = std::min(difference, kDay - difference);
		leapt = passed > kLeap;
		// At dusk the light falls to a hundredth within an hour, and what is stored should be right to about a third. With
		// the game's usual timescale that hardly matters
		constexpr float kFadePerHour = 20.0f, kSmoothing = 0.25f;  // Seconds
		const float fade = leapt || !HasSky() ? 0.0f : kFadePerHour * passed / std::max(RE::BSTimer::GetSingleton()->realTimeDelta, 1e-3f);
		lightFade = std::lerp(lightFade, fade, std::min(FrameTime() / kSmoothing, 1.0f));
	}
	// Natural weather changes fade in slowly, which the probes follow by themselves
	if (const auto* sky = globals::game::sky) {
		constexpr float kSet = 0.5f;
		leapt |= std::exchange(lastWeather, sky->currentWeather) != sky->currentWeather && sky->currentWeatherPct > kSet;
	}
	return leapt;
}

void RTGI::Schedule()
{
	++probeFrame;
	CountSeconds(FrameTime());
	restart = 0;
	// The light of the directional lamp of interiors is part of the probes' light
	const uint sun = InteriorSun();
	const bool relit = std::exchange(interiorSun, sun) != sun;
	if (LightLeapt() || relit)
		restart = kRestartLight;
	// Whether a miss counts as sky depends on kHideSky
	const bool open = HasSky(), skyChanged = std::exchange(hadSky, open) != open, requested = restartProbes.exchange(false);
	if (tracker->TakeDiscontinuity() || requested || skyChanged) {
		probesStale = true;
		sceneSettled = false;
	}
	// The table wraps around, so after a jump it has probes of other places. A turn releases them, and the next one adds those that are missing
	constexpr float kJump = 2.0f * kSpacing;  // After less, such probes are only at the edge of a grid, where the next one takes over
	constexpr uint kJumpTurns = 2;
	const float3 before = gridEye;
	MoveGrids();
	jumpTurns = float3::Distance(before, gridEye) > kJump ? kJumpTurns : jumpTurns - (jumpTurns ? 1 : 0);
	// Traces everything again once the scene is complete, as earlier rays missed geometry that was still loading
	if (!sceneSettled && tracker->Settled()) {
		sceneSettled = true;
		restart = kRestartScene;
	}
	// What starts over during a flash of lightning takes the light in, so it starts over once more when the game's cube map no longer shows it
	Flashes();
	const bool flashes = flashFrame && globals::state->frameCount - flashFrame <= kCubeFaces;
	if (restart || probesStale || (wholeSky && flashes))
		flashStale = flashes;
	else if (!flashes && std::exchange(flashStale, false))
		restart = kRestartLight;
	if (restart || probesStale)
		wholeSky = kWholeSkyFrames;
	const auto wait = [](std::initializer_list<const char*> a_passes) {
		for (const char* pass : a_passes)
			globals::profiler->MarkPassSkipped(pass);
	};
	// What an interrupted turn has traced is outdated. The next frame begins a new one
	wholeTurn = restart || probesStale || jumpTurns;
	phase = wholeTurn ? kStoring : static_cast<Phase>((phase + 1) % kPhases);
	sinceTurn += FrameTime();
	if (Does(kTracing)) {
		++turn;
		turnTime = std::exchange(sinceTurn, 0.0f);
	} else {
		wait({ "RTGI::PlaceProbes", "RTGI::ScheduleProbes", "RTGI::PurgeCache", "RTGI::SettleProbes", "RTGI::TraceProbes" });
	}
	if (!Does(kLighting))
		wait({ "RTGI::LightCache", "RTGI::UpdateCache", "RTGI::ResolveRays" });
	if (!Does(kStoring))
		wait({ "RTGI::BlendIrradiance", "RTGI::BlendDistance", "RTGI::BlendRadiance", "RTGI::FitRadiance", "RTGI::MoveProbes" });
}

bool RTGI::Flashes()
{
	// The game adds its own flash to the sunlight and to the lowest layer of clouds. In interiors it does not count it down
	const auto& physicalSky = globals::features::physicalSky;
	const auto* sky = globals::game::sky;
	if ((sky && sky->flash > 0.0f && !Util::IsInterior()) || (physicalSky.loaded && physicalSky.lightning.FlashedWithin(0)))
		flashFrame = globals::state->frameCount;
	return flashFrame && globals::state->frameCount - flashFrame <= 1;
}

bool RTGI::KeepsSky()
{
	// The game's cube map shows a flash until all its faces are drawn again
	Flashes();
	return !wholeSky && flashFrame && globals::state->frameCount - flashFrame <= kCubeFaces;
}

void RTGI::UpdateSky()
{
	if (KeepsSky())
		return;
	// The sky changes slowly, so each frame takes over one face. The work is the same in every frame that way
	auto* context = globals::d3d::context;
	auto& reflections = globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	auto* source = REX::W32::AsReal(reflections.texture);
	D3D11_TEXTURE2D_DESC from{}, to{};
	source->GetDesc(&from);
	skyTexture->resource->GetDesc(&to);
	globals::profiler->BeginPass("RTGI::CopySky");
	for (uint face = 0; face < kCubeFaces; ++face) {
		if (!wholeSky && face != skyFace)
			continue;
		context->CopySubresourceRegion(skyTexture->resource.get(), D3D11CalcSubresource(0, face, to.MipLevels), 0, 0, 0, source, D3D11CalcSubresource(0, face, from.MipLevels), nullptr);
		context->GenerateMips(skyFaces[face].get());
	}
	globals::profiler->EndPass();
}

void RTGI::PlaceLights(std::span<const RTGIScene::LightGrid::Sphere> a_lights)
{
	// As on screen, a light that is limited to rooms and portals only reaches the objects in them. Element 0 stands for
	// objects without a room
	std::array<std::uint8_t, RTGIScene::LightGrid::kRooms> rooms;
	rooms.fill(0xFF);
	if (tracker) {
		const auto& listed = globals::features::lightLimitFix.roomNodes;
		std::size_t index = 0;
		for (const auto* room : tracker->Rooms()) {
			++index;
			if (const auto it = listed.find(const_cast<RE::NiNode*>(room)); it != listed.end())
				rooms[index] = it->second;
		}
	}
	const auto words = lightGrid.Place(a_lights, rooms);
	lightCells->UpdatePartial(words.data(), words.size_bytes());
}

float RTGI::FrameTime()
{
	constexpr float kLongest = 0.1f;
	return std::clamp(RE::BSTimer::GetSingleton()->realTimeDelta, 0.0f, kLongest);
}

void RTGI::CountSeconds(float a_passed)
{
	cacheTime += static_cast<uint>(std::lround(a_passed * kCacheClock));
	secondTime += a_passed;
	if (secondTime >= 1.0f) {
		secondTime -= 1.0f;
		secondFrames[second++ % kCacheSeconds] = static_cast<uint>(probeFrame);
	}
}

void RTGI::UpdateConstants()
{
	const auto& screen = *globals::game::graphicsState;
	const auto size = Util::ConvertToDynamic({ static_cast<float>(screen.screenWidth), static_cast<float>(screen.screenHeight) }, true);
	Constants data{};
	data.gridEye = gridEye;
	data.spacing = kSpacing;
	data.gridBases = gridBases;
	data.frame = static_cast<uint>(probeFrame);
	data.restart = restart;
	data.dimensions = { static_cast<uint>(std::ceil(size.x)), static_cast<uint>(std::ceil(size.y)) };
	data.blocksX = DivideRoundUp(data.dimensions.x, kBlock);
	renderSize = { data.dimensions.x, data.dimensions.y };
	data.hysteresis = settings.Hysteresis;
	data.frameTime = FrameTime();
	data.cacheTime = cacheTime;
	data.oldestCacheUse = secondFrames[second % kCacheSeconds];
	data.oldestProbeUse = secondFrames[(second + kCacheSeconds - kProbeSeconds) % kCacheSeconds];
	data.skyFace = wholeSky ? 0 : skyFace;
	static const auto* effectsWeight = RE::GetINISetting("fAlphaWeight:Display");
	data.effectsWeight = effectsWeight ? effectsWeight->GetFloat() : 0.0f;
	// Up to twice as many while the time of day runs fast, as after a jump
	constexpr float kSlowFade = 0.25f;
	data.updateBudget = turnTime * static_cast<float>(settings.UpdatesPerSecond) * (1.0f + std::clamp(lightFade - kSlowFade, 0.0f, 1.0f));
	data.turnTime = turnTime;
	data.turn = turn;
	data.reflections = settings.Reflections;
	data.lightFade = lightFade;
	if (const auto& light = State::GetSharedData().DirLightColor; !Flashes() || sunLight == float3{})
		sunLight = { light.x, light.y, light.z };
	data.sunLight = sunLight;
	data.nearCorner = nearCorner;
	data.normalBias = settings.NormalBias * kUnitsPerMetre;
	data.viewBias = settings.ViewBias * kUnitsPerMetre;
	data.minFrontfaceDistance = settings.SurfaceDistance * kUnitsPerMetre;
	data.skyScale = settings.SkyIntensity;
	data.multiBounce = settings.MultiBounce;
	data.debugView = settings.DebugView;
	data.skylightLeaking = settings.SkylightLeaking;
	data.bounceExponent = 1.0f / settings.DiffuseBoost;
	data.sunMode = InteriorSun();
	data.gameLight = !settings.DiffuseLight;
	const auto rain = RE::Precipitation::GetDirection();
	data.rainSource = { -rain.x, -rain.y, -rain.z };
	// Without a valid direction, rain falls straight down
	if (!(data.rainSource.z > 0.0f))
		data.rainSource = { 0.0f, 0.0f, 1.0f };
	data.rainSource.Normalize();
	constantBuffer->Update(data);
}

void RTGI::BindFrame()
{
	auto* context = globals::d3d::context;
	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	BindSharedConstants();
	ID3D11Buffer* camera = worldCamera.get();
	context->CSSetConstantBuffers(12, 1, &camera);
	ID3D11SamplerState* sampler = clampSampler.get();
	context->CSSetSamplers(0, 1, &sampler);

	const auto scene = tracker->Views();
	const auto& lights = globals::features::lightLimitFix;
	const auto& ibl = globals::features::ibl;
	auto* sunMaps = globals::deferred->GetDirectionalShadowMap();
	const auto [lightMaps, lightMapPlaces] = globals::features::viewAtmosphere.PrepareLocalShadows(lights.loaded && lights.lights);
	context->CSSetConstantBuffers(1, 1, &lightMapPlaces);
	const std::array<ID3D11ShaderResourceView*, kSceneViews> views{
		scene[0], scene[1], scene[2], scene[3], scene[4],
		irradianceAtlas->srv.get(), distanceAtlas->srv.get(), probeInfo->SRV(), probeOffset->SRV(),
		lights.loaded && lights.lights ? lights.lights->srv.get() : nullptr,
		skyTexture->srv.get(),
		traceList->SRV(),
		Util::GetCurrentSceneDepthSRV(false),
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS].SRV),
		irradianceTexture->srv.get(),
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[ALBEDO].SRV),
		REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[MASKS2].SRV),
		occlusionTexture->srv.get(),
		nullptr,  // t18 and t22 are only for FitRadianceCS
		filteredSky->srv.get(),
		ibl.loaded ? ibl.envIBLTexture->srv.get() : nullptr,
		ibl.loaded ? ibl.skyIBLTexture->srv.get() : nullptr,
		nullptr,
		scene[5],
		lightCells->SRV(),
		nullptr,  // t25 is bound by CloudShadows::BindOcclusion below
		sunMaps,
		sunMaps ? globals::deferred->directionalShadowLights->srv.get() : nullptr,
		lightMaps,
		probeCell->SRV(),
		probeTable->srv.get()
	};
	context->CSSetShaderResources(0, kSceneViews, views.data());
	auto* directions = rayDirections->SRV();
	context->CSSetShaderResources(kRayDirectionsView, 1, &directions);
	auto* harmonics = probeHarmonics->SRV();
	context->CSSetShaderResources(kHarmonicsView, 1, &harmonics);
	// Light Limit Fix's cached shadow maps
	const bool keptMaps = lights.loaded && lights.IsLocalShadowCacheActive() && lights.localShadowBuffer;
	const std::array<ID3D11ShaderResourceView*, 2> kept{ keptMaps ? lights.localShadowBuffer->srv.get() : nullptr, keptMaps ? lights.localShadowCache->srv.get() : nullptr };
	context->CSSetShaderResources(kKeptShadowView, static_cast<UINT>(kept.size()), kept.data());

	// Shadows and transmittance of the sun
	const auto view = [](const auto& a_texture) { return a_texture ? a_texture->srv.get() : nullptr; };
	const auto& physicalSky = globals::features::physicalSky;
	BindSunShades(view(physicalSky.texDirLightTr), view(physicalSky.texCloudShadowMean), view(physicalSky.texShadowVolume));
	auto* terrain = view(globals::features::terrainShadows.texShadowHeight);
	context->CSSetShaderResources(kTerrainView, 1, &terrain);
	if (globals::features::cloudShadows.loaded)
		globals::features::cloudShadows.BindOcclusion();
	// Fog and air for the rays
	const auto medium = globals::features::viewAtmosphere.ReflectionMedium();
	context->CSSetShaderResources(kReflectionMediumView, static_cast<UINT>(medium.size()), medium.data());
}

void RTGI::Unbind()
{
	auto* context = globals::d3d::context;
	Bind({}, {});
	ReleaseViews();
	// The passes after this one expect the cloud and terrain shadows to stay bound
	if (globals::features::cloudShadows.loaded)
		globals::features::cloudShadows.BindOcclusion();
	const std::array<ID3D11ShaderResourceView*, 2> kept{};
	context->CSSetShaderResources(kKeptShadowView, static_cast<UINT>(kept.size()), kept.data());
	const std::array<ID3D11ShaderResourceView*, 3> noMedium{};
	context->CSSetShaderResources(kReflectionMediumView, static_cast<UINT>(noMedium.size()), noMedium.data());
	globals::features::viewAtmosphere.Bind(true);
	BindSunShades(nullptr, nullptr, nullptr);
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kRayDirectionsView, 1, &none);
	context->CSSetShaderResources(kHarmonicsView, 1, &none);
	ID3D11SamplerState* samplers[2]{};
	context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);
	ID3D11Buffer* constants[2]{};
	context->CSSetConstantBuffers(0, ARRAYSIZE(constants), constants);
	context->CSSetShader(nullptr, nullptr, 0);
}

void RTGI::Run(Kernel a_kernel, const char* a_name, uint a_x, uint a_y, uint a_z)
{
	auto* shader = GetShader(a_kernel);
	if (!shader)
		return;
	auto* context = globals::d3d::context;
	context->CSSetShader(shader, nullptr, 0);
	globals::profiler->BeginPass(a_name);
	context->Dispatch(a_x, a_y, a_z);
	globals::profiler->EndPass();
}

void RTGI::RunIndirect(Kernel a_kernel, const char* a_name, ID3D11Buffer* a_arguments, uint a_offset)
{
	auto* shader = GetShader(a_kernel);
	if (!shader)
		return;
	auto* context = globals::d3d::context;
	context->CSSetShader(shader, nullptr, 0);
	globals::profiler->BeginPass(a_name);
	context->DispatchIndirect(a_arguments, a_offset);
	globals::profiler->EndPass();
}

void RTGI::UpdateProbes()
{
	auto* context = globals::d3d::context;
	const uint zero[4]{};
	constexpr uint kGroup = 64;
	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	if (std::exchange(probesStale, false)) {
		context->ClearUnorderedAccessViewUint(probeTable->uav.get(), zero);
		context->ClearUnorderedAccessViewUint(probeCounts->UAV(), zero);
		// The next place may have the same coordinates, as interiors do
		ClearCache();
		ClearArguments(*requestArguments);
		Bind({}, { probeCell->UAV(), probeInfo->UAV(), freeProbes->UAV() });
		Run(kReset, "RTGI::ResetProbes", kProbes / kGroup);
	}
	// Requests probes for the points around what is on screen, and in a box around the camera
	BindFrame();
	auto* masks = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[MASKS].SRV);
	context->CSSetShaderResources(kMasksView, 1, &masks);
	const auto size = Util::GetScreenDispatchCount(true);
	Bind({}, { blockPixels->UAV(), probeUse->UAV(), requests->UAV(), requestArguments->uav.get(), probeTable->uav.get() });
	Run(kSelectBlocks, "RTGI::SelectBlocks", size.x, size.y);
	ReleaseViews();
	Bind({}, { probeTable->uav.get(), requests->UAV(), requestArguments->uav.get() });
	Run(kRequestNear, "RTGI::RequestNear", kNearCounts.x * kNearCounts.y * kNearCounts.z / kGroup);
	Bind({}, {});
	if (Does(kTracing))
		TraceProbes();
	else
		BindFrame();
	if (Does(kLighting))
		LightCache();
	if (Does(kStoring))
		StoreProbes();
}

void RTGI::TraceProbes()
{
	auto* context = globals::d3d::context;
	constexpr uint kGroup = 64;
	// If the last turn was interrupted before its cells were lit, no ray could list them again
	if (cellsListed)
		UpdateCache();
	const uint set = turn % 2 * kCounters * sizeof(uint);
	const D3D11_BOX counters{ set, 0, 0, set + kCounters * static_cast<uint>(sizeof(uint)), 1, 1 };
	constexpr std::array<uint, kCounters> kNoCounts{};
	context->UpdateSubresource(ResourceOf(probeCounts->UAV()).get(), 0, &counters, kNoCounts.data(), 0, 0);
	// Assigns probes to the points that the screen and the box around the camera have requested since the last turn
	Bind({ requests->SRV(), requestArguments->srv.get() }, { probeTable->uav.get(), probeCell->UAV(), probeInfo->UAV(), probeOffset->UAV(), probeUse->UAV(), probeAge->UAV(), freeProbes->UAV(), probeCounts->UAV() });
	RunIndirect(kPlace, "RTGI::PlaceProbes", requestArguments->resource.get());

	// Selects the probes to trace
	constexpr std::array<uint, kTraceArguments> kNone{ 0, 1, 1, 0, 1, 1 };
	context->UpdateSubresource(traceArguments->resource.get(), 0, nullptr, kNone.data(), 0, 0);
	Bind({ nullptr, nullptr }, {});
	Bind({ probeUse->SRV() }, { probeTable->uav.get(), probeCell->UAV(), probeInfo->UAV(), probeAge->UAV(), freeProbes->UAV(), traceList->UAV(), traceArguments->uav.get(), probeCounts->UAV() });
	Run(kSchedule, "RTGI::ScheduleProbes", kProbes / kGroup);
	Bind({ nullptr, nullptr }, {});
	ClearArguments(*requestArguments);

	Bind({}, { cacheSlots->UAV(), cacheState->UAV(), probeCounts->UAV(), cacheFree->UAV() });
	Run(kPurgeCache, "RTGI::PurgeCache", kCacheBuckets / kGroup / (restart ? 1 : kPurgeTurns));

	BindFrame();
	Bind({}, { probeOffset->UAV(), probeInfo->UAV() });
	RunIndirect(kSettle, "RTGI::SettleProbes", traceArguments->resource.get(), kPerProbe);
	Bind({}, {});
	const std::array placed{ probeInfo->SRV(), probeOffset->SRV() };
	context->CSSetShaderResources(kProbeInfoView, static_cast<UINT>(placed.size()), placed.data());
	constexpr std::array<uint, 2 * kArguments> kNoUpdates{ 0, 1, 1, 0, 0, 1, 1, 0 };
	context->UpdateSubresource(cacheArguments->resource.get(), 0, nullptr, kNoUpdates.data(), 0, 0);
	Bind({}, { rays->UAV(), rayCells->UAV(), cacheSlots->UAV(), cacheFree->UAV(), cacheLit->UAV(), cacheUpdates->UAV(), cacheArguments->uav.get(), shownRays->UAV() });
	ID3D11ShaderResourceView* state = cacheState->SRV();
	context->CSSetShaderResources(kCacheView, 1, &state);
	RunIndirect(kTrace, "RTGI::TraceProbes", traceArguments->resource.get());
	cellsListed = true;
	state = nullptr;
	context->CSSetShaderResources(kCacheView, 1, &state);
	Bind({}, {});
}

void RTGI::StoreProbes()
{
	auto* context = globals::d3d::context;
	ReleaseViews();
	Bind({ traceList->SRV(), rays->SRV(), probeInfo->SRV(), probeAge->SRV(), shownRays->SRV() }, { irradianceAtlas->uav.get() });
	RunIndirect(kBlendIrradiance, "RTGI::BlendIrradiance", traceArguments->resource.get(), kPerProbe);
	Bind({}, { distanceAtlas->uav.get() });
	RunIndirect(kBlendDistance, "RTGI::BlendDistance", traceArguments->resource.get(), kPerProbe);
	Bind({}, { radianceAtlas->uav.get(), skyAtlas->uav.get() });
	RunIndirect(kBlendRadiance, "RTGI::BlendRadiance", traceArguments->resource.get(), kPerProbe);
	{
		const auto maps = [&](ID3D11ShaderResourceView* a_radiance, ID3D11ShaderResourceView* a_sky) {
			context->CSSetShaderResources(kRadianceView, 1, &a_radiance);
			context->CSSetShaderResources(kSkyShareView, 1, &a_sky);
		};
		ID3D11ShaderResourceView* none = nullptr;
		context->CSSetShaderResources(kHarmonicsView, 1, &none);
		Bind({ traceList->SRV(), harmonicLobes->SRV(), probeInfo->SRV(), harmonicSolution->SRV() }, { probeHarmonics->UAV() });
		maps(radianceAtlas->srv.get(), skyAtlas->srv.get());
		RunIndirect(kFitRadiance, "RTGI::FitRadiance", traceArguments->resource.get(), kPerProbe);
		Bind({}, {});
		maps(nullptr, nullptr);
	}
	Bind({ traceList->SRV(), rays->SRV(), nullptr, nullptr }, { probeInfo->UAV(), probeOffset->UAV(), probeAge->UAV() });
	RunIndirect(kMove, "RTGI::MoveProbes", traceArguments->resource.get(), kPerProbe);
	Bind({ nullptr, nullptr }, {});
}

void RTGI::ClearCache()
{
	auto* context = globals::d3d::context;
	constexpr uint kNothing[4]{};
	context->ClearUnorderedAccessViewUint(cacheSlots->UAV(), kNothing);
	context->ClearUnorderedAccessViewUint(cacheState->UAV(), kNothing);
	std::vector<uint> free(kCacheTiles + 1);
	free[0] = kCacheTiles;
	std::iota(free.begin() + 1, free.end(), 0u);
	context->UpdateSubresource(ResourceOf(cacheFree->UAV()).get(), 0, nullptr, free.data(), 0, 0);
}

void RTGI::UpdateCache()
{
	Bind({ cacheLit->SRV(), cacheArguments->srv.get() }, { cacheIndirect->UAV(), cacheState->UAV(), cacheSlots->UAV() });
	RunIndirect(kUpdateCache, "RTGI::UpdateCache", cacheArguments->resource.get(), kArguments * sizeof(uint));
	Bind({ nullptr, nullptr }, {});
	cellsListed = false;
}

void RTGI::LightCache()
{
	// The probes' rays have listed the cells to light
	auto* context = globals::d3d::context;
	const auto bind = [&](uint a_slot, ID3D11ShaderResourceView* a_view) { context->CSSetShaderResources(a_slot, 1, &a_view); };
	Bind({}, { cacheDirect->UAV(), cacheIndirect->UAV(), cacheState->UAV() });
	bind(kListView, cacheUpdates->SRV());
	bind(kIrradianceView, cacheArguments->srv.get());
	bind(kCacheView, cacheSlots->SRV());
	RunIndirect(kLightCache, "RTGI::LightCache", cacheArguments->resource.get());

	auto* scene = tracker->Views()[0];
	auto* instances = tracker->Views()[1];
	bind(kIrradianceView, nullptr);
	bind(kCacheView, nullptr);
	UpdateCache();

	Bind({ scene, instances }, { rays->UAV(), shownRays->UAV() });
	bind(kListView, rayCells->SRV());
	const std::array light{ cacheSlots->SRV(), cacheDirect->SRV(), cacheIndirect->SRV(), cacheState->SRV() };
	context->CSSetShaderResources(kCacheView, static_cast<UINT>(light.size()), light.data());
	RunIndirect(kResolveRays, "RTGI::ResolveRays", traceArguments->resource.get());
	bind(kListView, traceList->SRV());
	const std::array<ID3D11ShaderResourceView*, light.size()> none{};
	context->CSSetShaderResources(kCacheView, static_cast<UINT>(none.size()), none.data());
	Bind({}, {});
}

void RTGI::FilterSky()
{
	auto* context = globals::d3d::context;
	BindFrame();
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kFilteredSkyView, 1, &none);
	constexpr uint kGroup = 8;
	D3D11_TEXTURE2D_DESC sky{};
	filteredSky->resource->GetDesc(&sky);
	if (auto* shader = GetShader(kFilterSky)) {
		// The face that UpdateSky has copied, see SkyFace
		const uint faces = wholeSky ? kCubeFaces : 1;
		wholeSky -= wholeSky ? 1 : 0;
		skyFace = (skyFace + 1) % kCubeFaces;
		context->CSSetShader(shader, nullptr, 0);
		globals::profiler->BeginPass("RTGI::FilterSky");
		for (uint mip = 0; mip < kCubeMips; ++mip) {
			const uint groups = DivideRoundUp(std::max(sky.Width >> mip, 1u), kGroup);
			Bind({}, { filteredSkyMips[mip].get() });
			context->Dispatch(groups, groups, faces);
		}
		globals::profiler->EndPass();
	}
	// The passes after this one stand its light in for probes that have none yet
	Bind({}, {});
	auto* filtered = filteredSky->srv.get();
	context->CSSetShaderResources(kFilteredSkyView, 1, &filtered);
}

void RTGI::UpdateFarField()
{
	// One face per turn of the probes, whose light it shows, see FarFieldCS.hlsl. The light around the camera changes slowly
	const bool whole = std::exchange(wholeFarField, false) || wholeTurn;
	if (!whole && phase != kStoring) {
		globals::profiler->MarkPassSkipped("RTGI::FarField");
		return;
	}
	constexpr uint kGroup = 8;
	Bind({}, { farFieldTexture->uav.get() });
	Run(kFarField, "RTGI::FarField", kFarFieldSide / kGroup, kFarFieldSide / kGroup, whole ? kCubeFaces : 1);
	Bind({}, {});
	globals::d3d::context->GenerateMips(farFieldTexture->srv.get());
}

void RTGI::GatherScreen()
{
	// The caller has bound the frame's views, see DrawIrradiance
	auto* context = globals::d3d::context;
	ID3D11ShaderResourceView* none = nullptr;
	context->CSSetShaderResources(kIrradianceView, 1, &none);
	auto* masks = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[MASKS].SRV);
	context->CSSetShaderResources(kMasksView, 1, &masks);
	auto* farField = farFieldTexture->srv.get();
	context->CSSetShaderResources(kForwardFarFieldView, 1, &farField);
	const auto size = Util::GetScreenDispatchCount(true);
	constexpr uint kGatherGroup = 64;
	if (settings.DiffuseLight) {
		Bind({ blockPixels->SRV() }, { blockSamples->UAV() });
		Run(kGatherBlocks, "RTGI::GatherBlocks", DivideRoundUp(size.x * size.y * 2, kGatherGroup));
		ClearArguments(*missedArguments);
		Bind({ blockSamples->SRV() }, { irradianceTexture->uav.get(), missedArguments->uav.get(), missedPixels->UAV() });
		Run(kUpscale, "RTGI::Upscale", size.x, size.y);
		Bind({ missedPixels->SRV(), missedArguments->srv.get() }, { irradianceTexture->uav.get(), probeUse->UAV(), requests->UAV(), requestArguments->uav.get(), probeTable->uav.get() });
		RunIndirect(kGatherMissed, "RTGI::GatherMissed", missedArguments->resource.get());
		// It has written the table, which the next pass reads
		auto* table = probeTable->srv.get();
		Bind({}, {});
		context->CSSetShaderResources(kTableView, 1, &table);
		// Most effects, particles and water are drawn after this with the camera of this frame, see KeepCamera
		const auto& camera = globals::game::frameBufferCached.GetCameraViewProj();
		constexpr std::array kRows{ 0, 1, 3 };
		for (std::size_t i = 0; i < kRows.size(); ++i)
			volumeClip[i] = float4(camera.m[kRows[i]]);
		constexpr uint kColumns = 2;
		Bind({}, { volumeLight->uav.get() });
		Run(kGatherVolume, "RTGI::GatherVolume", kVolume.x / kColumns, kVolume.y);
		Bind({}, {});
	} else if (settings.DebugView) {  // Only the debug view reads it then
		const float black[4]{};
		context->ClearUnorderedAccessViewFloat(irradianceTexture->uav.get(), black);
	}
}

bool RTGI::FollowsLoose() const
{
	return (settings.Reflections && settings.ReflectLoose) || settings.DebugView == kDebugLoose;
}

bool RTGI::CanReflect(bool a_water)
{
	if (!settings.Reflections)
		return false;
	// All are requested at once. A pass that is missing would leave the others with old input
	const std::array needed{ GetShader(a_water ? kSelectWater : kSelectMirrors), GetShader(kMirrorDepth), GetShader(a_water ? kFollowWater : kFollowMirrors), GetShader(a_water ? kTraceWater : kTraceMirrors), GetShader(a_water ? kFillWater : kFillMirrors), GetShader(a_water ? kCompositeWater : kUpscaleMirrors) };
	const bool blurs = a_water || (GetShader(kBlurMirrors) && GetShader(kBlurMirrorsDown));
	return blurs && !std::ranges::contains(needed, nullptr);
}

void RTGI::Reflect(bool a_water)
{
	auto* context = globals::d3d::context;
	const auto size = Util::GetScreenDispatchCount(true);
	constexpr uint kGroupsMerged = 2;  // The first two passes cover 16x16 pixels per group
	const uint x = DivideRoundUp(size.x, kGroupsMerged), y = DivideRoundUp(size.y, kGroupsMerged);
	const auto bind = [&](uint a_slot, ID3D11ShaderResourceView* a_view) { context->CSSetShaderResources(a_slot, 1, &a_view); };
	bind(kIrradianceView, nullptr);
	bind(kForwardFarFieldView, farFieldTexture->srv.get());

	const std::array<ID3D11ShaderResourceView*, 2> noAreas{}, areas{ mirrorAreas->SRV(), areaArguments->srv.get() };
	const auto bindAreas = [&](const auto& a_views) { context->CSSetShaderResources(kMirrorAreasView, static_cast<UINT>(a_views.size()), a_views.data()); };
	bindAreas(noAreas);
	// No groups yet. The last value is what the first becomes for the whole screen
	const std::array<uint, kAreaPasses * kArguments> start{ 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, y, 1, x };
	context->UpdateSubresource(areaArguments->resource.get(), 0, nullptr, start.data(), 0, 0);
	Bind({}, { mirrorAreas->UAV(), areaArguments->uav.get(), a_water ? nullptr : mirrorPixels->uav.get() });
	Run(a_water ? kSelectWater : kSelectMirrors, a_water ? "RTGI::SelectWater" : "RTGI::SelectMirrors", size.x, size.y);
	const auto runAreas = [&](Kernel a_kernel, const char* a_name, uint a_pass) { RunIndirect(a_kernel, a_name, areaArguments->resource.get(), a_pass * kArguments * sizeof(uint)); };
	enum : uint
	{
		kPerTile,
		kPerRay,
		kPerArea,
		kPerScreen
	};
	// What the areas without reflections contain, for those beside them
	constexpr float noMirror[4]{ 0.0f, 0.0f, 0.0f, -1.0f };  // Mirrors NO_MIRROR in MirrorRays.hlsli
	context->ClearUnorderedAccessViewFloat(mirrorSamples->uav.get(), noMirror);
	if (a_water) {
		constexpr float noRange[4]{};
		context->ClearUnorderedAccessViewFloat(waterRanges->uav.get(), noRange);
	} else {
		waterTraced = false;
		// The history is only of use if it is that of the last frame, at the same resolution
		const auto frame = globals::state->frameCount;
		if (std::exchange(mirrorFrame, frame) + 1 != frame || globals::state->ShouldResetHistory() || std::exchange(mirrorSize, renderSize) != renderSize)
			context->ClearUnorderedAccessViewFloat(blurredMirrors[mirrorTurn]->uav.get(), noMirror);
		mirrorTurn ^= 1;
		context->ClearUnorderedAccessViewFloat(blurredMirrors[mirrorTurn]->uav.get(), noMirror);
		// Areas without a ray in this frame would keep the distance of an earlier surface
		constexpr float noReach[4]{};
		context->ClearUnorderedAccessViewFloat(mirrorReach[mirrorTurn]->uav.get(), noReach);
	}

	Bind({}, { mirrorDepth->uav.get(), mirrorDepthMips[0].get(), mirrorDepthMips[1].get(), mirrorDepthMips[2].get(), mirrorDepthMips[3].get() });
	bindAreas(areas);
	runAreas(kMirrorDepth, a_water ? "RTGI::WaterDepth" : "RTGI::MirrorDepth", kPerScreen);

	constexpr uint kNone[4]{};
	context->ClearUnorderedAccessViewUint(tracedPixels->uav.get(), kNone);
	context->ClearUnorderedAccessViewFloat(tracedMirrors->uav.get(), noMirror);
	ClearArguments(*mirrorArguments);
	auto* ranges = a_water ? waterRanges->uav.get() : nullptr;
	Bind({}, { mirrorSamples->uav.get(), mirrorRest->uav.get(), tracedPixels->uav.get(), tracedTiles->UAV(), mirrorArguments->uav.get(), a_water ? ranges : smoothPixels->uav.get() });
	if (!a_water)
		bind(kMirrorPixelsView, mirrorPixels->srv.get());
	bind(kIrradianceView, mirrorDepth->srv.get());
	bind(kListView, REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA].SRV));
	if (!a_water) {
		bind(kCacheView, blurredMirrors[mirrorTurn ^ 1]->srv.get());
		bind(kCacheView + 1, mirrorReach[mirrorTurn ^ 1]->srv.get());
	}
	runAreas(a_water ? kFollowWater : kFollowMirrors, a_water ? "RTGI::FollowWater" : "RTGI::FollowMirrors", kPerRay);

	Bind({}, {});
	if (!a_water)
		bind(kMirrorPixelsView, smoothPixels->srv.get());
	const auto scene = tracker->Views();
	Bind({ scene[0], scene[1] }, { tracedMirrors->uav.get(), tracedPixels->uav.get() });
	bind(kListView, tracedTiles->SRV());
	bind(kIrradianceView, mirrorArguments->srv.get());
	bind(kColorView, mirrorRest->srv.get());
	const std::array cache{ cacheSlots->SRV(), cacheDirect->SRV(), cacheIndirect->SRV(), cacheState->SRV() };
	context->CSSetShaderResources(kCacheView, static_cast<UINT>(cache.size()), cache.data());
	RunIndirect(a_water ? kTraceWater : kTraceMirrors, a_water ? "RTGI::TraceWater" : "RTGI::TraceMirrors", mirrorArguments->resource.get());
	const std::array<ID3D11ShaderResourceView*, cache.size()> noCache{};
	context->CSSetShaderResources(kCacheView, static_cast<UINT>(noCache.size()), noCache.data());
	Bind({}, {});
	Bind({}, { mirrorSamples->uav.get(), ranges });
	bind(kListView, tracedMirrors->srv.get());
	bind(kIrradianceView, tracedPixels->srv.get());
	runAreas(a_water ? kFillWater : kFillMirrors, a_water ? "RTGI::FillWater" : "RTGI::FillMirrors", kPerRay);
	bind(kListView, nullptr);
	Bind({}, {});

	bind(kIrradianceView, nullptr);
	if (!a_water) {
		Bind({}, { blurredRows->uav.get() });
		context->ClearUnorderedAccessViewFloat(blurredRows->uav.get(), noMirror);
		bind(kIrradianceView, mirrorSamples->srv.get());
		runAreas(kBlurMirrors, "RTGI::BlurMirrors", kPerArea);
		Bind({}, { blurredMirrors[mirrorTurn]->uav.get(), mirrorReach[mirrorTurn]->uav.get(), mirrorTrend[mirrorTurn]->uav.get() });
		bind(kIrradianceView, blurredRows->srv.get());
		bind(kCacheView, blurredMirrors[mirrorTurn ^ 1]->srv.get());
		bind(kCacheView + 1, mirrorReach[mirrorTurn ^ 1]->srv.get());
		bind(kCacheView + 2, mirrorTrend[mirrorTurn ^ 1]->srv.get());
		bind(kCacheView + 3, REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV));
		runAreas(kBlurMirrorsDown, "RTGI::BlurMirrorsDown", kPerArea);
		bind(kCacheView + 1, nullptr);
		bind(kCacheView + 2, nullptr);
		bind(kCacheView + 3, nullptr);

		bind(kColorView, nullptr);
		Bind({}, { REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].UAV) });
		bind(kIrradianceView, nullptr);
		bind(kListView, blurredMirrors[mirrorTurn]->srv.get());
		bind(kCacheView, mirrorReach[mirrorTurn]->srv.get());
		const auto& sky = globals::features::physicalSky;
		bind(kHazeView, sky.loaded && sky.texApLut ? sky.texApLut->srv.get() : nullptr);
		bind(kCloudHazeView, sky.loaded && sky.texVolTr ? sky.texVolTr->srv.get() : nullptr);
		runAreas(kUpscaleMirrors, "RTGI::UpscaleMirrors", kPerTile);
		bind(kHazeView, nullptr);
		bind(kCloudHazeView, nullptr);
		bind(kCacheView, nullptr);
		bind(kMirrorPixelsView, nullptr);
	}
	bindAreas(noAreas);
	Unbind();
}

void RTGI::ReflectOnSurfaces()
{
	if (!surfacesTraced)
		return;
	const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
	auto* context = globals::d3d::context;
	BindFrame();
	auto *color = REX::W32::AsReal(targets[RE::RENDER_TARGETS::kMAIN].SRV), *reflectance = REX::W32::AsReal(targets[REFLECTANCE].SRV);
	context->CSSetShaderResources(kColorView, 1, &color);
	context->CSSetShaderResources(kReflectorView, 1, &reflectance);
	auto* masks = REX::W32::AsReal(targets[MASKS].SRV);
	context->CSSetShaderResources(kMasksView, 1, &masks);
	Reflect(false);
}

void RTGI::KeepReflectionPass(bool a_needed)
{
	// The game copies bScreenSpaceReflectionEnabled into this object at startup. Mirrors VR_REFLECTIONS_RAY_TRACING_HELPER
	struct ReflectionPass
	{
		RE::ImageSpaceEffect* effects[2];
		bool enabled;
	};
	auto* manager = globals::game::imageSpaceManager;
	auto* pass = manager ? reinterpret_cast<ReflectionPass*>(manager->GetRuntimeData().BSImagespaceShaderReflectionsRayTracing.get()) : nullptr;
	if (!pass)
		return;
	if (a_needed && !pass->enabled)
		pass->enabled = reflectionPassKept = true;
	else if (!a_needed && std::exchange(reflectionPassKept, false))
		pass->enabled = false;
}

void RTGI::ReflectInWater()
{
	// The game runs its reflection pass without any water too
	if (!defersWater)
		return;
	auto* context = globals::d3d::context;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 3> inputs;  // Water mask, colour and depth
	for (UINT i = 0; i < inputs.size(); ++i)
		context->PSGetShaderResources(i, 1, inputs[i].put());
	BindFrame();
	auto *mask = inputs[0].get(), *color = inputs[1].get(), *depth = inputs[2].get();
	context->CSSetShaderResources(kDepthView, 1, &depth);
	context->CSSetShaderResources(kColorView, 1, &color);
	context->CSSetShaderResources(kReflectorView, 1, &mask);
	Reflect(true);
	waterTraced = true;
	// The game's pass then finds no water and adds nothing
	ID3D11ShaderResourceView* none = nullptr;
	context->PSSetShaderResources(0, 1, &none);
}

bool RTGI::DefersReflection(uint a_pixelDescriptor) const
{
	const auto extra = globals::state->permutationData.ExtraShaderDescriptor;
	const bool inWorld = (extra & static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld)) && !(extra & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections));
	using Technique = SIE::ShaderCache::WaterShaderTechniques;
	const uint technique = a_pixelDescriptor >> 11 & 0xF;  // Or the number of lights that the draw adds
	return defersWater && inWorld && (technique == 0 || technique == static_cast<uint>(Technique::Underwater) || technique == static_cast<uint>(Technique::Simple));
}

void RTGI::BindWaterWaves()
{
	auto* context = globals::d3d::context;
	if (!std::exchange(waterDrawn, true)) {
		constexpr float none[4]{};
		context->ClearRenderTargetView(waterWavesTarget.get(), none);
	}
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
	winrt::com_ptr<ID3D11DepthStencilView> depth;
	context->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), depth.put());
	if (targets[0] && targets[1] != waterWavesTarget.get()) {
		auto changed = targets;
		changed[1] = waterWavesTarget.get();
		context->OMSetRenderTargets(static_cast<UINT>(changed.size()), changed.data(), depth.get());
		// Makes the game set its own again for the next draw
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
	}
	for (auto* target : targets)
		if (target)
			target->Release();
}

void RTGI::CompositeWater(RE::RENDER_TARGET a_target)
{
	if (!std::exchange(waterDrawn, false))
		return;
	auto* context = globals::d3d::context;
	const auto& data = *globals::game::renderer;
	const auto& targets = data.GetRuntimeData().renderTargets;
	// The next draw may have its inputs and targets bound already
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> bound{};
	winrt::com_ptr<ID3D11DepthStencilView> depth;
	context->OMGetRenderTargets(static_cast<UINT>(bound.size()), bound.data(), depth.put());
	context->OMSetRenderTargets(0, nullptr, nullptr);
	winrt::com_ptr<ID3D11ShaderResourceView> input;
	context->PSGetShaderResources(0, 1, input.put());
	ID3D11ShaderResourceView* none = nullptr;
	context->PSSetShaderResources(0, 1, &none);

	if (!std::exchange(waterTraced, false)) {
		constexpr float noMirror[4]{ 0.0f, 0.0f, 0.0f, -1.0f };  // Mirrors NO_MIRROR in MirrorRays.hlsli
		context->ClearUnorderedAccessViewFloat(mirrorSamples->uav.get(), noMirror);
	}
	BindFrame();
	const auto bind = [&](uint a_slot, ID3D11ShaderResourceView* a_view) { context->CSSetShaderResources(a_slot, 1, &a_view); };
	bind(kListView, waterWaves->srv.get());
	bind(kDepthView, REX::W32::AsReal(data.GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV));
	bind(kCubeMapView, REX::W32::AsReal(data.GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV));
	bind(kIrradianceView, mirrorSamples->srv.get());
	bind(kReflectorView, REX::W32::AsReal(targets[globals::deferred->forwardRenderTargets[2]].SRV));
	bind(kCacheView, waterRanges->srv.get());
	bind(kCacheView + 1, mirrorRest->srv.get());
	Bind({}, { REX::W32::AsReal(targets[a_target].UAV) });
	const auto size = Util::GetScreenDispatchCount(true);
	Run(kCompositeWater, "RTGI::CompositeWater", size.x, size.y);
	bind(kCacheView, nullptr);
	bind(kCacheView + 1, nullptr);
	Unbind();

	auto* before = input.get();
	context->PSSetShaderResources(0, 1, &before);
	auto restored = bound;
	if (restored[1] == waterWavesTarget.get())
		restored[1] = nullptr;
	context->OMSetRenderTargets(static_cast<UINT>(restored.size()), restored.data(), depth.get());
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
	for (auto* target : bound)
		if (target)
			target->Release();
}

void RTGI::Prepass()
{
	UnbindForward();
	DrawOcclusion();
	// The probes are from the last frame, but positions are relative to the current camera
	const auto eye = Util::GetEyePosition();
	// Surfaces leave out the game's ambient light only if DrawIrradiance will add the probes'
	forwardReady = forwardReady && Works() && tracker->Ready() && !resetRequested && !MapIsOpen();
	UpdateForward({ eye.x, eye.y, eye.z });
	BindForward();
}

bool RTGI::HasOcclusion()
{
	const std::lock_guard lock(shaderMutex);
	return occluderTable && std::ranges::none_of(std::array{ kOcclusionPrepass, kOcclusion, kOcclusionFilter }, [&](Kernel a_kernel) { return shaders[a_kernel].state == ShaderState::kFailed; });
}

void RTGI::DrawOcclusion()
{
	auto* context = globals::d3d::context;
	// Pixels of the sky stay unoccluded
	const float open[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	context->ClearUnorderedAccessViewFloat(occlusionTexture->uav.get(), open);
	// All three are requested at once. A pass that is missing would leave the filter with an old or empty input
	const std::array shadersNeeded{ GetShader(kOcclusionPrepass), GetShader(kOcclusion), GetShader(kOcclusionFilter) };
	if (!occluderTable || !settings.AmbientOcclusion || !settings.DiffuseLight || !Works() || std::ranges::contains(shadersNeeded, nullptr))
		return;
	UpdateConstants();
	ID3D11Buffer* constants = constantBuffer->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	BindSharedConstants();
	ID3D11Buffer* camera = *globals::game::perFrame;
	context->CSSetConstantBuffers(12, 1, &camera);
	ID3D11SamplerState* sampler = borderSampler.get();
	context->CSSetSamplers(1, 1, &sampler);
	auto* depth = Util::GetCurrentSceneDepthSRV(false);
	context->CSSetShaderResources(kDepthView, 1, &depth);
	ID3D11ShaderResourceView* none = nullptr;
	const auto size = Util::GetScreenDispatchCount(true);
	constexpr uint kGroupsMerged = 2;  // The two later passes cover 16x16 pixels per group
	const uint x = DivideRoundUp(size.x, kGroupsMerged), y = DivideRoundUp(size.y, kGroupsMerged);
	const auto& mips = packedDepthMips;
	Bind({ none, none }, { mips[0].get(), mips[1].get(), mips[2].get(), mips[3].get(), mips[4].get(), mips[5].get(), mips[6].get(), mips[7].get() });
	Run(kOcclusionPrepass, "RTGI::OcclusionPrepass", size.x, size.y);
	Bind({ packedDepth->srv.get(), occluderTable.get() }, { rawOcclusionTexture->uav.get() });
	Run(kOcclusion, "RTGI::Occlusion", x, y);
	Bind({ packedDepth->srv.get(), rawOcclusionTexture->srv.get() }, { occlusionTexture->uav.get() });
	Run(kOcclusionFilter, "RTGI::OcclusionFilter", x, y);
	Unbind();
}

void RTGI::KeepCamera()
{
	// Menus and the first person model replace the per frame constants before the debug view and the water are drawn
	ID3D11Buffer* source = *globals::game::perFrame;
	if (!worldCamera) {
		D3D11_BUFFER_DESC desc{};
		source->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = 0;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, worldCamera.put()));
		Util::SetResourceName(worldCamera.get(), "RTGI::WorldCamera");
	}
	globals::d3d::context->CopyResource(worldCamera.get(), source);
}

void RTGI::BindProbes(SetViews a_set, bool a_bind)
{
	std::array<ID3D11ShaderResourceView*, kForwardViews> views{};
	ID3D11ShaderResourceView *farField = nullptr, *sky = nullptr, *grid = nullptr, *places = nullptr, *volume = nullptr, *harmonics = nullptr;
	if (a_bind) {
		grid = forwardGrid->SRV();
		places = probeTable->srv.get();
		volume = volumeLight->srv.get();
		harmonics = probeHarmonics->SRV();
		views = { irradianceAtlas->srv.get(), distanceAtlas->srv.get(), probeInfo->SRV(), probeOffset->SRV() };
		farField = farFieldTexture->srv.get();
		sky = filteredSky->srv.get();
	}
	auto* context = globals::d3d::context;
	(context->*a_set)(kForwardView, kForwardViews, views.data());
	(context->*a_set)(kForwardGridView, 1, &grid);
	(context->*a_set)(kForwardTableView, 1, &places);
	(context->*a_set)(kForwardVolumeView, 1, &volume);
	(context->*a_set)(kHarmonicsView, 1, &harmonics);
	(context->*a_set)(kForwardFarFieldView, 1, &farField);
	(context->*a_set)(kForwardSkyView, 1, &sky);
}

void RTGI::BindForward()
{
	BindProbes(&ID3D11DeviceContext::PSSetShaderResources, true);
	auto* occlusion = occlusionTexture->srv.get();
	globals::d3d::context->PSSetShaderResources(kForwardOcclusionView, 1, &occlusion);
}

void RTGI::UnbindForward()
{
	BindProbes(&ID3D11DeviceContext::PSSetShaderResources, false);
	auto* context = globals::d3d::context;
	ID3D11ShaderResourceView* none = nullptr;
	context->PSSetShaderResources(kForwardOcclusionView, 1, &none);
}

void RTGI::BindCompute(bool a_bind)
{
	BindProbes(&ID3D11DeviceContext::CSSetShaderResources, a_bind);
}

void RTGI::BindVolume(bool a_bind)
{
	ID3D11ShaderResourceView *volume = a_bind ? volumeLight->srv.get() : nullptr, *grid = a_bind ? forwardGrid->SRV() : nullptr;
	auto* context = globals::d3d::context;
	context->CSSetShaderResources(kForwardVolumeView, 1, &volume);
	context->CSSetShaderResources(kForwardGridView, 1, &grid);
}

void RTGI::WatchColors()
{
	auto& linearLighting = globals::features::linearLighting;
	const auto colors = linearLighting.GetCommonBufferData();
	const bool linear = linearLighting.IsLinearLightingActive();
	const auto& hair = globals::features::hairSpecular.settings;
	const std::array<float, 7> now{ linear ? colors.diffuseGamma : 0.0f, linear ? colors.diffuseCurve : 0.0f, linear ? colors.diffuseWhiteReflectance : 0.0f,
		globals::features::truePBR.settings.VertexAOStrength, static_cast<float>(hair.Enabled), hair.HairSaturation, hair.BaseColorMult };
	if (const auto before = std::exchange(bakedSettings, now); before && before != now)
		colorsStale = true;
	// Waits for the last bake, as a slider that is dragged changes its value every frame
	if (colorsStale && tracker->Settled()) {
		colorsStale = false;
		tracker->ForgetColors();
	}
}

uint RTGI::InteriorSun() const
{
	return globals::state->HasDirectionalShadows() ? 0 : settings.InteriorSun;
}

void RTGI::UpdateForward(const float3& a_eye)
{
	ForwardGrid grid{};
	grid.gridEye = a_eye;
	grid.spacing = kSpacing;
	grid.gridBases = gridBases;
	grid.normalBias = settings.NormalBias * kUnitsPerMetre;
	grid.viewBias = settings.ViewBias * kUnitsPerMetre;
	grid.bouncedSun = settings.DiffuseLight && InteriorSun() != 0;
	// Other cameras, such as those of menus, may be far from the probes
	constexpr float kSamePlace = 8.0f * kUnitsPerMetre;
	grid.ready = forwardReady && float3::Distance(a_eye, gridEye) < kSamePlace;
	grid.diffuse = grid.ready && settings.DiffuseLight;
	surfacesTraced = grid.ready && CanReflect(false);
	grid.reflections = grid.ready && settings.Reflections ? (surfacesTraced ? 2 : 1) : 0;
	// Without temporal antialiasing the game draws water straight into the scene, and only the hook after it can add the rest
	defersWater = grid.ready && tracker->HasWater() && CanReflect(true) && (Util::GetTemporal() || globals::deferred->postWaterHookInstalled);
	grid.waterReflections = defersWater;
	// Effects in the G-buffer pass read the volume of the last frame, whose matrix expects positions relative to that camera
	const float3 moved = a_eye - gridEye;
	grid.volumeClip = volumeClip;
	for (auto& row : grid.volumeClip)
		row.w += row.x * moved.x + row.y * moved.y + row.z * moved.z;
	forwardGrid->Update(&grid, sizeof(grid));
}

bool RTGI::GuardScene(const std::function<void()>& a_work)
{
	try {
		a_work();
	} catch (const std::exception& error) {
		logger::error("[RTGI] Switched off: {}", error.what());
		if (const HRESULT lost = globals::d3d::device->GetDeviceRemovedReason(); FAILED(lost))
			logger::error("[RTGI] The graphics device is lost, reason {:#010x}", static_cast<uint32_t>(lost));
		outOfMemory = true;
		problem = Problem::kMemory;
	}
	return !outOfMemory;
}

void RTGI::DrawIrradiance()
{
	ZoneScoped;
	UnbindForward();
	problem = FindProblem();
	// The world map has a camera of its own, far from the player, and may replace the worldspace. The scene and its probes
	// stay as they are until it closes
	const bool map = MapIsOpen();
	if (resetRequested.exchange(false))
		tracker->Reset();
	// While the shaders compile, the scene is already loaded
	if (!SwitchedOn() || (problem != Problem::kNone && problem != Problem::kCompiling)) {
		tracker->Stop();
	} else if (!map) {
		BindSharedConstants();
		WatchColors();
		globals::profiler->BeginPass("RTGI::Scene");
		GuardScene([&] { tracker->Update({ GetShader(kBake), GetShader(kBakeLandscape) }, wrapSampler.get(), FollowsLoose()); });
		globals::profiler->EndPass();
	}
	KeepCamera();
	volumeClip = {};
	bool works = Works() && tracker->Ready() && !map;
	if (works) {
		Schedule();
		// Only rays meet what moves. The next ones of the probes start two frames later, but those of reflections in every frame
		const bool scenery = Does(kLighting) || tracker->PlaceDue(), loose = FollowsLoose();
		if (scenery || loose) {
			works = GuardScene([&] { tracker->Place(gridEye, { GetShader(kPoseTriangles), GetShader(kRefitNodes) }, scenery, loose); });
		} else {
			for (const char* pass : RTGIScene::SceneTracker::kPosePasses)
				globals::profiler->MarkPassSkipped(pass);
		}
	}
	UseGameOcclusion(!works || !settings.DiffuseLight || (settings.AmbientOcclusion && !HasOcclusion()));
	if (works) {
		UpdateConstants();
		UpdateProbes();
		if (!HasSky()) {
			wholeSky = kWholeSkyFrames;
			// FilterSky binds the views for the passes below otherwise
			BindFrame();
		} else {
			UpdateSky();
			FilterSky();
		}
		UpdateFarField();
		GatherScreen();
		Unbind();
	} else {
		// Raindrops and draws outside the world, such as menus, still read the far field, which would keep the light of
		// the last cell. Alpha is the sky's visibility
		const bool sky = HasSky();
		const float open[4]{ 0.0f, 0.0f, 0.0f, sky ? 1.0f : 0.0f };
		globals::d3d::context->ClearUnorderedAccessViewFloat(farFieldTexture->uav.get(), open);
		wholeFarField = true;
		globals::d3d::context->GenerateMips(farFieldTexture->srv.get());
		if (sky) {
			UpdateSky();
			UpdateConstants();
			FilterSky();
			Unbind();
		} else {
			wholeSky = kWholeSkyFrames;
		}
	}
	forwardReady = works;
	KeepReflectionPass(works && tracker->HasWater() && CanReflect(true));
	UpdateForward(gridEye);
	BindForward();
	ReadStatistics();
	if (settings.LogStatistics)
		LogStatistics();
}

void RTGI::DrawDebugView()
{
	if (!settings.DebugView || !Works() || !tracker->Ready() || MapIsOpen())
		return;
	auto* context = globals::d3d::context;
	// The main render target may still be bound, which would block the UAV
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
	std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> bound{};
	winrt::com_ptr<ID3D11DepthStencilView> depth;
	context->OMGetRenderTargets(static_cast<UINT>(bound.size()), bound.data(), depth.put());
	for (std::size_t i = 0; i < bound.size(); ++i)
		targets[i].attach(bound[i]);
	context->OMSetRenderTargets(0, nullptr, nullptr);

	BindFrame();
	const uint zero[4]{};
	context->ClearUnorderedAccessViewUint(debugCounts->UAV(), zero);
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	ID3D11UnorderedAccessView* outputs[]{ REX::W32::AsReal(main.UAV), debugCounts->UAV() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
	auto* masks = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[MASKS].SRV);
	context->CSSetShaderResources(kMasksView, 1, &masks);
	const auto size = Util::GetScreenDispatchCount(true);
	Run(kDebug, "RTGI::DebugView", size.x, size.y);
	Unbind();
	context->OMSetRenderTargets(static_cast<UINT>(bound.size()), bound.data(), depth.get());
	if (settings.DebugView != kDebugMatch)
		return;
	// Reads the last copy once the GPU is done with it, then takes the next
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (matchPending && SUCCEEDED(context->Map(matchReadback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
		std::memcpy(matchCounts.data(), mapped.pData, sizeof(matchCounts));
		context->Unmap(matchReadback.get(), 0);
		matchPending = false;
	}
	if (!std::exchange(matchPending, true))
		context->CopyResource(matchReadback.get(), ResourceOf(debugCounts->UAV()).get());
}

void RTGI::ReadStatistics()
{
	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (probesPending && SUCCEEDED(context->Map(probeReadback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
		const auto* counts = static_cast<const uint*>(mapped.pData);
		constexpr float kRateScale = 1024.0f;  // Mirrors ScheduleProbesCS.hlsl, like the order of the counters
		heldCount = kProbes - counts[0];
		tracedCount = counts[1];
		waitingCount = counts[2];
		seenCount = counts[3];
		rateSum = static_cast<float>(counts[4]) / kRateScale;
		tileCount = counts[5];
		context->Unmap(probeReadback.get(), 0);
		probesPending = false;
	}
	if (probesPending || !(std::exchange(statisticsWanted, false) || settings.LogStatistics))
		return;
	const D3D11_BOX free{ 0, 0, 0, sizeof(uint), 1, 1 };
	const uint set = turn % 2 * kCounters * sizeof(uint);
	const D3D11_BOX counters{ set, 0, 0, set + kCounters * static_cast<uint>(sizeof(uint)), 1, 1 };
	context->CopySubresourceRegion(probeReadback.get(), 0, 0, 0, 0, ResourceOf(freeProbes->UAV()).get(), 0, &free);
	context->CopySubresourceRegion(probeReadback.get(), 0, sizeof(uint), 0, 0, ResourceOf(probeCounts->UAV()).get(), 0, &counters);
	probesPending = true;
}

void RTGI::LogStatistics()
{
	constexpr uint kInterval = 120;
	if (++logFrame % kInterval != 0)
		return;
	const auto& s = tracker->GetStatistics();
	logger::info("[RTGI] objects {} placed {} moving {} glowing {} | meshes {} triangles {} | pending {} meshes {} bakes | baked {} | walk {} frames | still tree builds {} | unreadable {} corrected {} | {} MB | cpu {:.3f} ms peak {:.3f} | loose {} posed {} in {:.3f} ms | background: still tree {:.2f} ms, meshes {:.0f} ms in all",
		s.instances, s.placed, s.moving, s.glowing, s.meshes, s.triangles, s.pendingMeshes, s.pendingBakes, s.bakes, s.walkFrames, s.stillBuilds, s.unreadable, s.corrected, (s.bytes + fixedBytes) >> 20, s.cpuMs, s.cpuPeakMs, s.loose, s.posedMeshes, s.movingMs, s.stillMs, s.meshMs);
	logger::info("[RTGI] probes: in use {} of {} visible {} traced {} first in turn {} | full rate for {:.0f} | cache tiles {} of {} | settled {}", heldCount, kProbes, seenCount, tracedCount, waitingCount, rateSum, tileCount, kCacheTiles, sceneSettled);
	const auto& lights = globals::features::lightLimitFix;
	logger::info("[RTGI] lights {} limited to rooms {}", lights.lightCount, lights.roomLightCount);
	if (settings.DebugView == kDebugMatch)
		logger::info("[RTGI] pixels: match {} screen only {} traced only {} sky {}", matchCounts[0], matchCounts[1], matchCounts[2], matchCounts[3]);
}
