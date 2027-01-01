#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/CloudMaps.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/ViewAtmosphere.h"
#include "Globals.h"
#include "RenderGraph/GraphResources.h"
#include "Snapshot/Holders.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <imgui.h>
#include <limits>
#include <numbers>
#include <vector>

namespace
{
	constexpr float KilometersToGameUnits(float value) { return value / Util::Units::GAME_UNIT_TO_KM; }

	struct CloudMsQuadrature
	{
		std::array<double, 32> nodes, weights;

		CloudMsQuadrature()
		{
			for (uint32_t i = 0; i < nodes.size(); ++i) {
				double x = std::cos(std::numbers::pi * (i + 0.75) / (nodes.size() + 0.5));
				double derivative = 0.0;
				for (uint32_t iteration = 0; iteration < 16; ++iteration) {
					double previous = 1.0, current = x;
					for (uint32_t degree = 2; degree <= nodes.size(); ++degree) {
						const double next = ((2.0 * degree - 1.0) * x * current - (degree - 1.0) * previous) / degree;
						previous = current;
						current = next;
					}
					derivative = nodes.size() * (x * current - previous) / (x * x - 1.0);
					const double step = current / derivative;
					x -= step;
					if (std::abs(step) < 1e-14)
						break;
				}
				nodes[i] = 0.5 * (x + 1.0);
				weights[i] = 1.0 / ((1.0 - x * x) * derivative * derivative);
			}
		}
	};

	struct CloudMiePhase
	{
		float4 coefficients;

		explicit CloudMiePhase(float diameter)
		{
			const float d = std::isfinite(diameter) ? std::clamp(diameter, 5.f, 50.f) : 20.f;
			// Jendersie and d'Eon (2023), mean water-droplet diameter in micrometers.
			coefficients = float4{
				std::exp(-0.0990567f / (d - 1.67154f)),
				std::exp(-2.20679f / (d + 3.91029f) - 0.428934f),
				std::exp(3.62489f - 8.29288f / (d + 5.52825f)),
				std::exp(-0.599085f / (d - 0.641583f) - 0.665888f)
			};
		}

		double MeanCosine() const
		{
			const double g = coefficients.y;
			const double alpha = coefficients.z;
			const double meanDraine = g * (1.0 + alpha * (3.0 + 2.0 * g * g) / 5.0) /
			                          (1.0 + alpha * (1.0 + 2.0 * g * g) / 3.0);
			return std::lerp(static_cast<double>(coefficients.x), meanDraine, static_cast<double>(coefficients.w));
		}

		float4 AmbientPhase(float albedo) const
		{
			const double g = coefficients.y;
			const double g2 = g * g;
			const double alpha = coefficients.z;
			const double secondDraine = (g2 + alpha * (2.0 / 15.0 + 11.0 * g2 / 21.0 + 12.0 * g2 * g2 / 35.0)) /
			                            (1.0 + alpha * (1.0 + 2.0 * g2) / 3.0);
			const double first = MeanCosine();
			const double second = std::lerp(double(coefficients.x) * coefficients.x, secondDraine, double(coefficients.w));
			double fraction = first * first;
			double a = (first - fraction) / (1.0 - fraction);
			double b = (second - fraction) / (1.0 - fraction);
			const double vertex = b > 0.0 ? std::clamp(-a / (5.0 * b), -1.0, 1.0) : -1.0;
			if (b < 0.0 || 1.0 + 3.0 * a * vertex + 2.5 * b * (3.0 * vertex * vertex - 1.0) < 0.0) {
				fraction = std::max(0.0, (3.0 * first - 1.0) / 2.0);
				a = (first - fraction) / (1.0 - fraction);
				b = 0.0;
			}
			const double extinction = 1.0 - albedo * fraction;
			return { float(extinction), float(albedo * (1.0 - fraction) / extinction), float(std::sqrt(a)), float(std::sqrt(b)) };
		}

		double Evaluate4Pi(double cosine) const
		{
			const auto hg = [cosine](double g) {
				const double complement = 1.0 - g;
				const double denominator = complement * complement + 2.0 * g * (1.0 - cosine);
				return complement * (1.0 + g) / (denominator * std::sqrt(denominator));
			};
			const double g = coefficients.y;
			const double alpha = coefficients.z;
			const double draine = hg(g) * (1.0 + alpha * cosine * cosine) /
			                      (1.0 + alpha * (1.0 + 2.0 * g * g) / 3.0);
			return std::lerp(hg(coefficients.x), draine, static_cast<double>(coefficients.w));
		}
	};

	const std::array<float4, PhysicalSky::kCloudMsCalibrationSize>& CloudMsCoefficients(float albedo, const CloudMiePhase& phase)
	{
		static const CloudMsQuadrature quadrature;
		struct Integral
		{
			double depth, densityScale;
			std::array<double, 32> powers, weights, depths;
		};
		// Integrate a power-law boundary profile with finite-slab escape.
		static const auto integrals = [] {
			std::array<std::array<Integral, 4>, PhysicalSky::kCloudMsCalibrationSize> result{};
			for (uint32_t i = 0; i < result.size(); ++i) {
				const double referenceDepth = std::exp2(-12.0 + 0.5 * i);
				for (uint32_t j = 0; j < 4; ++j) {
					const double exponent = 0.35 + 0.1 * j;
					auto& integral = result[i][j];
					integral.depth = referenceDepth * std::tgamma(0.5) * std::tgamma(exponent + 1.0) / std::tgamma(exponent + 1.5);
					integral.densityScale = std::pow(referenceDepth / (exponent + 1.0), exponent / (exponent + 1.0));
					const double range = std::min(integral.depth, 40.0);
					for (uint32_t n = 0; n < quadrature.nodes.size(); ++n) {
						const double u = quadrature.nodes[n];
						const double depth = range * u * u;
						double escape = 0.0;
						for (uint32_t m = 0; m < quadrature.nodes.size(); ++m)
							escape += quadrature.weights[m] * std::exp(-depth / quadrature.nodes[m]);
						integral.depths[n] = depth;
						integral.powers[n] = std::pow(depth, exponent / (exponent + 1.0));
						integral.weights[n] = quadrature.weights[n] * range * u * escape;
					}
				}
			}
			return result;
		}();
		static std::array<float, 5> previous = { -1.f, 0.f, 0.f, 0.f, 0.f };
		static std::array<float4, PhysicalSky::kCloudMsCalibrationSize> coefficients{};
		const auto& fit = phase.coefficients;
		const std::array<float, 5> parameters = { albedo, fit.x, fit.y, fit.z, fit.w };
		if (parameters == previous)
			return coefficients;
		previous = parameters;
		const double omega = albedo;
		const double transport = 1.0 - omega * phase.MeanCosine();
		const double ratio = std::sqrt((1.0 - omega) / transport);
		const double reflectance = (1.0 - ratio) / (1.0 + ratio);
		const double attenuation = std::sqrt((1.0 - omega) * transport);
		std::array<double, 32> singleWeights{};
		for (uint32_t n = 0; n < quadrature.nodes.size(); ++n) {
			const double mu = quadrature.nodes[n];
			singleWeights[n] = quadrature.weights[n] * 0.5 * omega * phase.Evaluate4Pi(-mu) * mu / (1.0 + mu);
		}
		for (uint32_t i = 0; i < coefficients.size(); ++i) {
			std::array<float, 4> row{};
			for (uint32_t j = 0; j < row.size(); ++j) {
				const auto& integral = integrals[i][j];
				std::array<double, 32> transportWeights{};
				for (uint32_t n = 0; n < quadrature.nodes.size(); ++n)
					transportWeights[n] = integral.weights[n] * std::exp(-transport * integral.depths[n]);
				const double loss = -std::expm1(-2.0 * attenuation * integral.depth);
				const double total = reflectance * loss / (1.0 - reflectance * reflectance * (1.0 - loss));
				double single = 0.0;
				for (uint32_t n = 0; n < quadrature.nodes.size(); ++n) {
					const double mu = quadrature.nodes[n];
					single += singleWeights[n] * -std::expm1(-(1.0 + 1.0 / mu) * integral.depth);
				}
				if (total <= single)
					continue;
				double lower = 0.0, upper = 20.0;
				double maximum = 0.0;
				for (uint32_t n = 0; n < quadrature.nodes.size(); ++n) {
					const double transmission = std::exp(-upper * integral.powers[n]);
					maximum += omega * transportWeights[n] * omega * (1.0 - transmission) / (1.0 - omega + omega * transmission);
				}
				// Strong absorption can put the two-flux target outside the local closure's range.
				if (total - single >= maximum) {
					row[j] = static_cast<float>(upper * integral.densityScale);
					continue;
				}
				double amplitude = 1.0;
				for (uint32_t iteration = 0; iteration < 20; ++iteration) {
					double multiple = 0.0, derivative = 0.0;
					for (uint32_t n = 0; n < quadrature.nodes.size(); ++n) {
						const double transmission = std::exp(-amplitude * integral.powers[n]);
						const double denominator = 1.0 - omega + omega * transmission;
						const double gain = omega * (1.0 - transmission) / denominator;
						multiple += omega * transportWeights[n] * gain;
						derivative += omega * transportWeights[n] * omega * transmission * integral.powers[n] / (denominator * denominator);
					}
					const double error = multiple - (total - single);
					if (std::abs(error) < 1e-9)
						break;
					if (error < 0.0)
						lower = amplitude;
					else
						upper = amplitude;
					const double candidate = amplitude - error / std::max(derivative, 1e-20);
					amplitude = candidate > lower && candidate < upper ? candidate : 0.5 * (lower + upper);
				}
				row[j] = static_cast<float>(amplitude * integral.densityScale);
			}
			coefficients[i] = float4{ row[0], row[1], row[2], row[3] };
		}
		return coefficients;
	}

	float2 CloudVelocity(float2 velocity)
	{
		const float speed = std::hypot(velocity.x, velocity.y);
		if (!std::isfinite(speed))
			return {};
		return velocity * (speed > 80.f ? 80.f / speed : 1.f);
	}

	float CloudUnitParameter(float value)
	{
		return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f;
	}

	bool IsVolumeTexture(const CloudFile& file)
	{
		return file && file->dimension == D3D11_SRV_DIMENSION_TEXTURE3D && NdfManager::IsLinearFormat(file->format, 4);
	}

	constexpr DXGI_FORMAT kHistoryRadianceFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

	const GraphResources::Texture2D* CreateCloudTexture(uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, const char* a_name, std::string_view a_id = {})
	{
		D3D11_TEXTURE2D_DESC tex_desc = {
			.Width = a_width,
			.Height = a_height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = a_format,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		return VolumetricCloudsPasses::MakeTexture2D(tex_desc, a_name, a_id);
	}
}

CloudWindSettings CloudWindSettings::Interpolate(const CloudWindSettings& from, const CloudWindSettings& to, float weight)
{
	const float blend = CloudUnitParameter(weight);
	const float2 lowFrom = CloudVelocity(from.lowVelocity);
	const float2 highFrom = CloudVelocity(from.highVelocity);
	return {
		.lowVelocity = lowFrom + (CloudVelocity(to.lowVelocity) - lowFrom) * blend,
		.highVelocity = highFrom + (CloudVelocity(to.highVelocity) - highFrom) * blend,
		.development = std::lerp(CloudUnitParameter(from.development), CloudUnitParameter(to.development), blend),
		.disturbance = std::lerp(CloudUnitParameter(from.disturbance), CloudUnitParameter(to.disturbance), blend)
	};
}

float2 LowCloudSettings::GetNdfAltitudeRangeKm() const
{
	const float offset = std::isfinite(ndfAltitudeOffset) ? std::clamp(ndfAltitudeOffset, 0.f, 20000.f) : 256.f;
	const float scale = std::isfinite(ndfAltitudeScale) ? std::clamp(ndfAltitudeScale, 1.f, 20000.f) : 1792.f;
	return { offset * 0.001f, (offset + scale) * 0.001f };
}

float LowCloudSettings::GetCurvatureRadiusKm() const
{
	return std::isfinite(curvatureRadius) ? std::clamp(curvatureRadius, 25.f, 10000.f) : 74.946f;
}

float LowCloudSettings::GetShadowBottomKm(float bottomKm, float rangeKm, uint32_t resolution) const
{
	const float extent = rangeKm * (0.5f + 1.f / static_cast<float>(resolution));
	return bottomKm - 2.f * extent * extent / GetCurvatureRadiusKm();
}

float CirrusSettings::GetAltitudeKm() const
{
	return (std::isfinite(altitude) ? std::clamp(altitude, 1.f, 24000.f) : 8000.f) * 0.001f;
}

float CirrusSettings::GetUvSize() const
{
	return std::isfinite(uvSize) ? std::clamp(uvSize, 0.1f, 32.f) : 1.f;
}

namespace
{
	constexpr const char* kShapeNoisePath = "Data/Textures/PhysicalSky/NubisCloudShapeNoise.dds";
	constexpr const char* kProfileLutPath = "Data/Textures/PhysicalSky/NubisVerticalProfile.dds";
	constexpr const char* kAdjustmentLutPath = "Data/Textures/PhysicalSky/NubisVerticalAdjustment.dds";
}

void PhysicalSky::LoadCloudTextures()
{
	ndfTexManager.EnsureLoaded(kShapeNoisePath, settings.cloudNoise.procedural);
	ndfTexManager.EnsureLoaded(kProfileLutPath);
	ndfTexManager.EnsureLoaded(kAdjustmentLutPath);
}

bool PhysicalSky::CloudTexturesWaiting() const
{
	return ndfTexManager.Waiting(kProfileLutPath) || ndfTexManager.Waiting(kAdjustmentLutPath);
}

void PhysicalSky::AdoptCloudTextures()
{
	if (std::exchange(adoptedCloudRevision, ndfTexManager.revision) == ndfTexManager.revision)
		return;
	const std::array loaded{ ndfTexManager.Query(kShapeNoisePath), ndfTexManager.Query(kProfileLutPath), ndfTexManager.Query(kAdjustmentLutPath) };
	if (loaded == adoptedCloudTextures)
		return;
	adoptedCloudTextures = loaded;
	volMainHistoryValid = false;
	cloudAmbientValid = false;

	importedShapeNoise = loaded[0];
	cloudProfileLut = loaded[1];
	importedAdjustmentLut = loaded[2];
	if (importedShapeNoise && !IsVolumeTexture(importedShapeNoise)) {
		logger::warn("Ignoring Nubis noise composite because it is not a linear RGBA 3D texture.");
		importedShapeNoise = nullptr;
	}
	if (cloudProfileLut && !NdfManager::IsTextureNdf(cloudProfileLut, 2)) {
		logger::warn("Cloud profile DDS must be a linear 2D texture with at least RG channels.");
		cloudProfileLut = nullptr;
	}
	if (importedAdjustmentLut && !NdfManager::IsTextureNdf(importedAdjustmentLut, 3)) {
		logger::warn("Cloud adjustment DDS must be a linear 2D texture with at least RGB channels.");
		importedAdjustmentLut = nullptr;
	}
	baseShapeNoise = importedShapeNoise;
	cloudAdjustmentLut = importedAdjustmentLut;
	cloudCrossSectionDirty = true;
}

static constexpr struct
{
	const GraphResources::Texture2D* PhysicalSky::* texture;
	DXGI_FORMAT format;
	const char* name;
	std::string_view id = {};
	bool transmittance = false;  // else neutral is kClearLuminance
	bool lightning = false;      // has memory only around strikes
} kScreenTargets[] = {
	{ &PhysicalSky::texLightningMask, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningMask", {}, false, true },
	{ &PhysicalSky::texLightningHistory, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningHistory", {}, false, true },
	{ &PhysicalSky::texLightningChannels, kHistoryRadianceFormat, "PhysicalSky::LightningChannels", VolumetricCloudsPasses::kLightningChannelsId, false, true },
	{ &PhysicalSky::texVolFilteredTr, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudFilteredTr", VolumetricCloudsPasses::kVolTrId, true },
	{ &PhysicalSky::texVolFilteredLum, kHistoryRadianceFormat, "PhysicalSky::CloudFilteredLum", VolumetricCloudsPasses::kVolLumId },
	{ &PhysicalSky::texVolFilteredAux, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudFilteredAux", VolumetricCloudsPasses::kVolAuxId },
	{ &PhysicalSky::texVolTr, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudTr", VolumetricCloudsPasses::kVolTrCurrentId, true },
	{ &PhysicalSky::texVolLum, kHistoryRadianceFormat, "PhysicalSky::CloudLum", VolumetricCloudsPasses::kVolLumCurrentId },
	{ &PhysicalSky::texVolAux, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudAux" },
	{ &PhysicalSky::texVolHistoryTr, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudHistoryTr", VolumetricCloudsPasses::kVolTrCurrent1Id, true },
	{ &PhysicalSky::texVolHistoryLum, kHistoryRadianceFormat, "PhysicalSky::CloudHistoryLum", VolumetricCloudsPasses::kVolLumCurrent1Id },
	{ &PhysicalSky::texVolHistoryAux, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudHistoryAux" },
};

namespace
{
	/** @brief The cloud targets that hold memory, which one-texel targets do not. */
	::Snapshot::Holders::Count CloudScreenTargetCount()
	{
		::Snapshot::Holders::Count count;
		const auto& sky = globals::features::physicalSky;
		for (const auto& target : kScreenTargets) {
			const auto* texture = sky.*target.texture;
			if (!texture || texture->Desc().Width * texture->Desc().Height <= 1)
				continue;
			const std::uint64_t texel = target.format == DXGI_FORMAT_R16_FLOAT ? 2 : target.format == DXGI_FORMAT_R16G16_FLOAT ? 4 :
			                                                                                                                     8;
			++count.items;
			count.bytes += texel * texture->Desc().Width * texture->Desc().Height;
		}
		return count;
	}

	[[maybe_unused]] const bool g_cloudScreenTargetHolders = ::Snapshot::Holders::Register({ .name = "PhysicalSky.CloudScreenTargets",
		.bound = ::Snapshot::Holders::Bound::Process,
		.side = ::Snapshot::Holders::Side::Render,
		.count = &CloudScreenTargetCount,
		.limit = "one per full-resolution cloud target",
		.maxItems = std::size(kScreenTargets),
		.varies = "follows the clouds' use: none once they have been unwanted for a while, and the lightning targets only around strikes",
		.holds = "a full-resolution cloud target's memory" });
}

void PhysicalSky::SetupVolumetricResources()
{
	logger::debug("Setting up volumetric cloud resources...");

	texCloudHeightBounds = CreateCloudTexture(1, 1, DXGI_FORMAT_R32G32_FLOAT, "PhysicalSky::CloudHeightBounds");
	texCloudHeightBoundsTiles = CreateCloudTexture(16, 16, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudHeightBoundsTiles");
	texCloudWeatherBounds = CreateCloudTexture(1, 1, DXGI_FORMAT_R32G32_FLOAT, "PhysicalSky::CloudWeatherBounds");

	// Static low-cloud cross-section shown in the Clouds page.
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kCloudCrossSectionW;
		desc.Height = kCloudCrossSectionH;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		texCloudCrossSection = CloudMaps::MakeTexture2D(desc, "PhysicalSky::CloudCrossSection", false, GraphResources::Export::SRV);
		cloudCrossSectionReady = false;
		cloudCrossSectionDirty = true;
	}

	texVolCloudAmbientSH = CreateCloudTexture(6, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolumetricCloudAmbientSH");
	texCloudAmbientPartial = CreateCloudTexture(8, 8, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudAmbientPartial");

	// One texel per a_tile x a_tile tile of a trace target.
	const auto createTrace = [&](DXGI_FORMAT a_format, const char* a_name, uint32_t a_tile = 1, const std::array<float, 4>& a_neutral = kClearLuminance,
								 UINT a_output = D3D11_BIND_UNORDERED_ACCESS) {
		const D3D11_TEXTURE2D_DESC desc{ .MipLevels = 1,
			.ArraySize = 1,
			.Format = a_format,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | a_output };
		return VolumetricCloudsPasses::MakeTraceTarget(desc, a_name, a_tile, a_neutral);
	};
	texVolLowTr = createTrace(DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudTraceTr", 1, kClearTransmittance);
	texVolLowLum = createTrace(kHistoryRadianceFormat, "PhysicalSky::CloudTraceLum");
	texVolLowAux = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudTraceAux");
	texLightningTrace = createTrace(DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningTrace");
	texVolStormMotion = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudStormMotion");
	texStormTiles = createTrace(DXGI_FORMAT_R32_UINT, "PhysicalSky::StormTiles", 8);
	texUpperTiles = createTrace(DXGI_FORMAT_R32_UINT, "PhysicalSky::UpperCloudTiles", 8);
	texCloudBoundary = createTrace(DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudBoundary", 1, kClearLuminance, D3D11_BIND_RENDER_TARGET);
	texVoxelTraceTr = createTrace(DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VoxelTraceTr", 1, kClearTransmittance);
	texVoxelTraceLum = createTrace(kHistoryRadianceFormat, "PhysicalSky::VoxelTraceLum");
	texVoxelTraceAux = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VoxelTraceAux");
	texVoxelTraceMotion = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VoxelTraceMotion");
	texVoxelTraceLightning = createTrace(DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::VoxelTraceLightning");

	texUpperSunDepth = CreateCloudTexture(256, 256, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::UpperSunDepth");
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = kMiddleBoundsSize;
		desc.MipLevels = kMiddleBoundsLevels;
		desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32G32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		texMiddleBounds = VolumetricCloudsPasses::MakeTexture2D(desc, "PhysicalSky::MiddleCloudBounds");
	}

	const auto createCube = [](uint32_t size, DXGI_FORMAT format, const char* name, std::string_view id = {}, const std::array<float, 4>& neutral = kClearLuminance) {
		const D3D11_TEXTURE2D_DESC desc = {
			.Width = size,
			.Height = size,
			.MipLevels = 1,
			.ArraySize = 6,
			.Format = format,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE
		};
		return VolumetricCloudsPasses::MakeTexture2D(desc, name, id, neutral);
	};
	texVolCubeTr = createCube(kVolCubeSize, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VolCubeTr", VolumetricCloudsPasses::kVolCubeTrId, kClearTransmittance);
	texVolCubeLum = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeLum", VolumetricCloudsPasses::kVolCubeLumId);
	texVolCubeAux = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeAux", VolumetricCloudsPasses::kVolCubeDepthId);
	texVolCubeHistoryTr = createCube(kVolCubeSize, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VolCubeHistoryTr");
	texVolCubeHistoryLum = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeHistoryLum");
	texVolCubeHistoryAux = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeHistoryAux");
	texVolCubeTraceTr = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VolCubeTraceTr");
	texVolCubeTraceLum = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeTraceLum");
	texVolCubeTraceAux = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeTraceAux");
	texLightningCubeTrace = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningCubeTrace");
	texLightningCubeMask = createCube(kVolCubeSize, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningCubeMask");
	texLightningCubeHistory = createCube(kVolCubeSize, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningCubeHistory");
	texLightningCubeLum = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::LightningCubeRadiance", VolumetricCloudsPasses::kLightningReflectionId);
	texVolCubeStormMotion = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeStormMotion");
	lightning.Restart();

	const auto createVolume = [](uint32_t width, uint32_t height, uint32_t depth, DXGI_FORMAT format, const std::string& name, std::string_view id = {}, const std::array<float, 4>& neutral = kClearLuminance) {
		const D3D11_TEXTURE3D_DESC desc = {
			.Width = width,
			.Height = height,
			.Depth = depth,
			.MipLevels = 1,
			.Format = format,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
		};
		return VolumetricCloudsPasses::MakeTexture3D(desc, name.c_str(), id, neutral);
	};
	const auto createShadowVolume = [&](const char* name, std::string_view id = {}) {
		return createVolume(kShadowVolW, kShadowVolH, kShadowVolD, DXGI_FORMAT_R16_FLOAT, name, id, kClearShadowVolume);
	};
	texShadowVolume = createShadowVolume("PhysicalSky::VolumetricCloudShadowVolume", VolumetricCloudsPasses::kShadowVolumeId);
	texShadowVolumeHistory = createShadowVolume("PhysicalSky::VolumetricCloudShadowVolumeHistory");
	texShadowVolumeRaw = createShadowVolume("PhysicalSky::CloudShadowIntegration");
	// Metadata row plus endpoint-inclusive vertical mean transmittance profile.
	texCloudShadowMean = CreateCloudTexture(1, kShadowMeanHeights + 1u, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudShadowMean",
		VolumetricCloudsPasses::kCloudShadowMeanId);

	// Load textures and NDF
	LoadCloudTextures();
	ndfManager.SetupResources();
	localNdfManager.SetupResources();
	cirrusMapManager.SetupResources();
	midCloudMapManager.SetupResources();
	cloudNoiseGenerator.SetupResources();

	// They have one texel while the clouds are off, so their ids are published before any reader declares them.
	for (const auto& target : kScreenTargets) {
		const D3D11_TEXTURE2D_DESC desc{ .MipLevels = 1,
			.ArraySize = 1,
			.Format = target.format,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		this->*target.texture = VolumetricCloudsPasses::MakeScreenTarget(desc, target.name, target.id, target.transmittance ? kClearTransmittance : kClearLuminance, target.lightning);
	}

	texCloudAmbientLighting = CreateCloudTexture(512, 7, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudAmbientLighting");
	texCloudAmbientBoundary = CreateCloudTexture(26, 15, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudAmbientBoundary");
	for (uint32_t i = 0; i < texCloudAmbientLayout.size(); ++i)
		texCloudAmbientLayout[i] = CreateCloudTexture(5, kCloudAmbientCascadeCount, DXGI_FORMAT_R32G32B32A32_FLOAT, fmt::format("PhysicalSky::CloudAmbientLayout{}", i).c_str());
	texCloudAmbientDensity = createVolume(kCloudAmbientVolumeWidth, kCloudAmbientVolumeWidth, kCloudAmbientVolumeDepth, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::CloudAmbientDensity");
	for (uint32_t cascade = 0; cascade < kCloudAmbientCascadeCount; ++cascade) {
		const uint32_t width = cascade == 0 ? kCloudAmbientVolumeWidth : kCloudAmbientVolumeWidth / 2;
		texCloudAmbientView[cascade] = createVolume(width, width, width / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, fmt::format("PhysicalSky::CloudAmbientView{}", cascade));
		for (uint32_t i = 0; i < 2; ++i)
			texCloudAmbientSource[cascade][i] = createVolume(width, width, width / 2 * 9, DXGI_FORMAT_R16G16B16A16_FLOAT, fmt::format("PhysicalSky::CloudAmbientMoments{}_{}", cascade, i));
	}
	texCloudAmbientSweep = createVolume(2 * kCloudAmbientVolumeWidth, 2 * kCloudAmbientVolumeWidth, 26 * kCloudAmbientVolumeWidth, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudAmbientIntervals");
	cloudAmbientValid = false;
	volMainHistoryValid = false;

	VolumetricCloudsPasses::Get().Setup(*this);
}

void PhysicalSky::RenderCloudCrossSection()
{
	if (!texCloudCrossSection || !ndfManager.GetNdf() || !cloudProfileLut || !cloudAdjustmentLut)
		return;

	const auto& low = settings.cloudLayer.low;
	const float2 altitudeKm = low.GetNdfAltitudeRangeKm();
	const float spanX = std::max(low.ndfScale.x, 1.f) * 1000.f;
	const float spanY = std::max(low.ndfScale.y, 1.f) * 1000.f;
	const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	const float2 cameraMeters{ camera.x * Util::Units::GAME_UNIT_TO_M, camera.y * Util::Units::GAME_UNIT_TO_M };

	CloudCrossSectionCB data{};
	data.field = float4(1.f / spanX, 1.f / spanY, altitudeKm.x * 1000.f, altitudeKm.y * 1000.f);
	data.cameraSpan = float4(cameraMeters.x, cameraMeters.y, spanX, spanY);
	data.shape = float4(low.bottomSpreadScale, low.bottomSpreadHeight, low.bottomSoftness, low.bottomSoftnessHeight);
	data.shape2 = float4(low.topExpansionScale, low.densityScale, 0.f, 0.f);
	using Input = CloudMaps::Input;
	CloudMaps::Step step{ .name = "cross-section",
		.program = CloudMaps::Program::CrossSection,
		.inputs = { Input::Srv(ndfManager.texHeight), Input::Srv(ndfManager.texModeling), Input::Srv(cloudProfileLut),
			Input::Srv(cloudAdjustmentLut), Input::Uav(texCloudCrossSection, 0), Input::SamplerOf(CloudMaps::Sampler::WrapLinear),
			Input::SamplerOf(CloudMaps::Sampler::ClampLinear), Input::Latch() },
		.groups = { (kCloudCrossSectionW + 7u) >> 3, (kCloudCrossSectionH + 7u) >> 3, 1 } };
	step.Constants(data);
	CloudMaps::Get().Submit(CloudMaps::Owner::CrossSection, { step });
	cloudCrossSectionCamera = cameraMeters;
	cloudCrossSectionDirty = false;
	cloudCrossSectionReady = true;
}

void CloudStormManager::UpdateLighting(float dropletDiameter)
{
	if (lightingRevision == storms.revision && lightingDiameter == dropletDiameter)
		return;
	const CloudMiePhase phase(dropletDiameter);
	for (auto& instance : storms.active) {
		instance.ambientPhase = phase.AmbientPhase(instance.driftDensity.w);
		instance.msCalibration = CloudMsCoefficients(instance.driftDensity.w, phase);
	}
	lightingRevision = storms.revision;
	lightingDiameter = dropletDiameter;
}

void PhysicalSky::UpdateCloudWind()
{
	const double elapsed = frameGameDelta;
	if (!std::isfinite(elapsed) || elapsed <= 0.0)
		return;

	const auto& layer = settings.cloudLayer;
	const float2 lowVelocity = CloudVelocity(layer.wind.lowVelocity);
	const float2 highVelocity = CloudVelocity(layer.wind.highVelocity);
	volWind.lowOffset[0] += lowVelocity.x * elapsed;
	volWind.lowOffset[1] += lowVelocity.y * elapsed;
	volWind.highOffset[0] += highVelocity.x * elapsed;
	volWind.highOffset[1] += highVelocity.y * elapsed;
	volWind.phase += CloudUnitParameter(layer.wind.development) * 0.03 * elapsed;
	volWind.stormTime += elapsed;
	const float2 altitude = layer.low.GetNdfAltitudeRangeKm();
	const float span = altitude.y - altitude.x;
	const float heightFraction = span / std::max(layer.cirrus.GetAltitudeKm() - (altitude.x + altitude.y) * 0.5f, span);
	float2 targetShear = (highVelocity - lowVelocity) * (3.f * heightFraction);
	const float shearLength = std::hypot(targetShear.x, targetShear.y);
	if (shearLength > 150.f)
		targetShear *= 150.f / shearLength;
	volWind.shear += (targetShear - volWind.shear) * static_cast<float>(-std::expm1(-elapsed / 30.0));
	volWind.disturbance = std::lerp(volWind.disturbance, CloudUnitParameter(layer.wind.disturbance), static_cast<float>(-std::expm1(-elapsed / 2.0)));
}

PhysicalSky::DiskPhaseConstants PhysicalSky::DiskPhaseParameters() const
{
	const auto& lighting = settings.cloudLayer.lighting;
	const auto fit = CloudMiePhase(lighting.dropletDiameter).coefficients;
	return {
		.DropletPhase = { fit.x, fit.y, fit.z, fit.w },
		.DiskRadii = { cbData.diskAngularRadius.x, cbData.diskAngularRadius.y, cbData.diskAngularRadius.z, 0.f },
		.PhaseParameters = { std::clamp(lighting.phaseForwardG, 0.f, .95f), std::clamp(lighting.phaseBackwardG, -.95f, 0.f),
			std::clamp(settings.aerosolPhaseG, -.999f, .999f), std::lerp(.82f, .94f, std::clamp(1.f - std::abs(settings.silverLiningSpread), 0.f, 1.f)) }
	};
}

namespace
{
	/** @brief The captured directional light's, or the sun's. */
	float3 CloudLightDirection(const float3& a_sunDir, bool a_useSun)
	{
		// Ground shadow directions may be elevation-clamped or switched to a moon
		// while elevated clouds are still sunlit. Trace their actual solar column.
		if (a_useSun)
			return a_sunDir;
		const auto& direction = Snapshot::Core().dirLightDirection;  // zero for no light
		const float3 light{ -direction.x, -direction.y, -direction.z };
		const float lengthSq = light.x * light.x + light.y * light.y + light.z * light.z;
		if (!(lengthSq > 1e-6f))
			return a_sunDir;
		const float invLength = 1.0f / std::sqrt(lengthSq);
		return { light.x * invLength, light.y * invLength, light.z * invLength };
	}
}

void PhysicalSky::BindCloudPlacement()
{
	const auto adopted = VolumetricCloudsPasses::AdoptedMapSets();
	cloudPlacement.Bind(localNdfManager, cloudStormManager, voxelCloudManager, adopted ? &*adopted : nullptr, cloudAmbientWorldspace);
}

float2 PhysicalSky::CloudVolumeRangeKm() const
{
	auto range = settings.cloudLayer.low.GetNdfAltitudeRangeKm();
	const auto include = [&](float a_bottom, float a_top) {
		range.x = std::min(range.x, a_bottom * 0.001f);
		range.y = std::max(range.y, a_top * 0.001f);
	};
	if (const auto& local = cloudPlacement.Local().altitude; local.y > 0.f)
		include(local.x, local.x + local.y);
	if (const auto& storms = cloudPlacement.Storms(); !storms.Empty())
		include(storms.altitude.x, storms.altitude.y);
	if (const auto& voxels = cloudPlacement.Voxels(); !voxels.Empty())
		include(voxels.altitude.x, voxels.altitude.y);
	if (const auto& middle = settings.cloudLayer.middle; middle.enabled) {
		const auto altitude = middle.GetAltitudeRange();
		include(altitude.x, altitude.y);
	}
	return range;
}

void PhysicalSky::SetCloudAltitudes()
{
	const auto& layers = settings.cloudLayer;
	const auto range = CloudVolumeRangeKm();
	const float shadowBottomKm = layers.low.GetShadowBottomKm(range.x, settings.shadowVolumeRange, kShadowVolW);
	const float traceBottomKm = layers.cirrus.enabled ? std::min(range.x, layers.cirrus.GetAltitudeKm()) : range.x;
	const float traceTopKm = layers.cirrus.enabled ? std::max(range.y, layers.cirrus.GetAltitudeKm()) : range.y;
	cbData.lowestCloudAltitude = KilometersToGameUnits(traceBottomKm);
	cbData.highestCloudAltitude = KilometersToGameUnits(traceTopKm);
	cbData.volCloudLowBottom = KilometersToGameUnits(shadowBottomKm);
	cbData.volCloudLowThickness = KilometersToGameUnits(range.y - shadowBottomKm);
}

void PhysicalSky::RenderVolumetricClouds()
{
	const bool unified = globals::features::viewAtmosphere.IsPrepared();
	if (unified != volHistoryUnifiedMedium) {
		volMainHistoryValid = false;
		volHistoryUnifiedMedium = unified;
	}

	const float3 cloudLightDir = CloudLightDirection(cbData.sunDir, cbData.volCloudUseSun != 0);
	// The world's targets are the render size, so textureDim and frameDim are the same.
	const auto render = Util::RenderSize();
	const float2 textureDim(std::round(render.x), std::round(render.y));
	const float2 frameDim = { std::max(textureDim.x, 1.0f), std::max(textureDim.y, 1.0f) };
	const uint32_t renderW = static_cast<uint32_t>(frameDim.x);
	const uint32_t renderH = static_cast<uint32_t>(frameDim.y);

	auto& low = settings.cloudLayer.low;
	auto& cirrus = settings.cloudLayer.cirrus;
	const auto& middle = settings.cloudLayer.middle;
	const bool hasMiddleWeather = middle.enabled && midCloudMapManager.Weather();
	const auto middleAltitude = middle.GetAltitudeRange();
	const auto bandValue = [](float value, float lo, float hi, float fallback) {
		return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
	};
	const float bandAngle = (bandValue(middle.bands.direction, -360.f, 360.f, 0.f) + 90.f) * (std::numbers::pi_v<float> / 180.f);
	const float bandWavelength = bandValue(middle.bands.wavelength, 500.f, 16000.f, 2000.f) / Util::Units::GAME_UNIT_TO_M;
	const float bandCoverage = bandValue(middle.bands.coverage, 0.f, 1.f, 0.f);
	const float bandThickness = bandValue(middle.bands.thickness, 0.f, 1.f, 0.f);
	const float bandLift = bandValue(middle.bands.displacement, 0.f, .5f, 0.f) * bandValue(middle.thickness, 100.f, 4000.f, 800.f) / Util::Units::GAME_UNIT_TO_M;
	auto& lighting = settings.cloudLayer.lighting;

	low.ndfScale.x = std::clamp(low.ndfScale.x, 1.0f, 50.0f);
	low.ndfScale.y = std::clamp(low.ndfScale.y, 1.0f, 50.0f);

	const auto& previousWind = volMainHistoryValid ? volHistoryWind : volWind;
	auto offset = [](const std::array<double, 2>& value) -> float2 {
		return { static_cast<float>(value[0] / Util::Units::GAME_UNIT_TO_M), static_cast<float>(value[1] / Util::Units::GAME_UNIT_TO_M) };
	};
	auto delta = [](const std::array<double, 2>& current, const std::array<double, 2>& previous) -> float2 {
		return { static_cast<float>((current[0] - previous[0]) / Util::Units::GAME_UNIT_TO_M), static_cast<float>((current[1] - previous[1]) / Util::Units::GAME_UNIT_TO_M) };
	};
	const float2 noiseWindOffset = offset(volWind.lowOffset);
	const float2 windDelta = delta(volWind.lowOffset, previousWind.lowOffset);
	constexpr double phasePeriod = 6.283185307179586;
	const float2 lowAltitudeRange = low.GetNdfAltitudeRangeKm();
	const float lowCloudBaseKm = lowAltitudeRange.x;
	const float lowCloudTopKm = lowAltitudeRange.y;
	const float cloudCurvatureRadius = KilometersToGameUnits(low.GetCurvatureRadiusKm());
	const auto& local = cloudPlacement.Local();
	const float lowCloudTraceBottomKm = local.altitude.y > 0.f ? std::min(lowCloudBaseKm, local.altitude.x * 0.001f) : lowCloudBaseKm;
	const float lowCloudTraceTopKm = local.altitude.y > 0.f ? std::max(lowCloudTopKm, (local.altitude.x + local.altitude.y) * 0.001f) : lowCloudTopKm;
	const auto volumeRangeKm = CloudVolumeRangeKm();
	const auto& storms = cloudPlacement.Storms();
	const auto& voxels = cloudPlacement.Voxels();

	const uint32_t traceScale = settings.cloudHalfResTrace ? 2u : 1u;
	const uint32_t traceStride = 4u * traceScale;
	const uint32_t lowW = (renderW + traceStride - 1u) / traceStride;
	const uint32_t lowH = (renderH + traceStride - 1u) / traceStride;

	const auto cameraPosition = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	const float2 boundaryExtent = { KilometersToGameUnits(low.ndfScale.x * 2.f), KilometersToGameUnits(low.ndfScale.y * 2.f) };
	const float2 boundarySpacing = boundaryExtent / static_cast<float>(kCloudBoundaryCells);
	const float2 boundaryOrigin = {
		std::floor(cameraPosition.x / boundarySpacing.x) * boundarySpacing.x - boundaryExtent.x * 0.5f,
		std::floor(cameraPosition.y / boundarySpacing.y) * boundarySpacing.y - boundaryExtent.y * 0.5f
	};
	const auto cirrusTextures = cirrusMapManager.GetTextures();
	const bool renderCirrus = cirrus.enabled && bool(cirrusTextures);
	const CloudMiePhase lowCloudPhase(lighting.dropletDiameter);
	const bool ndfVoxelNoise = settings.cloudNoise.useVoxelNoise && voxelCloudManager.Noise();

	VolumetricCloudCB cloudData = {
		.rayMarchRange = KilometersToGameUnits(std::clamp(settings.rayMarchRange, 1.f, 64.f)),
		.shadowVolumeRange = KilometersToGameUnits(settings.shadowVolumeRange),
		.marchStepScale = std::clamp(settings.marchStepScale, 0.0625f, 4.f),
		.cloudFrameIndex = volFrameIndex,

		.rcpFrameDim = float2(1.0f) / textureDim,
		.activeFrameDim = { static_cast<float>(renderW), static_cast<float>(renderH) },
		.lowFrameDim = { static_cast<float>(lowW), static_cast<float>(lowH) },
		.previousFrameDim = volHistoryFrameDim,

		.dirlightDir = cloudLightDir,
		.bottomZ = cbData.zBottom,
		.previousCamera = volHistoryCamera,
		.planetRadius = cbData.rPlanet,

		.lowestCloudAltitude = KilometersToGameUnits(volumeRangeKm.x),
		.highestCloudAltitude = KilometersToGameUnits(volumeRangeKm.y),
		.lowCloudBaseAltitude = KilometersToGameUnits(lowCloudBaseKm),
		.lowCloudTopAltitude = KilometersToGameUnits(lowCloudTopKm),

		.lowCloudTraceBottomAltitude = KilometersToGameUnits(lowCloudTraceBottomKm),
		.lowCloudTraceTopAltitude = KilometersToGameUnits(lowCloudTraceTopKm),
		.cloudCurvatureRadius = cloudCurvatureRadius,
		.cloudEvolutionDelta = static_cast<float>((volWind.phase - previousWind.phase) / (phasePeriod * 0.0034834063 * Util::Units::GAME_UNIT_TO_M)),

		.shadowVolumeBottom = KilometersToGameUnits(low.GetShadowBottomKm(volumeRangeKm.x, settings.shadowVolumeRange, kShadowVolW)),
		.shadowVolumeTop = KilometersToGameUnits(volumeRangeKm.y),
		.historyValid = volMainHistoryValid ? 1u : 0u,
		.cirrusEnabled = renderCirrus ? 1u : 0u,

		.lowNdfFrequency = { Util::Units::GAME_UNIT_TO_KM / low.ndfScale.x, Util::Units::GAME_UNIT_TO_KM / low.ndfScale.y },
		.noiseWindOffset = noiseWindOffset,
		.cloudWindDelta = windDelta,
		.cloudShapeShear = volWind.shear / Util::Units::GAME_UNIT_TO_M,
		.previousShapeShear = previousWind.shear / Util::Units::GAME_UNIT_TO_M,
		.cirrusWindOffset = offset(volWind.highOffset),

		.cirrusWindDelta = delta(volWind.highOffset, previousWind.highOffset),
		.cirrusAltitude = KilometersToGameUnits(cirrus.GetAltitudeKm()),
		.cirrusUvInvSize = 1.f / cirrus.GetUvSize(),

		.cirrusDensityScale = std::max(cirrus.densityScale, 0.f),
		.cirrusLightThickness = std::max(lighting.cirrusLightThickness, 1.f),
		.phaseForwardG = std::clamp(lighting.phaseForwardG, 0.f, 0.95f),
		.phaseBackwardG = std::clamp(lighting.phaseBackwardG, -0.95f, 0.f),

		.lowDensityScale = std::max(low.densityScale, 0.f),
		.coverageBottomPower = 1.f - 0.75f * std::clamp(low.bottomSpreadScale, 0.f, 1.f),
		.coverageHeightRange = std::clamp(low.bottomSpreadHeight, 0.001f, 1.f),
		.bottomDensityPower = 2.f + 4.f * std::clamp(low.bottomSoftness, 0.f, 1.f),

		.bottomDensityWidth = 10.f * std::clamp(low.bottomSoftnessHeight, 0.f, 1.f),
		.topExpansion = std::clamp(low.topExpansionScale, 0.f, 1.f),
		.scatterDensityThreshold = std::max(lighting.scatterDensityThreshold, 0.001f),
		.scatterDensityPower = std::max(lighting.scatterDensityPower, 0.01f),

		.cloudLightingScale = std::max(lighting.brightness, 0.f),
		.sunExtinction = std::max(lighting.sunExtinction, 0.f),
		.viewExtinction = std::max(lighting.viewExtinction, 0.f),
		.ambientStrength = std::max(lighting.ambientStrength, 0.f),

		.msAlbedo = std::clamp(lighting.msAlbedo, 0.f, 0.9999f),
		.msStrength = std::max(lighting.msStrength, 0.f),

		.cloudEvolution = { static_cast<float>(std::fmod(volWind.phase, phasePeriod)), volWind.disturbance,
			static_cast<float>(std::fmod(previousWind.phase, phasePeriod)), previousWind.disturbance },
		.previousViewProj = volHistoryViewProj,

		.ndfBoundaryRect = { boundaryOrigin.x, boundaryOrigin.y, boundaryOrigin.x + boundaryExtent.x, boundaryOrigin.y + boundaryExtent.y },
		.localNdfRect = local.rect,
		.localNdfAltitude = local.altitude,
		.localNdfAuxiliary = ndfManager.GetHeightAuxiliaryRange(),
		.lowCloudPhase = lowCloudPhase.coefficients,
		.stormCount = storms.Count(),
		.voxelCount = voxels.Count(),
		.voxelAltitude = voxels.altitude,
		.skipShapeNoise = settings.cloudNoise.skipShapeNoise ? 1u : 0u,
		.useVoxelNoise = ndfVoxelNoise ? 1u : 0u,
		.noisePadding = { volMainHistoryValid ? volHistoryCurvatureRadius : cloudCurvatureRadius, cloudWeatherChanged ? 1.f / 32.f : 0.f },
		.middleLayer = { KilometersToGameUnits(middleAltitude.x * .001f), KilometersToGameUnits(middleAltitude.y * .001f),
			hasMiddleWeather && std::isfinite(middle.densityScale) ? std::clamp(middle.densityScale, 0.f, 1.f) : 0.f,
			Util::Units::GAME_UNIT_TO_M / (16384.f * (std::isfinite(middle.uvSize) ? std::clamp(middle.uvSize, .01f, 100.f) : 1.f)) },
		.middleShape = { std::isfinite(middle.edgeSoftness) ? std::clamp(middle.edgeSoftness, .01f, .49f) : .1f,
			0.f,
			Util::Units::GAME_UNIT_TO_M / (std::isfinite(middle.detailScale) ? std::clamp(middle.detailScale, 200.f, 4000.f) : 256.f),
			static_cast<float>(std::min(middle.detailMode, 1u)) },
		.middleCells = { std::isfinite(middle.cellFrequency) ? std::clamp(middle.cellFrequency, .25f, 16.f) : 2.f,
			std::isfinite(middle.cellStrength) ? std::clamp(middle.cellStrength, 0.f, 1.f) : .9f,
			std::isfinite(middle.stratusCellStrength) ? std::clamp(middle.stratusCellStrength, 0.f, 1.f) : .1f,
			std::isfinite(middle.warpStrength) ? std::clamp(middle.warpStrength, 0.f, .5f) : .1f },
		.middleBands = { std::cos(bandAngle) / bandWavelength, std::sin(bandAngle) / bandWavelength,
			bandValue(middle.bands.warp, 0.f, 1.f, .25f), bandCoverage },
		.middleBandShape = { bandThickness, bandLift, bandWavelength, bandCoverage + bandThickness + bandLift > 0.f ? 1.f : 0.f },
		.cloudTraceScale = traceScale,
		.cloudAmbientSHOnly = settings.cloudAmbientSHOnly ? 1u : 0u,
		.cloudCascadeShadows = settings.cloudCascadeShadows ? 1u : 0u,
	};
	cloudStormManager.UpdateLighting(lighting.dropletDiameter);
	// The storms kept for older maps move too, as they may be the ones drawn.
	const auto moveStorms = [&](auto& a_storms) {
		a_storms.UpdateMotion(volWind.stormTime, previousWind.stormTime,
			CloudVelocity(settings.cloudLayer.wind.lowVelocity), CloudVelocity(settings.cloudLayer.wind.highVelocity),
			(lowAltitudeRange.x + lowAltitudeRange.y) * 500.f, settings.cloudLayer.cirrus.GetAltitudeKm() * 1000.f);
	};
	moveStorms(cloudStormManager.Storms());
	moveStorms(cloudPlacement);
	cloudData.msTransportExtinction = 1.f - cloudData.msAlbedo * static_cast<float>(lowCloudPhase.MeanCosine());
	cloudData.msBoundaryWidth = std::clamp(lighting.msBoundaryWidth, 1.f, 200.f);
	cloudData.msCalibration = CloudMsCoefficients(cloudData.msAlbedo, lowCloudPhase);
	const VolumetricCloudsPasses::Frame frame{ .cloud = &cloudData,
		.textureDim = textureDim,
		.frameDim = frameDim,
		.renderW = renderW,
		.renderH = renderH,
		.lowW = lowW,
		.lowH = lowH,
		.camera = { cameraPosition.x, cameraPosition.y, cameraPosition.z },
		.boundaryOrigin = boundaryOrigin,
		.boundarySpacing = boundarySpacing,
		.noiseWindOffset = noiseWindOffset,
		.ambientPhase = lowCloudPhase.AmbientPhase(cloudData.msAlbedo),
		.renderCirrus = renderCirrus,
		.voxelActive = !voxels.Empty() };
	VolumetricCloudsPasses::Get().Stage(*this, frame);
}
