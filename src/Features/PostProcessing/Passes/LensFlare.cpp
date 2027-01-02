
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/LensFlare.h"
#include "Globals.h"
#include "RenderGraph/Frame/KeyedBake.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"

#include <algorithm>
#include <array>
#include <format>

namespace PostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/LensFlare/lensflare.cs.hlsl";
		constexpr const char* kFFTShader = "PostProcessing/LensFlare/lensflare_fft.cs.hlsl";
		constexpr DXGI_FORMAT kColorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // the threshold, ghost and blur images
		constexpr DXGI_FORMAT kComplexFormat = DXGI_FORMAT_R32G32_FLOAT;      // the FFT textures

		using CB = LensFlare::LensFlareCB;

		constexpr std::uint32_t Tiles(std::uint32_t a_size) { return (a_size + 7) >> 3; }

		/** @brief The pipeline's instance now, since PostProcessing::SetupResources makes new ones. */
		LensFlare& Live() { return *globals::features::postProcessing.GetPipelineFeature<LensFlare>(PostProcessing::FeaturePipelineIndex::LensFlare); }

		bool FFTMode(int a_ghostMode)
		{
			const auto mode = static_cast<LensFlare::GhostMode>(a_ghostMode);
			return mode == LensFlare::GhostMode::Quality || mode == LensFlare::GhostMode::Ultra;
		}

		/** @brief What one build's passes were made for. */
		struct PassShape
		{
			LensFlare::GhostMode mode{};  // the setting may be newer until the next build runs
			bool fft = false;
			std::uint32_t fftSize = 0;     // FFT path: N
			std::uint32_t groups = 0;      // FFT path: kernel groups
			std::uint32_t blurPasses = 0;  // Fast path: Kawase down and up pairs
		};

		/** @brief One kernel group of one build: its latch copy and the bake of its spectrum. */
		struct Kernel
		{
			LatchRegion<CB> constants;
			Condition bakes;
			std::unique_ptr<RenderGraph::Frame::KeyedBake<float, float, float, int>> bake;  // by scale, aperture size, rotation and blades
		};

		/** @brief The constants for a dispatch that reads and writes these sizes. */
		CB Sized(CB a_data, std::uint32_t a_outWidth, std::uint32_t a_outHeight, std::uint32_t a_inWidth, std::uint32_t a_inHeight)
		{
			a_data.OutputWidth = static_cast<float>(a_outWidth);
			a_data.OutputHeight = static_cast<float>(a_outHeight);
			a_data.InputWidth = static_cast<float>(a_inWidth);
			a_data.InputHeight = static_cast<float>(a_inHeight);
			return a_data;
		}

		/** @brief One build's latch regions, sizes and kernels. A new build bakes its kernels again. */
		class LensFlareRun final : public Run
		{
		public:
			PassShape shape;
			std::uint32_t fullWidth = 1, fullHeight = 1, halfWidth = 1, halfHeight = 1, quarterWidth = 1, quarterHeight = 1;
			LatchRegion<CB> thresholdConstants, ghostConstants, downConstants, upConstants;
			std::vector<Kernel> kernels;

			void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) override
			{
				auto& flare = static_cast<LensFlare&>(a_feature);
				const CB data = flare.BuildConstants(fullWidth, fullHeight, shape.mode);
				a_commit.Write(thresholdConstants, Sized(data, halfWidth, halfHeight, fullWidth, fullHeight));
				if (!shape.fft) {
					a_commit.Write(ghostConstants, Sized(data, halfWidth, halfHeight, halfWidth, halfHeight));
					a_commit.Write(downConstants, Sized(data, quarterWidth, quarterHeight, halfWidth, halfHeight));
					a_commit.Write(upConstants, Sized(data, halfWidth, halfHeight, quarterWidth, quarterHeight));
					return;
				}

				// The halo is in the first group only.
				const auto groups = flare.KernelGroups(data.ActiveGhostMask, shape.mode);
				const std::uint32_t n = shape.fftSize;
				for (std::size_t i = 0; i < kernels.size(); ++i) {
					auto& kernel = kernels[i];
					CB group = Sized(data, halfWidth, halfHeight, n, n);
					group.FFTResolution = n;
					// The observed words hold the group count, so groups has an entry for every kernel.
					if (i < groups.size()) {
						group.KernelScale = groups[i].kernelScale;
						group.ActiveGhostMask = groups[i].ghostMask;
					} else {
						group.ActiveGhostMask = 0;
					}
					if (i > 0)
						group.HaloStrength = 0.f;
					a_commit.Write(kernel.constants, group);

					if (kernel.bake->Due(group.KernelScale, group.ApertureSize, group.ApertureRotation, group.ApertureBlades)) {
						a_commit.Open(kernel.bakes);
						kernel.bake->Take();
					}
				}
			}
		};

		/**
		* @brief Every pass has its own latch copy of LensFlareCB, since the sizes and masks differ between them. The kernel spectra are
		* persistent, and each build bakes them again.
		*/
		class LensFlareEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies& a_dependencies) override
			{
				using namespace RenderGraph::Frame;
				auto& flare = static_cast<LensFlare&>(a_feature);
				a_dependencies.push_back(DependencyOf(flare.settings.FFTResolution));
				a_dependencies.push_back(DependencyOf(flare.settings.GhostModeInt));

				// The group count is no variable yet, so every group a mode can use is declared: the first in both FFT modes, the
				// rest in Ultra only. One texel otherwise, and while the effect is off.
				const auto dependencies = DependsOn(flare.settings.FFTResolution);
				for (int i = 0; i < LensFlare::MAX_KERNEL_GROUPS; ++i) {
					const auto used = ExistsWhen(DependsOn(flare.settings.GhostModeInt, flare.enabled), [i](const Inputs& a_in) {
						const auto& live = Live();
						const int mode = a_in.Get(live.settings.GhostModeInt);
						return a_in.Get(live.enabled) && FFTMode(mode) && (i == 0 || static_cast<LensFlare::GhostMode>(mode) == LensFlare::GhostMode::Ultra);
					});
					spectra[static_cast<std::size_t>(i)] = DeclareTexture2D(std::format("PostProcessing::LensFlare::BokehFFT{}", i), dependencies, [](const Inputs& a_in) {
							const UINT size = LensFlare::NormaliseFFTResolution(a_in.Get(Live().settings.FFTResolution));
							return CD3D11_TEXTURE2D_DESC(kComplexFormat, size, size, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS); }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent }, used);
				}
			}

			void Key(const RenderGraph::Frame::Inputs& a_values, const PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_key) override
			{
				const auto& flare = static_cast<const LensFlare&>(a_feature);
				const int mode = a_values.Get(flare.settings.GhostModeInt);
				a_key.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(mode)));
				// The FFT size matters on the FFT path only.
				a_key.push_back(FFTMode(mode) ? LensFlare::NormaliseFFTResolution(a_values.Get(flare.settings.FFTResolution)) : 0u);
			}

			void Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_observed) override
			{
				auto& flare = static_cast<LensFlare&>(a_feature);
				// Disable Ghosts: the graph builds no flare, so Composite sees it off.
				// Disable Threshold is a constant (BuildConstants). A debug switch is no variable, so it is observed.
				a_observed.push_back(flare.debugsettings.disableGhosts ? 1u : 0u);
				// The ghosts and the debug blur are not frame variables.
				a_observed.push_back(LiveGroups(flare));
				a_observed.push_back(LiveBlurPasses(flare));
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				// A debug switch builds no passes and publishes nothing.
				if (a_inputs.observed[0])
					return MakeRun([](const CommitContext&, PostProcessFeature&) {});
				auto run = std::make_shared<LensFlareRun>();
				run->shape = ShapeFor(a_inputs);
				const auto& shape = run->shape;
				run->fullWidth = a_builder.GetShape().width;
				run->fullHeight = a_builder.GetShape().height;
				run->halfWidth = (std::max)(run->fullWidth / 2, 1u);
				run->halfHeight = (std::max)(run->fullHeight / 2, 1u);
				run->quarterWidth = (std::max)(run->fullWidth / 4, 1u);
				run->quarterHeight = (std::max)(run->fullHeight / 4, 1u);

				constexpr UINT uav = D3D11_BIND_UNORDERED_ACCESS;
				const auto threshold = a_builder.CreateImage("PostProcessing::LensFlare::Threshold", kColorFormat, uav, run->halfWidth, run->halfHeight);
				const auto ghostHalo = a_builder.CreateImage("PostProcessing::LensFlare::GhostHalo", kColorFormat, uav, run->halfWidth, run->halfHeight);
				run->thresholdConstants = a_builder.Latch<CB>();
				a_builder.Dispatch({ .name = "threshold",
					.shader = { kShader, L"CSThreshold" },
					.bindings = FlareBindings(Bind::Srv(a_builder.Current()), Bind::Uav(threshold), run->thresholdConstants),
					.groups = { Tiles(run->halfWidth), Tiles(run->halfHeight), 1 } });

				if (shape.fft)
					BuildFFT(a_builder, *run, threshold, ghostHalo);
				else
					BuildFast(a_builder, *run, threshold, ghostHalo);

				a_builder.Publish(Published::kLensFlareOutput, ghostHalo);
				return run;
			}

		private:
			static PassShape ShapeFor(const EffectInputs& a_inputs)
			{
				PassShape shape;
				const int mode = static_cast<int>(static_cast<std::uint32_t>(a_inputs.key[0]));
				shape.mode = static_cast<LensFlare::GhostMode>(mode);
				shape.fft = FFTMode(mode);
				if (shape.fft) {
					shape.fftSize = static_cast<std::uint32_t>(a_inputs.key[1]);
					// Quality has one group. Ultra's count is observed by Update.
					shape.groups = shape.mode == LensFlare::GhostMode::Ultra ? static_cast<std::uint32_t>(a_inputs.observed[1]) : 1u;
				} else {
					shape.blurPasses = static_cast<std::uint32_t>(a_inputs.observed[2]);
				}
				return shape;
			}

			/** @brief The kernel groups the live ghosts ask for, at least one and at most MAX_KERNEL_GROUPS. */
			static std::uint32_t LiveGroups(const LensFlare& a_flare)
			{
				// The size does not change the ghost mask.
				const auto mode = static_cast<LensFlare::GhostMode>(a_flare.settings.GhostModeInt.Get());
				const auto groups = a_flare.KernelGroups(a_flare.BuildConstants(1, 1, mode).ActiveGhostMask, mode).size();
				return static_cast<std::uint32_t>(std::clamp<std::size_t>(groups, 1, LensFlare::MAX_KERNEL_GROUPS));
			}

			/** @brief The Fast path's Kawase down and up pairs. */
			static std::uint32_t LiveBlurPasses(const LensFlare& a_flare)
			{
				if (a_flare.debugsettings.disableBlur)
					return 0;
				// The debug slider's range.
				return static_cast<std::uint32_t>(std::clamp(a_flare.debugsettings.blurIterations, 0, 4));
			}

			static std::vector<Bind> FlareBindings(Bind a_input, Bind a_output, const LatchRegion<CB>& a_constants)
			{
				return { Bind::Shared(), std::move(a_input), Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp), Bind::Sampler(ShaderBindings::SamplerPreset::LinearBorder),
					std::move(a_output), Bind::Latch(a_constants) };
			}

			/** @brief Entries left out are unused by that entry point. */
			static std::vector<Bind> FFTBindings(const LatchRegion<CB>& a_constants, Bind a_input, Bind a_complexA, Bind a_complexB, Bind a_complexOut,
				Bind a_colorOut)
			{
				return { std::move(a_input), Bind::Unused(), Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp), Bind::Sampler(ShaderBindings::SamplerPreset::LinearBorder), std::move(a_complexA),
					std::move(a_complexB), std::move(a_complexOut), std::move(a_colorOut), Bind::Latch(a_constants) };
			}

			/** @brief Ghosts and halo, then Kawase blurs through a quarter-resolution image. */
			void BuildFast(Builder& a_builder, LensFlareRun& a_run, const Image& a_threshold, const Image& a_ghostHalo)
			{
				a_run.ghostConstants = a_builder.Latch<CB>();
				a_run.downConstants = a_builder.Latch<CB>();
				a_run.upConstants = a_builder.Latch<CB>();
				a_builder.Dispatch({ .name = "ghost-halo",
					.shader = { kShader, L"CSGhostHalo" },
					.bindings = FlareBindings(Bind::Srv(a_threshold), Bind::Uav(a_ghostHalo), a_run.ghostConstants),
					.groups = { Tiles(a_run.halfWidth), Tiles(a_run.halfHeight), 1 } });
				if (a_run.shape.blurPasses == 0)
					return;
				const auto blur = a_builder.CreateImage("PostProcessing::LensFlare::BlurTemp", kColorFormat, D3D11_BIND_UNORDERED_ACCESS, a_run.quarterWidth, a_run.quarterHeight);
				for (std::uint32_t pass = 0; pass < a_run.shape.blurPasses; ++pass) {
					a_builder.Dispatch({ .name = std::format("blur-down-{}", pass),
						.shader = { kShader, L"CSFlareDown" },
						.bindings = FlareBindings(Bind::Srv(a_ghostHalo), Bind::Uav(blur), a_run.downConstants),
						.groups = { Tiles(a_run.quarterWidth), Tiles(a_run.quarterHeight), 1 } });
					a_builder.Dispatch({ .name = std::format("blur-up-{}", pass),
						.shader = { kShader, L"CSFlareUp" },
						.bindings = FlareBindings(Bind::Srv(blur), Bind::Uav(a_ghostHalo), a_run.upConstants),
						.groups = { Tiles(a_run.halfWidth), Tiles(a_run.halfHeight), 1 } });
				}
			}

			/** @brief The scene's spectrum once, then per kernel group the convolution and compose. */
			void BuildFFT(Builder& a_builder, LensFlareRun& a_run, const Image& a_threshold, const Image& a_ghostHalo)
			{
				const std::uint32_t n = a_run.shape.fftSize;
				const auto transform = [n](const char* a_axis, const char* a_direction) {
					return Shader{ kFFTShader, L"CS_FFT", { { a_axis, "" }, { a_direction, "" }, { "FFT_SIZE", std::to_string(n) } } };
				};
				const auto rowForward = transform("ROW_PASS", "FORWARD"), colForward = transform("COL_PASS", "FORWARD");
				const auto rowInverse = transform("ROW_PASS", "INVERSE"), colInverse = transform("COL_PASS", "INVERSE");

				constexpr UINT uav = D3D11_BIND_UNORDERED_ACCESS;
				const auto fftA = a_builder.CreateImage("PostProcessing::LensFlare::FFT0", kComplexFormat, uav, n, n);
				const auto fftB = a_builder.CreateImage("PostProcessing::LensFlare::FFT1", kComplexFormat, uav, n, n);
				const auto scene = a_builder.CreateImage("PostProcessing::LensFlare::SceneFFT", kComplexFormat, uav, n, n);

				auto& kernels = a_run.kernels;
				kernels.resize(a_run.shape.groups);
				for (std::size_t i = 0; i < kernels.size(); ++i) {
					auto& kernel = kernels[i];
					a_builder.Register(*spectra[i]);
					kernel.bake = std::make_unique<RenderGraph::Frame::KeyedBake<float, float, float, int>>(std::format("lens flare kernel {}", i));
					kernel.bake->Output(spectra[i]);
					kernel.constants = a_builder.Latch<CB>();
					kernel.bakes = a_builder.When();
				}

				const auto none = Bind::Unused();
				const std::array<std::uint32_t, 3> tiles{ Tiles(n), Tiles(n), 1 };
				const std::array<std::uint32_t, 3> lines{ n, 1, 1 };
				const auto& first = kernels.front().constants;
				a_builder.Dispatch({ .name = "fft-threshold", .shader = { kFFTShader, L"CSFFTThreshold" }, .bindings = FFTBindings(first, Bind::Srv(a_threshold), none, none, Bind::Uav(fftA), none), .groups = tiles });
				a_builder.Dispatch({ .name = "scene-rows", .shader = rowForward, .bindings = FFTBindings(first, none, Bind::Srv(fftA), none, Bind::Uav(fftB), none), .groups = lines });
				a_builder.Dispatch({ .name = "scene-columns", .shader = colForward, .bindings = FFTBindings(first, none, Bind::Srv(fftB), none, Bind::Uav(scene), none), .groups = lines });

				for (std::size_t i = 0; i < kernels.size(); ++i) {
					const auto& kernel = kernels[i];
					const auto& spectrum = *spectra[i];
					const auto step = [i](const char* a_name) { return std::format("group{}-{}", i, a_name); };
					a_builder.Dispatch({ .name = step("bokeh"), .shader = { kFFTShader, L"CSBokehPrepare" }, .bindings = FFTBindings(kernel.constants, none, none, none, Bind::Uav(fftA), none), .groups = tiles, .when = kernel.bakes });
					a_builder.Dispatch({ .name = step("bokeh-rows"), .shader = rowForward, .bindings = FFTBindings(kernel.constants, none, Bind::Srv(fftA), none, Bind::Uav(fftB), none), .groups = lines, .when = kernel.bakes });
					a_builder.Dispatch({ .name = step("bokeh-columns"), .shader = colForward, .bindings = FFTBindings(kernel.constants, none, Bind::Srv(fftB), none, Bind::Uav(spectrum), none), .groups = lines, .when = kernel.bakes });
					a_builder.Dispatch({ .name = step("multiply"), .shader = { kFFTShader, L"CS_Multiply" }, .bindings = FFTBindings(kernel.constants, none, Bind::Srv(scene), Bind::Srv(spectrum), Bind::Uav(fftB), none), .groups = tiles });
					a_builder.Dispatch({ .name = step("inverse-rows"), .shader = rowInverse, .bindings = FFTBindings(kernel.constants, none, Bind::Srv(fftB), none, Bind::Uav(fftA), none), .groups = lines });
					a_builder.Dispatch({ .name = step("inverse-columns"), .shader = colInverse, .bindings = FFTBindings(kernel.constants, none, Bind::Srv(fftA), none, Bind::Uav(fftB), none), .groups = lines });
					// The first group writes the image, the others add to it.
					a_builder.Dispatch({ .name = step("compose"), .shader = { kFFTShader, L"CSFFTGhostCompose", i == 0 ? Defines{ { "FIRST_GROUP", "" } } : Defines{} }, .bindings = FFTBindings(kernel.constants, Bind::Srv(fftB), none, none, none, Bind::Uav(a_ghostHalo)), .groups = { Tiles(a_run.halfWidth), Tiles(a_run.halfHeight), 1 } });
				}
			}

			// Declared once. A build uses the first of them, one per kernel group.
			std::array<RenderGraph::Frame::DeclaredTexture2D, LensFlare::MAX_KERNEL_GROUPS> spectra;
		};
	}

	std::unique_ptr<Effect> MakeLensFlare() { return std::make_unique<LensFlareEffect>(); }
}
