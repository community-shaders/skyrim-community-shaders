
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing.h"
#include "Features/PostProcessing/HistogramAutoExposure.h"
#include "Features/PostProcessing/LocalExposure.h"
#include "Features/PostProcessing/PhysicalLens.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/KeyedBake.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"

#include <ORGModuleServices/Passes/GenerateMipsPass.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/LatchBlock.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <span>

/*
* Physical Lens in the post chain. Composite draws from its mapping, ghosts and diffraction outputs.
*
* A kept recording may replay a pass on a run whose commit did not open it. Direct dispatches then read zero group counts from the run
* gate, and indirect work reads counts that a copy from the effect's latch block seeds on every run, with zeros when there is none.
*/

namespace PostChain
{
	namespace
	{
		constexpr const char* kFocusShader = "PostProcessing/PhysicalLensImaging/focus.cs.hlsl";
		constexpr const char* kTraceShader = "PostProcessing/PhysicalLensImaging/trace.cs.hlsl";
		constexpr const char* kDetailShader = "PostProcessing/PhysicalLensImaging/diffraction_detail.cs.hlsl";
		constexpr const char* kWaveShader = "PostProcessing/PhysicalLensImaging/diffraction.cs.hlsl";
		constexpr const char* kAmplitudeShader = "PostProcessing/PhysicalLensImaging/diffraction_amplitude.cs.hlsl";
		constexpr const char* kSourcesShader = "PostProcessing/PhysicalLensImaging/diffraction_sources.cs.hlsl";
		constexpr const char* kTailShader = "PostProcessing/PhysicalLensImaging/diffraction_tail.cs.hlsl";
		constexpr const char* kFlareShader = "PostProcessing/PhysicalLensFlare/flare.cs.hlsl";
		constexpr const char* kPlanningShader = "PostProcessing/PhysicalLensFlare/planning.cs.hlsl";
		constexpr const char* kBeamTraceShader = "PostProcessing/PhysicalLensFlare/beam.trace.cs.hlsl";
		constexpr const char* kGhostWaveShader = "PostProcessing/PhysicalLensFlare/ghost_wave.cs.hlsl";
		constexpr const char* kResolveShader = "PostProcessing/PhysicalLensFlare/area.resolve.cs.hlsl";
		constexpr const char* kBeamShader = "PostProcessing/PhysicalLensFlare/beam.hlsl";

		constexpr auto kSampler = ShaderBindings::SamplerPreset::LinearBorder;
		constexpr DXGI_FORMAT kFocusFormat = DXGI_FORMAT_R32_FLOAT;
		constexpr DXGI_FORMAT kMappingFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;

		constexpr std::uint32_t Align256(std::uint32_t a_bytes) { return (a_bytes + 255u) & ~255u; }

		using Parameters = PhysicalLensOptics::Parameters;
		using std::uint32_t;

		// The effect's own latch block: the large blocks, each copied into a constant buffer before its readers, and the seeds
		// of the GPU-written indirect arguments.
		constexpr uint32_t kImagingOffset = 0;
		constexpr uint32_t kImagingBytes = sizeof(PhysicalLensImaging::GPUParameters);
		constexpr uint32_t kTableOffset = Align256(kImagingOffset + kImagingBytes);
		constexpr uint32_t kTableBytes = sizeof(PhysicalLensImaging::CameraTableParameters);
		constexpr uint32_t kLensOffset = Align256(kTableOffset + kTableBytes);
		constexpr uint32_t kLensBytes = sizeof(Parameters);
		constexpr uint32_t kWaveSeedOffset = Align256(kLensOffset + kLensBytes);
		constexpr uint32_t kWaveSeedBytes = 16;
		constexpr uint32_t kGhostSeedOffset = kWaveSeedOffset + kWaveSeedBytes;
		constexpr uint32_t kGhostSeedBytes = 128;
		constexpr uint32_t kPlanSeedOffset = kGhostSeedOffset + kGhostSeedBytes;
		constexpr uint32_t kPlanSeedBytes = 16;
		constexpr uint32_t kUploadBytes = Align256(kPlanSeedOffset + kPlanSeedBytes);

		// The seeds of the ghost arguments: TraceBeams/ShadeBeams at 0, the fine draw at 12 (read as a non-indexed
		// draw: count, instances, then two zero words), RequestPlans/ExpandCachedJobs at 32, ReduceGhosts at 48, the area draws at 64 + 20k.
		constexpr std::array<uint32_t, 32> kGhostSeed{ (PhysicalLensOptics::Vertices + 63) / 64, 0, 3, PhysicalLensOptics::BeamDrawVertices, 0, 0, 0, 0, 1, 0, 1,
			0, 1, 0, 3, 0, PhysicalLensOptics::BeamDrawVertices, 0, 0, 0, 0, PhysicalLensOptics::BeamDrawVertices, 0, 0, 0, 0,
			PhysicalLensOptics::BeamDrawVertices, 0, 0, 0, 0, 0 };
		constexpr std::array<uint32_t, 4> kPlanSeed{ 0, 1, 1, 0 };
		constexpr std::array<uint32_t, 4> kWaveSeed{ 0, 12, 0, 0 };

		constexpr uint32_t kPlanCount = 65 * PhysicalLensOptics::MaxPaths;
		constexpr uint32_t kAtlasMips = std::bit_width(PhysicalLensGhostWave::Size);

		// The word of each handle in the lens shaders' push blocks, in the order of their resource lists. A latch takes two words.
		// trace.cs.hlsl has the first three, and diffraction.cs.hlsl adds the others.
		namespace Wave
		{
			enum : uint32_t
			{
				kImaging,
				kCameraTable,
				kCameraMaps,
				kTraceWords,
				kDiffraction = kTraceWords,
				kPupil = kDiffraction + 2,
				kInput,
				kTransform,
				kPsf,
				kKernel,
				kMax,
				kWords
			};
		}
		// flare.cs.hlsl, planning.cs.hlsl and beam.trace.cs.hlsl.
		namespace Flare
		{
			enum : uint32_t
			{
				kLens,
				kPaths,
				kAdaptation,
				kExposure,
				kScene = kExposure + 2,
				kSources,
				kCandidates,
				kSelected,
				kRegions,
				kOutRays,
				kOutBundles,
				kOutJobs,
				kArguments,
				kJobs,
				kPupils,
				kOutPupils,
				kRays,
				kOutPlans,
				kPlans,
				kPlanStatus,
				kPlanRequests,
				kRequestedPlans,
				kWords
			};
		}
		// diffraction_sources.cs.hlsl.
		namespace WaveSource
		{
			enum : uint32_t
			{
				kLens,
				kPaths,
				kAdaptation,
				kExposure,
				kKernel = kExposure + 2,
				kDiffraction,
				kMaxDensity = kDiffraction + 2,
				kTileMapping,
				kRegions,
				kSources,
				kMapping,
				kOutSources,
				kWaveSources,
				kOutTiles,
				kDispatch,
				kWorkTiles,
				kWords
			};
		}
		// ghost_wave.cs.hlsl. Its stage starts on a 16-byte boundary, as in a constant buffer.
		namespace GhostWave
		{
			enum : uint32_t
			{
				kField,
				kMaterial,
				kOutField,
				kAtlas,
				kOutMaterial,
				kConstants,
				kStage = 8,
				kWords = 12
			};
		}
		struct Placed
		{
			uint32_t word;
			Bind bind;
		};

		/** @brief A push block of a_words with the entries an entry point reads. The others stay unused. */
		std::vector<Bind> PushBlock(uint32_t a_words, const std::vector<Placed>& a_entries)
		{
			std::vector<Bind> block;
			for (uint32_t word = 0; word < a_words; ++word) {
				const auto entry = std::ranges::find(a_entries, word, &Placed::word);
				block.push_back(entry == a_entries.end() ? Bind(Bind::Unused()) : entry->bind);
				if (block.back().kind == Bind::Kind::Latch)
					++word;
			}
			return block;
		}

		/** @brief A device-local buffer with a CBV over a_bytes rounded to 256, as SharedConstants makes its blocks. */
		std::shared_ptr<org::Buffer> MakeConstantBuffer(uint32_t a_bytes, const char* a_name)
		{
			const uint32_t size = Align256(a_bytes);
			auto buffer = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, size);
			org::BufferBase::DescriptorRequirements views{};
			views.createCBV = true;
			views.cbvDesc = { 0, size };
			buffer->SetDescriptorRequirements(views);
			buffer->SetName(a_name);
			buffer->Materialize();
			return buffer;
		}

		std::shared_ptr<org::Buffer> MakeStructured(uint32_t a_count, uint32_t a_stride, std::string_view a_name)
		{
			auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, a_count, a_stride, true);
			buffer->SetName(std::string(a_name));
			buffer->Materialize();
			return buffer;
		}

		/** @brief A raw buffer with raw SRV and UAV views, also read as indirect arguments. */
		std::shared_ptr<org::Buffer> MakeRaw(uint32_t a_bytes, const char* a_name)
		{
			auto buffer = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, a_bytes, true);
			org::BufferBase::DescriptorRequirements views{};
			views.createSRV = views.createUAV = true;
			views.srvDesc.dimension = rhi::SrvDim::Buffer;
			views.srvDesc.buffer.kind = rhi::BufferViewKind::Raw;
			views.srvDesc.buffer.numElements = a_bytes / 4;
			views.uavDesc.dimension = rhi::UavDim::Buffer;
			views.uavDesc.buffer.kind = rhi::BufferViewKind::Raw;
			views.uavDesc.buffer.numElements = a_bytes / 4;
			buffer->SetDescriptorRequirements(views);
			buffer->SetName(a_name);
			buffer->Materialize();
			return buffer;
		}

		D3D11_TEXTURE2D_DESC TextureDesc(UINT a_width, UINT a_height, UINT a_slices, DXGI_FORMAT a_format, UINT a_mips = 1)
		{
			return CD3D11_TEXTURE2D_DESC(a_format, a_width, a_height, a_slices, a_mips, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		}

		/** @brief The model fields of the flare constants, which the ghost paths were built for. */
		void CopyModel(Parameters& a_to, const Parameters& a_model)
		{
			a_to.surfaceCount = a_model.surfaceCount;
			a_to.surfaces = a_model.surfaces;
			a_to.pathCount = a_model.pathCount;
			a_to.sensorZ = a_model.sensorZ;
			a_to.focalLength = a_model.focalLength;
			a_to.pupilRadius = a_model.pupilRadius;
			a_to.coating = a_model.coating;
		}

		/** @brief ghost_wave.cs.hlsl's GhostWaveConstants: the cache's aperture and surface. */
		struct GhostWaveLatch
		{
			std::array<float, 4> aperture{}, surface{};
		};

		using MipGroups = std::array<org::services::GenerateMipsGroups, kAtlasMips - 1>;

		Defines AreaDefines() { return { { "PHYSICAL_LENS_AREA_LAYERS", "1" } }; }
		Defines PlanningDefines() { return { { "PHYSICAL_LENS_PLANNING", "1" } }; }

		/** @brief The chain images of one build. Those of a part that is off are null. */
		struct LensImages
		{
			std::array<Image, 2> scratch;  // 1024 squared, 3 bands
			Image waveRadiance, ghosts, blueViolet;
			std::array<Image, 3> areaLayers;
		};

		/** @brief The key words: the image mapping, the starburst and the ghosts (Intensity above zero). */
		struct LensParts
		{
			bool imageEffects = false, diffraction = false, ghosts = false;

			bool Any() const { return imageEffects || diffraction || ghosts; }

			static LensParts Of(std::span<const std::uint64_t> a_key) { return { a_key[0] != 0, a_key[1] != 0, a_key[2] != 0 }; }
		};

		/** @brief What one build's commits use: the parts it was built with, its regions and conditions, and its sizes. */
		struct LensRun
		{
			std::uint64_t shaderGeneration = 0;
			uint32_t width = 0, height = 0;
			std::array<uint32_t, 2> ghostSize{ 1, 1 };
			LensParts parts;
			bool hasExposure = false, ownFocus = true;
			bool hasLocalExposure = false;  // Local Exposure is in the chain, so Composite exposes the scene with its setting
			LatchRegion<PhysicalLens::FocusInputs> focusConstants;
			LatchRegion<PhysicalLensImaging::DiffractionParameters> diffraction;
			LatchRegion<GhostWaveLatch> ghostWaveLatch;
			LatchRegion<MipGroups> mipGroups;
			// The passes that only refresh a cache: the image mapping, the starburst's spectrum, the ghosts' diffraction and their plans.
			Condition mapping, waveCache, ghostWaveCache, planClear;
			Condition ownFocusPass, imagingUpload, extract, wave, ghosts;
			GateEntry jobs;
		};

		/**
		* @brief The key holds which parts are on. The lens model is CPU input that reaches the latch and the caches, never a build. The caches
		* are persistent and remade through gated passes when their inputs change. A request repeats until a frame with it reached the GPU. The
		* ghosts use the model of the paths version the adopted revision holds.
		*/
		class PhysicalLensEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies& a_dependencies) override
			{
				namespace RF = RenderGraph::Frame;
				auto& settings = static_cast<PhysicalLens&>(a_feature).settings;
				ghostsVariable = RF::DeriveFromSetting<float>("PostProcessing.PhysicalLens.ghosts", settings.Intensity,
					[](const float& a_intensity) { return a_intensity > 0.f ? 1u : 0u; });
				std::ranges::copy(RF::DependsOn(settings.ImageEffects, settings.Diffraction, ghostsVariable), std::back_inserter(a_dependencies));
			}

			void Key(const RenderGraph::Frame::Inputs& a_values, const PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_key) override
			{
				const auto& settings = static_cast<const PhysicalLens&>(a_feature).settings;
				a_key.push_back(a_values.Get(settings.ImageEffects) ? 1u : 0u);
				a_key.push_back(a_values.Get(settings.Diffraction) ? 1u : 0u);
				a_key.push_back(a_values.Get(ghostsVariable) != 0 ? 1u : 0u);
			}

			void Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>&) override
			{
				auto& lens = static_cast<PhysicalLens&>(a_feature);
				lens.SanitizeSettings();
				const auto display = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::DisplaySize());
				aspect = static_cast<float>(display.width) / static_cast<float>(display.height);
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				auto run = std::make_shared<LensRun>();
				auto& r = *run;
				r.parts = LensParts::Of(a_inputs.key);
				r.shaderGeneration = a_inputs.shaderGeneration;
				const auto& shape = a_builder.GetShape();
				EnsureSession();
				r.width = shape.width;
				r.height = shape.height;
				r.ghostSize = { (shape.width + 1) / 2, (shape.height + 1) / 2 };
				a_builder.Register(*mapping);
				a_builder.Register(*focus);
				a_builder.Register(imagingBuffer);
				a_builder.Register(tableBuffer);
				a_builder.Register(lensBuffer);
				if (!readback)
					readback = MakeReadback("PostProcessing::PhysicalLens::FocusReadback", { 256 });

				// The camera focus: DoF's when it runs in this chain, else this effect's own pass.
				const auto dofFocus = a_builder.Find(Published::kDoFFocus);
				r.ownFocus = !dofFocus;
				r.focusConstants = a_builder.Latch<PhysicalLens::FocusInputs>();
				if (r.ownFocus) {
					r.ownFocusPass = a_builder.When();
					a_builder.Dispatch({ .name = "focus",
						.shader = { kFocusShader, L"UpdateFocus" },
						.bindings = { Bind::Shared(), Bind::Latch(r.focusConstants), Bind::Srv(a_inputs.depth), Bind::Unused(), Bind::Sampler(kSampler), Bind::Uav(focus->Graph()) },
						.when = r.ownFocusPass });
				}
				// Every run copies it, so a kept recording can replay it. Commit takes it only while the camera is active.
				a_builder.AddReadback("focus-readback", *readback, 0, r.ownFocus ? focus->Graph() : dofFocus.graph.Plain(), 1, 1);

				// With every part off the lens publishes nothing, so Composite draws without it.
				if (r.parts.Any()) {
					r.diffraction = a_builder.Latch<PhysicalLensImaging::DiffractionParameters>();
					a_builder.PublishLatch(Published::kPhysicalLensDiffraction, r.diffraction);
					const Image mappingImage{ mapping->Graph(), kMappingFormat };
					a_builder.Publish(Published::kPhysicalLensMapping, mappingImage);

					// The reverse optics and mapping table, for the mapping and the diffraction cache.
					r.imagingUpload = a_builder.When();
					AddUpload(a_builder, "imaging-upload", { { imagingBuffer, kImagingOffset, kImagingBytes }, { tableBuffer, kTableOffset, kTableBytes } },
						r.imagingUpload);
					r.mapping = a_builder.When();
					const PhysicalLensImaging::CameraTableParameters table{};
					AddDispatch(a_builder, "mapping", kTraceShader, L"BuildCameraMaps", {}, Wave::kTraceWords,
						{ { Wave::kImaging, Bind::ConstantBuffer(imagingBuffer) }, { Wave::kCameraTable, Bind::ConstantBuffer(tableBuffer) },
							{ Wave::kCameraMaps, Bind::UavArray(mappingImage) } },
						{ .groups = { table.width, table.height, 3 }, .when = r.mapping });
				}

				if (r.parts.diffraction || r.parts.ghosts)
					BuildFlare(a_builder, r);
				return MakeRun([this, run](const CommitContext& a_commit, PostProcessFeature& a_feature) { CommitRun(*run, a_commit, static_cast<PhysicalLens&>(a_feature)); },
					[this] { ExecutedRun(); });
			}

		private:
			void CommitRun(LensRun& r, const CommitContext& a_commit, PhysicalLens& lens)
			{
				const auto& run = a_commit.Run();
				// The caches outlive the build, so recompiled shaders make them again.
				if (bakedGeneration != r.shaderGeneration) {
					bakedGeneration = r.shaderGeneration;
					mappingBake.Restart();
					waveBake.Restart();
					ghostWaveBake.Restart();
					planBake.Restart();
				}
				const auto* camera = lens.owner ? lens.owner->GetActivePhysicalCameraState() : nullptr;
				float focusM = 0.f;
				const auto stamp = readback->Commit(run);
				pendingOwnFocus = camera && r.ownFocus;
				if (camera) {
					// A frame gap or a history reset starts the focus over at the manual distance.
					const bool reset = !focusHistory.Valid();
					if (reset) {
						// A readback of a run before the reset is dropped.
						firstFocusStamp = stamp;
						resolvedFocusM = camera->ManualDistanceM;
					}
					TakeFocus();
					FrameAnchors::AfterSubmit([this] { focusHistory.Written(); });
					if (r.ownFocus) {
						a_commit.Write(r.focusConstants, lens.FocusInputsFor(*camera, reset || !ranOwnFocus));
						a_commit.Open(r.ownFocusPass);
					}
					focusM = resolvedFocusM;
					lens.SetResolvedFocus(focusM);
				} else {
					focusHistory.Clear();
				}

				const bool configured = lens.PrepareOptics(aspect, camera, focusM);
				// The build's parts, not the live settings: they switch in with the revision that adopts the build.
				const bool mapped = configured && r.parts.imageEffects;
				if (mapped != lastMapped || configured != lastConfigured)
					logger::info("[ORG] Physical Lens: the image mapping is {}{}", mapped ? "on" : "off",
						configured ? "" : " (the lens cannot be configured for these settings)");
				lastMapped = mapped;
				lastConfigured = configured;

				bool imaging = false;
				if (mapped) {
					const auto [optics, table] = lens.CameraMapping(aspect);
					if (mappingBake.Due(BytesOf(optics, table))) {
						constants->WriteValue(run, kImagingOffset, optics);
						constants->WriteValue(run, kTableOffset, table);
						imaging = true;
						a_commit.Open(r.mapping);
						mappingBake.Take();
					}
				}

				const bool wave = r.parts.diffraction && configured;
				const bool drawGhosts = r.parts.ghosts && configured && GhostModel();
				const bool extract = wave || (r.parts.ghosts && configured);
				PhysicalLensImaging::DiffractionParameters composite{};

				float sensorWidth = 0.f, sensorHeight = 0.f;
				if (extract) {
					const auto* local = r.hasLocalExposure ? lens.owner->GetPipelineFeature<LocalExposure>(PostProcessing::FeaturePipelineIndex::LocalExposure) : nullptr;
					auto data = lens.FlareParameters(r.width, r.height, r.ghostSize[0], r.ghostSize[1], r.hasExposure, local ? local->settings.Exposure : 1.f);
					if (r.parts.ghosts && configured)
						StageGhostPaths(lens, data);
					if (drawGhosts) {
						// A new paths version starts the beams over, as PrepareOptics does.
						const auto model = GhostModel();
						CopyModel(data, *std::static_pointer_cast<const Parameters>(model));
						if (model != beamModel) {
							beamModel = model;
							ghostHistory.Clear();
						}
					}
					sensorWidth = data.sensorWidth;
					sensorHeight = data.sensorHeight;
					data.beamState = ghostHistory.Valid() ? 2.f : 1.f;
					constants->WriteValue(run, kLensOffset, data);
					a_commit.Open(r.extract);
				}

				if (wave) {
					const auto inputs = lens.DiffractionFor(r.width, r.height, r.parts.imageEffects);
					if (waveBake.Due(BytesOf(PhysicalLens::DiffractionCacheKey(inputs.sampling)), inputs.optics.blades, inputs.optics.rotation, inputs.optics.bladeCurvature)) {
						if (!imaging) {
							constants->WriteValue(run, kImagingOffset, inputs.optics);
							constants->WriteValue(run, kTableOffset, inputs.table);
							imaging = true;
						}
						a_commit.Open(r.waveCache);
						waveBake.Take();
					}
					composite = inputs.sampling;
					a_commit.Open(r.wave);
				}
				if (imaging)
					a_commit.Open(r.imagingUpload);
				if (r.parts.Any())
					a_commit.Write(r.diffraction, composite);
				constants->WriteValue(run, kWaveSeedOffset, wave ? kWaveSeed : std::array<uint32_t, 4>{});

				MipGroups mips{};
				if (drawGhosts) {
					if (lens.settings.GhostDiffraction > 0.f) {
						const auto ghostWave = lens.GhostWaveFor();
						if (ghostWaveBake.Due(ghostWave.aperture, ghostWave.surface)) {
							a_commit.Write(r.ghostWaveLatch, GhostWaveLatch{ ghostWave.aperture, ghostWave.surface });
							a_commit.Open(r.ghostWaveCache);
							const auto groups = org::services::PlanGenerateMipsGroups(PhysicalLensGhostWave::Size, PhysicalLensGhostWave::Size, kAtlasMips, 1);
							std::copy_n(groups.begin(), (std::min)(groups.size(), mips.size()), mips.begin());
							ghostWaveBake.Take();
						}
					}
					// Cache only selected paths' plans. A new model or sensor starts the table over.
					if (planBake.Due(GhostModel(), sensorWidth, sensorHeight)) {
						a_commit.Open(r.planClear);
						planBake.Take();
					}
					a_commit.Open(r.jobs, static_cast<uint32_t>(lens.settings.MaxSources));
					a_commit.Open(r.ghosts);
					FrameAnchors::AfterSubmit([this] { ghostHistory.Written(); });
				} else if (!r.parts.ghosts || !configured)
					ghostHistory.Clear();
				if (r.parts.ghosts)
					a_commit.Write(r.mipGroups, mips);
				constants->WriteValue(run, kGhostSeedOffset, drawGhosts ? kGhostSeed : std::array<uint32_t, 32>{});
				constants->WriteValue(run, kPlanSeedOffset, drawGhosts ? kPlanSeed : std::array<uint32_t, 4>{});

				lens.compositeReads = { .cameraMap = mapped, .flare = drawGhosts };
			}

			void ExecutedRun()
			{
				readback->Executed();
				ranOwnFocus = pendingOwnFocus;
			}

			/** @brief The flare constants the adopted ghost paths were built for. Null until paths are adopted. */
			std::shared_ptr<const void> GhostModel() const { return paths->Current()->owner; }

			/** @brief Stages the lens model's ghost paths when they changed, with the flare constants they were built for. */
			void StageGhostPaths(const PhysicalLens& a_lens, const Parameters& a_data)
			{
				if (a_lens.GhostPathsVersion() == stagedPaths)
					return;
				stagedPaths = a_lens.GhostPathsVersion();
				const auto& source = a_lens.GhostPaths();
				std::vector<std::byte> bytes(source.size() * sizeof(source[0]));
				std::memcpy(bytes.data(), source.data(), bytes.size());
				RenderGraph::Frame::Revision::PublishBuffer(paths, PhysicalLensOptics::MaxPaths, std::move(bytes), std::make_shared<const Parameters>(a_data));
			}

			/** @brief Copies parts of the effect's own latch, on every run or under a_when. */
			void AddUpload(Builder& a_builder, std::string_view a_name, std::vector<RenderGraph::AnchorPasses::LatchPart> a_parts, std::optional<Condition> a_when)
			{
				const auto [gate, entry] = a_when ? a_builder.RunGate(*a_when) : std::pair<std::shared_ptr<const RenderGraph::RunGate>, uint32_t>{};
				a_builder.Add(a_name, FrameAnchors::PassKind::Copy, [parts = std::move(a_parts), latch = constants, gate, entry]() {
					return RenderGraph::AnchorPasses::MakeLatchCopy(parts, latch, gate, entry);
				});
			}

			/** @brief a_dispatch gives when it runs and its counts. */
			static void AddDispatch(Builder& a_builder, std::string a_name, const char* a_source, const wchar_t* a_entry, const Defines& a_defines, uint32_t a_words,
				const std::vector<Placed>& a_entries, ComputeDispatch a_dispatch)
			{
				a_dispatch.name = std::move(a_name);
				a_dispatch.shader = { a_source, a_entry, a_defines };
				a_dispatch.bindings = PushBlock(a_words, a_entries);
				a_builder.Dispatch(std::move(a_dispatch));
			}

			/** @brief The flare constants, the extraction front end, the diffraction passes and the ghosts. */
			void BuildFlare(Builder& a_builder, LensRun& r)
			{
				// The tile words are of this size. An older build holds its own.
				if (const uint32_t tiles = ((r.width + 15) / 16) * ((r.height + 15) / 16); tiles != tileCount) {
					tileCount = tiles;
					waveTiles = MakeStructured(tiles, 4, Published::kPhysicalLensWaveTiles);
					waveWorkTiles = MakeStructured(tiles, 4, "PostProcessing::PhysicalLens::ActiveDiffractionTiles");
				}
				for (const auto& buffer : { candidates, regions, sources, waveKernel, waveSources, jobs, bundles, rays, pupils, planTable, planStatus, planRequests, waveDispatch,
						 ghostArguments, planArguments, waveTiles, waveWorkTiles })
					a_builder.Register(buffer);
				for (const auto* texture : { waveSpectrum.get(), waveMax.get(), atlas.get(), material.get() })
					a_builder.Register(*texture);

				LensImages images;
				for (uint32_t i = 0; i < 2; ++i)
					images.scratch[i] = a_builder.CreateImage(std::format("PostProcessing::PhysicalLens::WaveScratch{}", i), DXGI_FORMAT_R32G32B32A32_FLOAT,
						D3D11_BIND_UNORDERED_ACCESS, 1024, 1024, 1, 3);
				if (r.parts.diffraction)
					images.waveRadiance = a_builder.CreateImage(Published::kPhysicalLensWaveTail, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS, r.width, r.height, 1, 3);
				if (r.parts.ghosts) {
					images.ghosts = a_builder.CreateImage(Published::kPhysicalLensGhosts, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS,
						r.ghostSize[0], r.ghostSize[1], 1, 3);
					// Floating-point blending must not overflow on concentrated caustics.
					images.blueViolet = a_builder.CreateImage("PostProcessing::PhysicalLens::BlueViolet", DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_RENDER_TARGET, r.ghostSize[0], r.ghostSize[1]);
					for (uint32_t level = 0; level < 3; ++level)
						images.areaLayers[level] = a_builder.CreateImage(std::format("PostProcessing::PhysicalLens::AreaLayer{}", level), DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_RENDER_TARGET,
							(std::max)(1u, r.ghostSize[0] >> (2 + 2 * level)) + 8, (std::max)(1u, r.ghostSize[1] >> (2 + 2 * level)) + 8);
				}

				// Auto Exposure's adaptation and constants. Without them the shaders read neither (AutoExposureEnabled is 0), and the
				// latch entry takes any valid region.
				const auto adaptation = a_builder.Find(Published::kAdaptation);
				const auto autoExposure = a_builder.FindLatch<HistogramAutoExposure::AutoExposureCB>(Published::kAutoExposureConstants);
				r.hasExposure = adaptation && autoExposure;
				r.hasLocalExposure = a_builder.FindLatch<LocalExposure::LocalExposureCB>(Published::kLocalExposureConstants).has_value();
				const Bind adapted = r.hasExposure ? Bind::Srv(adaptation) : Bind::Unused();
				const Bind exposure = r.hasExposure ? Bind::Latch(*autoExposure) : Bind::Latch(r.diffraction);

				r.extract = a_builder.When();
				AddUpload(a_builder, "parameters-upload", { { lensBuffer, kLensOffset, kLensBytes } }, r.extract);
				// The GPU-written arguments' seeds, on every run, so a kept recording's indirect work has zero counts on runs without it.
				AddUpload(a_builder, "arguments-seed",
					{ { waveDispatch, kWaveSeedOffset, kWaveSeedBytes }, { ghostArguments, kGhostSeedOffset, kGhostSeedBytes },
						{ planArguments, kPlanSeedOffset, kPlanSeedBytes } },
					std::nullopt);

				const auto lens = Bind::ConstantBuffer(lensBuffer);
				const auto front = [&](std::string a_name, const wchar_t* a_entry, std::optional<Placed> a_input, std::array<uint32_t, 3> a_groups) {
					std::vector<Placed> entries{ { Flare::kLens, lens }, { Flare::kAdaptation, adapted }, { Flare::kExposure, exposure },
						{ Flare::kCandidates, Bind::Uav(candidates) }, { Flare::kRegions, Bind::Uav(regions) } };
					if (a_input)
						entries.push_back(*a_input);
					AddDispatch(a_builder, std::move(a_name), kFlareShader, a_entry, {}, Flare::kWords, entries, { .groups = a_groups, .when = r.extract });
				};
				const Placed scene{ Flare::kScene, Bind::Srv(a_builder.Current()) };
				front("extract", L"Extract", scene, { 64, 36, 1 });
				front("prepare-regions", L"PrepareRegions", std::nullopt, { 1, 1, 1 });
				front("extract-layers", L"ExtractLayers", scene, { 64, 36, 1 });
				front("select-sources", L"SelectSources", Placed{ Flare::kSelected, Bind::Uav(sources) }, { 1, 1, 1 });

				if (r.parts.diffraction)
					BuildWave(a_builder, r, images, adapted, exposure);
				if (r.parts.ghosts)
					BuildGhosts(a_builder, r, images, adapted, exposure);

				a_builder.Publish(Published::kPhysicalLensWaveKernel, Image{ waveKernel });
				a_builder.Publish(Published::kPhysicalLensWaveRegions, Image{ regions });
				a_builder.Publish(Published::kPhysicalLensWaveSources, Image{ waveSources });
				a_builder.Publish(Published::kPhysicalLensWaveTiles, Image{ waveTiles });
				// Null while its part is off, and nothing writes it.
				a_builder.Publish(Published::kPhysicalLensWaveTail, images.waveRadiance);
				a_builder.Publish(Published::kPhysicalLensGhosts, images.ghosts);
			}

			void BuildWave(Builder& a_builder, LensRun& r, const LensImages& a_images, const Bind& a_adaptation, const Bind& a_exposure)
			{
				r.waveCache = a_builder.When();
				r.wave = a_builder.When();
				const auto& [first, second] = a_images.scratch;
				const Image spectrum{ waveSpectrum->Graph() };
				const Image density{ waveMax->Graph() };
				uint32_t step = 0;
				const auto cache = [&](const char* a_source, const wchar_t* a_entry, const Image& a_input, uint32_t a_word, const Bind& a_output, std::array<uint32_t, 3> a_groups) {
					AddDispatch(a_builder, std::format("wave-cache-{}", step++), a_source, a_entry, {}, Wave::kWords,
						{ { Wave::kImaging, Bind::ConstantBuffer(imagingBuffer) }, { Wave::kDiffraction, Bind::Latch(r.diffraction) },
							{ Wave::kInput, a_input ? Bind::SrvArray(a_input) : Bind::Unused() }, { a_word, a_output } },
						{ .groups = a_groups, .when = r.waveCache });
				};
				// The paper path reuses one real-pupil spectrum for all wavelengths. Higher-density pupils are cache-only.
				cache(kDetailShader, L"BuildDetailedPupil", {}, Wave::kPupil, Bind::UavArray(first), { 128, 128, 1 });
				cache(kDetailShader, L"TransformDetailed", first, Wave::kTransform, Bind::UavArray(second), { 1024, 1, 1 });
				cache(kDetailShader, L"TransformDetailed", second, Wave::kTransform, Bind::UavArray(first), { 1024, 1, 1 });
				cache(kDetailShader, L"NormalizeDetailed", first, Wave::kTransform, Bind::UavArray(second), { 128, 128, 1 });
				cache(kDetailShader, L"PrefixDetailed", second, Wave::kTransform, Bind::UavArray(first), { 1024, 1, 1 });
				cache(kDetailShader, L"PrefixDetailed", first, Wave::kTransform, Bind::UavArray(second), { 1024, 1, 1 });
				cache(kAmplitudeShader, L"FilterAmplitudeSpectrum", second, Wave::kPsf, Bind::UavArray(first), { 64, 64, 3 });
				cache(kWaveShader, L"PrefixTail", first, Wave::kTransform, Bind::UavArray(second), { 512, 3, 1 });
				cache(kWaveShader, L"PrefixTail", second, Wave::kTransform, Bind::UavArray(spectrum), { 512, 3, 1 });
				cache(kWaveShader, L"BuildCoreKernel", spectrum, Wave::kKernel, Bind::Uav(waveKernel), { 3, 1, 1 });
				cache(kWaveShader, L"BuildWaveMax", spectrum, Wave::kMax, Bind::UavArray(density.Mip(0)), { 64, 64, 3 });
				for (uint32_t mip = 1; mip < 7; ++mip) {
					const uint32_t groups = (std::max)(1u, (64u >> mip) / 8);
					cache(kWaveShader, L"ReduceWaveMax", density.Mip(mip - 1), Wave::kMax, Bind::UavArray(density.Mip(mip)), { groups, groups, 3 });
				}

				const auto lens = Bind::ConstantBuffer(lensBuffer);
				const auto diffraction = Bind::Latch(r.diffraction);
				const auto map = Bind::SrvArray(Image{ mapping->Graph() });
				AddDispatch(a_builder, "wave-sources", kSourcesShader, L"BuildWaveSources", {}, WaveSource::kWords,
					{ { WaveSource::kLens, lens }, { WaveSource::kAdaptation, a_adaptation }, { WaveSource::kExposure, a_exposure }, { WaveSource::kDiffraction, diffraction },
						{ WaveSource::kKernel, Bind::Srv(waveKernel) }, { WaveSource::kSources, Bind::Srv(sources) }, { WaveSource::kMapping, map },
						{ WaveSource::kOutSources, Bind::Uav(waveSources) } },
					{ .when = r.wave });
				AddDispatch(a_builder, "wave-tiles", kSourcesShader, L"BuildWaveTiles", {}, WaveSource::kWords,
					{ { WaveSource::kLens, lens }, { WaveSource::kAdaptation, a_adaptation }, { WaveSource::kExposure, a_exposure }, { WaveSource::kDiffraction, diffraction },
						{ WaveSource::kMaxDensity, Bind::SrvArray(density) }, { WaveSource::kTileMapping, map }, { WaveSource::kRegions, Bind::Srv(regions) },
						{ WaveSource::kWaveSources, Bind::Srv(waveSources) }, { WaveSource::kOutTiles, Bind::Uav(waveTiles) },
						{ WaveSource::kDispatch, Bind::Uav(waveDispatch) }, { WaveSource::kWorkTiles, Bind::Uav(waveWorkTiles) } },
					{ .groups = { ((r.width + 15) / 16 + 7) / 8, ((r.height + 15) / 16 + 7) / 8, 1 }, .when = r.wave });
				a_builder.Dispatch({ .name = "wave-tail",
					.shader = { kTailShader, L"BuildWaveTail" },
					.bindings = { diffraction, Bind::Srv(waveSources), Bind::Srv(waveTiles), Bind::SrvArray(spectrum), Bind::Srv(waveWorkTiles), Bind::Srv(waveDispatch),
						Bind::UavArray(a_images.waveRadiance), Bind::Sampler(kSampler) },
					.when = r.wave,
					.arguments = waveDispatch });
			}

			/** @brief The ghost-wave cache, then the ghost jobs, planning, tracing, raster and resolve. */
			void BuildGhosts(Builder& a_builder, LensRun& r, const LensImages& a_images, const Bind& a_adaptation, const Bind& a_exposure)
			{
				// The ghost-wave cache: material, then for each of 11 samples the field, four transforms and the accumulation.
				r.ghostWaveLatch = a_builder.Latch<GhostWaveLatch>();
				r.ghostWaveCache = a_builder.When();
				constexpr uint32_t waveSize = PhysicalLensGhostWave::Size;
				const auto& scratch = a_images.scratch;
				const Image pupilMaterial{ material->Graph() };
				const auto cache = [&](std::string a_name, const wchar_t* a_entry, std::vector<Placed> a_entries, std::array<uint32_t, 3> a_groups, std::array<uint32_t, 3> a_stage = {}) {
					a_entries.push_back({ GhostWave::kConstants, Bind::Latch(r.ghostWaveLatch) });
					for (uint32_t i = 0; i < 3; ++i)
						a_entries.push_back({ GhostWave::kStage + i, Bind::Handle(a_stage[i]) });
					AddDispatch(a_builder, std::move(a_name), kGhostWaveShader, a_entry, {}, GhostWave::kWords, a_entries, { .groups = a_groups, .when = r.ghostWaveCache });
				};
				cache("ghost-material", L"BuildMaterial", { { GhostWave::kOutMaterial, Bind::Uav(pupilMaterial) } }, { waveSize / 8, waveSize / 8, 1 });
				for (uint32_t sample = 0; sample < 11; ++sample) {
					cache(std::format("ghost-field-{}", sample), L"BuildField",
						{ { GhostWave::kMaterial, Bind::Srv(pupilMaterial) }, { GhostWave::kOutField, Bind::UavArray(scratch[0]) } }, { waveSize / 8, waveSize / 8, 3 }, { sample });
					for (uint32_t pass = 0; pass < 4; ++pass)
						cache(std::format("ghost-transform-{}-{}", sample, pass), L"Transform",
							{ { GhostWave::kField, Bind::SrvArray(scratch[pass % 2]) }, { GhostWave::kOutField, Bind::UavArray(scratch[1 - pass % 2]) } }, { waveSize, 3, 1 },
							{ sample, pass >= 2 ? 1u : 0u, pass == 2 ? 1u : 0u });
					cache(std::format("ghost-accumulate-{}", sample), L"Accumulate",
						{ { GhostWave::kField, Bind::SrvArray(scratch[0]) }, { GhostWave::kAtlas, Bind::Uav(Image{ atlas->Graph() }.Mip(0)) } }, { waveSize / 8, waveSize / 8, 1 }, { sample });
				}
				r.mipGroups = a_builder.Latch<MipGroups>();
				const auto mipProgram = a_builder.Program(ComputeProgram::GenerateMips(false));
				a_builder.Add("ghost-mips", FrameAnchors::PassKind::Compute,
					[program = org::services::GenerateMipsProgram{ mipProgram, false }, texture = atlas->Graph(), latch = a_builder.LatchBlock(), offset = r.mipGroups.offset]() {
						return org::services::MakeGenerateMipsPass(program, texture, { latch, offset });
					});

				const auto lens = Bind::ConstantBuffer(lensBuffer);
				const auto lensSources = Bind::Srv(sources);
				const auto ghostPaths = Bind::SrvBuffer(paths);
				r.ghosts = a_builder.When();
				r.jobs = a_builder.Gate();
				r.planClear = a_builder.When();
				const auto flare = [&](std::string a_name, const char* a_source, const wchar_t* a_entry, const Defines& a_defines, std::vector<Placed> a_entries, ComputeDispatch a_dispatch) {
					a_entries.insert(a_entries.end(), { { Flare::kLens, lens }, { Flare::kSources, lensSources }, { Flare::kPaths, ghostPaths } });
					AddDispatch(a_builder, std::move(a_name), a_source, a_entry, a_defines, Flare::kWords, a_entries, std::move(a_dispatch));
				};
				// The counts are at a_offset of the ghost arguments.
				const auto counted = [&](uint32_t a_offset) { return ComputeDispatch{ .when = r.ghosts, .arguments = ghostArguments, .argumentsOffset = a_offset }; };
				flare("build-jobs", kFlareShader, L"BuildJobs", AreaDefines(), { { Flare::kOutJobs, Bind::Uav(jobs) }, { Flare::kArguments, Bind::Uav(ghostArguments) } }, { .gate = r.jobs });
				flare("plan-clear", kPlanningShader, L"ClearPlanStatus", {}, { { Flare::kPlanStatus, Bind::Uav(planStatus) } }, { .groups = { (kPlanCount + 63) / 64, 1, 1 }, .when = r.planClear });
				flare("request-plans", kPlanningShader, L"RequestPlans", {},
					{ { Flare::kPlanStatus, Bind::Uav(planStatus) }, { Flare::kArguments, Bind::Uav(planArguments) }, { Flare::kPlanRequests, Bind::Uav(planRequests) },
						{ Flare::kJobs, Bind::Srv(jobs) } },
					counted(32));
				flare("bake-plans", kPlanningShader, L"BakeRequestedPlans", {}, { { Flare::kRequestedPlans, Bind::Srv(planRequests) }, { Flare::kOutPlans, Bind::Uav(planTable) } },
					{ .when = r.ghosts, .arguments = planArguments });
				flare("expand-jobs", kPlanningShader, L"ExpandCachedJobs", {},
					{ { Flare::kOutJobs, Bind::Uav(jobs) }, { Flare::kOutPupils, Bind::Uav(pupils) }, { Flare::kPlans, Bind::Srv(planTable) } }, counted(32));
				flare("trace-beams", kBeamTraceShader, L"TraceBeams", PlanningDefines(),
					{ { Flare::kJobs, Bind::Srv(jobs) }, { Flare::kPupils, Bind::Srv(pupils) }, { Flare::kOutRays, Bind::Uav(rays) } }, counted(0));
				flare("shade-beams", kBeamTraceShader, L"ShadeBeams", AreaDefines(), { { Flare::kJobs, Bind::Srv(jobs) }, { Flare::kOutRays, Bind::Uav(rays) } }, counted(0));
				flare("reduce-ghosts", kFlareShader, L"ReduceGhosts", PlanningDefines(),
					{ { Flare::kRays, Bind::Srv(rays) }, { Flare::kJobs, Bind::Srv(jobs) }, { Flare::kOutBundles, Bind::Uav(bundles) }, { Flare::kAdaptation, a_adaptation },
						{ Flare::kExposure, a_exposure } },
					counted(48));

				// The raster: two bands into the ghost slices, blue and violet packed, then the three area layers.
				// beam.hlsl's push block, then its band and area layer.
				const auto draw = [&](std::string a_name, const wchar_t* a_entry, const Image& a_target,
									  std::optional<uint32_t> a_slice, uint32_t a_band, uint32_t a_layer, uint32_t a_offset) {
					a_builder.Draw({ .name = std::move(a_name),
						.shader = { kBeamShader, a_entry, AreaDefines() },
						.vertexEntry = L"VSMain",
						.blend = { .enable = true,
							.srcColor = rhi::BlendFactor::One,
							.dstColor = rhi::BlendFactor::One,
							.colorOp = rhi::BlendOp::Add,
							.srcAlpha = rhi::BlendFactor::One,
							.dstAlpha = rhi::BlendFactor::One,
							.alphaOp = rhi::BlendOp::Add },
						.bindings = { lens, ghostPaths, Bind::Srv(rays), lensSources, Bind::Srv(jobs), Bind::Srv(bundles), Bind::Srv(*atlas), Bind::Sampler(kSampler),
							Bind::Handle(a_band), Bind::Handle(a_layer), Bind::Unused(), Bind::Unused() },
						.target = a_target,
						.slice = a_slice,
						.load = a_layer && a_band ? rhi::LoadOp::Load : rhi::LoadOp::Clear,
						.when = r.ghosts,
						.arguments = ghostArguments,
						.argumentsOffset = a_offset });
				};
				draw("ghosts-red", L"PSMain", a_images.ghosts, 0, 0, 0, 12);
				draw("ghosts-green", L"PSMain", a_images.ghosts, 1, 1, 0, 12);
				draw("ghosts-blue", L"PSPackedViolet", a_images.blueViolet, std::nullopt, 2, 0, 12);
				for (uint32_t level = 0; level < 3; ++level)
					for (uint32_t band = 0; band < 3; ++band)
						draw(std::format("ghosts-area-{}-{}", level, band), L"PSArea", a_images.areaLayers[level], std::nullopt, band, level + 1, 64 + 20 * level);

				a_builder.Dispatch({ .name = "resolve",
					.shader = { kResolveShader, L"ResolveArea" },
					.bindings = { Bind::Srv(ghostArguments), Bind::Srv(a_images.blueViolet), Bind::Srv(a_images.areaLayers[0]), Bind::Srv(a_images.areaLayers[1]), Bind::Srv(a_images.areaLayers[2]),
						Bind::UavArray(a_images.ghosts), Bind::Uav(waveTiles), Bind::Sampler(kSampler) },
					.groups = { (r.ghostSize[0] + 7) / 8, (r.ghostSize[1] + 7) / 8, 1 },
					.when = r.ghosts });
			}

			void EnsureSession()
			{
				if (mapping)
					return;
				const GraphResources::Options persistent{ .lifetime = GraphResources::Lifetime::Persistent };
				const PhysicalLensImaging::CameraTableParameters table{};
				mapping = std::make_unique<GraphResources::Texture2D>(TextureDesc(table.width, table.height, 3, kMappingFormat), std::string(Published::kPhysicalLensMapping), persistent);
				focus = std::make_unique<GraphResources::Texture2D>(TextureDesc(1, 1, 1, kFocusFormat), "PostProcessing::PhysicalLens::Focus",
					GraphResources::Options{ .lifetime = GraphResources::Lifetime::History });
				constants = RenderGraph::MakeLatch("cs.pp.physical-lens.constants", kUploadBytes);
				imagingBuffer = MakeConstantBuffer(kImagingBytes, "PostProcessing::PhysicalLens::ReverseOptics");
				tableBuffer = MakeConstantBuffer(kTableBytes, "PostProcessing::PhysicalLens::MappingParameters");
				lensBuffer = MakeConstantBuffer(kLensBytes, "PostProcessing::PhysicalLens::Parameters");
				constexpr uint32_t sourceCount = PhysicalLens::SourceCount, perSource = PhysicalLensOptics::PathsPerSource;
				constexpr uint32_t rayCount = 6 * perSource * 3 * PhysicalLensOptics::Vertices;
				candidates = MakeStructured(PhysicalLens::CandidateCount, 32, "PostProcessing::PhysicalLens::Candidates");
				regions = MakeStructured(PhysicalLens::TileCount, 16, Published::kPhysicalLensWaveRegions);
				sources = MakeStructured(sourceCount, 32, "PostProcessing::PhysicalLens::Sources");
				waveKernel = MakeStructured(12, 16, Published::kPhysicalLensWaveKernel);
				waveSources = MakeStructured(sourceCount * 7, 16, Published::kPhysicalLensWaveSources);
				jobs = MakeStructured(sourceCount * perSource, 32, "PostProcessing::PhysicalLens::VisibleJobs");
				bundles = MakeStructured(sourceCount * perSource * 3, 32, "PostProcessing::PhysicalLens::Bundles");
				rays = MakeStructured(rayCount, 16, "PostProcessing::PhysicalLens::Rays");
				pupils = MakeStructured(sourceCount * perSource * PhysicalLensOptics::Grid, 8, "PostProcessing::PhysicalLens::PupilCoordinates");
				planTable = MakeStructured(kPlanCount * 6, 16, "PostProcessing::PhysicalLens::PlanningTable");
				planStatus = MakeStructured(kPlanCount, 4, "PostProcessing::PhysicalLens::PlanningValidity");
				planRequests = MakeStructured(4 * perSource, 4, "PostProcessing::PhysicalLens::PlanningRequests");
				waveDispatch = MakeRaw(16, "PostProcessing::PhysicalLens::DiffractionDispatch");
				ghostArguments = MakeRaw(128, "PostProcessing::PhysicalLens::IndirectArguments");
				planArguments = MakeRaw(16, "PostProcessing::PhysicalLens::PlanningDispatch");
				waveSpectrum = std::make_unique<GraphResources::Texture2D>(TextureDesc(512, 512, 3, DXGI_FORMAT_R32G32B32A32_FLOAT), "PostProcessing::PhysicalLens::WaveSpectrum", persistent);
				waveMax = std::make_unique<GraphResources::Texture2D>(TextureDesc(64, 64, 3, DXGI_FORMAT_R32_FLOAT, 7), "PostProcessing::PhysicalLens::WaveMaxDensity", persistent);
				atlas = std::make_unique<GraphResources::Texture2D>(TextureDesc(PhysicalLensGhostWave::Size, PhysicalLensGhostWave::Size, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, kAtlasMips),
					"PostProcessing::PhysicalLens::GhostWaveAtlas", persistent);
				material = std::make_unique<GraphResources::Texture2D>(TextureDesc(PhysicalLensGhostWave::Size, PhysicalLensGhostWave::Size, 1, DXGI_FORMAT_R32G32B32A32_FLOAT),
					"PostProcessing::PhysicalLens::GhostPupilMaterial", persistent);
				auto firstPaths = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, PhysicalLensOptics::MaxPaths,
					static_cast<uint32_t>(sizeof(PhysicalLensOptics::GhostPath)), false);
				firstPaths->SetName("PostProcessing::PhysicalLens::Paths");
				firstPaths->Materialize();
				paths = org::VersionedBuffer::Create(std::move(firstPaths));
			}

			/** @brief The newest focus readback since the last reset, in metres. */
			void TakeFocus()
			{
				std::uint32_t stamp = 0;
				const auto bytes = readback->Take(0, &stamp);
				if (bytes.size() < sizeof(float) || stamp < firstFocusStamp)
					return;
				float km = 0.f;
				std::memcpy(&km, bytes.data(), sizeof(km));
				const float metres = km * 1000.f;
				if (std::isfinite(metres) && metres > 0.f)
					resolvedFocusM = metres;
			}

			RenderGraph::Frame::Vars::Var<std::uint32_t> ghostsVariable;  // Derived.PostProcessing.PhysicalLens.ghosts: Intensity above zero
			float aspect = 16.f / 9.f;

			// The persistent resources, for the session. The tile buffers are the newest build's.
			std::unique_ptr<GraphResources::Texture2D> mapping;  // the image mapping, RGBA32F, 3 bands
			std::unique_ptr<GraphResources::Texture2D> focus;    // this effect's focus in km when DoF is not in the chain
			std::shared_ptr<org::LatchBlock> constants;          // the large blocks and the argument seeds, by run
			std::shared_ptr<org::Buffer> imagingBuffer, tableBuffer, lensBuffer;
			std::shared_ptr<org::Buffer> candidates, regions, sources, waveKernel, waveSources, jobs, bundles, rays, pupils;
			std::shared_ptr<org::Buffer> planTable, planStatus, planRequests, waveDispatch, ghostArguments, planArguments, waveTiles, waveWorkTiles;
			uint32_t tileCount = 0;
			std::unique_ptr<GraphResources::Texture2D> waveSpectrum, waveMax, atlas, material;
			// A changed model is a new version, uploaded off the render thread and adopted with every stage that declares the buffer.
			std::shared_ptr<org::VersionedBuffer> paths;
			std::uint64_t stagedPaths = 0;

			std::shared_ptr<org::RunReadback> readback;  // kept across builds
			// Whether the last submitted run eased this effect's own focus. After one with DoF's focus, or none, it starts at its target.
			bool ranOwnFocus = false, pendingOwnFocus = false;
			std::uint32_t firstFocusStamp = 0;                               // the stamp of the last reset's run
			RenderGraph::Frame::TemporalHistory focusHistory, ghostHistory;  // the resolved focus and the traced beams
			std::shared_ptr<const void> beamModel;                           // the paths snapshot the beams last traced, held so that another cannot take its address
			float resolvedFocusM = 10.f;
			bool lastMapped = false, lastConfigured = true;  // for the log line when either changes

			// The caches, shared by every build, and the shaders they were made with.
			std::uint64_t bakedGeneration = 0;
			RenderGraph::Frame::KeyedBake<std::array<std::byte, kImagingBytes + kTableBytes>> mappingBake{ "the lens mapping" };
			RenderGraph::Frame::KeyedBake<std::array<std::byte, sizeof(PhysicalLensImaging::DiffractionParameters)>, unsigned, float, float> waveBake{ "the lens starburst" };
			RenderGraph::Frame::KeyedBake<std::array<float, 4>, std::array<float, 4>> ghostWaveBake{ "the lens ghost diffraction" };
			// By the ghost paths' snapshot, held so that another cannot take its address, and the sensor.
			RenderGraph::Frame::KeyedBake<std::shared_ptr<const void>, float, float> planBake{ "the lens ghost plans" };
		};
	}

	std::unique_ptr<Effect> MakePhysicalLens() { return std::make_unique<PhysicalLensEffect>(); }
}
