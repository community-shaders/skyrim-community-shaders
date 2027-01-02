
#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing.h"
#include "Features/PostProcessing/ColorGrading.h"
#include "Features/PostProcessing/ColorGradingSave.h"
#include "Globals.h"
#include "RenderGraph/Frame/KeyedBake.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace PostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/ColorGrading/colorgrading.hlsl";
		constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr std::uint32_t kLutGroups = ColorGrading::LUTDim >> 3;
		constexpr std::size_t kExternalSlots = ColorGrading::kMaxExternalLuts * 2;

		using ExternalTwins = std::array<std::shared_ptr<GraphResources::Texture3D>, kExternalSlots>;
		using ExternalVersions = std::array<std::uint64_t, kExternalSlots>;

		/** @brief Calls a_use(slot, LUT) for each active external LUT in shader slot order: display slots, then finishing slots. */
		void ForEachActiveLut(const ColorGrading& a_grading, const auto& a_use)
		{
			for (std::size_t i = 0; i < a_grading.activeDisplayLuts.size(); ++i)
				a_use(i, a_grading.activeDisplayLuts[i]);
			for (std::size_t i = 0; i < a_grading.activeFinishingLuts.size(); ++i)
				a_use(ColorGrading::kMaxExternalLuts + i, a_grading.activeFinishingLuts[i]);
		}

		/** @brief The active external LUTs' resource versions by slot. 0 is an empty slot. */
		ExternalVersions ActiveExternalVersions(const ColorGrading& a_grading)
		{
			ExternalVersions versions{};
			ForEachActiveLut(a_grading, [&](std::size_t a_slot, const auto& a_lut) { versions[a_slot] = a_lut.resourceVersion; });
			return versions;
		}

		/** @brief The built-in grading at full weight, so a build that never ran with the active LUTs never samples a slot it left empty. */
		void DropExternalLuts(ColorGrading::ColorCB& a_data)
		{
			a_data.builtinGradingWeight = 1.0f;
			a_data.displayLutCount = 0;
			a_data.finishingIdentityWeight = 1.0f;
			a_data.finishingLutCount = 0;
		}

		// The curve preview's ramp: one row of CurveSamples RGBA16F texels, read back whole.
		constexpr std::uint32_t kCurveBytes = ColorGrading::CurveSamples * 4 * sizeof(std::uint16_t);
		// A texture readback reserves 16 bytes a texel in its part.
		constexpr std::uint32_t kCurvePartBytes = ColorGrading::CurveSamples * 16;

		/** @brief The curve preview's input: a row of greys from 0 to CurveMaxInput, linear. */
		std::shared_ptr<GraphResources::Texture2D> MakeCurveRamp()
		{
			using DirectX::PackedVector::XMConvertFloatToHalf;
			const CD3D11_TEXTURE2D_DESC desc(kFormat, ColorGrading::CurveSamples, 1, 1, 1);
			std::array<DirectX::PackedVector::XMHALF4, ColorGrading::CurveSamples> texels;
			for (int i = 0; i < ColorGrading::CurveSamples; ++i) {
				const auto grey = XMConvertFloatToHalf(static_cast<float>(i) / static_cast<float>(ColorGrading::CurveSamples - 1) * ColorGrading::CurveMaxInput);
				texels[i] = { grey, grey, grey, XMConvertFloatToHalf(1.0f) };
			}
			auto twin = std::make_shared<GraphResources::Texture2D>(desc, "PostProcessing::ColorGrading::CurveRamp",
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
			const GraphResources::SubresourceData row{ texels.data(), sizeof(texels), sizeof(texels) };
			twin->Upload({ &row, 1 });
			return twin;
		}

		std::unique_ptr<GraphResources::Texture3D> MakeLut()
		{
			const CD3D11_TEXTURE3D_DESC desc(kFormat, ColorGrading::LUTDim, ColorGrading::LUTDim, ColorGrading::LUTDim, 1,
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			return std::make_unique<GraphResources::Texture3D>(desc, "PostProcessing::ColorGrading::LUT",
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		}

		/** @brief What a build that saves the graded image has for it. */
		struct SavedImage
		{
			std::shared_ptr<GraphResources::Texture2D> texture;
			LatchRegion<PostProcessing::CopyCB> constants;
			FrameAnchors::Texture lut;
		};

		/** @brief For SaveGraded. Persistent, since it is read after the frame, when the chain's transient images may hold other texels. */
		SavedImage MakeSaved(Builder& a_builder, const GraphResources::Texture3D& a_lut)
		{
			const auto& shape = a_builder.GetShape();
			const CD3D11_TEXTURE2D_DESC desc(kFormat, shape.width, shape.height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
			SavedImage saved{ .texture = std::make_shared<GraphResources::Texture2D>(desc, "PostProcessing::ColorGrading::Saved",
								  GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .remadeOnResize = true }),
				.constants = a_builder.Latch<PostProcessing::CopyCB>(),
				.lut = ImageOf(a_lut, kFormat).graph };
			a_builder.Register(*saved.texture);
			a_builder.Publish(Published::kSavedGrading, ImageOf(*saved.texture, kFormat));
			a_builder.PublishLatch(Published::kSavedGradingConstants, saved.constants);
			return saved;
		}

		/** @brief The preview's R, G and B from the halves of each texel. */
		void TakeCurve(ColorGrading& a_grading, const std::vector<std::byte>& a_bytes)
		{
			if (a_bytes.size() < kCurveBytes)
				return;
			const auto* pixels = reinterpret_cast<const std::uint16_t*>(a_bytes.data());
			for (int i = 0; i < ColorGrading::CurveSamples; ++i) {
				a_grading.curveR[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 0]);
				a_grading.curveG[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 1]);
				a_grading.curveB[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 2]);
			}
		}

		/** @brief Each build bakes the LUT again, with its own programs and external LUTs. */
		class ColorGradingRun final : public Run
		{
		public:
			ColorGradingRun(LatchRegion<ColorGrading::ColorCB> a_constants, Condition a_bakes, std::shared_ptr<org::RunReadback> a_curve,
				ExternalTwins a_external, ExternalVersions a_externalVersions, std::uint32_t a_tonemapId, std::optional<ColorGrading::ColorCB> a_data,
				std::optional<SavedImage> a_saved) :
				constants(a_constants), bakes(a_bakes), curve(std::move(a_curve)), saved(std::move(a_saved)),
				external(std::move(a_external)), externalVersions(a_externalVersions), tonemapId(a_tonemapId), lastData(std::move(a_data)) {}

			void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) override
			{
				auto& grading = static_cast<ColorGrading&>(a_feature);
				auto data = grading.BuildConstants();
				// This build has its own LUTs bound and its own tonemapper compiled in. Until the build for new ones runs, it keeps the
				// constants it last drew with: the tonemap parameters mean something else to each tonemapper.
				const bool sameLuts = ActiveExternalVersions(grading) == externalVersions;
				if (sameLuts && grading.TonemapId() == tonemapId)
					lastData = data;
				else if (lastData)
					data = *lastData;
				else if (!sameLuts)
					DropExternalLuts(data);
				a_commit.Write(constants, data);
				if (saved) {
					a_commit.Write(saved->constants, PostProcessing::CopyCB{});
					usesLut = !data.skipLUT;
				}
				if (curve) {
					curve->Commit(a_commit.Run());
					TakeCurve(grading, curve->Take(0));
				}
				// The LUT depends only on the constants, the program and the external LUTs, and a build binds one set of those.
				if (!data.skipLUT && bake.Due(BytesOf(data))) {
					a_commit.Open(bakes);
					bake.Take();
				}
			}

			void Executed() override
			{
				if (curve)
					curve->Executed();
				if (saved)
					ColorGradingSave::Drawn(ImageOf(*saved->texture, kFormat).graph, usesLut ? saved->lut : FrameAnchors::Texture{});
			}

		private:
			LatchRegion<ColorGrading::ColorCB> constants;
			Condition bakes;
			std::shared_ptr<org::RunReadback> curve;        // the effect's, null in a build without the curve preview
			std::optional<SavedImage> saved;                // null unless the build saves the graded image
			bool usesLut = false;                           // the last commit's grading reads the LUT
			ExternalTwins external;                         // held while the build runs
			ExternalVersions externalVersions;              // what external binds, 0 for an empty slot
			std::uint32_t tonemapId;                        // the tonemapper the programs were compiled with
			std::optional<ColorGrading::ColorCB> lastData;  // the last constants that fit this build's LUTs and tonemapper, at first those at the build
			RenderGraph::Frame::KeyedBake<std::array<std::byte, sizeof(ColorGrading::ColorCB)>> bake{ "the colour grading LUT" };
		};

		/**
		* @brief A gated LUT bake when the constants changed, then the grading draw. With Fusion::Graded Composite draws the grading from the LUT
		* and constants published here. The external LUTs are observed, so a new set builds again, and so is the tonemapper, which is a define.
		*/
		class ColorGradingEffect final : public Effect
		{
		public:
			void Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_observed) override
			{
				auto& grading = static_cast<ColorGrading&>(a_feature);
				grading.ResolveActiveExternalLuts();
				bound = {};
				ForEachActiveLut(grading, [&](std::size_t a_slot, const auto& a_lut) { bound[a_slot] = a_lut.texture; });
				boundVersions = ActiveExternalVersions(grading);
				std::ranges::copy(boundVersions, std::back_inserter(a_observed));
				a_observed.push_back(ColorGradingSave::Requested() ? 1u : 0u);
				// The curve preview's passes exist only while the menu shows it.
				a_observed.push_back(grading.curvePreviewFrame >= static_cast<std::int64_t>(globals::state->frameCount) - 1 ? 1u : 0u);
				// Last, as BuildRun reads it.
				a_observed.push_back(grading.TonemapId());
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				if (!lut)
					lut = MakeLut();
				a_builder.Register(*lut);
				for (const auto& twin : bound) {
					if (twin)
						a_builder.Register(*twin);
				}
				const Defines defines{ { "TONEMAP_FUNC", std::string(ColorGrading::TonemapFunctionName(static_cast<std::uint32_t>(a_inputs.observed.back()))) } };
				const Shader grade{ kShader, L"PSColorGrading", defines };
				// The grading vertex stage computes the white balance once per draw (colorgrading.hlsl).
				constexpr auto kVertexEntry = L"VSColorGrading";
				// Fused, Composite draws the grading after this effect's bake, so this effect draws no image of its own.
				const bool fused = Grades(a_builder.GetFusion());
				const auto constants = a_builder.ConstantLatch<ColorGrading::ColorCB>();
				const auto bakes = a_builder.When();
				const auto saved = a_inputs.observed[a_inputs.observed.size() - 3] ? std::optional(MakeSaved(a_builder, *lut)) : std::nullopt;
				const auto linear = Bind::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
				// COLOR_GRADING_RESOURCES order.
				const auto bindings = [&](Bind a_color, Bind a_lut, Bind a_rwLut) {
					std::vector<Bind> list{ a_color, a_lut, a_rwLut, linear };
					for (const auto& twin : bound)
						list.push_back(twin ? Bind::Srv(*twin) : Bind::Unused());
					list.push_back(Bind::Constants(constants));
					return list;
				};
				a_builder.Dispatch({ .name = "lut",
					.shader = { kShader, L"CSLUTGen", defines },
					.bindings = bindings(Bind::Unused(), Bind::Unused(), Bind::Uav(*lut)),
					.groups = { kLutGroups, kLutGroups, kLutGroups },
					.when = bakes });
				if (fused) {
					a_builder.Publish(Published::kColorGradingLUT, ImageOf(*lut, kFormat));
					a_builder.PublishLatch(Published::kColorGradingConstants, constants);
				} else {
					auto image = a_builder.CreateImage("PostProcessing::ColorGrading::Output", kFormat, D3D11_BIND_RENDER_TARGET);
					a_builder.Draw({ .name = "draw",
						.shader = grade,
						.vertexEntry = kVertexEntry,
						.bindings = bindings(Bind::Srv(a_builder.Current()), Bind::Srv(*lut), Bind::Unused()),
						.target = image });
					a_builder.SetCurrent(image);
					SaveGraded(a_builder, image);
				}
				// The settings may change again before this build's first commit, which then draws with what they were now.
				std::optional<ColorGrading::ColorCB> data;
				auto& live = *globals::features::postProcessing.GetPipelineFeature<ColorGrading>(PostProcessing::FeaturePipelineIndex::ColorGrading);
				const auto tonemapId = static_cast<std::uint32_t>(a_inputs.observed.back());
				if (live.TonemapId() == tonemapId && ActiveExternalVersions(live) == boundVersions)
					data = live.BuildConstants();
				const auto makeRun = [&](std::shared_ptr<org::RunReadback> a_curve) {
					return std::make_shared<ColorGradingRun>(constants, bakes, std::move(a_curve), bound, boundVersions, tonemapId, data, saved);
				};
				if (!a_inputs.observed[a_inputs.observed.size() - 2])
					return makeRun(nullptr);
				// The curve preview: the same program and constants over the ramp, into one row, then read back.
				if (!curve)
					curve = MakeReadback("PostProcessing::ColorGrading::CurveReadback", { kCurvePartBytes });
				if (!ramp)
					ramp = MakeCurveRamp();
				a_builder.Register(*ramp);
				constexpr auto samples = static_cast<UINT>(ColorGrading::CurveSamples);
				const auto curveImage = a_builder.CreateImage("PostProcessing::ColorGrading::Curve", kFormat, D3D11_BIND_RENDER_TARGET, samples, 1);
				a_builder.Draw({ .name = "curve",
					.shader = grade,
					.vertexEntry = kVertexEntry,
					.bindings = bindings(Bind::Srv(*ramp), Bind::Srv(*lut), Bind::Unused()),
					.target = curveImage });
				a_builder.AddReadback("curve-readback", *curve, 0, curveImage.graph.Plain(), samples, 1);
				return makeRun(curve);
			}

		private:
			std::unique_ptr<GraphResources::Texture3D> lut;
			std::shared_ptr<GraphResources::Texture2D> ramp;  // the curve preview's input: the same data for the session
			std::shared_ptr<org::RunReadback> curve;          // kept across builds
			ExternalTwins bound;                              // in shader slot order, from Update
			ExternalVersions boundVersions{};
		};
	}

	void SaveGraded(Builder& a_builder, const Image& a_graded)
	{
		const auto target = a_builder.Find(Published::kSavedGrading);
		const auto constants = a_builder.FindLatch<PostProcessing::CopyCB>(Published::kSavedGradingConstants);
		if (target && constants)
			a_builder.Draw({ .name = "save", .shader = { kCopyShader }, .bindings = { Bind::Srv(a_graded), Bind::Latch(*constants) }, .target = target });
	}

	std::unique_ptr<Effect> MakeColorGrading() { return std::make_unique<ColorGradingEffect>(); }
}
