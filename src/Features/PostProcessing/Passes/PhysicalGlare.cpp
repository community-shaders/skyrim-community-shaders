
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/PhysicalGlare.h"
#include "Globals.h"
#include "RenderGraph/Frame/KeyedBake.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/Publication.h"

#include <algorithm>
#include <array>
#include <format>

namespace PostChain
{
	namespace
	{
		constexpr DXGI_FORMAT kComplexFormat = DXGI_FORMAT_R32G32_FLOAT;
		constexpr DXGI_FORMAT kPackedFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
		constexpr const char* kChannels[3] = { "R", "G", "B" };

		/** @brief The PSF then starts from the tear-film pass and is made every frame. */
		bool TearFilmAnimated(const PhysicalGlare::Settings& a_effective) { return a_effective.ApertureMode == 1 && a_effective.TearFilmStrength > 0.f; }

		/** @brief The pipeline's instance now, since PostProcessing::SetupResources makes new ones. */
		PhysicalGlare& Live()
		{
			return *globals::features::postProcessing.GetPipelineFeature<PhysicalGlare>(PostProcessing::FeaturePipelineIndex::PhysicalGlare);
		}

		using GlareBake = RenderGraph::Frame::KeyedBake<std::array<std::byte, sizeof(PhysicalGlare::GlareCB)>>;

		/** @brief One build's latch regions, sizes and bakes. */
		class PhysicalGlareRun final : public Run
		{
		public:
			struct Regions
			{
				LatchRegion<PhysicalGlare::GlareCB> constants, apertureConstants;
				Condition aperture, psf;
				uint fftSize = PhysicalGlare::FFT_MIN;
				float width = 0.f, height = 0.f;
			};

			PhysicalGlareRun(const Regions& a_regions, const RenderGraph::Frame::DeclaredTexture2D& a_aperture,
				std::span<const RenderGraph::Frame::DeclaredTexture2D> a_psf) :
				regions(a_regions)
			{
				apertureBake.Output(a_aperture);
				for (const auto& texture : a_psf)
					psfBake.Output(texture);
			}

			void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) override
			{
				auto& glare = static_cast<PhysicalGlare&>(a_feature);
				const auto effective = glare.GetEffectiveSettings();
				const float deltaTime = Snapshot::VisualDelta();
				// The tear film's clock runs while it animates.
				if (TearFilmAnimated(effective))
					glare.tearFilmTimeAccum += deltaTime;
				const auto data = glare.BuildConstants(effective, deltaTime, regions.fftSize, regions.width, regions.height);
				a_commit.Write(regions.constants, data);
				// The static aperture leaves out the tear film, which has its own pass.
				auto apertureData = data;
				apertureData.TearFilmStrength = 0.f;
				a_commit.Write(regions.apertureConstants, apertureData);

				// The bakes read all but the scene passes' own constants. While the tear film animates, its time makes the PSF again every frame.
				auto psfKey = data;
				psfKey.Threshold = psfKey.Intensity = psfKey.AdaptSpeed = psfKey.DeltaTime = psfKey.PaddingRatio = 0.f;
				auto apertureKey = psfKey;
				apertureKey.TearFilmStrength = apertureKey.TearFilmTime = 0.f;
				const bool aperture = apertureBake.Due(BytesOf(apertureKey));
				if (aperture) {
					a_commit.Open(regions.aperture);
					apertureBake.Take();
				}
				if (psfBake.Due(BytesOf(psfKey)) || aperture) {
					a_commit.Open(regions.psf);
					psfBake.Take();
				}
			}

		private:
			Regions regions;
			GlareBake apertureBake{ "the glare aperture" }, psfBake{ "the glare PSF" };
		};

		/**
		* @brief The aperture and PSF spectrum are persistent and remade through gated passes when their settings change, and by each build. The
		* glare is a published side output for Composite.
		*/
		class PhysicalGlareEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies& a_dependencies) override
			{
				using namespace RenderGraph::Frame;
				auto& glare = static_cast<PhysicalGlare&>(a_feature);
				a_dependencies.push_back(DependencyOf(glare.settings.FFTResolution));
				a_dependencies.push_back(DependencyOf(glare.settings.ApertureMode));

				// One texel while the effect is off, so it holds no memory then.
				const auto desc = [](const Inputs& a_in) {
					const uint size = PhysicalGlare::NormaliseFFTResolution(a_in.Get(Live().settings.FFTResolution));
					return CD3D11_TEXTURE2D_DESC(kComplexFormat, size, size, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
				};
				const auto dependencies = DependsOn(glare.settings.FFTResolution);
				const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::Persistent };
				apertureBase = DeclareTexture2D("PostProcessing::PhysicalGlare::ApertureBase", dependencies, desc, options, ExistsWhen(glare.enabled));
				for (int channel = 0; channel < 3; ++channel)
					psfSpectrum[channel] =
						DeclareTexture2D(std::format("PostProcessing::PhysicalGlare::PSF_FFT_{}", kChannels[channel]), dependencies, desc, options, ExistsWhen(glare.enabled));
			}

			void Key(const RenderGraph::Frame::Inputs& a_values, const PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_key) override
			{
				const auto& glare = static_cast<const PhysicalGlare&>(a_feature);
				// The FFT size, and pupil mode (the tear film's pass needs it).
				a_key.push_back(PhysicalGlare::NormaliseFFTResolution(a_values.Get(glare.settings.FFTResolution)));
				a_key.push_back(a_values.Get(glare.settings.ApertureMode) == 1 ? 1u : 0u);
			}

			void Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_observed) override
			{
				auto& glare = static_cast<PhysicalGlare&>(a_feature);
				// The tear film's strength is no variable yet.
				a_observed.push_back(glare.GetEffectiveSettings().TearFilmStrength > 0.f ? 1u : 0u);
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				const uint size = static_cast<uint>(a_inputs.key[0]);
				const bool tearFilm = TearFilm(a_inputs);
				const auto& shape = a_builder.GetShape();

				a_builder.Register(*apertureBase);
				for (const auto& texture : psfSpectrum)
					a_builder.Register(*texture);

				// The FFT ping-pong pair per channel, the packed result, and the output.
				Image work[3][2];
				for (int channel = 0; channel < 3; ++channel)
					for (int side = 0; side < 2; ++side)
						work[channel][side] = a_builder.CreateImage(std::format("PostProcessing::PhysicalGlare::FFT{}{}", kChannels[channel], side), kComplexFormat,
							D3D11_BIND_UNORDERED_ACCESS, size, size);
				const auto packed = a_builder.CreateImage("PostProcessing::PhysicalGlare::Packed", kPackedFormat, D3D11_BIND_UNORDERED_ACCESS, size, size);
				const auto output = a_builder.CreateImage(Published::kGlare, shape.mainCopyFormat, D3D11_BIND_UNORDERED_ACCESS);

				PhysicalGlareRun::Regions regions;
				regions.constants = a_builder.Latch<PhysicalGlare::GlareCB>();
				regions.apertureConstants = a_builder.Latch<PhysicalGlare::GlareCB>();
				regions.aperture = a_builder.When();
				regions.psf = a_builder.When();
				regions.fftSize = size;
				regions.width = static_cast<float>(shape.width);
				regions.height = static_cast<float>(shape.height);
				const uint groups = (size + 7) >> 3;

				const auto glareLatch = Bind::Latch(regions.constants);
				const auto shader = [](const char* a_file, const wchar_t* a_entry) { return Shader{ std::format("PostProcessing/PhysicalGlare/{}.cs.hlsl", a_file), a_entry }; };
				struct Fft
				{
					const char *axis, *direction;
				};
				constexpr Fft rowForward{ "ROW_PASS", "FORWARD" }, colForward{ "COL_PASS", "FORWARD" }, rowInverse{ "ROW_PASS", "INVERSE" }, colInverse{ "COL_PASS", "INVERSE" };
				const auto dispatchFft = [&](std::string a_name, Fft a_fft, const auto& a_input, const auto& a_output, bool a_psf) {
					auto fft = shader("fft", L"CS_FFT");
					fft.defines = { { a_fft.axis, "" }, { a_fft.direction, "" }, { "FFT_SIZE", std::to_string(size) } };
					a_builder.Dispatch({ .name = std::move(a_name),
						.shader = std::move(fft),
						.bindings = { Bind::Srv(a_input), Bind::Uav(a_output) },
						.groups = { size, 1, 1 },
						.when = a_psf ? regions.psf : Condition{} });
				};

				// The PSF: static aperture, tear film, FFT, chromatic blur, then each channel's FFT into the spectrum.
				a_builder.Dispatch({ .name = "aperture",
					.shader = shader("aperture", L"CS_Aperture"),
					.bindings = { Bind::Uav(*apertureBase), Bind::Latch(regions.apertureConstants) },
					.groups = { groups, groups, 1 },
					.when = regions.aperture });
				if (tearFilm) {
					a_builder.Dispatch({ .name = "tear-film",
						.shader = shader("tearfilm", L"CS_TearFilm"),
						.bindings = { Bind::Srv(*apertureBase), Bind::Uav(work[0][0]), glareLatch },
						.groups = { groups, groups, 1 },
						.when = regions.psf });
					dispatchFft("psf-aperture-row", rowForward, work[0][0], work[0][1], true);
				} else {
					dispatchFft("psf-aperture-row", rowForward, *apertureBase, work[0][1], true);
				}
				dispatchFft("psf-aperture-col", colForward, work[0][1], work[0][0], true);
				a_builder.Dispatch({ .name = "psf",
					.shader = shader("psf", L"CS_ChromaticBlur"),
					.bindings = { Bind::Srv(work[0][0]), Bind::Uav(work[0][1]), Bind::Uav(work[1][1]), Bind::Uav(work[2][1]), Bind::Sampler(ShaderBindings::SamplerPreset::LinearWrap), glareLatch },
					.groups = { groups, groups, 1 },
					.when = regions.psf });
				for (int channel = 0; channel < 3; ++channel) {
					dispatchFft(std::format("psf-row-{}", kChannels[channel]), rowForward, work[channel][1], work[channel][0], true);
					dispatchFft(std::format("psf-col-{}", kChannels[channel]), colForward, work[channel][0], *psfSpectrum[channel], true);
				}

				// The glare: threshold, forward FFT, multiply by the PSF, inverse FFT, pack, composite.
				a_builder.Dispatch({ .name = "threshold",
					.shader = shader("threshold", L"CS_Threshold"),
					.bindings = { Bind::Shared(), Bind::Srv(a_builder.Current()), Bind::Uav(work[0][0]), Bind::Uav(work[1][0]), Bind::Uav(work[2][0]), glareLatch },
					.groups = { groups, groups, 1 } });
				for (int channel = 0; channel < 3; ++channel) {
					dispatchFft(std::format("row-{}", kChannels[channel]), rowForward, work[channel][0], work[channel][1], false);
					dispatchFft(std::format("col-{}", kChannels[channel]), colForward, work[channel][1], work[channel][0], false);
				}
				a_builder.Dispatch({ .name = "multiply",
					.shader = shader("multiply", L"CS_Multiply"),
					.bindings = { Bind::Srv(work[0][0]), Bind::Srv(*psfSpectrum[0]), Bind::Srv(work[1][0]), Bind::Srv(*psfSpectrum[1]), Bind::Srv(work[2][0]),
						Bind::Srv(*psfSpectrum[2]), Bind::Uav(work[0][1]), Bind::Uav(work[1][1]), Bind::Uav(work[2][1]), glareLatch },
					.groups = { groups, groups, 1 } });
				for (int channel = 0; channel < 3; ++channel) {
					dispatchFft(std::format("inverse-row-{}", kChannels[channel]), rowInverse, work[channel][1], work[channel][0], false);
					dispatchFft(std::format("inverse-col-{}", kChannels[channel]), colInverse, work[channel][0], work[channel][1], false);
				}
				a_builder.Dispatch({ .name = "pack",
					.shader = shader("pack", L"CS_Pack"),
					.bindings = { Bind::Srv(work[0][1]), Bind::Srv(work[1][1]), Bind::Srv(work[2][1]), Bind::Uav(packed) },
					.groups = { groups, groups, 1 } });
				a_builder.Dispatch({ .name = "composite",
					.shader = shader("composite", L"CS_Composite"),
					.bindings = { Bind::Shared(), Bind::Srv(a_builder.Current()), Bind::Srv(packed), Bind::Uav(output), glareLatch },
					.groups = { (shape.width + 7) >> 3, (shape.height + 7) >> 3, 1 } });
				a_builder.Publish(Published::kGlare, output);
				return std::make_shared<PhysicalGlareRun>(regions, apertureBase, psfSpectrum);
			}

		private:
			/** @brief Whether the build has the tear film's pass: pupil mode (Key), and the strength Update observed. */
			static bool TearFilm(const EffectInputs& a_inputs) { return a_inputs.key[1] != 0 && a_inputs.observed[0] != 0; }

			// Declared once, for every build.
			RenderGraph::Frame::DeclaredTexture2D apertureBase;
			std::array<RenderGraph::Frame::DeclaredTexture2D, 3> psfSpectrum;
		};
	}

	std::unique_ptr<Effect> MakePhysicalGlare() { return std::make_unique<PhysicalGlareEffect>(); }
}
