
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing/ColorGrading.h"
#include "Features/PostProcessing/Composite.h"
#include "Features/PostProcessing/HistogramAutoExposure.h"
#include "Features/PostProcessing/LocalExposure.h"
#include "Features/PostProcessing/PhysicalLens.h"
#include "Globals.h"
#include "RenderGraph/ShaderBindings.h"

namespace PostChain
{
	namespace
	{
		class CompositeRun final : public Run
		{
		public:
			void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) override
			{
				if (!drawn)
					return;
				auto& composite = static_cast<Composite&>(a_feature);
				bool physicalFlare = false, physicalLens = false;
				if (hasPhysical) {
					// The lens committed this frame before Composite, in chain order.
					const auto* lens = composite.owner->GetPipelineFeature<PhysicalLens>(PostProcessing::FeaturePipelineIndex::PhysicalLens);
					physicalFlare = lens->compositeReads.flare;
					physicalLens = lens->compositeReads.cameraMap;
				}
				auto data = composite.Constants(size, hasBloom, hasFlare, physicalFlare, physicalLens);
				if (hasFlare) {
					data.FlareSize[0] = flareSize.x;
					data.FlareSize[1] = flareSize.y;
				}
				a_commit.Write(constants, data);
				// The chain's output copy would convert as this, with no grading and the exposure resolved here.
				if (conversion)
					a_commit.Write(*conversion, composite.owner->OutputConversion(false, true));
			}

			LatchRegion<Composite::CompositeCB> constants;
			std::optional<LatchRegion<PostProcessing::CopyCB>> conversion;  // Fusion::Converted
			float2 size;
			float2 flareSize;
			bool hasBloom = false;
			bool hasFlare = false;
			bool hasPhysical = false;
			bool drawn = false;
		};

		/**
		* @brief Leaves out a contributor whose outputs are not published. With none the image passes through, unless linear lighting stores the
		* scene pre-exposed: then the draw still divides the pre-exposure out.
		*/
		class CompositeEffect final : public Effect
		{
		public:
			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs&) override
			{
				auto run = std::make_shared<CompositeRun>();
				const auto bloom = a_builder.Find(Published::kBloomOutput);
				const auto flare = a_builder.Find(Published::kLensFlareOutput);
				const auto glare = a_builder.Find(Published::kGlare);
				const auto adaptation = a_builder.Find(Published::kAdaptation);
				const auto autoExposure = a_builder.FindLatch<HistogramAutoExposure::AutoExposureCB>(Published::kAutoExposureConstants);
				const auto logLuminance = a_builder.Find(Published::kLogLuminance);
				const auto grid = a_builder.Find(Published::kLuminanceGrid);
				const auto blurred = a_builder.Find(Published::kBlurredLuminance);
				const auto localExposure = a_builder.FindLatch<LocalExposure::LocalExposureCB>(Published::kLocalExposureConstants);
				const auto lensMapping = a_builder.Find(Published::kPhysicalLensMapping);
				const auto lensDiffraction = a_builder.FindLatch<PhysicalLensImaging::DiffractionParameters>(Published::kPhysicalLensDiffraction);
				// Published only while the lens builds its ghosts or starburst.
				const auto lensGhosts = a_builder.Find(Published::kPhysicalLensGhosts);
				const auto waveKernel = a_builder.Find(Published::kPhysicalLensWaveKernel);
				const auto waveRegions = a_builder.Find(Published::kPhysicalLensWaveRegions);
				const auto waveSources = a_builder.Find(Published::kPhysicalLensWaveSources);
				const auto waveTiles = a_builder.Find(Published::kPhysicalLensWaveTiles);
				const auto waveTail = a_builder.Find(Published::kPhysicalLensWaveTail);

				const bool hasBloom = run->hasBloom = static_cast<bool>(bloom);
				const bool hasFlare = run->hasFlare = static_cast<bool>(flare);
				const bool hasGlare = static_cast<bool>(glare);
				const bool hasExposure = adaptation && autoExposure;
				const bool hasLocalExposure = logLuminance && grid && blurred && localExposure;
				// Which of the lens's parts draw is decided each frame, from the lens's commit.
				const bool hasPhysical = run->hasPhysical = lensMapping && lensDiffraction;
				Defines defines;
				for (const auto& [on, name] : { std::pair{ hasBloom, "HAS_BLOOM" }, std::pair{ hasFlare, "HAS_LENS_FLARE" }, std::pair{ hasGlare, "HAS_GLARE" },
						 std::pair{ hasExposure, "HAS_EXPOSURE" }, std::pair{ hasLocalExposure, "HAS_LOCAL_EXPOSURE" }, std::pair{ hasPhysical, "HAS_PHYSICAL_LENS" } }) {
					if (on)
						defines.emplace_back(name, "");
				}
				// Nothing to add, and no pre-exposure to divide out.
				if (defines.empty() && !a_builder.Linear())
					return run;

				const auto fusion = a_builder.GetFusion();
				const bool last = fusion == Fusion::Converted || fusion == Fusion::GradedLast;
				Image image;
				if (last && a_builder.Posted())
					image = a_builder.Posted();
				else if (last && !a_builder.ReadsMain())
					image = a_builder.Main();
				else if (Grades(fusion))
					image = a_builder.CreateImage("PostProcessing::Composite::Graded", DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET);
				else  // the resolved exposure can exceed FP16 before the tone mapper
					image = a_builder.CreateImage("PostProcessing::Composite::Output", a_builder.Linear() ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT,
						D3D11_BIND_RENDER_TARGET);
				const auto constants = run->constants = a_builder.ConstantLatch<Composite::CompositeCB>();

				// COMPOSITE_RESOURCES order. The shader never reads a left-out contributor's entry.
				const auto srvOrUnused = [](bool a_on, const Image& a_image) { return a_on ? Bind::Srv(a_image) : Bind::Unused(); };
				const auto unusedConstants = Bind::Constants(constants);
				std::vector<Bind> bindings{ Bind::Shared(), Bind::Srv(a_builder.Current()), srvOrUnused(hasBloom, bloom), srvOrUnused(hasFlare, flare),
					srvOrUnused(hasGlare, glare), srvOrUnused(hasExposure, adaptation), srvOrUnused(hasLocalExposure, logLuminance),
					srvOrUnused(hasLocalExposure, grid), srvOrUnused(hasLocalExposure, blurred), Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp),
					Bind::Sampler(ShaderBindings::SamplerPreset::LinearBorder), hasExposure ? Bind::Constants(*autoExposure) : unusedConstants,
					hasLocalExposure ? Bind::Constants(*localExposure) : unusedConstants, Bind::Constants(constants) };
				if (hasPhysical) {
					// Without the lens's ghosts or starburst, HasPhysicalFlare and DiffractionEnabled keep their branches off.
					const auto arrayOrUnused = [](const Image& a_image) { return a_image ? Bind::SrvArray(a_image) : Bind::Unused(); };
					const auto bufferOrUnused = [](const Image& a_image) { return a_image ? Bind::Srv(a_image) : Bind::Unused(); };
					bindings.insert(bindings.end(), { arrayOrUnused(lensGhosts), Bind::SrvArray(lensMapping), bufferOrUnused(waveKernel), bufferOrUnused(waveRegions),
														bufferOrUnused(waveSources), bufferOrUnused(waveTiles), arrayOrUnused(waveTail), Bind::Latch(*lensDiffraction) });
				}
				if (Grades(fusion)) {
					const auto lut = a_builder.Find(Published::kColorGradingLUT);
					const auto grading = a_builder.FindLatch<ColorGrading::ColorCB>(Published::kColorGradingConstants);
					if (!lut || !grading) {
						a_builder.Fail("the fused grading has no LUT or constants from Color Grading");
						return nullptr;
					}
					defines.emplace_back("COMPOSITE_APPLY_LUT", "");
					bindings.insert(bindings.end(), { Bind::Srv(lut), Bind::Constants(*grading) });
				} else if (fusion == Fusion::Converted) {
					defines.emplace_back("COMPOSITE_CONVERT_OUTPUT", "");
					run->conversion = a_builder.ConstantLatch<PostProcessing::CopyCB>();
					bindings.push_back(Bind::Constants(*run->conversion));
				}
				a_builder.Draw({ .name = "draw", .shader = { "PostProcessing/Composite/composite.ps.hlsl", L"PSComposite", std::move(defines) }, .bindings = std::move(bindings), .target = image });
				a_builder.SetCurrent(image);
				if (Grades(fusion))
					SaveGraded(a_builder, image);
				const auto& shape = a_builder.GetShape();
				run->size = float2(static_cast<float>(shape.width), static_cast<float>(shape.height));
				run->flareSize = float2(static_cast<float>((std::max)(shape.width / 2, 1u)), static_cast<float>((std::max)(shape.height / 2, 1u)));
				run->drawn = true;
				return run;
			}
		};
	}

	std::unique_ptr<Effect> MakeComposite() { return std::make_unique<CompositeEffect>(); }
}
