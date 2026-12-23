#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGCloudMaps.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/PhysicalSky/VolumetricCloudsInternal.h"
#include "Features/PostProcessing/RasterPass.h"
#include "Features/TerrainShadows.h"
#include "Features/ViewAtmosphere.h"
#include "Globals.h"
#include "Snapshot/Holders.h"
#include "State.h"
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
	using VolumetricCloudsDetail::CloudMiePhase;
	using VolumetricCloudsDetail::CloudMsCoefficients;
	using VolumetricCloudsDetail::CloudVelocity;
	using VolumetricCloudsDetail::KilometersToGameUnits;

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
}

namespace VolumetricCloudsDetail
{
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
}

namespace
{
	float CloudUnitParameter(float value)
	{
		return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f;
	}

	bool IsVolumeTexture(ID3D11ShaderResourceView* srv)
	{
		if (!srv)
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		srv->GetDesc(&desc);
		return desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D && NdfManager::IsLinearFormat(desc.Format, 4);
	}

	constexpr DXGI_FORMAT kHistoryRadianceFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

	/** @brief Creates a single-mip 2D texture with an SRV and a UAV. In the graph modes a graph twin, published under a_id when given. */
	eastl::unique_ptr<Texture2D> CreateCloudTexture(uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, const char* a_name, std::string_view a_id = {})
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
		D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {
			.Format = tex_desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {
			.Format = tex_desc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		if (auto* twin = ORGVolumetricClouds::MakeTexture2D(tex_desc, a_name, a_id))
			return eastl::unique_ptr<Texture2D>(twin);
		auto texture = eastl::make_unique<Texture2D>(tex_desc, a_name);
		texture->CreateSRV(srv_desc);
		texture->CreateUAV(uav_desc);
		return texture;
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

void PhysicalSky::LoadCloudTextures()
{
	volMainHistoryValid = false;
	cloudAmbientValid = false;
	auto loadDDS = [&](const wchar_t* path, winrt::com_ptr<ID3D11ShaderResourceView>& srv, bool required = false) {
		srv = nullptr;
		const auto key = NdfTextureManager::Key(path);
		std::error_code error;
		if (!std::filesystem::exists(path, error) && !error && !required) {
			if (ndfTexManager.texList.erase(key))
				++ndfTexManager.revision;
			ndfTexManager.loadResults.erase(key);
			return;
		}
		ndfTexManager.EnsureLoaded(key);
		srv.copy_from(ndfTexManager.Query(key));
	};

	loadDDS(L"Data\\Textures\\PhysicalSky\\NubisCloudShapeNoise.dds", importedShapeNoiseSrv, !settings.cloudNoise.procedural);
	if (importedShapeNoiseSrv && !IsVolumeTexture(importedShapeNoiseSrv.get())) {
		logger::warn("Ignoring Nubis noise composite because it is not a linear RGBA 3D texture.");
		importedShapeNoiseSrv = nullptr;
	}

	loadDDS(L"Data\\Textures\\PhysicalSky\\NubisVerticalProfile.dds", cloudProfileLutSrv, true);
	loadDDS(L"Data\\Textures\\PhysicalSky\\NubisVerticalAdjustment.dds", importedAdjustmentLutSrv, true);
	if (cloudProfileLutSrv && !NdfManager::IsTextureNdf(cloudProfileLutSrv.get(), 2)) {
		logger::warn("Cloud profile DDS must be a linear 2D texture with at least RG channels.");
		cloudProfileLutSrv = nullptr;
	}
	if (importedAdjustmentLutSrv && !NdfManager::IsTextureNdf(importedAdjustmentLutSrv.get(), 3)) {
		logger::warn("Cloud adjustment DDS must be a linear 2D texture with at least RGB channels.");
		importedAdjustmentLutSrv = nullptr;
	}
	baseShapeNoiseSrv = importedShapeNoiseSrv;
	cloudAdjustmentLutSrv = importedAdjustmentLutSrv;
	cloudCrossSectionDirty = true;
}

void PhysicalSky::SetupVolumetricResources()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	logger::debug("Setting up volumetric cloud resources...");

	debugCubeFaceSrvs.clear();
	texturePreview.ClearShaderCache();
	{
		auto createBounds = [](uint32_t size, const char* name, DXGI_FORMAT format = DXGI_FORMAT_R32G32_FLOAT) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = size;
			desc.MipLevels = desc.ArraySize = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (auto* twin = ORGVolumetricClouds::MakeTexture2D(desc, name))
				return eastl::unique_ptr<Texture2D>(twin);
			auto texture = eastl::make_unique<Texture2D>(desc, name);
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = desc.Format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MipLevels = 1;
			texture->CreateSRV(srv);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = desc.Format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			texture->CreateUAV(uav);
			return texture;
		};
		texCloudHeightBounds = createBounds(1, "PhysicalSky::CloudHeightBounds");
		texCloudHeightBoundsTiles = createBounds(16, "PhysicalSky::CloudHeightBoundsTiles", DXGI_FORMAT_R32G32B32A32_FLOAT);
		texCloudWeatherBounds = createBounds(1, "PhysicalSky::CloudWeatherBounds");
	}

	// Tileable sampler (wrap all axes)
	{
		D3D11_SAMPLER_DESC desc = {};
		desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		desc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		desc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		desc.MaxAnisotropy = 1;
		desc.MinLOD = 0;
		desc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&desc, sampTileable.put()));
	}

	// Volumetric cloud constants
	{
		volCloudCb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<VolumetricCloudCB>());
		cloudDispatchCb = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<Util::ScreenRect>(), "PhysicalSky::CloudDispatch");
	}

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
		// A graph twin in the graph modes, where the graph draws it.
		texCloudCrossSection = ORGCloudMaps::MakeTexture2D(desc, "PhysicalSky::CloudCrossSection");
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = desc.Format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		texCloudCrossSection->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = desc.Format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		texCloudCrossSection->CreateUAV(uav);
		cloudCrossSectionCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CloudCrossSectionCB>());
		cloudCrossSectionReady = false;
		cloudCrossSectionDirty = true;
	}

	{
		D3D11_TEXTURE2D_DESC texDesc{
			.Width = 6,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		if (auto* twin = ORGVolumetricClouds::MakeTexture2D(texDesc, "PhysicalSky::VolumetricCloudAmbientSH")) {
			texVolCloudAmbientSH.reset(twin);
		} else {
			texVolCloudAmbientSH = eastl::make_unique<Texture2D>(texDesc, "PhysicalSky::VolumetricCloudAmbientSH");
			texVolCloudAmbientSH->CreateSRV(srvDesc);
			texVolCloudAmbientSH->CreateUAV(uavDesc);
		}
		texDesc.Width = 8;
		texDesc.Height = 8;
		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		if (auto* twin = ORGVolumetricClouds::MakeTexture2D(texDesc, "PhysicalSky::CloudAmbientPartial")) {
			texCloudAmbientPartial.reset(twin);
		} else {
			texCloudAmbientPartial = eastl::make_unique<Texture2D>(texDesc, "PhysicalSky::CloudAmbientPartial");
			texCloudAmbientPartial->CreateSRV(srvDesc);
			texCloudAmbientPartial->CreateUAV(uavDesc);
		}
	}

	// Get main render target dimensions for TR/Lum textures
	auto renderer = CS_ENGINE_READ(Renderer, Other, RE::BSGraphics::Renderer::GetSingleton());
	auto& mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC mainDesc;
	REX::W32::AsReal(mainTex.texture)->GetDesc(&mainDesc);

	cloudAmbientVolumeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CloudAmbientVolumeCB>(), "PhysicalSky::CloudAmbientVolumeConstants");

	const uint32_t lowW = std::max(1u, (mainDesc.Width + 3u) / 4u);
	const uint32_t lowH = std::max(1u, (mainDesc.Height + 3u) / 4u);
	// A trace target, or one texel per a_tile x a_tile tile of it. On the render graph it follows the render size.
	const auto createTrace = [&](DXGI_FORMAT a_format, const char* a_name, uint32_t a_tile = 1, const float (&a_neutral)[4] = kClearLuminance) {
		const D3D11_TEXTURE2D_DESC desc{ .MipLevels = 1,
			.ArraySize = 1,
			.Format = a_format,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		if (auto* twin = ORGVolumetricClouds::MakeTraceTarget(desc, a_name, a_tile, { a_neutral[0], a_neutral[1], a_neutral[2], a_neutral[3] }))
			return eastl::unique_ptr<Texture2D>(twin);
		return CreateCloudTexture((lowW + a_tile - 1u) / a_tile, (lowH + a_tile - 1u) / a_tile, a_format, a_name);
	};
	texVolLowTr = createTrace(DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudTraceTr", 1, kClearTransmittance);
	texVolLowLum = createTrace(kHistoryRadianceFormat, "PhysicalSky::CloudTraceLum");
	texVolLowAux = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudTraceAux");
	texLightningTrace = createTrace(DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningTrace");
	texVolStormMotion = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudStormMotion");
	texStormTiles = createTrace(DXGI_FORMAT_R32_UINT, "PhysicalSky::StormTiles", 8);
	texUpperTiles = createTrace(DXGI_FORMAT_R32_UINT, "PhysicalSky::UpperCloudTiles", 8);
	{
		D3D11_TEXTURE2D_DESC desc = texVolLowAux->desc;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		if (auto* twin = ORGVolumetricClouds::MakeTraceTarget(desc, "PhysicalSky::CloudBoundary", 1, {})) {
			texCloudBoundary.reset(twin);
		} else {
			texCloudBoundary = eastl::make_unique<Texture2D>(desc, "PhysicalSky::CloudBoundary");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = desc.Format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MipLevels = 1;
			texCloudBoundary->CreateSRV(srv);
			D3D11_RENDER_TARGET_VIEW_DESC rtv{};
			rtv.Format = desc.Format;
			rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			texCloudBoundary->CreateRTV(rtv);
		}
		cloudBoundaryCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CloudBoundaryCB>());

		std::vector<uint32_t> indices;
		indices.reserve(kCloudBoundaryCells * kCloudBoundaryCells * 6u);
		for (uint32_t y = 0; y < kCloudBoundaryCells; ++y) {
			for (uint32_t x = 0; x < kCloudBoundaryCells; ++x) {
				const uint32_t v = y * (kCloudBoundaryCells + 1u) + x;
				const uint32_t next = v + kCloudBoundaryCells + 1u;
				indices.insert(indices.end(), { v, v + 1u, next, v + 1u, next + 1u, next });
			}
		}
		D3D11_BUFFER_DESC indexDesc{};
		indexDesc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(uint32_t));
		indexDesc.Usage = D3D11_USAGE_IMMUTABLE;
		indexDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA indexData{};
		indexData.pSysMem = indices.data();
		cloudBoundaryIndices = nullptr;
		DX::ThrowIfFailed(device->CreateBuffer(&indexDesc, &indexData, cloudBoundaryIndices.put()));

		D3D11_BLEND_DESC blend{};
		auto& target = blend.RenderTarget[0];
		target.BlendEnable = TRUE;
		target.SrcBlend = target.DestBlend = D3D11_BLEND_ONE;
		target.BlendOp = D3D11_BLEND_OP_MIN;
		target.SrcBlendAlpha = target.DestBlendAlpha = D3D11_BLEND_ONE;
		target.BlendOpAlpha = D3D11_BLEND_OP_MIN;
		target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		cloudBoundaryBlend = nullptr;
		DX::ThrowIfFailed(device->CreateBlendState(&blend, cloudBoundaryBlend.put()));
		D3D11_RASTERIZER_DESC raster{};
		raster.FillMode = D3D11_FILL_SOLID;
		raster.CullMode = D3D11_CULL_NONE;
		// The camera basis reverses the boundary mesh winding.
		raster.FrontCounterClockwise = TRUE;
		cloudBoundaryRasterizer = nullptr;
		DX::ThrowIfFailed(device->CreateRasterizerState(&raster, cloudBoundaryRasterizer.put()));
		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
		cloudBoundaryDepth = nullptr;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depth, cloudBoundaryDepth.put()));
	}
	texUpperSunDepth = CreateCloudTexture(256, 256, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::UpperSunDepth");
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = kMiddleBoundsSize;
		desc.MipLevels = kMiddleBoundsLevels;
		desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32G32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = desc.Format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = kMiddleBoundsLevels;
		if (auto* twin = ORGVolumetricClouds::MakeTexture2D(desc, "PhysicalSky::MiddleCloudBounds")) {
			texMiddleBounds.reset(twin);
		} else {
			texMiddleBounds = eastl::make_unique<Texture2D>(desc, "PhysicalSky::MiddleCloudBounds");
			texMiddleBounds->CreateSRV(srv);
		}
		for (uint32_t mip = 0; mip < kMiddleBoundsLevels; ++mip) {
			srv.Texture2D.MostDetailedMip = mip;
			srv.Texture2D.MipLevels = 1;
			middleBoundsSrvs[mip] = nullptr;
			DX::ThrowIfFailed(device->CreateShaderResourceView(texMiddleBounds->resource.get(), &srv, middleBoundsSrvs[mip].put()));
			Util::SetResourceName(middleBoundsSrvs[mip].get(), "PhysicalSky::MiddleCloudBounds Mip%u SRV", mip);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = desc.Format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uav.Texture2D.MipSlice = mip;
			middleBoundsUavs[mip] = nullptr;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(texMiddleBounds->resource.get(), &uav, middleBoundsUavs[mip].put()));
			Util::SetResourceName(middleBoundsUavs[mip].get(), "PhysicalSky::MiddleCloudBounds Mip%u UAV", mip);
		}
		middleBoundsDirty = true;
	}
	texVoxelTraceTr = createTrace(DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VoxelTraceTr", 1, kClearTransmittance);
	texVoxelTraceLum = createTrace(kHistoryRadianceFormat, "PhysicalSky::VoxelTraceLum");
	texVoxelTraceAux = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VoxelTraceAux");
	texVoxelTraceMotion = createTrace(DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VoxelTraceMotion");
	texVoxelTraceLightning = createTrace(DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::VoxelTraceLightning");

	auto createCube = [](uint32_t size, DXGI_FORMAT format, const char* name, std::string_view id = {}) {
		D3D11_TEXTURE2D_DESC desc = {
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
		D3D11_SHADER_RESOURCE_VIEW_DESC srv = {
			.Format = desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE,
			.TextureCube = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav = {
			.Format = desc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
			.Texture2DArray = { .MipSlice = 0, .FirstArraySlice = 0, .ArraySize = 6 }
		};
		if (auto* twin = ORGVolumetricClouds::MakeTexture2D(desc, name, id))
			return eastl::unique_ptr<Texture2D>(twin);
		auto texture = eastl::make_unique<Texture2D>(desc, name);
		texture->CreateSRV(srv);
		texture->CreateUAV(uav);
		return texture;
	};
	texVolCubeTr = createCube(kVolCubeSize, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VolCubeTr", ORGVolumetricClouds::kVolCubeTrId);
	texVolCubeLum = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeLum", ORGVolumetricClouds::kVolCubeLumId);
	texVolCubeAux = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeAux", ORGVolumetricClouds::kVolCubeDepthId);
	texVolCubeHistoryTr = createCube(kVolCubeSize, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VolCubeHistoryTr");
	texVolCubeHistoryLum = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeHistoryLum");
	texVolCubeHistoryAux = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeHistoryAux");
	texVolCubeTraceTr = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::VolCubeTraceTr");
	texVolCubeTraceLum = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeTraceLum");
	texVolCubeTraceAux = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeTraceAux");
	texLightningCubeTrace = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningCubeTrace");
	texLightningCubeMask = createCube(kVolCubeSize, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningCubeMask");
	texLightningCubeHistory = createCube(kVolCubeSize, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningCubeHistory");
	texLightningCubeLum = createCube(kVolCubeSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::LightningCubeRadiance", ORGVolumetricClouds::kLightningReflectionId);
	texVolCubeStormMotion = createCube(kVolCubeSize / 4u, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::VolCubeStormMotion");
	constexpr UINT kCubeTraceTexels = (kVolCubeSize / 4u) * (kVolCubeSize / 4u) * 6u;
	cloudReflectionLower = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<CloudReflectionLayer>(kCubeTraceTexels, true, false),
		kCubeTraceTexels, "PhysicalSky::CloudReflectionLower");
	cloudReflectionLower->CreateUAV();
	// In the graph modes the cloud client's first run clears them (ORGVolumetricClouds).
	const bool graph = ORGVolumetricClouds::On();
	if (!graph)
		for (auto* texture : { texLightningTrace.get(), texLightningCubeTrace.get(), texLightningCubeMask.get(), texLightningCubeHistory.get(), texLightningCubeLum.get() })
			context->ClearUnorderedAccessViewFloat(texture->uav.get(), kClearLuminance);
	lightning.SetupResources();
	if (!graph) {
		context->ClearUnorderedAccessViewFloat(texVolCubeTr->uav.get(), kClearTransmittance);
		context->ClearUnorderedAccessViewFloat(texVolCubeLum->uav.get(), kClearLuminance);
		context->ClearUnorderedAccessViewFloat(texVolCubeAux->uav.get(), kClearLuminance);
	}
	volMainHistoryValid = false;

	// Shadow volume 3D texture
	{
		D3D11_TEXTURE3D_DESC tex3d_desc = {
			.Width = kShadowVolW,
			.Height = kShadowVolH,
			.Depth = kShadowVolD,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {
			.Format = tex3d_desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
			.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {
			.Format = tex3d_desc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
			.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = kShadowVolD }
		};

		const auto createShadowVolume = [&](const char* name) {
			auto texture = eastl::make_unique<Texture3D>(tex3d_desc, name);
			texture->CreateSRV(srv_desc);
			texture->CreateUAV(uav_desc);
			return texture;
		};
		if (auto* twin = ORGVolumetricClouds::MakeTexture3D(tex3d_desc, "PhysicalSky::VolumetricCloudShadowVolume", ORGVolumetricClouds::kShadowVolumeId)) {
			// The graph keeps the published volume fixed and copies it into the history each frame.
			texShadowVolume.reset(twin);
			texShadowVolumeHistory.reset(ORGVolumetricClouds::MakeTexture3D(tex3d_desc, "PhysicalSky::VolumetricCloudShadowVolumeHistory"));
		} else {
			// The filtered volume and its history swap every frame, so their names alternate.
			texShadowVolume = createShadowVolume("PhysicalSky::VolumetricCloudShadowVolume A");
			texShadowVolumeHistory = createShadowVolume("PhysicalSky::VolumetricCloudShadowVolume B");
		}
		if (auto* twin = ORGVolumetricClouds::MakeTexture3D(tex3d_desc, "PhysicalSky::CloudShadowIntegration")) {
			texShadowVolumeRaw.reset(twin);
		} else {
			texShadowVolumeRaw = createShadowVolume("PhysicalSky::CloudShadowIntegration");
		}

		// Metadata row plus endpoint-inclusive vertical mean transmittance profile.
		texCloudShadowMean = CreateCloudTexture(1, kShadowMeanHeights + 1u, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudShadowMean",
			ORGVolumetricClouds::kCloudShadowMeanId);
		if (!graph) {
			context->ClearUnorderedAccessViewFloat(texShadowVolume->uav.get(), kClearShadowVolume);
			context->ClearUnorderedAccessViewFloat(texShadowVolumeHistory->uav.get(), kClearShadowVolume);
			context->ClearUnorderedAccessViewFloat(texShadowVolumeRaw->uav.get(), kClearShadowVolume);
			context->ClearUnorderedAccessViewFloat(texCloudShadowMean->uav.get(), kClearLuminance);
		}
	}

	// Load textures and NDF
	LoadCloudTextures();
	ndfManager.SetupResources();
	localNdfManager.SetupResources();
	cirrusMapManager.SetupResources();
	midCloudMapManager.SetupResources();
	cloudStormManager.SetupResources();
	cloudNoiseGenerator.SetupResources();
	// On the render graph the full-resolution targets exist from the start, one texel while the clouds are off, so their ids
	// are published before any reader declares them.
	// The ambient transport volumes too: the graph declares them at its setup, so they are not made on first use there.
	if (ORGVolumetricClouds::On()) {
		EnsureVolumetricScreenResources();
		EnsureCloudAmbientTransportResources();
	}
	ORGVolumetricClouds::Get().Setup(*this);
}

/** @brief Full-resolution cloud targets, created together on first use. */
static constexpr struct
{
	eastl::unique_ptr<Texture2D> PhysicalSky::* texture;
	DXGI_FORMAT format;
	const char* name;
	std::string_view id = {};     // the graph twin's published id (ORGVolumetricClouds)
	bool transmittance = false;  // neutral is kClearTransmittance, else kClearLuminance (ClearVolumetricToNeutral)
	bool lightning = false;      // the graph twin has memory only around strikes (MemoryDemand::Use::Lightning)
} kScreenTargets[] = {
	{ &PhysicalSky::texLightningMask, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningMask", {}, false, true },
	{ &PhysicalSky::texLightningHistory, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::LightningHistory", {}, false, true },
	{ &PhysicalSky::texLightningChannels, kHistoryRadianceFormat, "PhysicalSky::LightningChannels", ORGVolumetricClouds::kLightningChannelsId, false, true },
	{ &PhysicalSky::texVolFilteredTr, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudFilteredTr", ORGVolumetricClouds::kVolTrId, true },
	{ &PhysicalSky::texVolFilteredLum, kHistoryRadianceFormat, "PhysicalSky::CloudFilteredLum", ORGVolumetricClouds::kVolLumId },
	{ &PhysicalSky::texVolFilteredAux, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudFilteredAux", ORGVolumetricClouds::kVolAuxId },
	{ &PhysicalSky::texVolTr, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudTr", ORGVolumetricClouds::kVolTrCurrentId, true },
	{ &PhysicalSky::texVolLum, kHistoryRadianceFormat, "PhysicalSky::CloudLum", ORGVolumetricClouds::kVolLumCurrentId },
	{ &PhysicalSky::texVolAux, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudAux" },
	{ &PhysicalSky::texVolHistoryTr, DXGI_FORMAT_R16_FLOAT, "PhysicalSky::CloudHistoryTr", ORGVolumetricClouds::kVolTrCurrent1Id, true },
	{ &PhysicalSky::texVolHistoryLum, kHistoryRadianceFormat, "PhysicalSky::CloudHistoryLum", ORGVolumetricClouds::kVolLumCurrent1Id },
	{ &PhysicalSky::texVolHistoryAux, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudHistoryAux" },
};

namespace
{
	/**
	* @brief The full-resolution cloud targets that hold memory. A target of one texel (the render graph's while the clouds are off
	* or idle) holds none.
	*/
	::Snapshot::Holders::Count CloudScreenTargetCount()
	{
		::Snapshot::Holders::Count count;
		const auto& sky = globals::features::physicalSky;
		for (const auto& target : kScreenTargets) {
			const auto& texture = sky.*target.texture;
			if (!texture || texture->desc.Width * texture->desc.Height <= 1)
				continue;
			const std::uint64_t texel = target.format == DXGI_FORMAT_R16_FLOAT ? 2 : target.format == DXGI_FORMAT_R16G16_FLOAT ? 4 : 8;
			++count.items;
			count.bytes += texel * texture->desc.Width * texture->desc.Height;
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

bool PhysicalSky::EnsureVolumetricScreenResources()
{
	if (texVolTr) {
		assert(std::ranges::all_of(kScreenTargets, [this](const auto& target) { return this->*target.texture != nullptr; }));
		return true;
	}

	D3D11_TEXTURE2D_DESC mainDesc;
	REX::W32::AsReal(CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture)->GetDesc(&mainDesc);
	try {
		for (const auto& target : kScreenTargets) {
			if (ORGVolumetricClouds::On()) {
				// Declared on the render size and the toggles, born neutral (ORGVolumetricClouds::MakeScreenTarget).
				const D3D11_TEXTURE2D_DESC desc{ .Width = mainDesc.Width,
					.Height = mainDesc.Height,
					.MipLevels = 1,
					.ArraySize = 1,
					.Format = target.format,
					.SampleDesc = { .Count = 1, .Quality = 0 },
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
				// Null without an active render graph: a D3D11 texture then.
				const auto& neutral = target.transmittance ? kClearTransmittance : kClearLuminance;
				if (auto* twin = ORGVolumetricClouds::MakeScreenTarget(desc, target.name, target.id, { neutral[0], neutral[1], neutral[2], neutral[3] }, target.lightning)) {
					(this->*target.texture).reset(twin);
					continue;
				}
			}
			this->*target.texture = CreateCloudTexture(mainDesc.Width, mainDesc.Height, target.format, target.name, target.id);
		}
	} catch (const std::exception& e) {
		logger::error("[PhysicalSky] Failed to create the volumetric cloud screen targets ({}), disabling volumetric clouds for this session", e.what());
		for (const auto& target : kScreenTargets)
			(this->*target.texture).reset();
		volumetricScreenResourcesFailed = true;
		return false;
	}

	// New targets are read before the first cloud pass writes them.
	ClearVolumetricToNeutral();
	volMainHistoryValid = false;
	return true;
}

void PhysicalSky::ReleaseVolumetricScreenResources()
{
	// D3D11 only: on the render graph the members are wrappers its adoptions re-point (ORGVolumetricClouds::WantScreenTargets).
	if (ORGVolumetricClouds::On())
		return;
	// Cloud transmittance and luminance sit on t110-t111, the lightning channels on t113 (see Reset and
	// RenderVolumetricClouds) and the filtered aux target on t116 (ViewAtmosphere::CompositeAfterWater):
	// unbind them so the freed targets are not held by the pixel shader stage.
	ID3D11ShaderResourceView* nullViews[2] = {};
	globals::d3d::context->PSSetShaderResources(110, 2, nullViews);
	globals::d3d::context->PSSetShaderResources(113, 1, nullViews);
	globals::d3d::context->PSSetShaderResources(116, 1, nullViews);
	for (const auto& target : kScreenTargets)
		(this->*target.texture).reset();
	volMainHistoryValid = false;
	volHistoryFrameDim = float2{};
}

bool PhysicalSky::EnsureCloudAmbientTransportResources()
{
	if (texCloudAmbientSweep)
		return true;
	if (cloudAmbientResourcesFailed)
		return false;

	try {
		texCloudAmbientLighting = CreateCloudTexture(512, 7, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudAmbientLighting");
		texCloudAmbientBoundary = CreateCloudTexture(26, 15, DXGI_FORMAT_R32G32B32A32_FLOAT, "PhysicalSky::CloudAmbientBoundary");
		for (uint32_t i = 0; i < texCloudAmbientLayout.size(); ++i)
			texCloudAmbientLayout[i] = CreateCloudTexture(5, kCloudAmbientCascadeCount, DXGI_FORMAT_R32G32B32A32_FLOAT, fmt::format("PhysicalSky::CloudAmbientLayout{}", i).c_str());
		auto createVolume = [](uint32_t width, uint32_t height, uint32_t depth, DXGI_FORMAT format, const std::string& name) {
			D3D11_TEXTURE3D_DESC desc = {
				.Width = width,
				.Height = height,
				.Depth = depth,
				.MipLevels = 1,
				.Format = format,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC srv = {
				.Format = format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
				.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
			};
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav = {
				.Format = format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
				.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = depth }
			};
			if (auto* twin = ORGVolumetricClouds::MakeTexture3D(desc, name.c_str()))
				return eastl::unique_ptr<Texture3D>(twin);
			auto texture = eastl::make_unique<Texture3D>(desc, name.c_str());
			texture->CreateSRV(srv);
			texture->CreateUAV(uav);
			return texture;
		};
		texCloudAmbientDensity = createVolume(kCloudAmbientVolumeWidth, kCloudAmbientVolumeWidth, kCloudAmbientVolumeDepth, DXGI_FORMAT_R16G16_FLOAT, "PhysicalSky::CloudAmbientDensity");
		for (uint32_t cascade = 0; cascade < kCloudAmbientCascadeCount; ++cascade) {
			const uint32_t width = cascade == 0 ? kCloudAmbientVolumeWidth : kCloudAmbientVolumeWidth / 2;
			texCloudAmbientView[cascade] = createVolume(width, width, width / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, fmt::format("PhysicalSky::CloudAmbientView{}", cascade));
			for (uint32_t i = 0; i < 2; ++i)
				texCloudAmbientSource[cascade][i] = createVolume(width, width, width / 2 * 9, DXGI_FORMAT_R16G16B16A16_FLOAT, fmt::format("PhysicalSky::CloudAmbientMoments{}_{}", cascade, i));
		}
		texCloudAmbientSweep = createVolume(2 * kCloudAmbientVolumeWidth, 2 * kCloudAmbientVolumeWidth, 26 * kCloudAmbientVolumeWidth, DXGI_FORMAT_R16G16B16A16_FLOAT, "PhysicalSky::CloudAmbientIntervals");
	} catch (const std::exception& e) {
		texCloudAmbientLighting.reset();
		texCloudAmbientBoundary.reset();
		texCloudAmbientLayout = {};
		texCloudAmbientDensity.reset();
		texCloudAmbientView = {};
		texCloudAmbientSource = {};
		cloudAmbientResourcesFailed = true;
		logger::error("[PhysicalSky] Failed to allocate cloud ambient transport resources ({}). Using approximate ambient occlusion.", e.what());
		return false;
	}
	cloudAmbientValid = false;
	return true;
}

void PhysicalSky::CompileVolumetricShaders()
{
	cloudAmbientValid = false;
	volMainHistoryValid = false;
	logger::debug("Queueing volumetric cloud shaders...");
	cloudStormManager.CompileShaders(shaders);

	struct ShaderInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* csPtr;
		const char* filename;
		Util::AsyncShaderSet::Defines defines;
		std::string entry = "main";
	};

	std::array shaderInfos = {
		ShaderInfo{ &csCloudHeightBounds, "Volumetrics.cs.hlsl", {}, "buildCloudHeightBounds" },
		ShaderInfo{ &csCloudHeightBoundsReduce, "Volumetrics.cs.hlsl", {}, "reduceCloudHeightBounds" },
		ShaderInfo{ &csVolAmbientSH, "Volumetrics.cs.hlsl", {}, "buildCloudAmbientSH" },
		ShaderInfo{ &csCloudAmbientReduce, "Volumetrics.cs.hlsl", {}, "reduceCloudAmbientSH" },
		ShaderInfo{ &csCloudAmbientLighting, "Volumetrics.cs.hlsl", {}, "buildCloudAmbientLighting" },
		ShaderInfo{ &csCloudAmbientDensity, "Volumetrics.cs.hlsl", {}, "buildCloudAmbientDensity" },
		ShaderInfo{ &csCloudAmbientBoundary, "Volumetrics.cs.hlsl", {}, "buildCloudAmbientBoundary" },
		ShaderInfo{ &csCloudAmbientSweep, "Volumetrics.cs.hlsl", {}, "sweepCloudAmbient" },
		ShaderInfo{ &csCloudAmbientSweepFar, "Volumetrics.cs.hlsl", { { "CLOUD_AMBIENT_SWEEP_THREADS", "16" } }, "sweepCloudAmbient" },
		ShaderInfo{ &csCloudAmbientProject, "Volumetrics.cs.hlsl", {}, "projectCloudAmbient" },
		ShaderInfo{ &csCloudAmbientLayout, "Volumetrics.cs.hlsl", {}, "updateCloudAmbientLayout" },
		ShaderInfo{ &csCloudAmbientView, "Volumetrics.cs.hlsl", {}, "resolveCloudAmbientView" },
		ShaderInfo{ &csVolMainView, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_MAIN_DISPATCH", "" } } },
		ShaderInfo{ &csUpperSunDepth, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "buildUpperSunDepth" },
		ShaderInfo{ &csUpperView, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "renderUpperView" },
		ShaderInfo{ &csUpperTiles, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "classifyUpperTiles" },
		ShaderInfo{ &csUpperViewTiles, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "renderUpperTiles" },
		ShaderInfo{ &csMiddleBounds, "MidCloudBounds.cs.hlsl", {} },
		ShaderInfo{ &csMiddleBoundsReduce, "MidCloudBounds.cs.hlsl", {}, "reduceBounds" },
		ShaderInfo{ &csStormTiles, "Volumetrics.cs.hlsl", {}, "classifyStormTiles" },
		ShaderInfo{ &csVolMainWithoutStorm, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_MAIN_DISPATCH", "" }, { "NO_CLOUD_STORMS", "" } } },
		ShaderInfo{ &csVolMainWeather, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_MAIN_DISPATCH", "" }, { "NO_CLOUD_STORMS", "" }, { "NO_LOCAL_NDF", "" } } },
		ShaderInfo{ &csVolMainVolcanic, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_MAIN_DISPATCH", "" }, { "VOLCANIC_STORMS_ONLY", "" } } },
		ShaderInfo{ &csVolMainSingleVolcanic, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_MAIN_DISPATCH", "" }, { "VOLCANIC_STORMS_ONLY", "" }, { "SINGLE_CLOUD_STORM", "" } } },
		ShaderInfo{ &csVolCubemapVolcanic, "Volumetrics.cs.hlsl", { { "CLOUD_REFLECTION", "" }, { "VOLCANIC_STORMS_ONLY", "" } }, "renderCubemap" },
		ShaderInfo{ &csVolShadowVolcanic, "Volumetrics.cs.hlsl", { { "VOLCANIC_STORMS_ONLY", "" } }, "renderShadowVolume" },
		ShaderInfo{ &csCloudAmbientDensityVolcanic, "Volumetrics.cs.hlsl", { { "VOLCANIC_STORMS_ONLY", "" } }, "buildCloudAmbientDensity" },
		ShaderInfo{ &csVoxelView, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_VOXELS", "" }, { "CLOUD_VOXEL_VIEW", "" }, { "NO_CLOUD_STORMS", "" } }, "renderVoxelView" },
		ShaderInfo{ &csVoxelViewSingle, "Volumetrics.cs.hlsl", { { "CLOUD_AP_SHADOW", "" }, { "CLOUD_VOXELS", "" }, { "CLOUD_VOXEL_SINGLE", "" }, { "CLOUD_VOXEL_VIEW", "" }, { "NO_CLOUD_STORMS", "" } }, "renderVoxelView" },
		ShaderInfo{ &csVoxelLighting, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "buildVoxelLighting" },
		ShaderInfo{ &csVolCubemapVoxel, "Volumetrics.cs.hlsl", { { "CLOUD_REFLECTION", "" }, { "CLOUD_VOXELS", "" }, { "CLOUD_VOXEL_COARSE", "" } }, "renderCubemap" },
		ShaderInfo{ &csVolShadowVoxel, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "renderShadowVolume" },
		ShaderInfo{ &csCloudAmbientDensityVoxel, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "buildCloudAmbientDensity" },
		ShaderInfo{ &csVolFilter, "Volumetrics.cs.hlsl", {}, "filterCloud" },
		ShaderInfo{ &csVolFilterWide, "Volumetrics.cs.hlsl", { { "CLOUD_BLUR_RADIUS", "2" } }, "filterCloud" },
		ShaderInfo{ &csVolFilterWideFast, "Volumetrics.cs.hlsl", {}, "filterCloudWideFast" },
		ShaderInfo{ &csVolReproject, "Volumetrics.cs.hlsl", {}, "reproject" },
		ShaderInfo{ &csVolReprojectFast, "Volumetrics.cs.hlsl", { { "CLOUD_FAST_RECONSTRUCTION", "" } }, "reproject" },
		ShaderInfo{ &csVolCubeReproject, "Volumetrics.cs.hlsl", {}, "reprojectCubemap" },
		ShaderInfo{ &csVolShadowVolume, "Volumetrics.cs.hlsl", {}, "renderShadowVolume" },
		ShaderInfo{ &csVolShadowWeather, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "renderShadowVolume" },
		ShaderInfo{ &csVolShadowColumns, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "renderShadowColumns" },
		ShaderInfo{ &csVolShadowResample, "Volumetrics.cs.hlsl", {}, "resampleShadowVolume" },
		ShaderInfo{ &csCloudShadowMean, "Volumetrics.cs.hlsl", {}, "buildCloudShadowMean" },
		ShaderInfo{ &csCloudShadowMeanWeather, "Volumetrics.cs.hlsl", { { "NO_CLOUD_STORMS", "" } }, "buildCloudShadowMean" },
		ShaderInfo{ &csCloudShadowMeanVolcanic, "Volumetrics.cs.hlsl", { { "VOLCANIC_STORMS_ONLY", "" } }, "buildCloudShadowMean" },
		ShaderInfo{ &csCloudShadowMeanVoxel, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "buildCloudShadowMean" },
		ShaderInfo{ &csVolCubemap, "Volumetrics.cs.hlsl", { { "CLOUD_REFLECTION", "" } }, "renderCubemap" },
		ShaderInfo{ &csVolCubemapUpper, "Volumetrics.cs.hlsl", { { "CLOUD_REFLECTION", "" } }, "renderCubemapUpper" },
		ShaderInfo{ &csCloudCrossSection, "CloudCrossSection.cs.hlsl", {} },
		ShaderInfo{ &csLightningQuery, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "findLightningSource" },
		ShaderInfo{ &csLightningComposite, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "compositeLightning" },
		ShaderInfo{ &csLightningCubeComposite, "Volumetrics.cs.hlsl", { { "CLOUD_VOXELS", "" } }, "compositeLightningCube" }
	};

	// The graph modes render the clouds with the render graph's programs (ORGVolumetricClouds), so FXC builds none of these.
	const bool graph = ORGVolumetricClouds::On();
	if (!graph)
		for (auto& info : shaderInfos)
			shaders.Add(*info.csPtr, (std::filesystem::path(kShaderDir) / info.filename).wstring(), std::move(info.defines), std::move(info.entry));
	ndfManager.CompileShaders(shaders);
	localNdfManager.CompileShaders(shaders);
	cirrusMapManager.CompileShaders(shaders);
	midCloudMapManager.CompileShaders(shaders);
	middleBoundsDirty = true;
	cloudNoiseGenerator.CompileShaders(shaders);
	if (graph)
		return;
	const auto boundaryPath = (std::filesystem::path(kShaderDir) / "CloudBoundary.hlsl").wstring();
	shaders.Add(vsCloudBoundary, boundaryPath, {}, "vertexMain");
	shaders.Add(psCloudBoundary, boundaryPath, {}, "pixelMain");
}

void PhysicalSky::RenderCloudCrossSection()
{
	const bool graph = ORGCloudMaps::On();
	if (!texCloudCrossSection || (!graph && !csCloudCrossSection) || !cloudCrossSectionCB ||
		!ndfManager.texHeight || !ndfManager.texModeling || !cloudProfileLutSrv || !cloudAdjustmentLutSrv ||
		!sampNoise || !sampTr)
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
	if (graph) {
		using Input = ORGCloudMaps::Input;
		ORGCloudMaps::Dispatch step{ .step = "cross-section",
			.order = ORGCloudMaps::kCrossSectionOrder,
			.program = ORGCloudMaps::Program::CrossSection,
			.inputs = { Input::Srv(ndfManager.texHeight->srv.get()), Input::Srv(ndfManager.texModeling->srv.get()), Input::Srv(cloudProfileLutSrv.get()),
				Input::Srv(cloudAdjustmentLutSrv.get()), Input::Uav(texCloudCrossSection->resource.get(), 0), Input::SamplerOf(ORGCloudMaps::Sampler::Noise),
				Input::SamplerOf(ORGCloudMaps::Sampler::Transmittance), Input::Latch() },
			.groups = { (kCloudCrossSectionW + 7u) >> 3, (kCloudCrossSectionH + 7u) >> 3, 1 } };
		step.Constants(data);
		ORGCloudMaps::Work work;
		work.dispatches.push_back(std::move(step));
		work.owner = "cross-section";
		ORGCloudMaps::Get().Submit(std::move(work));
		cloudCrossSectionCamera = cameraMeters;
		cloudCrossSectionDirty = false;
		cloudCrossSectionReady = true;
		return;
	}
	cloudCrossSectionCB->Update(data);

	auto* context = globals::d3d::context;
	auto* cb = cloudCrossSectionCB->CB();
	ID3D11ShaderResourceView* srvs[] = {
		ndfManager.texHeight->srv.get(),
		ndfManager.texModeling->srv.get(),
		cloudProfileLutSrv.get(),
		cloudAdjustmentLutSrv.get()
	};
	ID3D11SamplerState* samplers[] = { sampNoise.get(), sampTr.get() };
	auto* uav = texCloudCrossSection->uav.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	context->CSSetSamplers(0, 2, samplers);
	context->CSSetShaderResources(0, 4, srvs);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(csCloudCrossSection.get(), nullptr, 0);
	globals::profiler->BeginPass("PhysicalSky::CloudCrossSection");
	context->Dispatch((kCloudCrossSectionW + 7u) >> 3, (kCloudCrossSectionH + 7u) >> 3, 1);
	globals::profiler->EndPass();

	ID3D11ShaderResourceView* nullSrvs[4] = {};
	ID3D11UnorderedAccessView* nullUav = nullptr;
	ID3D11Buffer* nullCb = nullptr;
	ID3D11SamplerState* nullSamplers[2] = {};
	context->CSSetShaderResources(0, 4, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	context->CSSetConstantBuffers(0, 1, &nullCb);
	context->CSSetSamplers(0, 2, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);

	cloudCrossSectionCamera = cameraMeters;
	cloudCrossSectionDirty = false;
	cloudCrossSectionReady = true;
}

void PhysicalSky::RenderCloudBoundary(const CloudBoundaryCB& a_data, NdfTextureSet a_textures)
{
	auto* context = globals::d3d::context;
	cloudBoundaryCB->Update(a_data);
	ID3D11ShaderResourceView* nullSrv = nullptr;
	context->CSSetShaderResources(15, 1, &nullSrv);
	const float clear[4] = { std::numeric_limits<float>::max(), 0.f, std::numeric_limits<float>::max(), 0.f };
	context->ClearRenderTargetView(texCloudBoundary->rtv.get(), clear);

	PostProcessingRaster::RasterPass pass(context);
	winrt::com_ptr<ID3D11Buffer> savedIndex, savedCB, savedFrame;
	winrt::com_ptr<ID3D11SamplerState> savedSampler;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> savedResources;
	DXGI_FORMAT savedIndexFormat;
	UINT savedIndexOffset;
	context->IAGetIndexBuffer(savedIndex.put(), &savedIndexFormat, &savedIndexOffset);
	context->VSGetConstantBuffers(0, 1, savedCB.put());
	context->VSGetConstantBuffers(12, 1, savedFrame.put());
	context->VSGetSamplers(0, 1, savedSampler.put());
	for (UINT i = 0; i < savedResources.size(); ++i)
		context->VSGetShaderResources(i, 1, savedResources[i].put());

	pass.SetTargets({ texCloudBoundary->rtv.get() }, a_data.frameDimensions.z, a_data.frameDimensions.w);
	pass.SetShaders(vsCloudBoundary.get(), psCloudBoundary.get());
	context->RSSetState(cloudBoundaryRasterizer.get());
	context->OMSetBlendState(cloudBoundaryBlend.get(), nullptr, 0xFFFFFFFFu);
	context->OMSetDepthStencilState(cloudBoundaryDepth.get(), 0);
	context->IASetIndexBuffer(cloudBoundaryIndices.get(), DXGI_FORMAT_R32_UINT, 0);
	ID3D11Buffer* cb = cloudBoundaryCB->CB();
	ID3D11Buffer* perFrame = *CS_ENGINE_READ(BoundState, BoundState, globals::game::perFrame);
	ID3D11SamplerState* sampler = sampTileable.get();
	ID3D11ShaderResourceView* resources[] = { a_textures.height, a_textures.modeling };
	context->VSSetConstantBuffers(0, 1, &cb);
	context->VSSetConstantBuffers(12, 1, &perFrame);
	context->VSSetSamplers(0, 1, &sampler);
	context->VSSetShaderResources(0, 2, resources);
	globals::profiler->BeginPass("PhysicalSky::CloudBoundary");
	context->DrawIndexedInstanced(kCloudBoundaryCells * kCloudBoundaryCells * 6u, 2, 0, 0, 0);
	globals::profiler->EndPass();

	context->IASetIndexBuffer(savedIndex.get(), savedIndexFormat, savedIndexOffset);
	cb = savedCB.get();
	perFrame = savedFrame.get();
	sampler = savedSampler.get();
	context->VSSetConstantBuffers(0, 1, &cb);
	context->VSSetConstantBuffers(12, 1, &perFrame);
	context->VSSetSamplers(0, 1, &sampler);
	for (UINT i = 0; i < savedResources.size(); ++i) {
		auto* srv = savedResources[i].get();
		context->VSSetShaderResources(i, 1, &srv);
	}
}

void CloudStormManager::UpdateLighting(float dropletDiameter)
{
	if (lightingRevision == revision && lightingDiameter == dropletDiameter)
		return;
	const CloudMiePhase phase(dropletDiameter);
	for (auto& instance : active) {
		instance.ambientPhase = phase.AmbientPhase(instance.driftDensity.w);
		instance.msCalibration = CloudMsCoefficients(instance.driftDensity.w, phase);
	}
	lightingRevision = revision;
	lightingDiameter = dropletDiameter;
}

void PhysicalSky::UpdateCloudWind()
{
	// The snapshot's game time, once per new snapshot (Reset): 0 while paused and on a repeated snapshot.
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

std::array<float, 12> PhysicalSky::DiskPhaseParameters() const
{
	const auto& lighting = settings.cloudLayer.lighting;
	const auto fit = CloudMiePhase(lighting.dropletDiameter).coefficients;
	return {
		fit.x, fit.y, fit.z, fit.w,
		cbData.diskAngularRadius.x, cbData.diskAngularRadius.y, cbData.diskAngularRadius.z, 0.f,
		std::clamp(lighting.phaseForwardG, 0.f, .95f), std::clamp(lighting.phaseBackwardG, -.95f, 0.f),
		std::clamp(settings.aerosolPhaseG, -.999f, .999f), std::lerp(.82f, .94f, std::clamp(1.f - std::abs(settings.silverLiningSpread), 0.f, 1.f))
	};
}

void PhysicalSky::UpdateDiskPhaseLut()
{
	if (!csDiskPhaseLutGen || !texDiskPhaseLut || !diskPhaseCb)
		return;
	const auto parameters = DiskPhaseParameters();
	auto* context = globals::d3d::context;
	if (!diskPhaseValid || parameters != diskPhaseParameters) {
		ID3D11ShaderResourceView* nullSrv = nullptr;
		context->PSSetShaderResources(106, 1, &nullSrv);
		context->CSSetShaderResources(106, 1, &nullSrv);
		diskPhaseCb->Update(parameters);
		auto* constants = diskPhaseCb->CB();
		winrt::com_ptr<ID3D11Buffer> previousConstants;
		context->CSGetConstantBuffers(0, 1, previousConstants.put());
		context->CSSetConstantBuffers(0, 1, &constants);
		auto* uav = texDiskPhaseLut->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(csDiskPhaseLutGen.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::DiskPhaseLut");
		context->Dispatch((kDiskPhaseLutSize + 63u) / 64u, 3, 1);
		globals::profiler->EndPass();
		uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(nullptr, nullptr, 0);
		constants = previousConstants.get();
		context->CSSetConstantBuffers(0, 1, &constants);
		diskPhaseParameters = parameters;
		diskPhaseValid = true;
	}
	auto* srv = texDiskPhaseLut->srv.get();
	context->CSSetShaderResources(106, 1, &srv);
}

ID3D11ShaderResourceView* PhysicalSky::GetDebugCubeFaceSrv(Texture2D* a_texture)
{
	if (!a_texture || !a_texture->resource)
		return nullptr;

	ID3D11Resource* resource = a_texture->resource.get();
	if (auto it = debugCubeFaceSrvs.find(resource); it != debugCubeFaceSrvs.end())
		return it->second.get();
	if (debugCubeFace < 0 || static_cast<uint32_t>(debugCubeFace) >= a_texture->desc.ArraySize)
		return nullptr;

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = a_texture->desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
		.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = static_cast<UINT>(debugCubeFace), .ArraySize = 1 }
	};

	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (FAILED(globals::d3d::device->CreateShaderResourceView(resource, &srvDesc, srv.put())))
		return nullptr;

	return debugCubeFaceSrvs.emplace(resource, std::move(srv)).first->second.get();
}

void PhysicalSky::DrawDebugCube(Texture2D* a_texture, const char* a_label, float a_scale)
{
	if (!a_texture || !a_texture->srv)
		return;

	if (auto srv = GetDebugCubeFaceSrv(a_texture)) {
		ImGui::BulletText("%s", a_label);
		ImGui::Image(srv, { a_texture->desc.Width * a_scale, a_texture->desc.Height * a_scale });
	}
}

ID3D11ShaderResourceView* PhysicalSky::GetDebugVolumeSliceSrv(ID3D11ShaderResourceView* a_srv, eastl::unique_ptr<Texture2D>& a_target)
{
	if (!a_srv)
		return nullptr;

	winrt::com_ptr<ID3D11Resource> resource;
	a_srv->GetResource(resource.put());
	winrt::com_ptr<ID3D11Texture3D> texture;
	if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.put()))))
		return nullptr;

	D3D11_TEXTURE3D_DESC desc;
	texture->GetDesc(&desc);

	if (!a_target || a_target->desc.Width != desc.Width || a_target->desc.Height != desc.Height || a_target->desc.Format != desc.Format) {
		D3D11_TEXTURE2D_DESC sliceDesc = {
			.Width = desc.Width,
			.Height = desc.Height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = desc.Format,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = sliceDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		a_target = eastl::make_unique<Texture2D>(sliceDesc, "PhysicalSky::DebugVolumeSlice");
		a_target->CreateSRV(srvDesc);
	}

	// A 3D subresource covers every depth slice, so the slice is selected by the box.
	const D3D11_BOX box = { 0, 0, 0, desc.Width, desc.Height, 1 };
	globals::d3d::context->CopySubresourceRegion(a_target->resource.get(), 0, 0, 0, 0, texture.get(), 0, &box);

	return a_target->srv.get();
}

void PhysicalSky::DrawDebugVolume(ID3D11ShaderResourceView* a_srv, const char* a_label, eastl::unique_ptr<Texture2D>& a_target, float a_scale)
{
	if (!a_srv)
		return;

	if (auto srv = GetDebugVolumeSliceSrv(a_srv, a_target)) {
		ImGui::BulletText("%s", a_label);
		ImGui::Image(srv, { a_target->desc.Width * a_scale, a_target->desc.Height * a_scale });
	}
}

#define I18N_KEY_PREFIX "feature.physical_sky."

void PhysicalSky::DrawDebugCloudTexture(ID3D11ShaderResourceView* srv, const char* id, const char* label, float scale, bool scalar)
{
	texturePreview.Draw(srv, id, label, scale, scalar);
}

#undef I18N_KEY_PREFIX
