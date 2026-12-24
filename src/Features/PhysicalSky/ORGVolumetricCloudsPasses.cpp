// The render-graph passes of the Physical Sky clouds client: Impl::Make declares them, one step per group,
// in the order the graph runs them (pass order follows declaration order).
// They are kept apart from ORGVolumetricClouds.cpp, which stages each frame's work, because they are long.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include <Resources/GloballyIndexedResource.h>

#include "Features/PhysicalSky/ORGVolumetricCloudsInternal.h"

namespace
{
	// After cs.physical-sky.cloud-maps (150), before cs.physical-sky (200), whose AP shadow and sky tail read the shadow volume.
	constexpr std::int32_t kCloudsOrder = 160;

	namespace AnchorPasses = RenderGraph::AnchorPasses;

	/** @brief The twin a D3D11 member names, or null when it is a D3D11 texture. */
	template <class Wrapper>
	const GraphResources::Resource* CloudTwinOf(const eastl::unique_ptr<Wrapper>& a_member)
	{
		if (!a_member)
			return nullptr;
		const auto& twins = Twins().byWrapper;
		const auto found = twins.find(static_cast<const void*>(a_member.get()));
		return found == twins.end() ? nullptr : found->second;
	}

	/**
	* @brief What Impl::Make's steps share: the client state, the key, the builder, the cloud targets as graph handles and
	* the pass helpers. Each step adds its passes to the builder, so the steps run in Make's order.
	*/
	struct CloudPassBuilder
	{
		using Impl = ORGVolumetricClouds::Impl;
		using Bind = AnchorPasses::Bind;

		Impl& impl;
		const PhysicalSky& f;
		const CloudClientKey& a_clientKey;
		const CloudRegistrationKey& a_key;
		const ORGCloudInputs::Inputs& in;
		AnchorPasses::Builder& builder;
		const Bind null;

		// The client state the passes name.
		decltype(Impl::programs)& programs = impl.programs;
		decltype(Impl::middleBounds)& middleBounds = impl.middleBounds;
		decltype(Impl::middleBoundsReduce)& middleBoundsReduce = impl.middleBoundsReduce;
		decltype(Impl::boundary)& boundary = impl.boundary;
		decltype(Impl::tileable)& tileable = impl.tileable;
		decltype(Impl::samplerTr)& samplerTr = impl.samplerTr;
		decltype(Impl::samplerSv)& samplerSv = impl.samplerSv;
		decltype(Impl::candidates)& candidates = impl.candidates;
		decltype(Impl::reflectionLower)& reflectionLower = impl.reflectionLower;
		decltype(Impl::readback)& readback = impl.readback;
		decltype(Impl::latch)& latch = impl.latch;

		// The cloud targets, the depth copy and the reflection cubemap, as ImportTargets imports them.
		FrameAnchors::Texture shadowVolume, shadowRaw, shadowMean, shadowHistory, ambientSH, ambientPartial;
		FrameAnchors::Texture ambientLighting, ambientBoundary, ambientDensity, ambientSweep, heightBounds, heightTiles;
		FrameAnchors::Texture weatherBounds, middleBoundsTex, upperSunDepth, boundaryTarget, stormTiles, upperTiles;
		FrameAnchors::Texture lowTr, lowLum, lowAux, lightningTrace, stormMotion, voxelTr;
		FrameAnchors::Texture voxelLum, voxelAux, voxelMotion, voxelLightning, volTr, volLum;
		FrameAnchors::Texture volAux, historyTr, historyLum, historyAux, filteredTr, filteredLum;
		FrameAnchors::Texture filteredAux, lightningMask, lightningHistory, lightningChannels, cubeTr, cubeLum;
		FrameAnchors::Texture cubeAux, cubeHistoryTr, cubeHistoryLum, cubeHistoryAux, cubeTraceTr, cubeTraceLum;
		FrameAnchors::Texture cubeTraceAux, lightningCubeTrace, lightningCubeMask, lightningCubeHistory, lightningCubeLum, cubeStormMotion;
		FrameAnchors::Texture depth, groundReflection;
		std::array<FrameAnchors::Texture, 2> ambientLayout;
		std::array<std::array<FrameAnchors::Texture, 2>, PhysicalSky::kCloudAmbientCascadeCount> ambientSource;
		std::array<FrameAnchors::Texture, PhysicalSky::kCloudAmbientCascadeCount> ambientView;

		// A member's twin as a graph handle. A member without one fails the builder.
		FrameAnchors::Texture tex(const auto& a_member, const char* a_name)
		{
			const auto* twin = CloudTwinOf(a_member);
			if (!twin) {
				builder.Fail(std::format("{} is not a graph twin", a_name));
				return {};
			}
			return AnchorPasses::TextureOf(*twin);
		}

		auto srv(const FrameAnchors::Texture& a_texture)
		{
			return a_texture ? Bind::Srv(a_texture) : null;
		}
		auto srvCube(const FrameAnchors::Texture& a_texture)
		{
			return a_texture ? Bind::SrvCube(a_texture) : null;
		}
		auto uavArray(const FrameAnchors::Texture& a_texture)
		{
			return a_texture ? Bind::UavArray(a_texture) : null;
		}
		auto srvArray(const FrameAnchors::Texture& a_texture)
		{
			return a_texture ? Bind::SrvArray(a_texture) : null;
		}

		// The push block: the shared handles, the table, the cloud constants, then the latches in Volumetrics.cs.hlsl's order.
		static auto push(std::uint32_t a_dispatchRect)
		{
			return std::vector<Bind>{ Bind::Shared(), Bind::Table(), Bind::Constants(kCloudOffset), Bind::Latch(a_dispatchRect), Bind::Latch(kAmbientOffset),
				Bind::Latch(kSingleStormOffset), Bind::Latch(kVoxelUpdateOffset), Bind::Latch(kShadowLightOffset), Bind::Latch(kStormsOffset),
				Bind::Latch(kWeightsOffset), Bind::Latch(kVoxelsOffset), Bind::Latch(kSegmentsOffset) };
		}
		auto program(CloudProgram a_program)
		{
			return programs[static_cast<std::size_t>(a_program)].Get();
		}
		auto dispatch(std::string a_name, CloudProgram a_program, std::uint32_t a_entry, std::vector<Bind> a_table,
			std::uint32_t a_rect = kZeroRectOffset)
		{
			builder.Add(AnchorPasses::Dispatch{ .name = std::move(a_name), .program = program(a_program), .bindings = push(a_rect), .gate = a_entry, .table = std::move(a_table) });
		}
		auto gatedClear(std::string a_name, const FrameAnchors::Texture& a_target, const float (&a_value)[4], std::uint32_t a_entry)
		{
			const std::array<float, 4> value{ a_value[0], a_value[1], a_value[2], a_value[3] };
			builder.Add(AnchorPasses::Clear{ .name = std::move(a_name), .target = a_target, .value = value, .gate = a_entry });
		}
		// A gated copy of a whole texture of the twin's shape.
		auto copy(std::string a_name, const FrameAnchors::Texture& a_source, const FrameAnchors::Texture& a_target, std::uint32_t a_entry,
			std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_depth = 1, std::uint32_t a_slices = 1)
		{
			builder.Add(AnchorPasses::Copy{ .name = std::move(a_name), .source = a_source, .target = a_target, .width = a_width, .height = a_height, .gate = a_entry, .depth = a_depth, .slices = a_slices });
		}
		static auto size2D(const eastl::unique_ptr<Texture2D>& a_member)
		{
			return std::array<std::uint32_t, 2>{ a_member->desc.Width, a_member->desc.Height };
		}
		auto copy2D(std::string a_name, const FrameAnchors::Texture& a_source, const FrameAnchors::Texture& a_target, std::uint32_t a_entry,
			const eastl::unique_ptr<Texture2D>& a_shape)
		{
			const auto size = size2D(a_shape);
			copy(std::move(a_name), a_source, a_target, a_entry, size[0], size[1], 1, a_shape->desc.ArraySize);
		}
		// A copy between two screen targets, at the extent this key's revision binds. Their wrappers still hold the adopted one.
		auto copyScreen(std::string a_name, const FrameAnchors::Texture& a_source, const FrameAnchors::Texture& a_target, std::uint32_t a_entry)
		{
			copy(std::move(a_name), a_source, a_target, a_entry, a_clientKey.screen[0], a_clientKey.screen[1]);
		}
		// The same between two trace targets.
		auto copyTrace(std::string a_name, const FrameAnchors::Texture& a_source, const FrameAnchors::Texture& a_target, std::uint32_t a_entry)
		{
			copy(std::move(a_name), a_source, a_target, a_entry, TraceExtent(a_clientKey.screen[0]), TraceExtent(a_clientKey.screen[1]));
		}

		/** @brief Imports the cloud targets, the depth copy and the reflection cubemap. Fatal when one is missing. */
		void ImportTargets();
		/** @brief The neutral clears, before everything else of the run. */
		void DeclareNeutralClears();
		/** @brief The table both D3D11 passes start from. */
		CloudTable BaseTable();
		/** @brief The shadow volume pass: the volume, its history copy, the resample and the mean. */
		void DeclareShadowVolume(const CloudTable& base);
		/** @brief The voxel lighting, the ambient SH and the ambient lighting; adds their outputs and the local maps to main. */
		void DeclareAmbientSH(CloudTable& main);
		/** @brief The middle layer's bounds, the upper sun depth and the height bounds; adds them to main. */
		void DeclareBounds(CloudTable& main);
		/** @brief The ambient transport, one cascade a frame; adds its sources, layout, boundary and views to main. */
		void DeclareAmbientTransport(CloudTable& main);
		/** @brief The lightning query and its readback. */
		void DeclareLightningQuery(const CloudTable& main);
		/** @brief The boundary raster; adds its target to main. */
		void DeclareBoundary(CloudTable& main);
		/** @brief The main view: the storm tiles and trace, then the voxel and upper views with their copies back. */
		void DeclareMainView(const CloudTable& main);
		/** @brief Reprojection, the filter and its copies, the map menu clears and the lightning composite, for each slot of the histories. */
		void DeclareReprojectionAndFilter(const CloudTable& main);
		/** @brief The cubemap trace, its reprojection and the lightning reflection. */
		void DeclareCubemap(const CloudTable& main);
		/** @brief The copies that make the next frame's cube histories. */
		void DeclareHistories();
	};
}

void CloudPassBuilder::ImportTargets()
{
#define CLOUD_TEX(M) tex(f.M, #M)
	// The cloud targets.
	shadowVolume = CLOUD_TEX(texShadowVolume);
	shadowRaw = CLOUD_TEX(texShadowVolumeRaw);
	shadowMean = CLOUD_TEX(texCloudShadowMean);
	shadowHistory = CLOUD_TEX(texShadowVolumeHistory);
	ambientSH = CLOUD_TEX(texVolCloudAmbientSH);
	ambientPartial = CLOUD_TEX(texCloudAmbientPartial);
	ambientLighting = CLOUD_TEX(texCloudAmbientLighting);
	ambientBoundary = CLOUD_TEX(texCloudAmbientBoundary);
	ambientDensity = CLOUD_TEX(texCloudAmbientDensity);
	ambientSweep = CLOUD_TEX(texCloudAmbientSweep);
	ambientLayout = { CLOUD_TEX(texCloudAmbientLayout[0]), CLOUD_TEX(texCloudAmbientLayout[1]) };
	for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i) {
		ambientSource[i] = { tex(f.texCloudAmbientSource[i][0], "texCloudAmbientSource"), tex(f.texCloudAmbientSource[i][1], "texCloudAmbientSource") };
		ambientView[i] = tex(f.texCloudAmbientView[i], "texCloudAmbientView");
	}
	heightBounds = CLOUD_TEX(texCloudHeightBounds);
	heightTiles = CLOUD_TEX(texCloudHeightBoundsTiles);
	weatherBounds = CLOUD_TEX(texCloudWeatherBounds);
	middleBoundsTex = CLOUD_TEX(texMiddleBounds);
	upperSunDepth = CLOUD_TEX(texUpperSunDepth);
	boundaryTarget = CLOUD_TEX(texCloudBoundary);
	stormTiles = CLOUD_TEX(texStormTiles);
	upperTiles = CLOUD_TEX(texUpperTiles);
	lowTr = CLOUD_TEX(texVolLowTr);
	lowLum = CLOUD_TEX(texVolLowLum);
	lowAux = CLOUD_TEX(texVolLowAux);
	lightningTrace = CLOUD_TEX(texLightningTrace);
	stormMotion = CLOUD_TEX(texVolStormMotion);
	voxelTr = CLOUD_TEX(texVoxelTraceTr);
	voxelLum = CLOUD_TEX(texVoxelTraceLum);
	voxelAux = CLOUD_TEX(texVoxelTraceAux);
	voxelMotion = CLOUD_TEX(texVoxelTraceMotion);
	voxelLightning = CLOUD_TEX(texVoxelTraceLightning);
	volTr = CLOUD_TEX(texVolTr);
	volLum = CLOUD_TEX(texVolLum);
	volAux = CLOUD_TEX(texVolAux);
	historyTr = CLOUD_TEX(texVolHistoryTr);
	historyLum = CLOUD_TEX(texVolHistoryLum);
	historyAux = CLOUD_TEX(texVolHistoryAux);
	filteredTr = CLOUD_TEX(texVolFilteredTr);
	filteredLum = CLOUD_TEX(texVolFilteredLum);
	filteredAux = CLOUD_TEX(texVolFilteredAux);
	lightningMask = CLOUD_TEX(texLightningMask);
	lightningHistory = CLOUD_TEX(texLightningHistory);
	lightningChannels = CLOUD_TEX(texLightningChannels);
	cubeTr = CLOUD_TEX(texVolCubeTr);
	cubeLum = CLOUD_TEX(texVolCubeLum);
	cubeAux = CLOUD_TEX(texVolCubeAux);
	cubeHistoryTr = CLOUD_TEX(texVolCubeHistoryTr);
	cubeHistoryLum = CLOUD_TEX(texVolCubeHistoryLum);
	cubeHistoryAux = CLOUD_TEX(texVolCubeHistoryAux);
	cubeTraceTr = CLOUD_TEX(texVolCubeTraceTr);
	cubeTraceLum = CLOUD_TEX(texVolCubeTraceLum);
	cubeTraceAux = CLOUD_TEX(texVolCubeTraceAux);
	lightningCubeTrace = CLOUD_TEX(texLightningCubeTrace);
	lightningCubeMask = CLOUD_TEX(texLightningCubeMask);
	lightningCubeHistory = CLOUD_TEX(texLightningCubeHistory);
	lightningCubeLum = CLOUD_TEX(texLightningCubeLum);
	cubeStormMotion = CLOUD_TEX(texVolCubeStormMotion);
#undef CLOUD_TEX
	depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
	groundReflection = FrameAnchors::EngineTexture(FrameAnchors::Cubemap(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS));
	if (!depth || !groundReflection)
		builder.Fail("the depth copy or the reflection cubemap cannot be imported");
	if (builder.Failed())
		RenderGraph::Fatal("Physical Sky clouds", builder.Failure());
}

void CloudPassBuilder::DeclareNeutralClears()
{
	// The neutral clears (ClearVolumetricToNeutral and SetupVolumetricResources' clears), before everything else of the run.
	{
		std::uint32_t i = 0;
		for (const auto& target : { volTr, lowTr, historyTr, filteredTr, cubeTr })
			gatedClear(std::format("neutral.tr{}", i++), target, PhysicalSky::kClearTransmittance, kNeutral);
		i = 0;
		for (const auto& target : { volLum, volAux, lowLum, lowAux, historyLum, historyAux, filteredLum, filteredAux, cubeLum, cubeAux, lightningMask,
				 lightningHistory, lightningChannels, lightningTrace, lightningCubeTrace, lightningCubeMask, lightningCubeHistory, lightningCubeLum, shadowMean })
			gatedClear(std::format("neutral.lum{}", i++), target, PhysicalSky::kClearLuminance, kNeutral);
		gatedClear("neutral.shadow-volume", shadowVolume, PhysicalSky::kClearShadowVolume, kNeutral);
		gatedClear("neutral.shadow-raw", shadowRaw, PhysicalSky::kClearShadowVolume, kNeutral);
		gatedClear("neutral.shadow-history", shadowHistory, PhysicalSky::kClearShadowVolume, kNeutral);
	}
}

CloudTable CloudPassBuilder::BaseTable()
{
	// What D3D11 binds for both passes (RenderVolumetricClouds' srvs, samplers, the managers' maps and the voxel bindings).
	CloudTable base(null);
	base.Set(Slot::TexTransmittance, Bind::Published(ORGPhysicalSky::kTransmittanceLutId));
	base.Set(Slot::TexAerialPerspective, Bind::Published(ORGPhysicalSky::kApLutId));
	base.Set(Slot::TexDepth, Bind::Srv(depth));
	base.Set(Slot::TexCloudShapeNoise, srv(in.shapeNoise));
	base.Set(Slot::TexCloudHeight, srv(in.ndfHeight));
	base.Set(Slot::TexCloudModeling, srv(in.ndfModeling));
	base.Set(Slot::TexCloudAtmosphereMs, Bind::Published(ORGPhysicalSky::kMultiscatterLutId));
	base.Set(Slot::TexCirrusWeather, srv(in.cirrusWeather));
	base.Set(Slot::TexCirrusPatterns, srv(in.cirrusPatterns));
	base.Set(Slot::TexCloudProfileLUT, srv(in.profileLut));
	base.Set(Slot::TexCloudAdjustmentLUT, srv(in.adjustmentLut));
	base.Set(Slot::TexDiskPhaseLut, Bind::Published(ORGPhysicalSky::kDiskPhaseLutId));
	base.Set(Slot::TexMiddleWeather, srv(in.middleWeather));
	base.Set(Slot::TexMiddleWarp, srv(in.middleNoise[0]));
	base.Set(Slot::TexMiddleCell, srv(in.middleNoise[2]));
	base.Set(Slot::NoiseVoxel, srv(in.voxelNoise));
	for (std::uint32_t i = 0; i < 8; ++i) {
		base.Set(static_cast<Slot>(Slot::TexVoxelModeling0 + i), srvArray(in.voxelModeling[i]));
		base.Set(static_cast<Slot>(Slot::TexVoxelDistance0 + i), srvArray(in.voxelDistance[i]));
	}
	base.Set(Slot::TileableSampler, Bind::Handle(tileable.Index()));
	base.Set(Slot::SampTr, Bind::Handle(samplerTr));
	base.Set(Slot::SampSv, Bind::Handle(samplerSv));
	return base;
}

void CloudPassBuilder::DeclareShadowVolume(const CloudTable& base)
{
	// The shadow volume pass also binds the local NDF and storm maps.
	CloudTable shadow = base;
	shadow.Set(Slot::TexLocalNdfHeight, srvArray(in.localHeight));
	shadow.Set(Slot::TexLocalNdfModeling, srvArray(in.localModeling));
	shadow.Set(Slot::TexLocalNdfMaximum, srvArray(in.localMaximum));
	shadow.Set(Slot::TexStormHeight, srvArray(in.stormHeight));
	shadow.Set(Slot::TexStormModeling, srvArray(in.stormModeling));
	{
		const std::array<std::pair<CloudProgram, std::uint32_t>, 7> variants{ { { CloudProgram::ShadowVoxel, kShadowVoxel },
			{ CloudProgram::ShadowColumnsNoLocal, kShadowColumnsNoLocal }, { CloudProgram::ShadowWeatherNoLocal, kShadowWeatherNoLocal },
			{ CloudProgram::ShadowColumns, kShadowColumns }, { CloudProgram::ShadowWeather, kShadowWeather }, { CloudProgram::ShadowVolcanic, kShadowVolcanic },
			{ CloudProgram::ShadowVolume, kShadowVolume } } };
		for (const auto& [variant, entry] : variants)
			dispatch(std::format("shadow-volume.{}", entry), variant, entry, shadow.With({ { Slot::RWShadowVolume, Bind::Uav(shadowRaw) } }));
		// The last frame's filtered volume becomes the history the resample blends toward, in place of D3D11's swap.
		copy("shadow-volume.history", shadowVolume, shadowHistory, kShadowHistoryCopy, PhysicalSky::kShadowVolW, PhysicalSky::kShadowVolH,
			PhysicalSky::kShadowVolD);
		CloudTable resample = shadow;
		resample.Set(Slot::TexShadowVolume, Bind::Srv(shadowRaw));
		resample.Set(Slot::TexShadowVolumeHistory, Bind::Srv(shadowHistory));
		dispatch("shadow-volume.resample", CloudProgram::ShadowResample, kShadowResample, resample.With({ { Slot::RWShadowVolume, Bind::Uav(shadowVolume) } }));
		CloudTable mean = shadow;
		mean.Set(Slot::TexShadowVolume, Bind::Srv(shadowVolume));
		const std::array<std::pair<CloudProgram, std::uint32_t>, 4> means{ { { CloudProgram::ShadowMeanVoxel, kShadowMeanVoxel },
			{ CloudProgram::ShadowMeanWeather, kShadowMeanWeather }, { CloudProgram::ShadowMeanVolcanic, kShadowMeanVolcanic },
			{ CloudProgram::ShadowMean, kShadowMean } } };
		for (const auto& [variant, entry] : means)
			dispatch(std::format("shadow-mean.{}", entry), variant, entry, mean.With({ { Slot::RWCloudShadowMean, Bind::Uav(shadowMean) } }));
	}
}

void CloudPassBuilder::DeclareAmbientSH(CloudTable& main)
{
	dispatch("voxel-lighting", CloudProgram::VoxelLighting, kVoxelLighting, main.With({ { Slot::RWVoxelLighting, uavArray(in.voxelLighting) } }));
	main.Set(Slot::TexVoxelLighting, srvArray(in.voxelLighting));
	{
		CloudTable sh = main;
		sh.Set(Slot::TexCloudGroundReflection, Bind::SrvCube(groundReflection));
		dispatch("ambient-sh", CloudProgram::AmbientSH, kAmbientSH, sh.With({ { Slot::RWCloudAmbientPartial, Bind::Uav(ambientPartial) } }));
		sh.Set(Slot::TexCloudAmbientPartial, Bind::Srv(ambientPartial));
		dispatch("ambient-sh.reduce", CloudProgram::AmbientReduce, kAmbientReduce, sh.With({ { Slot::RWCloudAmbientSH, Bind::Uav(ambientSH) } }));
		main.Set(Slot::TexCloudAmbientSH, Bind::Srv(ambientSH));
		dispatch("ambient-lighting", CloudProgram::AmbientLighting, kAmbientLighting, main.With({ { Slot::RWCloudAmbientLighting, Bind::Uav(ambientLighting) } }));
	}
	main.Set(Slot::TexCloudAmbientLighting, Bind::Srv(ambientLighting));
	main.Set(Slot::TexLocalNdfHeight, srvArray(in.localHeight));
	main.Set(Slot::TexLocalNdfModeling, srvArray(in.localModeling));
	main.Set(Slot::TexLocalNdfMaximum, srvArray(in.localMaximum));
	main.Set(Slot::TexStormHeight, srvArray(in.stormHeight));
	main.Set(Slot::TexStormModeling, srvArray(in.stormModeling));
}

void CloudPassBuilder::DeclareBounds(CloudTable& main)
{
	// The middle layer's bounds, a mip chain (MidCloudBounds.cs.hlsl), when its weather map changes.
	builder.Add(AnchorPasses::Dispatch{ .name = "middle-bounds.0",
		.program = middleBounds.Get(),
		.bindings = { srv(in.middleWeather), null, Bind::Uav(middleBoundsTex, 0) },
		.gate = kMiddleBounds });
	for (std::uint32_t mip = 1; mip < PhysicalSky::kMiddleBoundsLevels; ++mip)
		builder.Add(AnchorPasses::Dispatch{ .name = std::format("middle-bounds.{}", mip),
			.program = middleBoundsReduce.Get(),
			.bindings = { null, Bind::Srv(middleBoundsTex, mip - 1), Bind::Uav(middleBoundsTex, mip) },
			.gate = kMiddleBounds + mip });
	// D3D11 binds them while the middle layer is on, and the upper sun depth on frames that render it. Programs read them
	// only then, so they are in the table whenever the layer's maps are.
	if (in.middleWeather)
		main.Set(Slot::TexMiddleBounds, Bind::Srv(middleBoundsTex));
	dispatch("upper-sun-depth", CloudProgram::UpperSunDepth, kUpperSunDepth, main.With({ { Slot::RWUpperSunDepth, Bind::Uav(upperSunDepth) } }));
	if (in.middleWeather || in.cirrusWeather)
		main.Set(Slot::TexUpperSunDepth, Bind::Srv(upperSunDepth));

	// The height bounds, when the weather changed or the history is new.
	dispatch("height-bounds", CloudProgram::HeightBounds, kHeightBounds, main.With({ { Slot::RWCloudHeightTiles, Bind::Uav(heightTiles) } }));
	{
		CloudTable reduce = main;
		reduce.Set(Slot::TexCloudHeightBounds, Bind::Srv(heightTiles));
		reduce.Set(Slot::TexCloudHeightBoundsTiles, Bind::Srv(heightTiles));
		dispatch("height-bounds.reduce", CloudProgram::HeightBoundsReduce, kHeightBoundsReduce,
			reduce.With({ { Slot::RWCloudHeightBounds, Bind::Uav(heightBounds) }, { Slot::RWCloudWeatherBounds, Bind::Uav(weatherBounds) } }));
	}
	main.Set(Slot::TexCloudHeightBounds, Bind::Srv(heightBounds));
	main.Set(Slot::TexCloudWeatherBounds, Bind::Srv(weatherBounds));
}

void CloudPassBuilder::DeclareAmbientTransport(CloudTable& main)
{
	// The ambient transport, one cascade a frame. The ping-pong sources and layouts are fixed targets refreshed by copies.
	{
		const std::array<float, 4> zero{};
		for (std::uint32_t i = 0; i < 2; ++i) {
			builder.Add(AnchorPasses::Clear{ .name = std::format("ambient.reset{}", i), .target = ambientLayout[i], .value = zero, .gate = kAmbientReset });
		}
		dispatch("ambient.boundary", CloudProgram::AmbientBoundary, kAmbientBoundary, main.With({ { Slot::RWCloudAmbientBoundary, Bind::Uav(ambientBoundary) } }));
		CloudTable transport = main;
		transport.Set(Slot::TexCloudAmbientBoundary, Bind::Srv(ambientBoundary));
		const std::array<std::pair<CloudProgram, std::uint32_t>, 3> densities{ { { CloudProgram::AmbientDensityVoxel, kAmbientDensityVoxel },
			{ CloudProgram::AmbientDensityVolcanic, kAmbientDensityVolcanic }, { CloudProgram::AmbientDensity, kAmbientDensity } } };
		for (const auto& [variant, entry] : densities)
			dispatch(std::format("ambient.density.{}", entry), variant, entry, transport.With({ { Slot::RWCloudAmbientDensity, Bind::Uav(ambientDensity) } }));
		transport.Set(Slot::TexCloudAmbientDensity, Bind::Srv(ambientDensity));
		const std::array<Slot, PhysicalSky::kCloudAmbientCascadeCount> sourceSlots{ Slot::TexCloudAmbientSource0, Slot::TexCloudAmbientSource1,
			Slot::TexCloudAmbientSource2, Slot::TexCloudAmbientSource3 };
		for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i)
			transport.Set(sourceSlots[i], Bind::Srv(ambientSource[i][0]));
		transport.Set(Slot::TexCloudAmbientPreviousLayout, Bind::Srv(ambientLayout[0]));
		dispatch("ambient.sweep", CloudProgram::AmbientSweep, kAmbientSweep, transport.With({ { Slot::RWCloudAmbientSweep, Bind::Uav(ambientSweep) } }));
		dispatch("ambient.sweep-far", CloudProgram::AmbientSweepFar, kAmbientSweepFar, transport.With({ { Slot::RWCloudAmbientSweep, Bind::Uav(ambientSweep) } }));
		transport.Set(Slot::TexCloudAmbientSweep, Bind::Srv(ambientSweep));
		const auto& sourceDesc = f.texCloudAmbientSource;
		for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i) {
			dispatch(std::format("ambient.project{}", i), CloudProgram::AmbientProject, kAmbientProject + i,
				transport.With({ { Slot::RWCloudAmbientSource, Bind::Uav(ambientSource[i][1]) } }));
			const auto& shape = sourceDesc[i][1]->desc;
			copy(std::format("ambient.source{}", i), ambientSource[i][1], ambientSource[i][0], kAmbientSourceCopy + i, shape.Width, shape.Height, shape.Depth);
		}
		// D3D11 unbinds t41 to t49 before the layout update, so it reads only its own UAV.
		const auto layoutSize = size2D(f.texCloudAmbientLayout[0]);
		copy("ambient.layout-in", ambientLayout[0], ambientLayout[1], kAmbientLayoutIn, layoutSize[0], layoutSize[1]);
		CloudTable layout = main;
		layout.Set(Slot::TexCloudAmbientBoundary, null);
		dispatch("ambient.layout", CloudProgram::AmbientLayout, kAmbientLayout, layout.With({ { Slot::RWCloudAmbientLayout, Bind::Uav(ambientLayout[1]) } }));
		copy("ambient.layout-out", ambientLayout[1], ambientLayout[0], kAmbientLayoutOut, layoutSize[0], layoutSize[1]);
		// The view resolve and everything after it see the new sources, the layout and the boundary.
		for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i)
			main.Set(sourceSlots[i], Bind::Srv(ambientSource[i][0]));
		main.Set(Slot::TexCloudAmbientLayout, Bind::Srv(ambientLayout[0]));
		main.Set(Slot::TexCloudAmbientBoundary, Bind::Srv(ambientBoundary));
		dispatch("ambient.view", CloudProgram::AmbientView, kAmbientView,
			main.With({ { Slot::RWCloudAmbientView0, Bind::Uav(ambientView[0]) }, { Slot::RWCloudAmbientView1, Bind::Uav(ambientView[1]) },
				{ Slot::RWCloudAmbientView2, Bind::Uav(ambientView[2]) }, { Slot::RWCloudAmbientView3, Bind::Uav(ambientView[3]) } }));
		const std::array<Slot, PhysicalSky::kCloudAmbientCascadeCount> viewSlots{ Slot::TexCloudAmbientView0, Slot::TexCloudAmbientView1,
			Slot::TexCloudAmbientView2, Slot::TexCloudAmbientView3 };
		for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i)
			main.Set(viewSlots[i], Bind::Srv(ambientView[i]));
	}
}

void CloudPassBuilder::DeclareLightningQuery(const CloudTable& main)
{
	// The lightning query: one group finds the candidates, and a copy reads them back with the run's stamp.
	if (!candidates || !*candidates)
		builder.Fail("the lightning candidates buffer is missing");
	else {
		dispatch("lightning.query", CloudProgram::LightningQuery, kLightningQuery, main.With({ { Slot::LightningCandidates, Bind::Uav(*candidates) } }));
		readback->Bind(latch, kStampOffset);
		std::string why;
		auto pass = readback->BufferPass(0, candidates->Graph(), why);
		if (pass)
			builder.Add("lightning.readback", FrameAnchors::PassKind::Copy, std::move(pass));
		else
			builder.Fail(std::format("lightning.readback: {}", why));
	}
}

void CloudPassBuilder::DeclareBoundary(CloudTable& main)
{
	// The boundary raster, into the low-resolution boundary target.
	{
		AnchorPasses::Draw draw{ .name = "boundary",
			.program = boundary.Get(),
			.bindings = { Bind::Shared(), srv(in.ndfHeight), srv(in.ndfModeling), Bind::Handle(tileable.Index()), Bind::Latch(kBoundaryOffset) },
			.target = boundaryTarget,
			.load = rhi::LoadOp::Clear,
			.clear = { std::numeric_limits<float>::max(), 0.f, std::numeric_limits<float>::max(), 0.f },
			.gate = kBoundary };
		builder.Add(std::move(draw));
	}
	main.Set(Slot::TexCloudBoundary, Bind::Srv(boundaryTarget));
}

void CloudPassBuilder::DeclareMainView(const CloudTable& main)
{
	// The main view, while the map menu is closed: the shadow volume, the AP shadow's inputs, the trace targets.
	CloudTable view = main;
	view.Set(Slot::TexShadowVolume, Bind::Srv(shadowVolume));
	CloudTable apView = view;
	apView.Set(Slot::TexDirectShadows, a_key.shadowMap ? Bind::SrvArray(a_key.shadowMap) : null);
	apView.Set(Slot::ShadowHeightTexture, a_key.terrain.empty() ? null : Bind::Published(a_key.terrain));
	apView.Set(Slot::CloudShadowsTexture,
		a_key.cloudLayer.empty() ? null : Bind::Published(a_key.cloudLayer, static_cast<std::uint32_t>(org::SRVViewType::TextureCube)));
	{
		const auto trace = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexTr, Bind::Uav(lowTr) }, { Slot::RWTexLum, Bind::Uav(lowLum) },
			{ Slot::RWTexAux, Bind::Uav(lowAux) }, { Slot::RWLightningMask, Bind::Uav(lightningTrace) }, { Slot::RWStormMotion, Bind::Uav(stormMotion) } };
		dispatch("main.storm-tiles", CloudProgram::StormTiles, kStormTiles, view.With({ { Slot::RWStormTiles, Bind::Uav(stormTiles) } }), kStormRectOffset);
		CloudTable tiled = apView;
		tiled.Set(Slot::TexStormTiles, Bind::Srv(stormTiles));
		dispatch("main.weather", CloudProgram::MainWeather, kMainWeather, apView.With(trace), kStormRectOffset);
		dispatch("main.weather-tiles", CloudProgram::MainWeather, kMainWeatherTiles, tiled.With(trace), kStormRectOffset);
		dispatch("main.without-storm", CloudProgram::MainWithoutStorm, kMainWithoutStorm, apView.With(trace), kStormRectOffset);
		dispatch("main.without-storm-tiles", CloudProgram::MainWithoutStorm, kMainWithoutStormTiles, tiled.With(trace), kStormRectOffset);
		dispatch("main.storm", CloudProgram::MainView, kMainStorm, tiled.With(trace), kStormRectOffset);
		dispatch("main.volcanic", CloudProgram::MainVolcanic, kMainVolcanic, tiled.With(trace), kStormRectOffset);
		dispatch("main.single-volcanic", CloudProgram::MainSingleVolcanic, kMainSingleVolcanic, tiled.With(trace), kStormRectOffset);
	}
	// The voxel and upper views read the trace and write the second set of targets, which copies make the trace again.
	{
		CloudTable second = view;
		second.Set(Slot::TexVolLowTr, Bind::Srv(lowTr));
		second.Set(Slot::TexVolLowLum, Bind::Srv(lowLum));
		second.Set(Slot::TexVolLowAux, Bind::Srv(lowAux));
		second.Set(Slot::TexVolLowStormMotion, Bind::Srv(stormMotion));
		second.Set(Slot::TexLightningTrace, Bind::Srv(lightningTrace));
		CloudTable apSecond = apView;
		apSecond.Set(Slot::TexVolLowTr, Bind::Srv(lowTr));
		apSecond.Set(Slot::TexVolLowLum, Bind::Srv(lowLum));
		apSecond.Set(Slot::TexVolLowAux, Bind::Srv(lowAux));
		apSecond.Set(Slot::TexVolLowStormMotion, Bind::Srv(stormMotion));
		apSecond.Set(Slot::TexLightningTrace, Bind::Srv(lightningTrace));
		const auto outputs = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexTr, Bind::Uav(voxelTr) }, { Slot::RWTexLum, Bind::Uav(voxelLum) },
			{ Slot::RWTexAux, Bind::Uav(voxelAux) }, { Slot::RWLightningMask, Bind::Uav(voxelLightning) }, { Slot::RWStormMotion, Bind::Uav(voxelMotion) } };
		const auto copyBack = [&](const char* a_step, std::uint32_t a_entry) {
			copyTrace(std::format("{}.copy-tr", a_step), voxelTr, lowTr, a_entry);
			copyTrace(std::format("{}.copy-lum", a_step), voxelLum, lowLum, a_entry);
			copyTrace(std::format("{}.copy-aux", a_step), voxelAux, lowAux, a_entry);
			copyTrace(std::format("{}.copy-motion", a_step), voxelMotion, stormMotion, a_entry);
			copyTrace(std::format("{}.copy-lightning", a_step), voxelLightning, lightningTrace, a_entry);
		};
		dispatch("voxel-view", CloudProgram::VoxelView, kVoxelView, apSecond.With(outputs), kVoxelRectOffset);
		dispatch("voxel-view.single", CloudProgram::VoxelViewSingle, kVoxelViewSingle, apSecond.With(outputs), kVoxelRectOffset);
		copyBack("voxel-view", kVoxelCopy);
		// The classification also writes the hidden tiles' pixels (the trace without the upper layers), as D3D11 binds the
		// second set of targets for it too. Left unbound, the copy back would carry unwritten texels into the trace.
		dispatch("upper.tiles", CloudProgram::UpperTiles, kUpperTiles,
			second.With({ { Slot::RWUpperTiles, Bind::Uav(upperTiles) }, { Slot::RWTexTr, Bind::Uav(voxelTr) }, { Slot::RWTexLum, Bind::Uav(voxelLum) },
				{ Slot::RWTexAux, Bind::Uav(voxelAux) }, { Slot::RWLightningMask, Bind::Uav(voxelLightning) }, { Slot::RWStormMotion, Bind::Uav(voxelMotion) } }));
		CloudTable upperTiled = second;
		upperTiled.Set(Slot::TexUpperTiles, Bind::Srv(upperTiles));
		dispatch("upper.view-tiles", CloudProgram::UpperViewTiles, kUpperViewTiles, upperTiled.With(outputs));
		dispatch("upper.view", CloudProgram::UpperView, kUpperView, second.With(outputs));
		copyBack("upper", kUpperCopy);
	}
}

void CloudPassBuilder::DeclareReprojectionAndFilter(const CloudTable& main)
{
	// Each step once per slot of the histories: it writes one set of targets and reads the other, which the last run wrote.
	struct Set
	{
		const FrameAnchors::Texture &tr, &lum, &aux, &lightning;
	};
	const std::array<Set, 2> sets{ Set{ volTr, volLum, volAux, lightningMask }, Set{ historyTr, historyLum, historyAux, lightningHistory } };
	for (std::uint32_t slot = 0; slot < 2; ++slot) {
		const auto& current = sets[slot];
		const auto& history = sets[1 - slot];
		const auto name = [&](const char* a_step) { return slot ? std::format("{}.1", a_step) : std::string(a_step); };
		{
			CloudTable reproject = main;
			reproject.Set(Slot::TexVolHistoryTr, Bind::Srv(history.tr));
			reproject.Set(Slot::TexVolHistoryLum, Bind::Srv(history.lum));
			reproject.Set(Slot::TexVolHistoryAux, Bind::Srv(history.aux));
			reproject.Set(Slot::TexLightningTrace, Bind::Srv(lightningTrace));
			reproject.Set(Slot::TexLightningHistory, Bind::Srv(history.lightning));
			reproject.Set(Slot::TexVolLowTr, Bind::Srv(lowTr));
			reproject.Set(Slot::TexVolLowLum, Bind::Srv(lowLum));
			reproject.Set(Slot::TexVolLowAux, Bind::Srv(lowAux));
			reproject.Set(Slot::TexVolLowStormMotion, Bind::Srv(stormMotion));
			const auto outputs = reproject.With({ { Slot::RWTexTr, Bind::Uav(current.tr) }, { Slot::RWTexLum, Bind::Uav(current.lum) },
				{ Slot::RWTexAux, Bind::Uav(current.aux) }, { Slot::RWLightningMask, Bind::Uav(current.lightning) } });
			dispatch(name("reproject"), CloudProgram::Reproject, kReproject + slot, outputs);
			dispatch(name("reproject.fast"), CloudProgram::ReprojectFast, kReprojectFast + slot, outputs);
		}
		{
			CloudTable filter = main;
			filter.Set(Slot::TexCloudResultTr, Bind::Srv(current.tr));
			filter.Set(Slot::TexCloudResultLum, Bind::Srv(current.lum));
			filter.Set(Slot::TexCloudResultAux, Bind::Srv(current.aux));
			const auto outputs = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexFilteredTr, Bind::Uav(filteredTr) },
				{ Slot::RWTexFilteredLum, Bind::Uav(filteredLum) }, { Slot::RWTexFilteredAux, Bind::Uav(filteredAux) } };
			dispatch(name("filter"), CloudProgram::Filter, kFilter + slot, filter.With(outputs));
			dispatch(name("filter.wide"), CloudProgram::FilterWide, kFilterWide + slot, filter.With(outputs));
			dispatch(name("filter.wide-fast"), CloudProgram::FilterWideFast, kFilterWideFast + slot, filter.With(outputs));
			copyScreen(name("filter.copy-tr"), current.tr, filteredTr, kFilterCopy + slot);
			copyScreen(name("filter.copy-lum"), current.lum, filteredLum, kFilterCopy + slot);
			copyScreen(name("filter.copy-aux"), current.aux, filteredAux, kFilterCopy + slot);
			// The map menu clears the main view's targets instead.
			gatedClear(name("map-menu.tr"), current.tr, PhysicalSky::kClearTransmittance, kMapMenuClear + slot);
			gatedClear(name("map-menu.lum"), current.lum, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
			gatedClear(name("map-menu.aux"), current.aux, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
			gatedClear(name("map-menu.filtered-tr"), filteredTr, PhysicalSky::kClearTransmittance, kMapMenuClear + slot);
			gatedClear(name("map-menu.filtered-lum"), filteredLum, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
			gatedClear(name("map-menu.filtered-aux"), filteredAux, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
		}
		CloudTable composite = main;
		composite.Set(Slot::LightningResolvedMask, Bind::Srv(current.lightning));
		dispatch(name("lightning.composite"), CloudProgram::LightningComposite, kLightningComposite + slot,
			composite.With({ { Slot::RWLightningChannels, Bind::Uav(lightningChannels) }, { Slot::RWLightningColor, Bind::Uav(filteredLum) } }));
	}
}

void CloudPassBuilder::DeclareCubemap(const CloudTable& main)
{
	// The cubemap: the low layer trace, the upper layers, reprojection from the cube histories, the lightning reflection.
	{
		CloudTable cube = main;
		cube.Set(Slot::TexCloudBoundary, null);
		cube.Set(Slot::TexCloudHeightBoundsTiles, Bind::Srv(heightTiles));
		// Every variant writes the low layer to the buffer, then the upper pass reads it and writes the trace targets.
		const auto trace = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexCubeTr, Bind::UavArray(cubeTraceTr) },
			{ Slot::RWTexCubeLum, Bind::UavArray(cubeTraceLum) }, { Slot::RWTexCubeAux, Bind::UavArray(cubeTraceAux) },
			{ Slot::RWLightningCubeMask, Bind::UavArray(lightningCubeTrace) }, { Slot::RWCubeStormMotion, Bind::UavArray(cubeStormMotion) },
			{ Slot::RWCloudReflectionLower, Bind::Uav(*reflectionLower) } };
		dispatch("cube.voxel", CloudProgram::CubeVoxel, kCubeVoxel, cube.With(trace));
		dispatch("cube.volcanic", CloudProgram::CubeVolcanic, kCubeVolcanic, cube.With(trace));
		dispatch("cube", CloudProgram::Cube, kCube, cube.With(trace));
		dispatch("cube.upper", CloudProgram::CubeUpper, kCubeUpper, cube.With(trace));
		CloudTable reproject = main;
		reproject.Set(Slot::TexCloudBoundary, null);
		reproject.Set(Slot::TexCubeHistoryTr, srvCube(cubeHistoryTr));
		reproject.Set(Slot::TexCubeHistoryLum, srvCube(cubeHistoryLum));
		reproject.Set(Slot::TexCubeHistoryAux, srvCube(cubeHistoryAux));
		reproject.Set(Slot::TexCubeTraceTr, srvCube(cubeTraceTr));
		reproject.Set(Slot::TexCubeTraceLum, srvCube(cubeTraceLum));
		reproject.Set(Slot::TexCubeTraceAux, srvCube(cubeTraceAux));
		reproject.Set(Slot::TexCubeStormMotion, srvCube(cubeStormMotion));
		reproject.Set(Slot::TexLightningCubeTrace, srvCube(lightningCubeTrace));
		reproject.Set(Slot::TexLightningCubeHistory, srvCube(lightningCubeHistory));
		dispatch("cube.reproject", CloudProgram::CubeReproject, kCubeReproject,
			reproject.With({ { Slot::RWTexCubeTr, Bind::UavArray(cubeTr) }, { Slot::RWTexCubeLum, Bind::UavArray(cubeLum) },
				{ Slot::RWTexCubeAux, Bind::UavArray(cubeAux) }, { Slot::RWLightningCubeMask, Bind::UavArray(lightningCubeMask) } }));
		CloudTable lightning = main;
		lightning.Set(Slot::TexCloudBoundary, null);
		lightning.Set(Slot::TexLightningCubeTrace, srvCube(lightningCubeTrace));
		lightning.Set(Slot::TexLightningCubeHistory, srvCube(lightningCubeHistory));
		lightning.Set(Slot::LightningResolvedCubeMask, srvCube(lightningCubeMask));
		dispatch("lightning.cube", CloudProgram::LightningCubeComposite, kLightningCube,
			lightning.With({ { Slot::RWLightningCubeColor, Bind::UavArray(lightningCubeLum) } }));
	}
}

void CloudPassBuilder::DeclareHistories()
{
	// The next frame's cube histories, in place of D3D11's pointer swaps.
	copy2D("history.cube-tr", cubeTr, cubeHistoryTr, kHistories, f.texVolCubeTr);
	copy2D("history.cube-lum", cubeLum, cubeHistoryLum, kHistories, f.texVolCubeLum);
	copy2D("history.cube-aux", cubeAux, cubeHistoryAux, kHistories, f.texVolCubeAux);
	copy2D("history.lightning-cube", lightningCubeMask, lightningCubeHistory, kHistories, f.texLightningCubeMask);
}

bool ORGVolumetricClouds::Impl::Make(const PhysicalSky& a_feature, const CloudClientKey& a_clientKey, const std::shared_ptr<Impl>& a_self,
	FrameAnchors::ClientDesc& a_client)
{
	namespace AnchorPasses = RenderGraph::AnchorPasses;
	using Bind = AnchorPasses::Bind;
	if (!MakeHandles())
		return false;
	const auto& f = a_feature;
	const auto& a_key = a_clientKey.observed;
	const auto& in = a_key.inputs;
	AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kCloudsClientId, kCloudsOrder, latch, gate);
	const auto null = Bind::Handle(nullIndex);
	CloudPassBuilder passes{ *this, f, a_clientKey, a_key, in, builder, null };

	passes.ImportTargets();
	passes.DeclareNeutralClears();
	CloudTable base = passes.BaseTable();
	passes.DeclareShadowVolume(base);

	// The main view pass. Its start sees what the shadow pass's cleanup left: the base, without the local NDF and storm maps,
	// which it binds again after the ambient SH.
	CloudTable main = base;
	passes.DeclareAmbientSH(main);
	passes.DeclareBounds(main);
	passes.DeclareAmbientTransport(main);
	passes.DeclareLightningQuery(main);
	passes.DeclareBoundary(main);
	passes.DeclareMainView(main);
	passes.DeclareReprojectionAndFilter(main);
	passes.DeclareCubemap(main);
	passes.DeclareHistories();

	a_client.id = kCloudsClientId;
	a_client.sharedConstants = builder.ReadsSharedConstants();
	a_client.passes = builder.TakeOrFatal("Physical Sky clouds");
	a_client.gates = { gate };
	a_client.registerResources = [state = a_self](org::RenderGraph& a_graph) {
		for (const auto& [_, twin] : Twins().textures2D)
			twin->Register(a_graph);
		for (const auto& [_, twin] : Twins().textures3D)
			twin->Register(a_graph);
		for (const auto& [_, screen] : Twins().screens)
			screen.twin->Register(a_graph);
		for (const auto& [_, trace] : Twins().traces)
			trace.twin->Register(a_graph);
		if (state->candidates)
			state->candidates->Register(a_graph);
		if (state->reflectionLower)
			state->reflectionLower->Register(a_graph);
	};
	a_client.active = [state = a_self] { return state->Active(); };
	a_client.commit = [state = a_self](const FrameAnchors::Point&) { state->Commit(); };
	a_client.executed = [state = a_self](const FrameAnchors::Point&) { state->Executed(); };
	// Every registration commits the same run, so the one the schedule holds keeps running until a newer one is adopted (by id).
	logger::info("[ORG] Physical Sky clouds: a registration for the next revision ({}; {}x{}, shadow map {}, terrain heights {}, cloud layer {})", kCloudsClientId,
		a_clientKey.screen[0], a_clientKey.screen[1], a_key.shadowMap ? "imported" : "none", a_key.terrain.empty() ? "none" : a_key.terrain,
		a_key.cloudLayer.empty() ? "none" : a_key.cloudLayer);
	return true;
}
