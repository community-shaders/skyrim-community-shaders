#include <Resources/GloballyIndexedResource.h>

#include "Features/CloudShadows.h"
#include "Features/PhysicalSky/VolumetricCloudsPassesInternal.h"
#include "Features/TerrainShadows.h"
#include "Globals.h"

namespace
{
	// Between the cloud maps (150) and cs.physical-sky (200), whose AP shadow and sky tail read the shadow volume.
	constexpr std::int32_t kCloudsOrder = 160;

	namespace AnchorPasses = RenderGraph::AnchorPasses;

	/** @brief What Impl::Make's steps share. The passes run in the order the steps add them. */
	struct CloudPassBuilder
	{
		using Impl = VolumetricCloudsPasses::Impl;
		using Bind = AnchorPasses::Bind;
		using Resource = GraphResources::Resource;

		Impl& impl;
		const PhysicalSky& f;
		const CloudClientKey& a_clientKey;
		AnchorPasses::Builder& builder;
		const CloudRegistrationKey& a_key = a_clientKey.observed;
		const CloudInputs::Inputs& in = a_key.inputs;
		// For what a pass does not have: they read zero.
		const CloudNulls nulls = [] {
			CloudNulls made{};
			for (std::size_t i = 0; i < made.size(); ++i)
				made[i] = DCLF::GpuTextures::Get().NullIndex(static_cast<org::runtime::NullViewKind>(i));
			return made;
		}();
		const Bind null = Bind::Handle(nulls.front());

		Bind srv(const FrameAnchors::Texture& a_texture) { return a_texture ? Bind::Srv(a_texture) : null; }
		Bind srvArray(const FrameAnchors::Texture& a_texture) { return a_texture ? Bind::SrvArray(a_texture) : null; }
		Bind uavArray(const FrameAnchors::Texture& a_texture) { return a_texture ? Bind::UavArray(a_texture) : null; }
		static Bind uavArray(const Resource& a_twin) { return Bind::UavArray(AnchorPasses::TextureOf(a_twin)); }
		static Bind srvCube(const Resource& a_twin) { return Bind::SrvCube(AnchorPasses::TextureOf(a_twin)); }

		// The shared handles, the table, the cloud constants, then the latches in Volumetrics.cs.hlsl's order.
		static std::vector<Bind> push(CloudProgram a_program, std::uint32_t a_dispatchRect)
		{
			return { Bind::Shared(), ReadsConstantTable(a_program) ? Bind::ConstantTable() : Bind::Table(), Bind::Constants(kCloudOffset), Bind::Latch(a_dispatchRect), Bind::Latch(kAmbientOffset),
				Bind::Latch(kSingleStormOffset), Bind::Latch(kVoxelUpdateOffset), Bind::Latch(kShadowLightOffset), Bind::Latch(kStormsOffset),
				Bind::Latch(kWeightsOffset), Bind::Latch(kVoxelsOffset), Bind::Latch(kSegmentsOffset) };
		}
		void dispatch(std::string a_name, CloudProgram a_program, std::uint32_t a_entry, std::vector<Bind> a_table,
			std::uint32_t a_rect = kZeroRectOffset)
		{
			builder.Add(AnchorPasses::Dispatch{ .name = std::move(a_name), .program = impl.programs[static_cast<std::size_t>(a_program)].Get(), .bindings = push(a_program, a_rect), .gate = a_entry, .table = std::move(a_table) });
		}
		void gatedClear(std::string a_name, const Resource* a_target, const std::array<float, 4>& a_value, std::uint32_t a_entry)
		{
			builder.Add(AnchorPasses::ClearOf(std::move(a_name), *a_target, a_value, a_entry));
		}
		void copy(std::string a_name, const Resource* a_source, const Resource* a_target, std::uint32_t a_entry,
			std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_depth = 1, std::uint32_t a_slices = 1)
		{
			builder.Add(AnchorPasses::Copy{ .name = std::move(a_name), .source = AnchorPasses::TextureOf(*a_source), .target = AnchorPasses::TextureOf(*a_target), .width = a_width, .height = a_height, .gate = a_entry, .depth = a_depth, .slices = a_slices });
		}
		void copy2D(std::string a_name, const GraphResources::Texture2D* a_source, const Resource* a_target, std::uint32_t a_entry)
		{
			const auto& desc = a_source->Desc();
			copy(std::move(a_name), a_source, a_target, a_entry, desc.Width, desc.Height, 1, desc.ArraySize);
		}
		// At the extent this key's revision binds, as Desc() is still the adopted one's.
		void copyScreen(std::string a_name, const Resource* a_source, const Resource* a_target, std::uint32_t a_entry)
		{
			copy(std::move(a_name), a_source, a_target, a_entry, a_clientKey.screen[0], a_clientKey.screen[1]);
		}
		void copyTrace(std::string a_name, const Resource* a_source, const Resource* a_target, std::uint32_t a_entry)
		{
			copy(std::move(a_name), a_source, a_target, a_entry, TraceExtent(a_clientKey.screen[0]), TraceExtent(a_clientKey.screen[1]));
		}

		void SetPlacementMaps(CloudTable& a_table)
		{
			a_table.Set(Slot::TexLocalNdfHeight, srvArray(in.localHeight));
			a_table.Set(Slot::TexLocalNdfModeling, srvArray(in.localModeling));
			a_table.Set(Slot::TexLocalNdfMaximum, srvArray(in.localMaximum));
			a_table.Set(Slot::TexStormHeight, srvArray(in.stormHeight));
			a_table.Set(Slot::TexStormModeling, srvArray(in.stormModeling));
		}
		void SetTrace(CloudTable& a_table)
		{
			a_table.Set(Slot::TexVolLowTr, Bind::Srv(*f.texVolLowTr));
			a_table.Set(Slot::TexVolLowLum, Bind::Srv(*f.texVolLowLum));
			a_table.Set(Slot::TexVolLowAux, Bind::Srv(*f.texVolLowAux));
			a_table.Set(Slot::TexVolLowStormMotion, Bind::Srv(*f.texVolStormMotion));
			a_table.Set(Slot::TexLightningTrace, Bind::Srv(*f.texLightningTrace));
		}

		CloudTable BaseTable()
		{
			CloudTable base(nulls);
			base.Set(Slot::TexTransmittance, Bind::Published(PhysicalSkyPasses::kTransmittanceLutId));
			base.Set(Slot::TexAerialPerspective, Bind::Published(PhysicalSkyPasses::kApLutId));
			// At the Prepass anchor only the Z-prepass's depth is complete, so water does not end the march.
			base.Set(Slot::TexDepth, Bind::Srv(FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY))));
			base.Set(Slot::TexCloudShapeNoise, srv(in.shapeNoise));
			base.Set(Slot::TexCloudHeight, srv(in.ndfHeight));
			base.Set(Slot::TexCloudModeling, srv(in.ndfModeling));
			base.Set(Slot::TexCloudAtmosphereMs, Bind::Published(PhysicalSkyPasses::kMultiscatterLutId));
			base.Set(Slot::TexCirrusWeather, srv(in.cirrusWeather));
			base.Set(Slot::TexCirrusPatterns, srv(in.cirrusPatterns));
			base.Set(Slot::TexCloudProfileLUT, srv(in.profileLut));
			base.Set(Slot::TexCloudAdjustmentLUT, srv(in.adjustmentLut));
			base.Set(Slot::TexDiskPhaseLut, Bind::Published(PhysicalSkyPasses::kDiskPhaseLutId));
			base.Set(Slot::TexMiddleWeather, srv(in.middleWeather));
			base.Set(Slot::TexMiddleWarp, srv(in.middleNoise[0]));
			base.Set(Slot::TexMiddleCell, srv(in.middleNoise[2]));
			base.Set(Slot::NoiseVoxel, srv(in.voxelNoise));
			for (std::uint32_t i = 0; i < 8; ++i) {
				base.Set(static_cast<Slot>(Slot::TexVoxelModeling0 + i), srvArray(in.voxelModeling[i]));
				base.Set(static_cast<Slot>(Slot::TexVoxelDistance0 + i), srvArray(in.voxelDistance[i]));
			}
			base.Set(Slot::TileableSampler, Bind::Handle(impl.tileable.Index()));
			base.Set(Slot::SampTr, Bind::Handle(PhysicalSkyPasses::Get().SamplerOf(PhysicalSkyPasses::Sampler::Transmittance).Index()));
			base.Set(Slot::SampSv, Bind::Handle(PhysicalSkyPasses::Get().SamplerOf(PhysicalSkyPasses::Sampler::SkyView).Index()));
			return base;
		}

		void DeclareShadowVolume(const CloudTable& base)
		{
			CloudTable shadow = base;
			SetPlacementMaps(shadow);
			const std::array<std::pair<CloudProgram, std::uint32_t>, 7> variants{ { { CloudProgram::ShadowVoxel, kShadowVoxel },
				{ CloudProgram::ShadowColumnsNoLocal, kShadowColumnsNoLocal }, { CloudProgram::ShadowWeatherNoLocal, kShadowWeatherNoLocal },
				{ CloudProgram::ShadowColumns, kShadowColumns }, { CloudProgram::ShadowWeather, kShadowWeather }, { CloudProgram::ShadowVolcanic, kShadowVolcanic },
				{ CloudProgram::ShadowVolume, kShadowVolume } } };
			for (const auto& [variant, entry] : variants)
				dispatch(std::format("shadow-volume.{}", entry), variant, entry, shadow.With({ { Slot::RWShadowVolume, Bind::Uav(*f.texShadowVolumeRaw) } }));
			// The resample blends toward the last frame's filtered volume.
			copy("shadow-volume.history", f.texShadowVolume, f.texShadowVolumeHistory, kShadowHistoryCopy, PhysicalSky::kShadowVolW, PhysicalSky::kShadowVolH,
				PhysicalSky::kShadowVolD);
			CloudTable resample = shadow;
			resample.Set(Slot::TexShadowVolume, Bind::Srv(*f.texShadowVolumeRaw));
			resample.Set(Slot::TexShadowVolumeHistory, Bind::Srv(*f.texShadowVolumeHistory));
			dispatch("shadow-volume.resample", CloudProgram::ShadowResample, kShadowResample, resample.With({ { Slot::RWShadowVolume, Bind::Uav(*f.texShadowVolume) } }));
			CloudTable mean = shadow;
			mean.Set(Slot::TexShadowVolume, Bind::Srv(*f.texShadowVolume));
			const std::array<std::pair<CloudProgram, std::uint32_t>, 4> means{ { { CloudProgram::ShadowMeanVoxel, kShadowMeanVoxel },
				{ CloudProgram::ShadowMeanWeather, kShadowMeanWeather }, { CloudProgram::ShadowMeanVolcanic, kShadowMeanVolcanic },
				{ CloudProgram::ShadowMean, kShadowMean } } };
			for (const auto& [variant, entry] : means)
				dispatch(std::format("shadow-mean.{}", entry), variant, entry, mean.With({ { Slot::RWCloudShadowMean, Bind::Uav(*f.texCloudShadowMean) } }));
		}

		void DeclareAmbientSH(CloudTable& main)
		{
			dispatch("voxel-lighting", CloudProgram::VoxelLighting, kVoxelLighting, main.With({ { Slot::RWVoxelLighting, uavArray(in.voxelLighting) } }));
			main.Set(Slot::TexVoxelLighting, srvArray(in.voxelLighting));
			CloudTable sh = main;
			sh.Set(Slot::TexCloudGroundReflection, Bind::SrvCube(FrameAnchors::EngineTexture(FrameAnchors::Cubemap(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS))));
			dispatch("ambient-sh", CloudProgram::AmbientSH, kAmbientSH, sh.With({ { Slot::RWCloudAmbientPartial, Bind::Uav(*f.texCloudAmbientPartial) } }));
			sh.Set(Slot::TexCloudAmbientPartial, Bind::Srv(*f.texCloudAmbientPartial));
			dispatch("ambient-sh.reduce", CloudProgram::AmbientReduce, kAmbientReduce, sh.With({ { Slot::RWCloudAmbientSH, Bind::Uav(*f.texVolCloudAmbientSH) } }));
			main.Set(Slot::TexCloudAmbientSH, Bind::Srv(*f.texVolCloudAmbientSH));
			dispatch("ambient-lighting", CloudProgram::AmbientLighting, kAmbientLighting, main.With({ { Slot::RWCloudAmbientLighting, Bind::Uav(*f.texCloudAmbientLighting) } }));
			main.Set(Slot::TexCloudAmbientLighting, Bind::Srv(*f.texCloudAmbientLighting));
			SetPlacementMaps(main);
		}

		void DeclareBounds(CloudTable& main)
		{
			// The middle layer's bounds, a mip chain (MidCloudBounds.cs.hlsl).
			builder.Add(AnchorPasses::Dispatch{ .name = "middle-bounds.0",
				.program = impl.middleBounds.Get(),
				.bindings = { srv(in.middleWeather), null, Bind::Uav(*f.texMiddleBounds, 0) },
				.gate = kMiddleBounds });
			for (std::uint32_t mip = 1; mip < PhysicalSky::kMiddleBoundsLevels; ++mip)
				builder.Add(AnchorPasses::Dispatch{ .name = std::format("middle-bounds.{}", mip),
					.program = impl.middleBoundsReduce.Get(),
					.bindings = { null, Bind::Srv(*f.texMiddleBounds, mip - 1), Bind::Uav(*f.texMiddleBounds, mip) },
					.gate = kMiddleBounds + mip });
			if (in.middleWeather)
				main.Set(Slot::TexMiddleBounds, Bind::Srv(*f.texMiddleBounds));
			dispatch("upper-sun-depth", CloudProgram::UpperSunDepth, kUpperSunDepth, main.With({ { Slot::RWUpperSunDepth, Bind::Uav(*f.texUpperSunDepth) } }));
			if (in.middleWeather || in.cirrusWeather)
				main.Set(Slot::TexUpperSunDepth, Bind::Srv(*f.texUpperSunDepth));

			dispatch("height-bounds", CloudProgram::HeightBounds, kHeightBounds, main.With({ { Slot::RWCloudHeightTiles, Bind::Uav(*f.texCloudHeightBoundsTiles) } }));
			CloudTable reduce = main;
			reduce.Set(Slot::TexCloudHeightBounds, Bind::Srv(*f.texCloudHeightBoundsTiles));
			reduce.Set(Slot::TexCloudHeightBoundsTiles, Bind::Srv(*f.texCloudHeightBoundsTiles));
			dispatch("height-bounds.reduce", CloudProgram::HeightBoundsReduce, kHeightBoundsReduce,
				reduce.With({ { Slot::RWCloudHeightBounds, Bind::Uav(*f.texCloudHeightBounds) }, { Slot::RWCloudWeatherBounds, Bind::Uav(*f.texCloudWeatherBounds) } }));
			main.Set(Slot::TexCloudHeightBounds, Bind::Srv(*f.texCloudHeightBounds));
			main.Set(Slot::TexCloudWeatherBounds, Bind::Srv(*f.texCloudWeatherBounds));
		}

		void DeclareAmbientTransport(CloudTable& main)
		{
			// One cascade a frame. Copies refresh the ping-pong sources and layouts, which are fixed targets.
			for (std::uint32_t i = 0; i < 2; ++i)
				builder.Add(AnchorPasses::ClearOf(std::format("ambient.reset{}", i), *f.texCloudAmbientLayout[i], {}, kAmbientReset));
			dispatch("ambient.boundary", CloudProgram::AmbientBoundary, kAmbientBoundary, main.With({ { Slot::RWCloudAmbientBoundary, Bind::Uav(*f.texCloudAmbientBoundary) } }));
			CloudTable transport = main;
			transport.Set(Slot::TexCloudAmbientBoundary, Bind::Srv(*f.texCloudAmbientBoundary));
			const std::array<std::pair<CloudProgram, std::uint32_t>, 3> densities{ { { CloudProgram::AmbientDensityVoxel, kAmbientDensityVoxel },
				{ CloudProgram::AmbientDensityVolcanic, kAmbientDensityVolcanic }, { CloudProgram::AmbientDensity, kAmbientDensity } } };
			for (const auto& [variant, entry] : densities)
				dispatch(std::format("ambient.density.{}", entry), variant, entry, transport.With({ { Slot::RWCloudAmbientDensity, Bind::Uav(*f.texCloudAmbientDensity) } }));
			transport.Set(Slot::TexCloudAmbientDensity, Bind::Srv(*f.texCloudAmbientDensity));
			const std::array<Slot, PhysicalSky::kCloudAmbientCascadeCount> sourceSlots{ Slot::TexCloudAmbientSource0, Slot::TexCloudAmbientSource1,
				Slot::TexCloudAmbientSource2, Slot::TexCloudAmbientSource3 };
			for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i)
				transport.Set(sourceSlots[i], Bind::Srv(*f.texCloudAmbientSource[i][0]));
			transport.Set(Slot::TexCloudAmbientPreviousLayout, Bind::Srv(*f.texCloudAmbientLayout[0]));
			dispatch("ambient.sweep", CloudProgram::AmbientSweep, kAmbientSweep, transport.With({ { Slot::RWCloudAmbientSweep, Bind::Uav(*f.texCloudAmbientSweep) } }));
			dispatch("ambient.sweep-far", CloudProgram::AmbientSweepFar, kAmbientSweepFar, transport.With({ { Slot::RWCloudAmbientSweep, Bind::Uav(*f.texCloudAmbientSweep) } }));
			transport.Set(Slot::TexCloudAmbientSweep, Bind::Srv(*f.texCloudAmbientSweep));
			for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i) {
				dispatch(std::format("ambient.project{}", i), CloudProgram::AmbientProject, kAmbientProject + i,
					transport.With({ { Slot::RWCloudAmbientSource, Bind::Uav(*f.texCloudAmbientSource[i][1]) } }));
				const auto shape = f.texCloudAmbientSource[i][1]->Desc();
				copy(std::format("ambient.source{}", i), f.texCloudAmbientSource[i][1], f.texCloudAmbientSource[i][0], kAmbientSourceCopy + i, shape.Width, shape.Height, shape.Depth);
			}
			copy2D("ambient.layout-in", f.texCloudAmbientLayout[0], f.texCloudAmbientLayout[1], kAmbientLayoutIn);
			CloudTable layout = main;
			layout.Set(Slot::TexCloudAmbientBoundary, null);
			dispatch("ambient.layout", CloudProgram::AmbientLayout, kAmbientLayout, layout.With({ { Slot::RWCloudAmbientLayout, Bind::Uav(*f.texCloudAmbientLayout[1]) } }));
			copy2D("ambient.layout-out", f.texCloudAmbientLayout[1], f.texCloudAmbientLayout[0], kAmbientLayoutOut);
			for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i)
				main.Set(sourceSlots[i], Bind::Srv(*f.texCloudAmbientSource[i][0]));
			main.Set(Slot::TexCloudAmbientLayout, Bind::Srv(*f.texCloudAmbientLayout[0]));
			main.Set(Slot::TexCloudAmbientBoundary, Bind::Srv(*f.texCloudAmbientBoundary));
			dispatch("ambient.view", CloudProgram::AmbientView, kAmbientView,
				main.With({ { Slot::RWCloudAmbientView0, Bind::Uav(*f.texCloudAmbientView[0]) }, { Slot::RWCloudAmbientView1, Bind::Uav(*f.texCloudAmbientView[1]) },
					{ Slot::RWCloudAmbientView2, Bind::Uav(*f.texCloudAmbientView[2]) }, { Slot::RWCloudAmbientView3, Bind::Uav(*f.texCloudAmbientView[3]) } }));
			const std::array<Slot, PhysicalSky::kCloudAmbientCascadeCount> viewSlots{ Slot::TexCloudAmbientView0, Slot::TexCloudAmbientView1,
				Slot::TexCloudAmbientView2, Slot::TexCloudAmbientView3 };
			for (std::uint32_t i = 0; i < PhysicalSky::kCloudAmbientCascadeCount; ++i)
				main.Set(viewSlots[i], Bind::Srv(*f.texCloudAmbientView[i]));
		}

		void DeclareLightningQuery(const CloudTable& main)
		{
			// One group finds the candidates.
			dispatch("lightning.query", CloudProgram::LightningQuery, kLightningQuery, main.With({ { Slot::LightningCandidates, Bind::Uav(*impl.candidates) } }));
			std::string why;
			if (auto pass = impl.readback->BufferPass(0, impl.candidates->Graph(), why))
				builder.Add("lightning.readback", FrameAnchors::PassKind::Copy, std::move(pass));
			else
				builder.Fail(std::format("lightning.readback: {}", why));
		}

		void DeclareBoundary(CloudTable& main)
		{
			builder.Add(AnchorPasses::Draw{ .name = "boundary",
				.program = impl.boundary.Get(),
				.bindings = { Bind::Shared(), srv(in.ndfHeight), srv(in.ndfModeling), Bind::Handle(impl.tileable.Index()), Bind::Latch(kBoundaryOffset) },
				.target = AnchorPasses::TextureOf(*f.texCloudBoundary),
				.load = rhi::LoadOp::Clear,
				.clear = { std::numeric_limits<float>::max(), 0.f, std::numeric_limits<float>::max(), 0.f },
				.gate = kBoundary });
			main.Set(Slot::TexCloudBoundary, Bind::Srv(*f.texCloudBoundary));
		}

		void DeclareMainView(const CloudTable& main)
		{
			// Only while the map menu is closed.
			CloudTable view = main;
			view.Set(Slot::TexShadowVolume, Bind::Srv(*f.texShadowVolume));
			CloudTable apView = view;
			// The latch's light count and the shared constants say which of them hold this frame's shadows.
			if (a_clientKey.cascades) {
				const auto shadowMap = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM));
				if (!shadowMap)
					RenderGraph::Fatal(VolumetricCloudsPasses::kName, "the engine's cascade shadow map could not be imported");
				apView.Set(Slot::TexDirectShadows, Bind::SrvArray(shadowMap));
			}
			if (globals::features::terrainShadows.loaded)
				apView.Set(Slot::ShadowHeightTexture, Bind::Published(TerrainShadowsPasses::kShadowHeightId));
			if (globals::features::cloudShadows.loaded)
				apView.Set(Slot::CloudShadowsTexture, Bind::Published(CloudShadowsPasses::kTotalId, static_cast<std::uint32_t>(org::SRVViewType::TextureCube)));
			const auto trace = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexTr, Bind::Uav(*f.texVolLowTr) }, { Slot::RWTexLum, Bind::Uav(*f.texVolLowLum) },
				{ Slot::RWTexAux, Bind::Uav(*f.texVolLowAux) }, { Slot::RWLightningMask, Bind::Uav(*f.texLightningTrace) }, { Slot::RWStormMotion, Bind::Uav(*f.texVolStormMotion) } };
			dispatch("main.storm-tiles", CloudProgram::StormTiles, kStormTiles, view.With({ { Slot::RWStormTiles, Bind::Uav(*f.texStormTiles) } }), kStormRectOffset);
			CloudTable tiled = apView;
			tiled.Set(Slot::TexStormTiles, Bind::Srv(*f.texStormTiles));
			dispatch("main.weather", CloudProgram::MainWeather, kMainWeather, apView.With(trace), kStormRectOffset);
			dispatch("main.weather-tiles", CloudProgram::MainWeather, kMainWeatherTiles, tiled.With(trace), kStormRectOffset);
			dispatch("main.without-storm", CloudProgram::MainWithoutStorm, kMainWithoutStorm, apView.With(trace), kStormRectOffset);
			dispatch("main.without-storm-tiles", CloudProgram::MainWithoutStorm, kMainWithoutStormTiles, tiled.With(trace), kStormRectOffset);
			dispatch("main.storm", CloudProgram::MainView, kMainStorm, tiled.With(trace), kStormRectOffset);
			dispatch("main.volcanic", CloudProgram::MainVolcanic, kMainVolcanic, tiled.With(trace), kStormRectOffset);
			dispatch("main.single-volcanic", CloudProgram::MainSingleVolcanic, kMainSingleVolcanic, tiled.With(trace), kStormRectOffset);
			// The voxel and upper views read the trace and write the second set, which copies make the trace again.
			CloudTable second = view;
			SetTrace(second);
			CloudTable apSecond = apView;
			SetTrace(apSecond);
			const auto outputs = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexTr, Bind::Uav(*f.texVoxelTraceTr) }, { Slot::RWTexLum, Bind::Uav(*f.texVoxelTraceLum) },
				{ Slot::RWTexAux, Bind::Uav(*f.texVoxelTraceAux) }, { Slot::RWLightningMask, Bind::Uav(*f.texVoxelTraceLightning) }, { Slot::RWStormMotion, Bind::Uav(*f.texVoxelTraceMotion) } };
			const auto copyBack = [&](const char* a_step, std::uint32_t a_entry) {
				copyTrace(std::format("{}.copy-tr", a_step), f.texVoxelTraceTr, f.texVolLowTr, a_entry);
				copyTrace(std::format("{}.copy-lum", a_step), f.texVoxelTraceLum, f.texVolLowLum, a_entry);
				copyTrace(std::format("{}.copy-aux", a_step), f.texVoxelTraceAux, f.texVolLowAux, a_entry);
				copyTrace(std::format("{}.copy-motion", a_step), f.texVoxelTraceMotion, f.texVolStormMotion, a_entry);
				copyTrace(std::format("{}.copy-lightning", a_step), f.texVoxelTraceLightning, f.texLightningTrace, a_entry);
			};
			dispatch("voxel-view", CloudProgram::VoxelView, kVoxelView, apSecond.With(outputs), kVoxelRectOffset);
			dispatch("voxel-view.single", CloudProgram::VoxelViewSingle, kVoxelViewSingle, apSecond.With(outputs), kVoxelRectOffset);
			copyBack("voxel-view", kVoxelCopy);
			// The classification also writes the hidden tiles' pixels (the trace without the upper layers) to the second set. Without them
			// the copy back would carry unwritten texels into the trace.
			dispatch("upper.tiles", CloudProgram::UpperTiles, kUpperTiles,
				second.With({ { Slot::RWUpperTiles, Bind::Uav(*f.texUpperTiles) }, { Slot::RWTexTr, Bind::Uav(*f.texVoxelTraceTr) }, { Slot::RWTexLum, Bind::Uav(*f.texVoxelTraceLum) },
					{ Slot::RWTexAux, Bind::Uav(*f.texVoxelTraceAux) }, { Slot::RWLightningMask, Bind::Uav(*f.texVoxelTraceLightning) }, { Slot::RWStormMotion, Bind::Uav(*f.texVoxelTraceMotion) } }));
			CloudTable upperTiled = second;
			upperTiled.Set(Slot::TexUpperTiles, Bind::Srv(*f.texUpperTiles));
			dispatch("upper.view-tiles", CloudProgram::UpperViewTiles, kUpperViewTiles, upperTiled.With(outputs));
			dispatch("upper.view", CloudProgram::UpperView, kUpperView, second.With(outputs));
			copyBack("upper", kUpperCopy);
		}

		void DeclareReprojectionAndFilter(const CloudTable& main)
		{
			// Once per slot of the histories: each step writes one set and reads the other.
			struct Set
			{
				const GraphResources::Texture2D *tr, *lum, *aux, *lightning;
			};
			const std::array<Set, 2> sets{ { { f.texVolTr, f.texVolLum, f.texVolAux, f.texLightningMask },
				{ f.texVolHistoryTr, f.texVolHistoryLum, f.texVolHistoryAux, f.texLightningHistory } } };
			for (std::uint32_t slot = 0; slot < 2; ++slot) {
				const auto& current = sets[slot];
				const auto& history = sets[1 - slot];
				const auto name = [&](const char* a_step) { return slot ? std::format("{}.1", a_step) : std::string(a_step); };
				CloudTable reproject = main;
				reproject.Set(Slot::TexVolHistoryTr, Bind::Srv(*history.tr));
				reproject.Set(Slot::TexVolHistoryLum, Bind::Srv(*history.lum));
				reproject.Set(Slot::TexVolHistoryAux, Bind::Srv(*history.aux));
				reproject.Set(Slot::TexLightningHistory, Bind::Srv(*history.lightning));
				SetTrace(reproject);
				const auto outputs = reproject.With({ { Slot::RWTexTr, Bind::Uav(*current.tr) }, { Slot::RWTexLum, Bind::Uav(*current.lum) },
					{ Slot::RWTexAux, Bind::Uav(*current.aux) }, { Slot::RWLightningMask, Bind::Uav(*current.lightning) } });
				dispatch(name("reproject"), CloudProgram::Reproject, kReproject + slot, outputs);
				dispatch(name("reproject.fast"), CloudProgram::ReprojectFast, kReprojectFast + slot, outputs);
				CloudTable filter = main;
				filter.Set(Slot::TexCloudResultTr, Bind::Srv(*current.tr));
				filter.Set(Slot::TexCloudResultLum, Bind::Srv(*current.lum));
				filter.Set(Slot::TexCloudResultAux, Bind::Srv(*current.aux));
				const std::initializer_list<std::pair<Slot, Bind>> filtered{ { Slot::RWTexFilteredTr, Bind::Uav(*f.texVolFilteredTr) },
					{ Slot::RWTexFilteredLum, Bind::Uav(*f.texVolFilteredLum) }, { Slot::RWTexFilteredAux, Bind::Uav(*f.texVolFilteredAux) } };
				dispatch(name("filter"), CloudProgram::Filter, kFilter + slot, filter.With(filtered));
				dispatch(name("filter.wide"), CloudProgram::FilterWide, kFilterWide + slot, filter.With(filtered));
				dispatch(name("filter.wide-fast"), CloudProgram::FilterWideFast, kFilterWideFast + slot, filter.With(filtered));
				copyScreen(name("filter.copy-tr"), current.tr, f.texVolFilteredTr, kFilterCopy + slot);
				copyScreen(name("filter.copy-lum"), current.lum, f.texVolFilteredLum, kFilterCopy + slot);
				copyScreen(name("filter.copy-aux"), current.aux, f.texVolFilteredAux, kFilterCopy + slot);
				gatedClear(name("map-menu.tr"), current.tr, PhysicalSky::kClearTransmittance, kMapMenuClear + slot);
				gatedClear(name("map-menu.lum"), current.lum, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
				gatedClear(name("map-menu.aux"), current.aux, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
				gatedClear(name("map-menu.filtered-tr"), f.texVolFilteredTr, PhysicalSky::kClearTransmittance, kMapMenuClear + slot);
				gatedClear(name("map-menu.filtered-lum"), f.texVolFilteredLum, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
				gatedClear(name("map-menu.filtered-aux"), f.texVolFilteredAux, PhysicalSky::kClearLuminance, kMapMenuClear + slot);
				CloudTable composite = main;
				composite.Set(Slot::LightningResolvedMask, Bind::Srv(*current.lightning));
				dispatch(name("lightning.composite"), CloudProgram::LightningComposite, kLightningComposite + slot,
					composite.With({ { Slot::RWLightningChannels, Bind::Uav(*f.texLightningChannels) }, { Slot::RWLightningColor, Bind::Uav(*f.texVolFilteredLum) } }));
			}
		}

		void DeclareCubemap(const CloudTable& main)
		{
			CloudTable cube = main;
			cube.Set(Slot::TexCloudBoundary, null);
			cube.Set(Slot::TexCloudHeightBoundsTiles, Bind::Srv(*f.texCloudHeightBoundsTiles));
			// Every variant writes the low layer to the buffer, which the upper pass reads.
			const auto trace = std::initializer_list<std::pair<Slot, Bind>>{ { Slot::RWTexCubeTr, uavArray(*f.texVolCubeTraceTr) },
				{ Slot::RWTexCubeLum, uavArray(*f.texVolCubeTraceLum) }, { Slot::RWTexCubeAux, uavArray(*f.texVolCubeTraceAux) },
				{ Slot::RWLightningCubeMask, uavArray(*f.texLightningCubeTrace) }, { Slot::RWCubeStormMotion, uavArray(*f.texVolCubeStormMotion) },
				{ Slot::RWCloudReflectionLower, Bind::Uav(*impl.reflectionLower) } };
			dispatch("cube.voxel", CloudProgram::CubeVoxel, kCubeVoxel, cube.With(trace));
			dispatch("cube.volcanic", CloudProgram::CubeVolcanic, kCubeVolcanic, cube.With(trace));
			dispatch("cube", CloudProgram::Cube, kCube, cube.With(trace));
			dispatch("cube.upper", CloudProgram::CubeUpper, kCubeUpper, cube.With(trace));
			CloudTable reproject = main;
			reproject.Set(Slot::TexCloudBoundary, null);
			reproject.Set(Slot::TexCubeHistoryTr, srvCube(*f.texVolCubeHistoryTr));
			reproject.Set(Slot::TexCubeHistoryLum, srvCube(*f.texVolCubeHistoryLum));
			reproject.Set(Slot::TexCubeHistoryAux, srvCube(*f.texVolCubeHistoryAux));
			reproject.Set(Slot::TexCubeTraceTr, srvCube(*f.texVolCubeTraceTr));
			reproject.Set(Slot::TexCubeTraceLum, srvCube(*f.texVolCubeTraceLum));
			reproject.Set(Slot::TexCubeTraceAux, srvCube(*f.texVolCubeTraceAux));
			reproject.Set(Slot::TexCubeStormMotion, srvCube(*f.texVolCubeStormMotion));
			reproject.Set(Slot::TexLightningCubeTrace, srvCube(*f.texLightningCubeTrace));
			reproject.Set(Slot::TexLightningCubeHistory, srvCube(*f.texLightningCubeHistory));
			dispatch("cube.reproject", CloudProgram::CubeReproject, kCubeReproject,
				reproject.With({ { Slot::RWTexCubeTr, uavArray(*f.texVolCubeTr) }, { Slot::RWTexCubeLum, uavArray(*f.texVolCubeLum) },
					{ Slot::RWTexCubeAux, uavArray(*f.texVolCubeAux) }, { Slot::RWLightningCubeMask, uavArray(*f.texLightningCubeMask) } }));
			CloudTable lightning = main;
			lightning.Set(Slot::TexCloudBoundary, null);
			lightning.Set(Slot::TexLightningCubeTrace, srvCube(*f.texLightningCubeTrace));
			lightning.Set(Slot::TexLightningCubeHistory, srvCube(*f.texLightningCubeHistory));
			lightning.Set(Slot::LightningResolvedCubeMask, srvCube(*f.texLightningCubeMask));
			dispatch("lightning.cube", CloudProgram::LightningCubeComposite, kLightningCube,
				lightning.With({ { Slot::RWLightningCubeColor, uavArray(*f.texLightningCubeLum) } }));
		}

		void DeclareHistories()
		{
			copy2D("history.cube-tr", f.texVolCubeTr, f.texVolCubeHistoryTr, kHistories);
			copy2D("history.cube-lum", f.texVolCubeLum, f.texVolCubeHistoryLum, kHistories);
			copy2D("history.cube-aux", f.texVolCubeAux, f.texVolCubeHistoryAux, kHistories);
			copy2D("history.lightning-cube", f.texLightningCubeMask, f.texLightningCubeHistory, kHistories);
		}
	};
}

void VolumetricCloudsPasses::Impl::Make(const PhysicalSky& a_feature, const CloudClientKey& a_clientKey, const std::shared_ptr<Impl>& a_self,
	FrameAnchors::ClientDesc& a_client)
{
	AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kCloudsClientId, kCloudsOrder, latch, gate);
	CloudPassBuilder passes{ *this, a_feature, a_clientKey, builder };

	CloudTable base = passes.BaseTable();
	passes.DeclareShadowVolume(base);

	// It gets the local NDF and storm maps after the ambient SH, which reads none.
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
	a_client.registerResources = [state = a_self](org::RenderGraph& a_graph) {
		for (const auto& twin : Twins().textures2D)
			twin->Register(a_graph);
		for (const auto& twin : Twins().textures3D)
			twin->Register(a_graph);
		for (const auto& screen : Twins().screens)
			screen.twin->Register(a_graph);
		state->candidates->Register(a_graph);
		state->reflectionLower->Register(a_graph);
	};
	a_client.active = [state = a_self] { return state->Active(); };
	a_client.commit = [state = a_self](const FrameAnchors::Point&) { state->Commit(); };
	a_client.executed = [state = a_self](const FrameAnchors::Point&) { state->Executed(); };
	logger::info("[ORG] Physical Sky clouds: a registration for the next revision ({}; {}x{}, shadow map {})", kCloudsClientId, a_clientKey.screen[0],
		a_clientKey.screen[1], a_clientKey.cascades);
}
