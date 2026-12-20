// The D3D11 volumetric cloud passes: RenderVolumetricClouds and its steps.
// It fills the cloud constants, binds the inputs, and runs the shadow volume or the main view and cubemap passes.
// On the render graph it only stages the frame (ORGVolumetricClouds).
// It is apart from VolumetricClouds.cpp, which holds the resources, shaders and settings.

#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/VolumetricCloudsInternal.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "RenderGraph/Frame/Variables.h"
#include "Features/TerrainShadows.h"
#include "Features/ViewAtmosphere.h"
#include "State.h"
#include "Util.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>

namespace
{
	using VolumetricCloudsDetail::CloudMiePhase;
	using VolumetricCloudsDetail::CloudMsCoefficients;
	using VolumetricCloudsDetail::CloudVelocity;
	using VolumetricCloudsDetail::KilometersToGameUnits;
}

/** @brief Values one RenderVolumetricClouds call works out in one step and uses in later ones. */
struct PhysicalSky::VolumetricCloudRenderState
{
	float3 cloudLightDir;
	float2 textureDim;
	float2 frameDim;
	uint32_t renderW = 0;
	uint32_t renderH = 0;

	ID3D11ShaderResourceView* middleWeather = nullptr;
	bool voxelActive = false;
	uint32_t traceScale = 1;
	uint32_t lowW = 0;
	uint32_t lowH = 0;
	int blurRadius = 0;
	float4 cameraPosition;
	float2 boundaryOrigin;
	float2 boundarySpacing;
	float2 noiseWindOffset;
	float cloudCurvatureRadius = 0.f;
	float4 localRect;
	float4 localAltitude;
	CirrusTextureSet cirrusTextures;
	bool renderCirrus = false;
	std::optional<CloudMiePhase> lowCloudPhase;
	ID3D11ShaderResourceView* ndfVoxelNoise = nullptr;
	VolumetricCloudCB cloudData{};
	bool useAmbientGrid = false;

	RE::BSGraphics::Renderer* renderer = nullptr;
	NdfTextureSet ndfTextures;
	std::array<ID3D11ShaderResourceView*, 12> srvs{};
	ID3D11ShaderResourceView* ambientShSrv = nullptr;
	std::array<ID3D11SamplerState*, 3> samplers{};
	std::array<ID3D11ShaderResourceView*, 3> outputSrvs{};
};

void PhysicalSky::RenderVolumetricClouds(VolumetricCloudPass a_pass)
{
	// On the render graph the shadow volume pass stages both passes (ORGVolumetricClouds), so the main view always runs from
	// Prepass with the depth copy, and the main pass's own calls (Prepass, ViewAtmosphere's composite) do nothing.
	const bool graph = ORGVolumetricClouds::On();
	if (graph && a_pass == VolumetricCloudPass::kMainViewAndCubemap)
		return;
	if (!BeginVolumetricClouds(a_pass, graph))
		return;

	VolumetricCloudRenderState f;
	ResolveVolumetricCloudFrame(f);
	if (!FillVolumetricCloudConstants(a_pass, graph, f))
		return;
	if (!BindVolumetricCloudInputs(a_pass, f))
		return;
	RenderVolumetricCloudAmbientSH(a_pass, f);
	BindVolumetricCloudLocalInputs(f);

	if (a_pass == VolumetricCloudPass::kShadowVolume) {
		RenderVolumetricCloudShadowVolume(f);
	}

	if (a_pass == VolumetricCloudPass::kMainViewAndCubemap) {
		RenderVolumetricCloudMainBounds(f);
		RenderVolumetricCloudAmbientTransport(f);
		RenderVolumetricCloudMainTrace(f);
		CompositeVolumetricCloudLightning(f);
		RenderVolumetricCloudCubemap(f);
		CommitVolumetricCloudHistory(f);
	}

	// Cleanup
	UnbindVolumetricClouds(f);
}

bool PhysicalSky::BeginVolumetricClouds(VolumetricCloudPass a_pass, bool graph)
{
	if (a_pass == VolumetricCloudPass::kMainViewAndCubemap || graph) {
		const bool unified = globals::features::viewAtmosphere.IsReady();
		if (unified != volHistoryUnifiedMedium) {
			volMainHistoryValid = false;
			volHistoryUnifiedMedium = unified;
		}
	}
	if (!ShadersOK())
		return false;
	if (!baseShapeNoiseSrv || !cloudProfileLutSrv || !cloudAdjustmentLutSrv)
		return false;
	volumetricNeutralCleared = false;
	return true;
}

void PhysicalSky::ResolveVolumetricCloudFrame(VolumetricCloudRenderState& f)
{
	float3 cloudLightDir = cbData.sunDir;
	// The scene's directional light, as the capture found it (PhysicalSky::Block).
	if (const Block* frameBlock = Snapshot::CurrentBlock<Block>(); frameBlock && frameBlock->sunLight) {
		const auto& direction = frameBlock->sunLightDirection;
		cloudLightDir = float3{ -direction.x, -direction.y, -direction.z };
		const float lengthSq = cloudLightDir.x * cloudLightDir.x + cloudLightDir.y * cloudLightDir.y + cloudLightDir.z * cloudLightDir.z;
		if (lengthSq > 1e-6f) {
			const float invLength = 1.0f / std::sqrt(lengthSq);
			cloudLightDir.x *= invLength;
			cloudLightDir.y *= invLength;
			cloudLightDir.z *= invLength;
		} else {
			cloudLightDir = cbData.sunDir;
		}
	}
	// Ground shadow directions may be elevation-clamped or switched to a moon
	// while elevated clouds are still sunlit. Trace their actual solar column.
	if (cbData.volCloudUseSun != 0)
		cloudLightDir = cbData.sunDir;
	const auto& frameBuffer = Snapshot::FrameCamera::Main();
	const auto& resolutionScale = frameBuffer.GetDynamicResolutionParams1();
	// textureDim: the screen targets' size, which the passes address their pixels against; frameDim: the render area in it. On the graph
	// the render area is the display times the upscaler's ratios, and the targets are the render size when the world draws at it, else
	// the display's. On D3D11 the targets are the display's size and the frame's ratio rows give the area.
	float2 textureDim, scaled;
	if (ORGVolumetricClouds::On()) {
		const auto render = Util::ConvertToDynamic(Util::DisplaySize(), true);
		scaled = float2(std::round(render.x), std::round(render.y));
		textureDim = RenderGraph::Frame::Vars::WorldAtRender() ? scaled : Util::DisplaySize();
	} else {
		textureDim = float2(static_cast<float>(texVolTr->desc.Width), static_cast<float>(texVolTr->desc.Height));
		scaled = float2(textureDim.x * resolutionScale.x, textureDim.y * resolutionScale.y);
	}
	const float2 frameDim = { std::clamp(scaled.x, 1.0f, textureDim.x), std::clamp(scaled.y, 1.0f, textureDim.y) };
	const uint32_t renderW = static_cast<uint32_t>(frameDim.x);
	const uint32_t renderH = static_cast<uint32_t>(frameDim.y);

	f.cloudLightDir = cloudLightDir;
	f.textureDim = textureDim;
	f.frameDim = frameDim;
	f.renderW = renderW;
	f.renderH = renderH;
}

bool PhysicalSky::FillVolumetricCloudConstants(VolumetricCloudPass a_pass, bool graph, VolumetricCloudRenderState& f)
{
	const auto& cloudLightDir = f.cloudLightDir;
	const auto& textureDim = f.textureDim;
	const auto& frameDim = f.frameDim;
	const uint32_t renderW = f.renderW;
	const uint32_t renderH = f.renderH;

	auto& low = settings.cloudLayer.low;
	auto& cirrus = settings.cloudLayer.cirrus;
	const auto& middle = settings.cloudLayer.middle;
	auto* middleWeather = middle.enabled ? midCloudMapManager.Weather() : nullptr;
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
	const auto localRect = localNdfManager.GetRect();
	const auto localAltitude = localNdfManager.GetAltitude();
	const float lowCloudTraceBottomKm = localAltitude.y > 0.f ? std::min(lowCloudBaseKm, localAltitude.x * 0.001f) : lowCloudBaseKm;
	const float lowCloudTraceTopKm = localAltitude.y > 0.f ? std::max(lowCloudTopKm, (localAltitude.x + localAltitude.y) * 0.001f) : lowCloudTopKm;
	const auto stormAltitude = cloudStormManager.Altitude();
	const bool stormActive = cloudStormManager.Count() > 0;
	float volumeBottomKm = stormActive ? std::min(lowCloudTraceBottomKm, stormAltitude.x * 0.001f) : lowCloudTraceBottomKm;
	float volumeTopKm = stormActive ? std::max(lowCloudTraceTopKm, stormAltitude.y * 0.001f) : lowCloudTraceTopKm;
	if (middle.enabled) {
		volumeBottomKm = std::min(volumeBottomKm, middleAltitude.x * .001f);
		volumeTopKm = std::max(volumeTopKm, middleAltitude.y * .001f);
	}
	const bool voxelActive = voxelCloudManager.Count() > 0;
	if (voxelActive) {
		const auto altitude = voxelCloudManager.Altitude();
		volumeBottomKm = std::min(volumeBottomKm, altitude.x * .001f);
		volumeTopKm = std::max(volumeTopKm, altitude.y * .001f);
	}

	const uint32_t traceScale = settings.cloudHalfResTrace ? 2u : 1u;
	const uint32_t traceStride = 4u * traceScale;
	const uint32_t lowW = (renderW + traceStride - 1u) / traceStride;
	const uint32_t lowH = (renderH + traceStride - 1u) / traceStride;
	const int blurRadius = std::clamp(settings.cloudBlurRadius, 0, 2);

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
	auto* ndfVoxelNoise = settings.cloudNoise.useVoxelNoise ? voxelCloudManager.Noise() : nullptr;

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

		.lowestCloudAltitude = KilometersToGameUnits(volumeBottomKm),
		.highestCloudAltitude = KilometersToGameUnits(volumeTopKm),
		.lowCloudBaseAltitude = KilometersToGameUnits(lowCloudBaseKm),
		.lowCloudTopAltitude = KilometersToGameUnits(lowCloudTopKm),

		.lowCloudTraceBottomAltitude = KilometersToGameUnits(lowCloudTraceBottomKm),
		.lowCloudTraceTopAltitude = KilometersToGameUnits(lowCloudTraceTopKm),
		.cloudCurvatureRadius = cloudCurvatureRadius,
		.cloudEvolutionDelta = static_cast<float>((volWind.phase - previousWind.phase) / (phasePeriod * 0.0034834063 * Util::Units::GAME_UNIT_TO_M)),

		.shadowVolumeBottom = KilometersToGameUnits(low.GetShadowBottomKm(volumeBottomKm, settings.shadowVolumeRange, kShadowVolW)),
		.shadowVolumeTop = KilometersToGameUnits(volumeTopKm),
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
		.localNdfRect = localRect,
		.localNdfAltitude = localAltitude,
		.localNdfAuxiliary = ndfManager.GetHeightAuxiliaryRange(),
		.lowCloudPhase = lowCloudPhase.coefficients,
		.stormCount = cloudStormManager.Count(),
		.voxelCount = voxelCloudManager.Count(),
		.voxelAltitude = voxelCloudManager.Altitude(),
		.skipShapeNoise = settings.cloudNoise.skipShapeNoise ? 1u : 0u,
		.useVoxelNoise = ndfVoxelNoise ? 1u : 0u,
		.noisePadding = { volMainHistoryValid ? volHistoryCurvatureRadius : cloudCurvatureRadius, cloudWeatherChanged ? 1.f / 32.f : 0.f },
		.middleLayer = { KilometersToGameUnits(middleAltitude.x * .001f), KilometersToGameUnits(middleAltitude.y * .001f),
			middleWeather && std::isfinite(middle.densityScale) ? std::clamp(middle.densityScale, 0.f, 1.f) : 0.f,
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
	const bool useAmbientGrid = a_pass == VolumetricCloudPass::kMainViewAndCubemap &&
	                            !settings.cloudAmbientSHOnly && cloudData.ambientStrength > 0.f &&
	                            (cloudData.msAlbedo > 0.f || cloudData.stormCount > 0u) && EnsureCloudAmbientTransportResources();
	cloudData.cloudAmbientSHOnly |= cloudAmbientResourcesFailed ? 1u : 0u;
	cloudStormManager.UpdateLighting(lighting.dropletDiameter);
	cloudStormManager.UpdateMotion(volWind.stormTime, previousWind.stormTime,
		CloudVelocity(settings.cloudLayer.wind.lowVelocity), CloudVelocity(settings.cloudLayer.wind.highVelocity),
		(lowAltitudeRange.x + lowAltitudeRange.y) * 500.f, settings.cloudLayer.cirrus.GetAltitudeKm() * 1000.f);
	cloudData.msTransportExtinction = 1.f - cloudData.msAlbedo * static_cast<float>(lowCloudPhase.MeanCosine());
	cloudData.msBoundaryWidth = std::clamp(lighting.msBoundaryWidth, 1.f, 200.f);
	cloudData.msCalibration = CloudMsCoefficients(cloudData.msAlbedo, lowCloudPhase);
	if (graph) {
		const ORGVolumetricClouds::Frame frame{ .cloud = &cloudData,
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
			.voxelActive = voxelActive };
		ORGVolumetricClouds::Get().Stage(*this, frame);
		return false;
	}
	volCloudCb->Update(cloudData);

	f.middleWeather = middleWeather;
	f.voxelActive = voxelActive;
	f.traceScale = traceScale;
	f.lowW = lowW;
	f.lowH = lowH;
	f.blurRadius = blurRadius;
	f.cameraPosition = cameraPosition;
	f.boundaryOrigin = boundaryOrigin;
	f.boundarySpacing = boundarySpacing;
	f.noiseWindOffset = noiseWindOffset;
	f.cloudCurvatureRadius = cloudCurvatureRadius;
	f.localRect = localRect;
	f.localAltitude = localAltitude;
	f.cirrusTextures = cirrusTextures;
	f.renderCirrus = renderCirrus;
	f.lowCloudPhase.emplace(lowCloudPhase);
	f.ndfVoxelNoise = ndfVoxelNoise;
	f.cloudData = cloudData;
	f.useAmbientGrid = useAmbientGrid;
	return true;
}

bool PhysicalSky::BindVolumetricCloudInputs(VolumetricCloudPass a_pass, VolumetricCloudRenderState& f)
{
	auto context = globals::d3d::context;
	const auto& cloudData = f.cloudData;
	auto& middleWeather = f.middleWeather;
	auto& ndfVoxelNoise = f.ndfVoxelNoise;
	const bool voxelActive = f.voxelActive;
	const bool renderCirrus = f.renderCirrus;
	const auto& cirrusTextures = f.cirrusTextures;

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, RE::BSGraphics::Renderer::GetSingleton());
	const auto depthTarget = globals::features::viewAtmosphere.CompositeEnabled() && a_pass == VolumetricCloudPass::kMainViewAndCubemap ?
	                             RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN :
	                             RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY;

	// Shared SRVs for both passes
	auto ndfTextures = ndfManager.GetNdf(settings.cloudMap, ndfTexManager);
	if (!ndfTextures)
		return false;

	auto* cloudConstants = volCloudCb->CB();
	context->CSSetConstantBuffers(1, 1, &cloudConstants);
	context->CSSetShaderResources(99, 1, &middleWeather);
	// Reuse the mipmapped NDF noises; middle detail is evaluated independently
	// of the coarse weather-map resolution in every upper-cloud density query.
	const auto& middleNoise = ndfManager.GetNoiseInputs();
	context->CSSetShaderResources(101, 3, middleNoise.data() + 1);
	if (voxelActive)
		voxelCloudManager.Bind();
	if (ndfVoxelNoise)
		context->CSSetShaderResources(76, 1, &ndfVoxelNoise);
	std::array<ID3D11ShaderResourceView*, 12> srvs = {
		texTrLut->srv.get(),                                                                    // t1
		texApLut->srv.get(),                                                                    // t2
		REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[depthTarget].depthSRV),  // t3
		baseShapeNoiseSrv.get(),                                                                // t4 cloud shape noise
		ndfTextures.height,                                                                     // t5 NDF height
		ndfTextures.modeling,                                                                   // t6 NDF modeling
		globals::deferred->GetDirectionalShadowMap(),                                           // t7
		texMsLut->srv.get(),                                                                    // t8
		renderCirrus ? cirrusTextures.weather : nullptr,                                        // t9
		renderCirrus ? cirrusTextures.patterns : nullptr,                                       // t10
		cloudProfileLutSrv.get(),                                                               // t11 vertical profile
		cloudAdjustmentLutSrv.get(),                                                            // t12 profile expansion and noise warp
	};
	ID3D11ShaderResourceView* ambientShSrv = texVolCloudAmbientSH ? texVolCloudAmbientSH->srv.get() : nullptr;
	std::array<ID3D11SamplerState*, 3> samplers = { sampTileable.get(), sampTr.get(), sampSv.get() };
	context->CSSetSamplers(2, (uint)samplers.size(), samplers.data());
	if (voxelActive && a_pass == VolumetricCloudPass::kMainViewAndCubemap)
		voxelCloudManager.UpdateLighting(csVoxelLighting.get(), cloudData.dirlightDir);

	f.renderer = renderer;
	f.ndfTextures = ndfTextures;
	f.srvs = srvs;
	f.ambientShSrv = ambientShSrv;
	f.samplers = samplers;
	return true;
}

void PhysicalSky::RenderVolumetricCloudAmbientSH(VolumetricCloudPass a_pass, VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	auto context = globals::d3d::context;
	auto* renderer = f.renderer;
	auto& srvs = f.srvs;
	auto& ambientShSrv = f.ambientShSrv;
	const bool useAmbientGrid = f.useAmbientGrid;

	if (a_pass == VolumetricCloudPass::kMainViewAndCubemap && texVolCloudAmbientSH) {
		state->BeginPerfEvent("Volumetric Clouds: Ambient SH");
		ID3D11ShaderResourceView* nullAmbientSrv = nullptr;
		context->CSSetShaderResources(13, 1, &nullAmbientSrv);
		auto* groundReflection = REX::W32::AsReal(renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].SRV);
		context->CSSetShaderResources(39, 1, &groundReflection);
		auto* partialOutput = texCloudAmbientPartial->uav.get();
		context->CSSetShaderResources(1, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(1, 1, &partialOutput, nullptr);
		context->CSSetShader(csVolAmbientSH.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::VolumetricCloudAmbientSH");
		context->Dispatch(8, 1, 1);
		ID3D11UnorderedAccessView* nullUav = nullptr;
		context->CSSetUnorderedAccessViews(1, 1, &nullUav, nullptr);
		auto* partialInput = texCloudAmbientPartial->srv.get();
		context->CSSetShaderResources(90, 1, &partialInput);
		auto* ambientShOutput = texVolCloudAmbientSH->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &ambientShOutput, nullptr);
		context->CSSetShader(csCloudAmbientReduce.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		globals::profiler->EndPass();
		context->CSSetShaderResources(90, 1, &nullAmbientSrv);
		context->CSSetShaderResources(39, 1, &nullAmbientSrv);

		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		if (useAmbientGrid) {
			context->CSSetShaderResources(13, 1, &ambientShSrv);
			auto* ambientOutput = texCloudAmbientLighting->uav.get();
			context->CSSetUnorderedAccessViews(0, 1, &ambientOutput, nullptr);
			context->CSSetShader(csCloudAmbientLighting.get(), nullptr, 0);
			globals::profiler->BeginPass("PhysicalSky::CloudAmbientLighting");
			context->Dispatch(1, 5, 1);
			globals::profiler->EndPass();
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		}
		context->CSSetShader(nullptr, nullptr, 0);
		state->EndPerfEvent();
	}
}

void PhysicalSky::BindVolumetricCloudLocalInputs(VolumetricCloudRenderState& f)
{
	auto context = globals::d3d::context;
	auto& samplers = f.samplers;

	std::array<ID3D11ShaderResourceView*, 3> outputSrvs = { texVolTr->srv.get(), texVolLum->srv.get(), texShadowVolume->srv.get() };

	context->CSSetSamplers(2, (uint)samplers.size(), samplers.data());
	const auto localMaps = localNdfManager.GetTextures();
	ID3D11ShaderResourceView* localSrvs[] = { localMaps.height, localMaps.modeling, localNdfManager.GetMaximum(), localNdfManager.GetWeights() };
	context->CSSetShaderResources(32, 4, localSrvs);
	ID3D11ShaderResourceView* stormSrvs[] = { cloudStormManager.Height(), cloudStormManager.Modeling(), cloudStormManager.Data() };
	context->CSSetShaderResources(55, 3, stormSrvs);

	f.outputSrvs = outputSrvs;
}

void PhysicalSky::RenderVolumetricCloudShadowVolume(VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	auto context = globals::d3d::context;
	auto& srvs = f.srvs;
	const auto& cloudLightDir = f.cloudLightDir;
	const auto& cloudData = f.cloudData;
	const bool voxelActive = f.voxelActive;

	// Shadow path: accumulate the cloud extinction column into the 3D shadow
	// volume along the light direction.
	state->BeginPerfEvent("Volumetric Clouds: Shadow Volume");
	std::array<ID3D11UnorderedAccessView*, 1> uavs = { texShadowVolumeRaw->uav.get() };
	ID3D11ShaderResourceView* nullPsShadowSrv = nullptr;
	context->PSSetShaderResources(112, 1, &nullPsShadowSrv);

	context->CSSetShaderResources(1, (uint)srvs.size(), srvs.data());
	context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);

	// Dispatch based on dominant light direction component
	const float shadowRangeGu = KilometersToGameUnits(settings.shadowVolumeRange);
	const float shadowThicknessGu = std::max(cloudData.shadowVolumeTop - cloudData.shadowVolumeBottom, 1.f);
	float3 ray_px_dir = { -cloudLightDir.x, -cloudLightDir.y, -cloudLightDir.z };
	ray_px_dir.x *= kShadowVolW / shadowRangeGu;
	ray_px_dir.y *= kShadowVolH / shadowRangeGu;
	ray_px_dir.z *= kShadowVolD / shadowThicknessGu;
	const float dir_max_component = std::max({ std::abs(ray_px_dir.x), std::abs(ray_px_dir.y), std::abs(ray_px_dir.z) });
	const bool horizontal = std::abs(ray_px_dir.x) == dir_max_component || std::abs(ray_px_dir.y) == dir_max_component;
	// Long, nearly horizontal low/storm rays need the parallel scan's latency
	// hiding. Short columns and sparse multi-layer weather favour coherent rays.
	const bool serialColumns = !voxelActive && cloudData.stormCount == 0u && (!horizontal || cloudData.middleLayer.z > 0.f);
	auto* shadowShader = voxelActive                      ? csVolShadowVoxel.get() :
	                     cloudData.stormCount == 0u       ? (serialColumns ? csVolShadowColumns.get() : csVolShadowWeather.get()) :
	                     cloudStormManager.VolcanicOnly() ? csVolShadowVolcanic.get() :
	                                                        csVolShadowVolume.get();
	context->CSSetShader(shadowShader, nullptr, 0);

	// Half-rate march: the resample blends the persistent raw grid into history slowly, so reusing last frame's grid is invisible.
	// A change of place, direction, range or shader marches anyway, as the reused grid would be misplaced.
	const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
	const float cellSize = shadowRangeGu / kShadowVolW;  // Mirrors CloudShadowVolume::GridCenter (W == H)
	static_assert(kShadowVolW == kShadowVolH);
	const ShadowVolumeKey key{
		.cellX = static_cast<int64_t>(std::floor(camera.x / cellSize)),
		.cellY = static_cast<int64_t>(std::floor(camera.y / cellSize)),
		// Same x, then y, then z tie-break as renderShadowColumns and renderShadowVolume.
		.axis = std::abs(ray_px_dir.x) == dir_max_component ? 0u : (std::abs(ray_px_dir.y) == dir_max_component ? 1u : 2u),
		.bottom = cloudData.shadowVolumeBottom,
		.top = cloudData.shadowVolumeTop,
		.range = shadowRangeGu,
		.shader = shadowShader,
	};
	const float3 increment = ray_px_dir / dir_max_component;
	const float3 drift = increment - shadowVolumeMarchIncrement;
	const float maxDrift = std::max({ std::abs(drift.x), std::abs(drift.y), std::abs(drift.z) }) * kShadowVolW;
	const bool rebuild = !volMainHistoryValid || key != shadowVolumeKey || maxDrift > kShadowVolumeMaxDriftVoxels;
	const bool march = rebuild || !shadowVolumeMarchedLastFrame;
	shadowVolumeMarchedLastFrame = march;

	globals::profiler->BeginPass("PhysicalSky::VolumetricShadowVolume");
	if (march) {
		if (serialColumns) {
			const uint32_t columnsY = horizontal ? kShadowVolD : kShadowVolH;
			context->Dispatch((kShadowVolW + 7u) / 8u, (columnsY + 7u) / 8u, 1);
		} else if (horizontal) {
			context->Dispatch(kShadowVolW, kShadowVolD, 1);
		} else {
			constexpr uint32_t columnsPerGroup = kShadowVolW / kShadowVolD;
			static_assert(kShadowVolW % kShadowVolD == 0);
			context->Dispatch(kShadowVolW / columnsPerGroup, kShadowVolH, 1);
		}
		shadowVolumeKey = key;
		shadowVolumeMarchIncrement = increment;
	}
	ID3D11UnorderedAccessView* nullUav = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	texShadowVolume.swap(texShadowVolumeHistory);
	auto* rawShadow = texShadowVolumeRaw->srv.get();
	auto* shadowHistory = texShadowVolumeHistory->srv.get();
	context->CSSetShaderResources(14, 1, &rawShadow);
	context->CSSetShaderResources(38, 1, &shadowHistory);
	auto* filteredShadow = texShadowVolume->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &filteredShadow, nullptr);
	context->CSSetShader(csVolShadowResample.get(), nullptr, 0);
	context->Dispatch((kShadowVolW + 7u) / 8u, (kShadowVolH + 7u) / 8u, (kShadowVolD + 3u) / 4u);
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	context->CSSetShaderResources(14, 1, &nullPsShadowSrv);
	context->CSSetShaderResources(38, 1, &nullPsShadowSrv);
	globals::profiler->EndPass();

	context->CSSetShaderResources(69, 1, &nullPsShadowSrv);
	context->PSSetShaderResources(69, 1, &nullPsShadowSrv);
	auto* shadowInput = texShadowVolume->srv.get();
	context->CSSetShaderResources(14, 1, &shadowInput);
	auto* meanOutput = texCloudShadowMean->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &meanOutput, nullptr);
	context->CSSetShader(voxelActive ? csCloudShadowMeanVoxel.get() : (cloudData.stormCount == 0u ? csCloudShadowMeanWeather.get() : (cloudStormManager.VolcanicOnly() ? csCloudShadowMeanVolcanic.get() : csCloudShadowMean.get())), nullptr, 0);
	globals::profiler->BeginPass("PhysicalSky::CloudShadowMean");
	context->Dispatch(1, kShadowMeanHeights, 1);
	globals::profiler->EndPass();
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	context->CSSetShaderResources(14, 1, &nullPsShadowSrv);
	state->EndPerfEvent();
}

void PhysicalSky::RenderVolumetricCloudMainBounds(VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	auto context = globals::d3d::context;
	auto& srvs = f.srvs;
	const auto& cloudData = f.cloudData;
	const bool renderCirrus = f.renderCirrus;
	const bool useAmbientGrid = f.useAmbientGrid;

	auto* ambientInput = useAmbientGrid ? texCloudAmbientLighting->srv.get() : nullptr;
	context->CSSetShaderResources(40, 1, &ambientInput);
	context->CSSetShaderResources(1, (uint)srvs.size(), srvs.data());
	ID3D11UnorderedAccessView* nullBoundsUav = nullptr;
	ID3D11ShaderResourceView* noMiddleBounds = nullptr;
	context->CSSetShaderResources(105, 1, &noMiddleBounds);
	if (cloudData.middleLayer.z > 0.f && csMiddleBounds && csMiddleBoundsReduce) {
		if (middleBoundsDirty) {
			globals::profiler->BeginPass("PhysicalSky::MiddleCloudBounds");
			auto* output = middleBoundsUavs[0].get();
			context->CSSetUnorderedAccessViews(5, 1, &output, nullptr);
			context->CSSetShader(csMiddleBounds.get(), nullptr, 0);
			context->Dispatch(kMiddleBoundsSize, kMiddleBoundsSize, 1);
			ID3D11UnorderedAccessView* noOutput = nullptr;
			context->CSSetUnorderedAccessViews(5, 1, &noOutput, nullptr);
			context->CSSetShader(csMiddleBoundsReduce.get(), nullptr, 0);
			for (uint32_t mip = 1; mip < kMiddleBoundsLevels; ++mip) {
				auto* input = middleBoundsSrvs[mip - 1].get();
				output = middleBoundsUavs[mip].get();
				context->CSSetShaderResources(105, 1, &input);
				context->CSSetUnorderedAccessViews(5, 1, &output, nullptr);
				const auto groups = ((kMiddleBoundsSize >> mip) + 7u) / 8u;
				context->Dispatch(groups, groups, 1);
				context->CSSetUnorderedAccessViews(5, 1, &noOutput, nullptr);
				context->CSSetShaderResources(105, 1, &noMiddleBounds);
			}
			globals::profiler->EndPass();
			middleBoundsDirty = false;
		}
		auto* input = texMiddleBounds->srv.get();
		context->CSSetShaderResources(105, 1, &input);
	}
	if (cloudData.middleLayer.z > 0.f || renderCirrus) {
		ID3D11ShaderResourceView* noSunInput = nullptr;
		context->CSSetShaderResources(100, 1, &noSunInput);
		auto* output = texUpperSunDepth->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(csUpperSunDepth.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::UpperSunDepth");
		context->Dispatch(32, 32, 1);
		globals::profiler->EndPass();
		context->CSSetUnorderedAccessViews(0, 1, &nullBoundsUav, nullptr);
		auto* input = texUpperSunDepth->srv.get();
		context->CSSetShaderResources(100, 1, &input);
	}
	if (!volMainHistoryValid || cloudHeightBoundsDirty) {
		state->BeginPerfEvent("Volumetric Clouds: Height Bounds");
		globals::profiler->BeginPass("PhysicalSky::CloudHeightBounds");
		auto* boundsOutput = texCloudHeightBoundsTiles->uav.get();
		context->CSSetUnorderedAccessViews(6, 1, &boundsOutput, nullptr);
		context->CSSetShader(csCloudHeightBounds.get(), nullptr, 0);
		context->Dispatch(16, 16, 1);
		context->CSSetUnorderedAccessViews(6, 1, &nullBoundsUav, nullptr);
		auto* boundsInput = texCloudHeightBoundsTiles->srv.get();
		context->CSSetShaderResources(16, 1, &boundsInput);
		context->CSSetShaderResources(54, 1, &boundsInput);
		boundsOutput = texCloudHeightBounds->uav.get();
		context->CSSetUnorderedAccessViews(6, 1, &boundsOutput, nullptr);
		auto* weatherBoundsOutput = texCloudWeatherBounds->uav.get();
		context->CSSetUnorderedAccessViews(5, 1, &weatherBoundsOutput, nullptr);
		context->CSSetShader(csCloudHeightBoundsReduce.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		context->CSSetUnorderedAccessViews(6, 1, &nullBoundsUav, nullptr);
		context->CSSetUnorderedAccessViews(5, 1, &nullBoundsUav, nullptr);
		cloudHeightBoundsDirty = false;
		globals::profiler->EndPass();
		state->EndPerfEvent();
	}
	auto* heightBounds = texCloudHeightBounds->srv.get();
	context->CSSetShaderResources(16, 1, &heightBounds);
	auto* weatherBounds = texCloudWeatherBounds->srv.get();
	context->CSSetShaderResources(89, 1, &weatherBounds);
}

void PhysicalSky::RenderVolumetricCloudAmbientTransport(VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	auto context = globals::d3d::context;
	const auto& cloudData = f.cloudData;
	const CloudMiePhase& lowCloudPhase = *f.lowCloudPhase;
	const bool voxelActive = f.voxelActive;
	const bool useAmbientGrid = f.useAmbientGrid;

	if (useAmbientGrid) {
		state->BeginPerfEvent("Volumetric Clouds: Ambient Transport");
		globals::profiler->BeginPass("PhysicalSky::CloudAmbientTransport");
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUavs[2] = {};
		ID3D11ShaderResourceView* nullSources[8] = {};
		context->CSSetShaderResources(42, 8, nullSources);
		const bool resetField = !cloudAmbientValid;
		if (resetField) {
			const float clear[4] = {};
			for (auto& layout : texCloudAmbientLayout)
				context->ClearUnorderedAccessViewFloat(layout->uav.get(), clear);
			cloudAmbientIterations.fill(0);
			cloudAmbientUpdateIndex = 0;
			cloudAmbientValid = true;
		}
		static constexpr uint32_t schedule[] = { 0, 1, 0, 2, 0, 3 };
		const uint32_t cascade = schedule[cloudAmbientUpdateIndex++ % std::size(schedule)];
		const uint32_t width = cascade == 0 ? kCloudAmbientVolumeWidth : kCloudAmbientVolumeWidth / 2;
		const uint32_t depth = width / 2;
		CloudAmbientVolumeCB volumeData{
			.phase = lowCloudPhase.AmbientPhase(cloudData.msAlbedo),
			.cascade = cascade,
			.width = width,
			.reset = resetField ? 1u : 0u,
			.iterations = ++cloudAmbientIterations[cascade]
		};
		cloudAmbientVolumeCB->Update(volumeData);
		auto* constants = cloudAmbientVolumeCB->CB();
		context->CSSetConstantBuffers(2, 1, &constants);
		auto* output = texCloudAmbientBoundary->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(csCloudAmbientBoundary.get(), nullptr, 0);
		context->Dispatch(1, 5, 1);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		auto* boundary = texCloudAmbientBoundary->srv.get();
		context->CSSetShaderResources(47, 1, &boundary);

		output = texCloudAmbientDensity->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(voxelActive ? csCloudAmbientDensityVoxel.get() : (cloudStormManager.VolcanicOnly() && csCloudAmbientDensityVolcanic ? csCloudAmbientDensityVolcanic.get() : csCloudAmbientDensity.get()), nullptr, 0);
		context->Dispatch(width / 4, width / 4, depth / 4);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		auto* density = texCloudAmbientDensity->srv.get();
		context->CSSetShaderResources(41, 1, &density);
		for (uint32_t i = 0; i < kCloudAmbientCascadeCount; ++i) {
			auto* source = texCloudAmbientSource[i][0]->srv.get();
			context->CSSetShaderResources(i < 3 ? 42 + i : 49, 1, &source);
		}
		auto* previousLayout = texCloudAmbientLayout[0]->srv.get();
		context->CSSetShaderResources(46, 1, &previousLayout);
		context->CSSetShaderResources(45, 1, &nullSrv);
		output = texCloudAmbientSweep->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(cascade == 0 ? csCloudAmbientSweep.get() : csCloudAmbientSweepFar.get(), nullptr, 0);
		context->Dispatch(2 * width, 2 * width, 26);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		auto* intervals = texCloudAmbientSweep->srv.get();
		context->CSSetShaderResources(45, 1, &intervals);
		output = texCloudAmbientSource[cascade][1]->uav.get();
		context->CSSetUnorderedAccessViews(1, 1, &output, nullptr);
		context->CSSetShader(csCloudAmbientProject.get(), nullptr, 0);
		context->Dispatch(width / 4, width / 4, depth / 4);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		context->CSSetShaderResources(42, 8, nullSources);
		context->CSSetShaderResources(41, 1, &nullSrv);
		context->CopyResource(texCloudAmbientLayout[1]->resource.get(), texCloudAmbientLayout[0]->resource.get());
		output = texCloudAmbientLayout[1]->uav.get();
		context->CSSetUnorderedAccessViews(1, 1, &output, nullptr);
		context->CSSetShader(csCloudAmbientLayout.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		texCloudAmbientSource[cascade][0].swap(texCloudAmbientSource[cascade][1]);
		texCloudAmbientLayout[0].swap(texCloudAmbientLayout[1]);
		for (uint32_t i = 0; i < kCloudAmbientCascadeCount; ++i) {
			auto* source = texCloudAmbientSource[i][0]->srv.get();
			context->CSSetShaderResources(i < 3 ? 42 + i : 49, 1, &source);
		}
		auto* layout = texCloudAmbientLayout[0]->srv.get();
		context->CSSetShaderResources(48, 1, &layout);
		context->CSSetShaderResources(47, 1, &boundary);
		ID3D11UnorderedAccessView* viewOutputs[kCloudAmbientCascadeCount] = {};
		ID3D11UnorderedAccessView* nullViewOutputs[kCloudAmbientCascadeCount] = {};
		ID3D11ShaderResourceView* viewInputs[kCloudAmbientCascadeCount] = {};
		context->CSSetShaderResources(50, kCloudAmbientCascadeCount, viewInputs);
		for (uint32_t i = 0; i < kCloudAmbientCascadeCount; ++i) {
			viewOutputs[i] = texCloudAmbientView[i]->uav.get();
			viewInputs[i] = texCloudAmbientView[i]->srv.get();
		}
		context->CSSetUnorderedAccessViews(0, kCloudAmbientCascadeCount, viewOutputs, nullptr);
		context->CSSetShader(csCloudAmbientView.get(), nullptr, 0);
		static_assert(kCloudAmbientVolumeWidth == 32 && kCloudAmbientVolumeDepth == 16 && kCloudAmbientCascadeCount == 4);
		constexpr uint32_t nearViewGroups = (kCloudAmbientVolumeWidth / 4) * (kCloudAmbientVolumeWidth / 4) * (kCloudAmbientVolumeDepth / 4);
		constexpr uint32_t farViewGroups = nearViewGroups / 8;
		context->Dispatch(nearViewGroups + (kCloudAmbientCascadeCount - 1) * farViewGroups, 1, 1);
		context->CSSetUnorderedAccessViews(0, kCloudAmbientCascadeCount, nullViewOutputs, nullptr);
		context->CSSetShaderResources(50, kCloudAmbientCascadeCount, viewInputs);
		globals::profiler->EndPass();
		state->EndPerfEvent();
	} else {
		cloudAmbientValid = false;
		CloudAmbientVolumeCB volumeData{ .phase = lowCloudPhase.AmbientPhase(cloudData.msAlbedo) };
		cloudAmbientVolumeCB->Update(volumeData);
		auto* constants = cloudAmbientVolumeCB->CB();
		context->CSSetConstantBuffers(2, 1, &constants);
	}
}

void PhysicalSky::RenderVolumetricCloudMainTrace(VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	auto context = globals::d3d::context;
	auto& srvs = f.srvs;
	auto& ambientShSrv = f.ambientShSrv;
	const auto& cloudData = f.cloudData;
	const auto& textureDim = f.textureDim;
	const uint32_t renderW = f.renderW;
	const uint32_t renderH = f.renderH;
	const uint32_t lowW = f.lowW;
	const uint32_t lowH = f.lowH;
	const uint32_t traceScale = f.traceScale;
	const int blurRadius = f.blurRadius;
	const auto& boundaryOrigin = f.boundaryOrigin;
	const auto& boundarySpacing = f.boundarySpacing;
	const auto& noiseWindOffset = f.noiseWindOffset;
	const auto& localRect = f.localRect;
	const auto& localAltitude = f.localAltitude;
	const auto& ndfTextures = f.ndfTextures;
	const bool renderCirrus = f.renderCirrus;

	globals::features::viewAtmosphere.Bind(true);
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11ShaderResourceView* nullTemporalSrvs[6] = {};
	ID3D11ShaderResourceView* nullOutputs[2] = {};
	context->PSSetShaderResources(110, 2, nullOutputs);
	context->PSSetShaderResources(114, 2, nullOutputs);
	context->PSSetShaderResources(116, 1, nullOutputs);
	context->PSSetShaderResources(113, 1, nullOutputs);
	context->PSSetShaderResources(109, 1, nullOutputs);
	texVolCubeTr.swap(texVolCubeHistoryTr);
	const auto voxelRect = voxelCloudManager.ScreenRect(cloudData.bottomZ, lowW, lowH);
	const bool voxelVisible = !voxelRect.Empty() && !state->isMapMenuOpen;
	texVolCubeLum.swap(texVolCubeHistoryLum);
	texVolCubeAux.swap(texVolCubeHistoryAux);
	texLightningCubeMask.swap(texLightningCubeHistory);
	context->CSSetShaderResources(1, (uint)srvs.size(), srvs.data());
	context->CSSetShaderResources(13, 1, &ambientShSrv);
	lightning.QuerySource(csLightningQuery.get());
	std::array<ID3D11UnorderedAccessView*, 3> uavs = {};
	if (!state->isMapMenuOpen) {
		const CloudBoundaryCB boundaryData = {
			.gridOriginSpacing = { boundaryOrigin.x, boundaryOrigin.y, boundarySpacing.x, boundarySpacing.y },
			.fieldFrequencyWind = { cloudData.lowNdfFrequency.x, cloudData.lowNdfFrequency.y, noiseWindOffset.x, noiseWindOffset.y },
			.shearAltitude = { cloudData.cloudShapeShear.x, cloudData.cloudShapeShear.y, cloudData.lowCloudBaseAltitude, cloudData.lowCloudTopAltitude },
			.evolution = cloudData.cloudEvolution,
			.frameDimensions = { textureDim.x, textureDim.y, static_cast<float>(lowW), static_cast<float>(lowH) },
			.cloudCurvatureRadius = cloudData.cloudCurvatureRadius,
			.bottomZ = cloudData.bottomZ,
			.gridCellCount = kCloudBoundaryCells,
			.cloudFrameIndex = volFrameIndex,
			.localRect = localRect,
			.localAltitude = localAltitude,
			.traceScale = traceScale
		};
		RenderCloudBoundary(boundaryData, ndfTextures);
		auto* boundarySrv = texCloudBoundary->srv.get();
		context->CSSetShaderResources(15, 1, &boundarySrv);
		auto& terrainShadows = globals::features::terrainShadows;
		auto& cloudShadows = globals::features::cloudShadows;
		auto* cloudShadowLayer = cloudShadows.loaded ? cloudShadows.texCloudShadowLayers[CloudShadows::kMaxCloudLayers - 1] : nullptr;
		std::array<ID3D11ShaderResourceView*, 2> apShadowSrvs = {
			terrainShadows.IsShadowMapReady() ? terrainShadows.GetShadowHeightSRV() : nullptr,
			cloudShadowLayer ? cloudShadowLayer->srv.get() : nullptr
		};
		ID3D11ShaderResourceView* directionalShadowLights = globals::deferred->directionalShadowLights ?
		                                                        globals::deferred->directionalShadowLights->srv.get() :
		                                                        nullptr;
		auto* volumeShadow = texShadowVolume->srv.get();
		context->CSSetShaderResources(14, 1, &volumeShadow);
		context->CSSetShaderResources(36, (uint)apShadowSrvs.size(), apShadowSrvs.data());
		context->CSSetShaderResources(98, 1, &directionalShadowLights);
		globals::features::viewAtmosphere.Bind(true);
		texVolTr.swap(texVolHistoryTr);
		texVolLum.swap(texVolHistoryLum);
		texVolAux.swap(texVolHistoryAux);
		texLightningMask.swap(texLightningHistory);
		uavs = { texVolLowTr->uav.get(), texVolLowLum->uav.get(), texVolLowAux->uav.get() };
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		auto* lightningOutput = texLightningTrace->uav.get();
		context->CSSetUnorderedAccessViews(3, 1, &lightningOutput, nullptr);
		auto* stormMotionOutput = texVolStormMotion->uav.get();
		context->CSSetUnorderedAccessViews(6, 1, &stormMotionOutput, nullptr);
		auto stormRect = cloudStormManager.ScreenRect(cloudData.bottomZ, lowW, lowH,
			{ cloudData.lowCloudTraceBottomAltitude, cloudData.lowCloudTraceTopAltitude }, cloudData.cloudCurvatureRadius);
		const bool stormVisible = !stormRect.Empty();
		cloudDispatchCb->Update(stormRect);
		auto* dispatchConstants = cloudDispatchCb->CB();
		context->CSSetConstantBuffers(3, 1, &dispatchConstants);
		globals::profiler->BeginPass("PhysicalSky::VolumetricMainView");
		if (stormVisible) {
			auto* tilesOutput = texStormTiles->uav.get();
			context->CSSetUnorderedAccessViews(7, 1, &tilesOutput, nullptr);
			context->CSSetShader(csStormTiles.get(), nullptr, 0);
			context->Dispatch((lowW + 63u) / 64u, (lowH + 63u) / 64u, 1);
			context->CSSetUnorderedAccessViews(7, 1, nullUavs, nullptr);
			auto* tilesInput = texStormTiles->srv.get();
			context->CSSetShaderResources(88, 1, &tilesInput);
		}
		// Ordinary pixels retain the small, storm-free shader even while a storm
		// is visible. The two dispatches write disjoint pixels of the same outputs.
		context->CSSetShader(cloudData.localNdfAltitude.z <= 0.f ? csVolMainWeather.get() : csVolMainWithoutStorm.get(), nullptr, 0);
		context->Dispatch((lowW + 7u) / 8u, (lowH + 3u) / 4u, 1);
		if (stormVisible) {
			const bool volcanic = cloudStormManager.VolcanicOnly() && csVolMainVolcanic;
			auto* singleConstants = volcanic && csVolMainSingleVolcanic ? cloudStormManager.SingleData() : nullptr;
			winrt::com_ptr<ID3D11Buffer> previousConstants;
			if (singleConstants) {
				context->CSGetConstantBuffers(0, 1, previousConstants.put());
				context->CSSetConstantBuffers(0, 1, &singleConstants);
			}
			context->CSSetShader(singleConstants ? csVolMainSingleVolcanic.get() : (volcanic ? csVolMainVolcanic.get() : csVolMainView.get()), nullptr, 0);
			const uint32_t groupWidth = volcanic ? 16u : 8u;
			const uint32_t groupHeight = volcanic && !singleConstants ? 4u : 8u;
			context->Dispatch((stormRect.Width() + groupWidth - 1u) / groupWidth,
				(stormRect.Height() + groupHeight - 1u) / groupHeight, 1);
			if (singleConstants) {
				auto* previous = previousConstants.get();
				context->CSSetConstantBuffers(0, 1, &previous);
			}
		}
		globals::profiler->EndPass();
		context->CSSetShaderResources(88, 1, nullOutputs);
		stormMotionOutput = nullptr;
		context->CSSetUnorderedAccessViews(6, 1, &stormMotionOutput, nullptr);
		dispatchConstants = nullptr;
		context->CSSetConstantBuffers(3, 1, &dispatchConstants);
		context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
		if (voxelVisible) {
			RenderVolumetricCloudVoxelTrace(f, voxelRect);
		}
		if (cloudData.middleLayer.z > 0.f || renderCirrus) {
			RenderVolumetricCloudUpperTrace(f);
		}
		context->CSSetShaderResources(14, 1, nullOutputs);
		context->CSSetShaderResources(36, (uint)apShadowSrvs.size(), nullTemporalSrvs);
		context->CSSetShaderResources(98, 1, nullOutputs);

		std::array<ID3D11ShaderResourceView*, 3> historySrvs = {
			texVolHistoryTr->srv.get(), texVolHistoryLum->srv.get(), texVolHistoryAux->srv.get()
		};
		std::array<ID3D11ShaderResourceView*, 3> traceSrvs = {
			texVolLowTr->srv.get(), texVolLowLum->srv.get(), texVolLowAux->srv.get()
		};
		context->CSSetShaderResources(17, (uint)historySrvs.size(), historySrvs.data());
		ID3D11UnorderedAccessView* nullLightning = nullptr;
		context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
		ID3D11ShaderResourceView* lightningInputs[] = { texLightningTrace->srv.get(), texLightningHistory->srv.get() };
		context->CSSetShaderResources(90, 2, lightningInputs);
		lightningOutput = texLightningMask->uav.get();
		context->CSSetUnorderedAccessViews(3, 1, &lightningOutput, nullptr);
		context->CSSetShaderResources(20, (uint)traceSrvs.size(), traceSrvs.data());
		uavs = { texVolTr->uav.get(), texVolLum->uav.get(), texVolAux->uav.get() };
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		auto* stormMotionInput = texVolStormMotion->srv.get();
		context->CSSetShaderResources(58, 1, &stormMotionInput);
		context->CSSetShader(settings.cloudFastReconstruction ? csVolReprojectFast.get() : csVolReproject.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::VolumetricReproject");
		context->Dispatch((renderW + 7u) >> 3, (renderH + 7u) >> 3, 1);
		globals::profiler->EndPass();
		context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
		context->CSSetShaderResources(17, (uint)historySrvs.size(), nullTemporalSrvs);
		context->CSSetShaderResources(20, (uint)traceSrvs.size(), nullTemporalSrvs);
		context->CSSetShaderResources(58, 1, nullTemporalSrvs);

		if (blurRadius == 0) {
			// Forward draws already hold these output identities. Keep them and
			// the unfiltered history separate without dispatching a blur shader.
			context->CopyResource(texVolFilteredTr->resource.get(), texVolTr->resource.get());
			context->CopyResource(texVolFilteredLum->resource.get(), texVolLum->resource.get());
			context->CopyResource(texVolFilteredAux->resource.get(), texVolAux->resource.get());
		} else {
			std::array<ID3D11ShaderResourceView*, 3> resultSrvs = {
				texVolTr->srv.get(), texVolLum->srv.get(), texVolAux->srv.get()
			};
			context->CSSetShaderResources(29, (uint)resultSrvs.size(), resultSrvs.data());
			std::array<ID3D11UnorderedAccessView*, 3> filteredUavs = {
				texVolFilteredTr->uav.get(), texVolFilteredLum->uav.get(), texVolFilteredAux->uav.get()
			};
			context->CSSetUnorderedAccessViews(3, (uint)filteredUavs.size(), filteredUavs.data(), nullptr);
			auto* filter = blurRadius == 1 ? csVolFilter.get() :
			                                 (settings.cloudFastReconstruction ? csVolFilterWideFast.get() : csVolFilterWide.get());
			context->CSSetShader(filter, nullptr, 0);
			globals::profiler->BeginPass("PhysicalSky::VolumetricFilter");
			context->Dispatch((renderW + 7u) >> 3, (renderH + 7u) >> 3, 1);
			globals::profiler->EndPass();
			context->CSSetUnorderedAccessViews(3, 3, nullUavs, nullptr);
			context->CSSetShaderResources(29, (uint)resultSrvs.size(), nullTemporalSrvs);
		}
	} else {
		context->ClearUnorderedAccessViewFloat(texVolTr->uav.get(), kClearTransmittance);
		context->ClearUnorderedAccessViewFloat(texVolLum->uav.get(), kClearLuminance);
		context->ClearUnorderedAccessViewFloat(texVolAux->uav.get(), kClearLuminance);
		context->ClearUnorderedAccessViewFloat(texVolFilteredTr->uav.get(), kClearTransmittance);
		context->ClearUnorderedAccessViewFloat(texVolFilteredLum->uav.get(), kClearLuminance);
		context->ClearUnorderedAccessViewFloat(texVolFilteredAux->uav.get(), kClearLuminance);
	}
}

void PhysicalSky::RenderVolumetricCloudVoxelTrace(VolumetricCloudRenderState& f, const Util::ScreenRect& voxelRect)
{
	auto context = globals::d3d::context;
	const uint32_t lowW = f.lowW;
	const uint32_t lowH = f.lowH;
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11ShaderResourceView* nullTemporalSrvs[6] = {};
	ID3D11ShaderResourceView* nullOutputs[2] = {};
	ID3D11Buffer* dispatchConstants = nullptr;

	cloudDispatchCb->Update(voxelRect);
	dispatchConstants = cloudDispatchCb->CB();
	context->CSSetConstantBuffers(3, 1, &dispatchConstants);
	// NDF and NVDF sample the same checkerboard phase. Combine their
	// low-resolution integrals before the shared temporal reconstruction.
	ID3D11UnorderedAccessView* nullLightning = nullptr;
	context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
	std::array<ID3D11ShaderResourceView*, 3> ndfInputs = { texVolLowTr->srv.get(), texVolLowLum->srv.get(), texVolLowAux->srv.get() };
	context->CSSetShaderResources(20, (uint)ndfInputs.size(), ndfInputs.data());
	auto* motionInput = texVolStormMotion->srv.get();
	context->CSSetShaderResources(58, 1, &motionInput);
	auto* maskInput = texLightningTrace->srv.get();
	context->CSSetShaderResources(90, 1, &maskInput);
	std::array<ID3D11UnorderedAccessView*, 4> voxelOutputs = { texVoxelTraceTr->uav.get(), texVoxelTraceLum->uav.get(), texVoxelTraceAux->uav.get(), texVoxelTraceLightning->uav.get() };
	context->CSSetUnorderedAccessViews(0, (uint)voxelOutputs.size(), voxelOutputs.data(), nullptr);
	auto* motionOutput = texVoxelTraceMotion->uav.get();
	context->CSSetUnorderedAccessViews(6, 1, &motionOutput, nullptr);
	context->CSSetShader(voxelCloudManager.Count() == 1 && csVoxelViewSingle ? csVoxelViewSingle.get() : csVoxelView.get(), nullptr, 0);
	globals::profiler->BeginPass("PhysicalSky::VoxelMainView");
	// Outside the voxel rectangle the shader copies the NDF sample.
	context->Dispatch((lowW + 7u) / 8u, (lowH + 7u) / 8u, 1);
	globals::profiler->EndPass();
	context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
	motionOutput = nullptr;
	context->CSSetUnorderedAccessViews(6, 1, &motionOutput, nullptr);
	context->CSSetShaderResources(20, 3, nullTemporalSrvs);
	context->CSSetShaderResources(58, 1, nullOutputs);
	context->CSSetShaderResources(90, 1, nullOutputs);
	texVolLowTr.swap(texVoxelTraceTr);
	texVolLowLum.swap(texVoxelTraceLum);
	texVolLowAux.swap(texVoxelTraceAux);
	texVolStormMotion.swap(texVoxelTraceMotion);
	texLightningTrace.swap(texVoxelTraceLightning);
	dispatchConstants = nullptr;
	context->CSSetConstantBuffers(3, 1, &dispatchConstants);
}

void PhysicalSky::RenderVolumetricCloudUpperTrace(VolumetricCloudRenderState& f)
{
	auto context = globals::d3d::context;
	const auto& cloudData = f.cloudData;
	const auto& cameraPosition = f.cameraPosition;
	const uint32_t lowW = f.lowW;
	const uint32_t lowH = f.lowH;
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11ShaderResourceView* nullTemporalSrvs[6] = {};
	ID3D11ShaderResourceView* nullOutputs[2] = {};
	ID3D11Buffer* dispatchConstants = nullptr;

	// Reuse the free composition targets after the voxel pass. Upper
	// layers retain their own march and share only temporal reconstruction.
	ID3D11UnorderedAccessView* nullLightning = nullptr;
	context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
	std::array<ID3D11ShaderResourceView*, 3> ndfInputs = { texVolLowTr->srv.get(), texVolLowLum->srv.get(), texVolLowAux->srv.get() };
	context->CSSetShaderResources(20, (uint)ndfInputs.size(), ndfInputs.data());
	auto* motionInput = texVolStormMotion->srv.get();
	context->CSSetShaderResources(58, 1, &motionInput);
	auto* maskInput = texLightningTrace->srv.get();
	context->CSSetShaderResources(90, 1, &maskInput);
	std::array<ID3D11UnorderedAccessView*, 4> voxelOutputs = { texVoxelTraceTr->uav.get(), texVoxelTraceLum->uav.get(), texVoxelTraceAux->uav.get(), texVoxelTraceLightning->uav.get() };
	context->CSSetUnorderedAccessViews(0, (uint)voxelOutputs.size(), voxelOutputs.data(), nullptr);
	auto* motionOutput = texVoxelTraceMotion->uav.get();
	context->CSSetUnorderedAccessViews(6, 1, &motionOutput, nullptr);
	globals::profiler->BeginPass("PhysicalSky::UpperCloudMainView");
	// Below the middle layer, opaque foreground can hide whole tiles.
	// Cirrus-only and inside/above-layer views keep the direct dispatch.
	const bool classify = cloudData.middleLayer.z > 0.f &&
	                      cameraPosition.z - cloudData.bottomZ < cloudData.middleLayer.x && csUpperTiles && csUpperViewTiles;
	if (classify) {
		auto* tileOutput = texUpperTiles->uav.get();
		context->CSSetUnorderedAccessViews(4, 1, &tileOutput, nullptr);
		context->CSSetShader(csUpperTiles.get(), nullptr, 0);
		context->Dispatch((lowW + 7u) / 8u, (lowH + 7u) / 8u, 1);
		tileOutput = nullptr;
		context->CSSetUnorderedAccessViews(4, 1, &tileOutput, nullptr);
		auto* tileInput = texUpperTiles->srv.get();
		context->CSSetShaderResources(87, 1, &tileInput);
	}
	context->CSSetShader(classify ? csUpperViewTiles.get() : csUpperView.get(), nullptr, 0);
	// All pixels use the same phase as the low-cloud trace.
	context->Dispatch((lowW + 7u) / 8u, (lowH + 7u) / 8u, 1);
	globals::profiler->EndPass();
	context->CSSetShaderResources(87, 1, nullOutputs);
	context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
	motionOutput = nullptr;
	context->CSSetUnorderedAccessViews(6, 1, &motionOutput, nullptr);
	context->CSSetShaderResources(20, 3, nullTemporalSrvs);
	context->CSSetShaderResources(58, 1, nullOutputs);
	context->CSSetShaderResources(90, 1, nullOutputs);
	texVolLowTr.swap(texVoxelTraceTr);
	texVolLowLum.swap(texVoxelTraceLum);
	texVolLowAux.swap(texVoxelTraceAux);
	texVolStormMotion.swap(texVoxelTraceMotion);
	texLightningTrace.swap(texVoxelTraceLightning);
	dispatchConstants = nullptr;
	context->CSSetConstantBuffers(3, 1, &dispatchConstants);
}

void PhysicalSky::CompositeVolumetricCloudLightning(VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	auto context = globals::d3d::context;
	auto& outputSrvs = f.outputSrvs;
	const uint32_t renderW = f.renderW;
	const uint32_t renderH = f.renderH;
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11ShaderResourceView* nullTemporalSrvs[6] = {};

	outputSrvs[0] = texVolFilteredTr->srv.get();
	outputSrvs[1] = texVolFilteredLum->srv.get();
	if (!state->isMapMenuOpen && cbData.lightningColorIntensity.w > 0.f) {
		ID3D11ShaderResourceView* inputs[] = { lightning.Segments(), texLightningMask->srv.get() };
		context->CSSetShaderResources(94, 2, inputs);
		ID3D11UnorderedAccessView* outputs[] = { texLightningChannels->uav.get(), texVolFilteredLum->uav.get() };
		context->CSSetUnorderedAccessViews(4, 2, outputs, nullptr);
		context->CSSetShader(csLightningComposite.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::LightningChannels");
		context->Dispatch((renderW + 7u) / 8u, (renderH + 7u) / 8u, 1);
		globals::profiler->EndPass();
		context->CSSetUnorderedAccessViews(4, 2, nullUavs, nullptr);
		context->CSSetShaderResources(94, 2, nullTemporalSrvs);
	}
}

void PhysicalSky::RenderVolumetricCloudCubemap(VolumetricCloudRenderState& f)
{
	auto context = globals::d3d::context;
	const bool voxelActive = f.voxelActive;
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11ShaderResourceView* nullTemporalSrvs[6] = {};
	std::array<ID3D11UnorderedAccessView*, 3> uavs = {};

	uavs = { texVolCubeTraceTr->uav.get(), texVolCubeTraceLum->uav.get(), texVolCubeTraceAux->uav.get() };
	auto* cubeLightningOutput = texLightningCubeTrace->uav.get();
	context->CSSetUnorderedAccessViews(3, 1, &cubeLightningOutput, nullptr);
	auto* reflectionBounds = texCloudHeightBoundsTiles->srv.get();
	context->CSSetShaderResources(54, 1, &reflectionBounds);
	auto* stormMotionOutput = texVolCubeStormMotion->uav.get();
	context->CSSetUnorderedAccessViews(7, 1, &stormMotionOutput, nullptr);
	context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	// The low layer goes to cloudReflectionLower, then the upper pass adds the upper layers and writes the trace textures.
	auto* lowerLayer = cloudReflectionLower->UAV();
	context->CSSetUnorderedAccessViews(4, 1, &lowerLayer, nullptr);
	context->CSSetShader(voxelActive ? csVolCubemapVoxel.get() : (cloudStormManager.VolcanicOnly() && csVolCubemapVolcanic ? csVolCubemapVolcanic.get() : csVolCubemap.get()), nullptr, 0);
	globals::profiler->BeginPass("PhysicalSky::VolumetricCubemap");
	context->Dispatch(kVolCubeSize / 4u, kVolCubeSize / 4u, 6);
	context->CSSetShader(csVolCubemapUpper.get(), nullptr, 0);
	context->Dispatch(kVolCubeSize / 4u, kVolCubeSize / 4u, 6);
	globals::profiler->EndPass();
	lowerLayer = nullptr;
	context->CSSetUnorderedAccessViews(4, 1, &lowerLayer, nullptr);
	context->CSSetShaderResources(54, 1, nullTemporalSrvs);
	stormMotionOutput = nullptr;
	context->CSSetUnorderedAccessViews(7, 1, &stormMotionOutput, nullptr);
	context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	std::array<ID3D11ShaderResourceView*, 6> cubeSrvs = {
		texVolCubeHistoryTr->srv.get(), texVolCubeHistoryLum->srv.get(), texVolCubeHistoryAux->srv.get(),
		texVolCubeTraceTr->srv.get(), texVolCubeTraceLum->srv.get(), texVolCubeTraceAux->srv.get()
	};
	context->CSSetShaderResources(23, (uint)cubeSrvs.size(), cubeSrvs.data());
	uavs = { texVolCubeTr->uav.get(), texVolCubeLum->uav.get(), texVolCubeAux->uav.get() };
	context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	auto* stormMotionInput = texVolCubeStormMotion->srv.get();
	context->CSSetShaderResources(59, 1, &stormMotionInput);
	context->CSSetShader(csVolCubeReproject.get(), nullptr, 0);
	ID3D11UnorderedAccessView* nullLightning = nullptr;
	context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
	ID3D11ShaderResourceView* lightningCubeInputs[] = { texLightningCubeTrace->srv.get(), texLightningCubeHistory->srv.get() };
	context->CSSetShaderResources(92, 2, lightningCubeInputs);
	cubeLightningOutput = texLightningCubeMask->uav.get();
	context->CSSetUnorderedAccessViews(3, 1, &cubeLightningOutput, nullptr);
	globals::profiler->BeginPass("PhysicalSky::VolumetricCubeReproject");
	context->Dispatch((kVolCubeSize + 7u) >> 3, (kVolCubeSize + 7u) >> 3, 6);
	globals::profiler->EndPass();
	context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	context->CSSetShaderResources(23, (uint)cubeSrvs.size(), nullTemporalSrvs);
	context->CSSetShaderResources(59, 1, nullTemporalSrvs);
	context->CSSetUnorderedAccessViews(3, 1, &nullLightning, nullptr);
	if (lightning.HasSource()) {
		auto* mask = texLightningCubeMask->srv.get();
		auto* channel = lightning.Segments();
		context->CSSetShaderResources(94, 1, &channel);
		context->CSSetShaderResources(95, 1, &mask);
		auto* output = texLightningCubeLum->uav.get();
		context->CSSetUnorderedAccessViews(5, 1, &output, nullptr);
		context->CSSetShader(csLightningCubeComposite.get(), nullptr, 0);
		globals::profiler->BeginPass("PhysicalSky::LightningReflections");
		context->Dispatch((kVolCubeSize + 7u) / 8u, (kVolCubeSize + 7u) / 8u, 6);
		globals::profiler->EndPass();
		context->CSSetUnorderedAccessViews(5, 1, &nullLightning, nullptr);
	}
}

void PhysicalSky::CommitVolumetricCloudHistory(VolumetricCloudRenderState& f)
{
	auto state = globals::state;
	const auto& cameraPosition = f.cameraPosition;
	const float cloudCurvatureRadius = f.cloudCurvatureRadius;
	const auto& frameDim = f.frameDim;

	lightning.CloudFrameComplete(volMainHistoryValid && !state->isMapMenuOpen);
	volMainHistoryValid = true;
	volHistoryWind = volWind;
	cloudStormManager.CommitMotion();
	volHistoryViewProj = Snapshot::FrameCamera::Main().GetCameraViewProj();
	volHistoryCamera = float3{ cameraPosition.x, cameraPosition.y, cameraPosition.z };
	volHistoryCurvatureRadius = cloudCurvatureRadius;
	volHistoryFrameDim = state->isMapMenuOpen ? float2{} : frameDim;
	++volFrameIndex;
}

void PhysicalSky::UnbindVolumetricClouds(VolumetricCloudRenderState& f)
{
	auto context = globals::d3d::context;
	auto& outputSrvs = f.outputSrvs;

	ID3D11ShaderResourceView* nullSrvs[86] = {};
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11Buffer* nullCb[1] = {};
	ID3D11SamplerState* nullSamplers[3] = {};
	context->CSSetShaderResources(0, ARRAYSIZE(nullSrvs), nullSrvs);
	context->CSSetShaderResources(89, 1, nullSrvs);
	context->CSSetShaderResources(90, 7, nullSrvs);
	context->CSSetShaderResources(99, 1, nullSrvs);
	context->CSSetShaderResources(100, 1, nullSrvs);
	context->CSSetShaderResources(101, 3, nullSrvs);
	context->CSSetShaderResources(105, 1, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	context->CSSetUnorderedAccessViews(3, 3, nullUavs, nullptr);
	context->CSSetConstantBuffers(1, 1, nullCb);
	context->CSSetConstantBuffers(2, 1, nullCb);
	context->CSSetSamplers(2, 3, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);

	// Make results available to any later pixel-shader passes that sample PhysicalSky/Common.hlsli.
	context->PSSetShaderResources(110, (uint)outputSrvs.size(), outputSrvs.data());
	auto* channels = texLightningChannels->srv.get();
	auto* reflection = texLightningCubeLum->srv.get();
	context->PSSetShaderResources(113, 1, &channels);
	context->PSSetShaderResources(109, 1, &reflection);
}
