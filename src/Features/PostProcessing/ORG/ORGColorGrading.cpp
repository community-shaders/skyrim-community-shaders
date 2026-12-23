// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/PostProcessing/ORGPostEffect.h"

#include "Features/PostProcessing.h"
#include "Features/PostProcessing/ColorGrading.h"
#include "Globals.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <DirectXPackedVector.h>
#include <rhi_helpers.h>

#include <array>
#include <cstring>
#include <format>

namespace ORGPostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/ColorGrading/colorgrading.hlsl";
		constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // as ColorGrading::SetupResources
		constexpr std::uint32_t kLutGroups = ColorGrading::LUTDim >> 3;
		constexpr std::size_t kExternalSlots = ColorGrading::kMaxExternalLuts * 2;

		// COLOR_GRADING_RESOURCES, then the ColorGradingFrame latch.
		struct ColorBlock
		{
			ShaderBindings::Handle texColor, texLUT, rwLUT, linearSampler;
			std::array<ShaderBindings::Handle, kExternalSlots> externalLuts;  // TexDisplayLut0-3, then TexFinishingLut0-3
			ShaderBindings::Latch colorGradingFrame;
		};

		using ExternalTwins = std::array<std::shared_ptr<GraphResources::Texture3D>, kExternalSlots>;
		using ExternalVersions = std::array<std::uint64_t, kExternalSlots>;

		/** @brief The active external LUTs' resource versions in shader slot order: display slots, then finishing slots. 0 is an empty slot. */
		ExternalVersions ActiveExternalVersions(const ColorGrading& a_grading)
		{
			ExternalVersions versions{};
			for (std::size_t i = 0; i < a_grading.activeDisplayLuts.size() && i < ColorGrading::kMaxExternalLuts; ++i)
				versions[i] = a_grading.activeDisplayLuts[i].resourceVersion;
			for (std::size_t i = 0; i < a_grading.activeFinishingLuts.size() && i < ColorGrading::kMaxExternalLuts; ++i)
				versions[ColorGrading::kMaxExternalLuts + i] = a_grading.activeFinishingLuts[i].resourceVersion;
			return versions;
		}

		/** @brief A graph copy of a loaded LUT. The D3D11 texture is 3D, which FrameAnchors::ImportTexture cannot import. */
		std::shared_ptr<GraphResources::Texture3D> MakeExternalLut(const ColorGrading::LutVolume& a_volume, std::uint64_t a_version)
		{
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = a_volume.width;
			desc.Height = a_volume.height;
			desc.Depth = a_volume.depth;
			desc.MipLevels = 1;
			desc.Format = a_volume.format;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			auto twin = std::make_shared<GraphResources::Texture3D>(desc, std::format("PostProcessing::ColorGrading::ExternalLUT{}", a_version),
				GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
			std::vector<GraphResources::SubresourceData> slices(a_volume.depth);
			for (std::uint32_t z = 0; z < a_volume.depth; ++z)
				slices[z] = { a_volume.bytes.data() + static_cast<std::size_t>(z) * a_volume.slicePitch, a_volume.rowPitch, a_volume.slicePitch };
			if (!twin->Upload(slices))
				return nullptr;
			return twin;
		}

		/**
		* @brief The constants with no external LUT: the built-in grading at full weight. For a build that never ran with the LUTs it
		* binds active, so the shader never samples a slot the build left empty.
		*/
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

		/** @brief As ColorGrading::Draw reads its staging copy: the R, G and B halves of each texel. */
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

		/**
		* @brief One build's draw and gated LUT bake. A bake repeats until a frame with it reached the GPU with this build, and a new
		* build bakes again, since it may have a new bake program. A new LUT version bakes too.
		*/
		class ColorGradingRun final : public Run
		{
		public:
			ColorGradingRun(const RenderGraph::Frame::DeclaredTexture3D& a_lut, LatchRegion<ColorGrading::ColorCB> a_constants, GateEntry a_bakeGate,
				std::shared_ptr<RunReadback> a_curve, LatchRegion<org::RunReadback::Stamp> a_curveStamp, ExternalTwins a_external,
				ExternalVersions a_externalVersions) :
				lut(a_lut), constants(a_constants), bakeGate(a_bakeGate), curve(std::move(a_curve)), curveStamp(a_curveStamp),
				external(std::move(a_external)), externalVersions(a_externalVersions) {}

			void Commit(const CommitContext& a_commit, PostProcessFeature& a_feature) override
			{
				auto& grading = static_cast<ColorGrading&>(a_feature);
				auto data = grading.BuildConstants();
				// Until the build for a new set of LUTs runs, this one has other textures bound, so it keeps the constants it last drew them with.
				if (ActiveExternalVersions(grading) == externalVersions)
					lastData = data;
				else if (lastData)
					data = *lastData;
				else
					DropExternalLuts(data);
				a_commit.Write(constants, data);
				// The curve preview: every run draws the ramp and copies it back, and the menu takes it while the preview is open.
				curve->Commit(a_commit, curveStamp);
				const bool previewOpen = grading.curveReadbackRequested &&
				                         grading.curveReadbackRequestFrame >= static_cast<std::int64_t>(globals::state->frameCount) - 1;
				if (previewOpen)
					TakeCurve(grading, curve->Take(0));
				else
					grading.curveReadbackRequested = false;
				pending = false;
				// A new LUT version holds only its birth until a bake of it was submitted.
				const auto& adopted = RenderGraph::Frame::Revision::Adopted();
				if (!adopted.Written(lut))
					lutValid = false;
				pendingVersion = adopted.Version(lut);
				// The LUT depends only on the constants, the program and the external LUTs, and a build binds one set of those.
				const bool bake = !data.skipLUT && (!lutValid || std::memcmp(&data, lutKey.data(), sizeof(data)) != 0);
				if (bake) {
					a_commit.Open(bakeGate, kLutGroups, kLutGroups, kLutGroups);
					std::memcpy(pendingKey.data(), &data, sizeof(data));
					pending = true;
				}
			}

			void Executed(PostProcessFeature&) override
			{
				curve->Executed();
				if (!pending)
					return;
				lutKey = pendingKey;
				lutValid = true;
				pending = false;
				RenderGraph::Frame::NoteWritten(lut, pendingVersion);
			}

		private:
			const RenderGraph::Frame::DeclaredTexture3D& lut;  // the effect's, for the session
			LatchRegion<ColorGrading::ColorCB> constants;
			GateEntry bakeGate;
			std::shared_ptr<RunReadback> curve;  // the effect's, kept across builds
			LatchRegion<org::RunReadback::Stamp> curveStamp;
			ExternalTwins external;              // held while the build runs
			ExternalVersions externalVersions;  // what external binds, 0 for an empty slot
			std::optional<ColorGrading::ColorCB> lastData;  // the last constants whose LUTs were the ones this build binds
			std::array<char, sizeof(ColorGrading::ColorCB)> lutKey{};
			bool lutValid = false;
			// Until Executed.
			std::array<char, sizeof(ColorGrading::ColorCB)> pendingKey{};
			bool pending = false;
			const void* pendingVersion = nullptr;  // the LUT version the bake writes
		};

		/**
		* @brief ColorGrading::Draw on the graph: a gated LUT bake when the constants changed, then the grading draw. With
		* Fusion::Graded the chain builds it before Composite, which draws the grading from the LUT and constants published here. The LUT is
		* declared on the effect's on/off, one texel while off. The curve preview draws ColorGrading's ramp with the same program
		* and reads it back (RunReadback). The image export captures D3D11 textures, so the menu does not offer it in graph mode.
		* The external display-transform and finishing LUTs are graph copies of the loaded files, one per resource version, observed so
		* a new set builds again; the bake, the draw and the curve bind them in the shader's slots.
		* The tonemapper is a define, so it is observed. Its programs are listed in Programs and built on the programs lane.
		*/
		class ColorGradingEffect final : public Effect
		{
		public:
			// The curve preview ramp is made by SetupResources.
			bool ReadsD3D11Resources() const override { return true; }

			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies& a_dependencies) override
			{
				using namespace RenderGraph::Frame;
				(void)a_dependencies;
				lut = DeclareTexture3D("PostProcessing::ColorGrading::LUT", DependsOn(),
					[](const Inputs&) {
						const UINT size = ColorGrading::LUTDim;
						D3D11_TEXTURE3D_DESC desc{};
						desc.Width = desc.Height = desc.Depth = size;
						desc.MipLevels = 1;
						desc.Format = kFormat;
						desc.Usage = D3D11_USAGE_DEFAULT;
						desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
						return desc;
					},
					GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent }, ExistsWhen(a_feature.enabled));
			}

			const char* Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_observed) override
			{
				auto& grading = static_cast<ColorGrading&>(a_feature);
				if (!lut)
					return "its LUT could not be declared";
				// The ramp is the same constant data in every instance. Turning grading off frees the feature's textures, and
				// turning it on makes new ones mid-frame, where an import may not change. So the first ramp is kept for the session.
				if (!ramp) {
					if (!grading.texCurveInput || !grading.texCurveInput->resource || !grading.texCurveInput->srv)
						return "its curve preview ramp is missing";
					rampTexture.copy_from(grading.texCurveInput->resource.get());
					rampView.copy_from(grading.texCurveInput->srv.get());
					ramp = FrameAnchors::ImportTexture("cs.d3d11.PostProcessing::ColorGrading::CurveRamp",
						{ .texture = rampTexture.get(), .srv = rampView.get(), .immutable = true });
				}
				if (!ramp)
					return "its curve preview ramp cannot be imported";
				a_observed.push_back(reinterpret_cast<std::uintptr_t>(ramp.Key()));
				UpdateExternalLuts(grading);
				for (const std::uint64_t version : boundVersions)
					a_observed.push_back(version);
				// The tonemapper is a define, so another one is another program. LoadPrograms reads it as the last word.
				a_observed.push_back(grading.TonemapId());
				return nullptr;
			}

			void Programs(ProgramSource& a_programs, const EffectInputs& a_inputs) override
			{
				LoadPrograms(a_programs, a_inputs);
				if (Grades(a_programs.GetFusion())) {
					a_programs.Publishes(Published::kColorGradingLUT);
					a_programs.Publishes(Published::kColorGradingConstants);
				}
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				if (!sampler) {
					// Linear, clamped, every mip.
					sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
					if (!sampler) {
						a_builder.Fail("its sampler could not be made");
						return nullptr;
					}
				}
				if (!curve)
					curve = RunReadback::Create("PostProcessing::ColorGrading::CurveReadback", { kCurvePartBytes });
				if (!ramp) {
					a_builder.Fail("its curve preview ramp is not imported");
					return nullptr;
				}
				const auto curveStamp = curve->BuildStamp(a_builder);
				a_builder.Register(*lut);

				for (const auto& twin : bound) {
					if (twin)
						a_builder.Register(*twin);
				}
				auto [bake, grade] = LoadPrograms(a_builder, a_inputs);
				// Fused, Composite draws the grading after this effect's bake, so this effect draws no image of its own.
				const bool fused = Grades(a_builder.GetFusion());
				const auto constants = a_builder.Latch<ColorGrading::ColorCB>();
				const auto bakeGate = a_builder.Gate();
				const auto linear = Bind::Handle(sampler.Index());
				// In COLOR_GRADING_RESOURCES order: colour, LUT, RW LUT, sampler, the external LUTs, then the latch.
				const auto bindings = [&](Bind a_color, Bind a_lut, Bind a_rwLut) {
					std::vector<Bind> list{ a_color, a_lut, a_rwLut, linear };
					for (const auto& twin : bound)
						list.push_back(twin ? Bind::Srv(*twin) : Bind::Unused());
					list.push_back(Bind::Latch(constants));
					return list;
				};
				a_builder.Dispatch({ .name = "lut",
					.program = std::move(bake),
					.bindings = bindings(Bind::Unused(), Bind::Unused(), Bind::Uav(*lut)),
					.gate = bakeGate });
				if (fused) {
					a_builder.Publish(Published::kColorGradingLUT, ImageOf(*lut, kFormat));
					a_builder.PublishLatch(Published::kColorGradingConstants, constants);
				} else {
					auto image = a_builder.CreateImage("PostProcessing::ColorGrading::Output", kFormat, D3D11_BIND_RENDER_TARGET);
					a_builder.Draw({ .name = "draw",
						.program = grade,
						.bindings = bindings(Bind::Srv(a_builder.Current()), Bind::Srv(*lut), Bind::Unused()),
						.target = image });
					a_builder.SetCurrent(image);
				}
				// As ColorGrading::Draw's curve: the same program and constants over the ramp, into one row, then read back.
				constexpr auto samples = static_cast<UINT>(ColorGrading::CurveSamples);
				const auto curveImage = a_builder.CreateImage("PostProcessing::ColorGrading::Curve", kFormat, D3D11_BIND_RENDER_TARGET, samples, 1);
				a_builder.Draw({ .name = "curve",
					.program = std::move(grade),
					.bindings = bindings(Bind::Srv(ramp), Bind::Srv(*lut), Bind::Unused()),
					.target = curveImage,
					.viewport = RasterProgram::Viewport{ .width = samples, .height = 1 } });
				curve->AddTexture(a_builder, "curve-readback", 0, curveImage.graph.Plain(), samples, 1);
				if (a_builder.Failed())
					return nullptr;
				return std::make_shared<ColorGradingRun>(lut, constants, bakeGate, curve, curveStamp, bound, boundVersions);
			}

		private:
			/**
			* @brief The active external LUTs as graph textures, in shader slot order. A LUT is copied once per resource version, so
			* a reloaded file is a new texture. One without a CPU copy (ColorGrading::LutVolume) stays an empty slot, and the run
			* then draws without external LUTs.
			*/
			void UpdateExternalLuts(ColorGrading& a_grading)
			{
				a_grading.ResolveActiveExternalLuts();
				const ExternalVersions versions = ActiveExternalVersions(a_grading);
				std::array<std::shared_ptr<const ColorGrading::LutVolume>, kExternalSlots> volumes{};
				for (std::size_t i = 0; i < a_grading.activeDisplayLuts.size() && i < ColorGrading::kMaxExternalLuts; ++i)
					volumes[i] = a_grading.activeDisplayLuts[i].volume;
				for (std::size_t i = 0; i < a_grading.activeFinishingLuts.size() && i < ColorGrading::kMaxExternalLuts; ++i)
					volumes[ColorGrading::kMaxExternalLuts + i] = a_grading.activeFinishingLuts[i].volume;
				std::unordered_map<std::uint64_t, std::shared_ptr<GraphResources::Texture3D>> kept;
				for (std::size_t i = 0; i < kExternalSlots; ++i) {
					bound[i] = nullptr;
					boundVersions[i] = 0;
					if (!volumes[i] || !versions[i])
						continue;
					auto& twin = kept[versions[i]];
					if (!twin) {
						const auto found = externalLuts.find(versions[i]);
						twin = found != externalLuts.end() ? found->second : MakeExternalLut(*volumes[i], versions[i]);
					}
					if (!twin) {
						kept.erase(versions[i]);
						continue;
					}
					bound[i] = twin;
					boundVersions[i] = versions[i];
				}
				// A build's run holds the textures it binds, so the effect keeps only the active ones.
				externalLuts = std::move(kept);
			}

			struct GradingPrograms
			{
				std::shared_ptr<const ComputeProgram> bake;
				std::shared_ptr<const RasterProgram> grade;
			};

			/** @brief Listed in Programs and built on the programs lane. The tonemapper is the last word Update observed. */
			static GradingPrograms LoadPrograms(ProgramSource& a_programs, const EffectInputs& a_inputs)
			{
				const std::vector<std::pair<std::string, std::string>> defines{ { "TONEMAP_FUNC", std::string(ColorGrading::TonemapFunctionName(static_cast<std::uint32_t>(a_inputs.observed.back()))) } };
				return { .bake = a_programs.Compute(kShader, ShaderBindings::Words<ColorBlock>(), defines, L"CSLUTGen"),
					// The grading vertex stage computes the white balance once per draw (colorgrading.hlsl, VSColorGrading).
					.grade = a_programs.RasterTargets(kShader, ShaderBindings::Words<ColorBlock>(), { RasterProgram::Target{ .format = rhi::helpers::ToRHI(kFormat) } }, defines,
						L"PSColorGrading", kShader, L"VSColorGrading") };
			}

			RenderGraph::Frame::DeclaredTexture3D lut;
			org::OwnedDescriptorBinding sampler;
			FrameAnchors::Texture ramp;          // the curve preview's input, from Update
			winrt::com_ptr<ID3D11Texture2D> rampTexture;  // the first instance's ramp, kept for the session
			winrt::com_ptr<ID3D11ShaderResourceView> rampView;
			std::shared_ptr<RunReadback> curve;  // kept across builds
			std::unordered_map<std::uint64_t, std::shared_ptr<GraphResources::Texture3D>> externalLuts;  // by resource version, from Update
			ExternalTwins bound;                                                                     // in shader slot order, from Update
			ExternalVersions boundVersions{};
		};
	}

	std::unique_ptr<Effect> MakeColorGrading() { return std::make_unique<ColorGradingEffect>(); }
}

