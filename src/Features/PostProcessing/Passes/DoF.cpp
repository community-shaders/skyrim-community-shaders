#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/Frame/Variables.h"

#include "Features/PostProcessing/PostEffect.h"

#include "Features/PostProcessing.h"
#include "Features/PostProcessing/DoF.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ShaderBindings.h"

#include <algorithm>
#include <format>

namespace PostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/DoF/dof.cs.hlsl";
		// CoC in R16F, tiles in RGBA16F, focus distance in R32F.
		// The setup colour and the near layer carry near coverage in alpha, so they are RGBA16F too.
		// A scene format such as R11G11B10F drops alpha and reads 1, and the near layer then covers every pixel.
		constexpr DXGI_FORMAT kLayerFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr DXGI_FORMAT kCoCFormat = DXGI_FORMAT_R16_FLOAT;
		constexpr DXGI_FORMAT kTileFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr DXGI_FORMAT kFocusFormat = DXGI_FORMAT_R32_FLOAT;
		constexpr std::size_t kPyramidLevels = 3;

		// DoFCB, then OrgResetFocus and its row's padding.
		struct DoFLatch
		{
			DoF::DoFCB cb;
			std::uint32_t resetFocus = 0;
			std::uint32_t pad[3]{};
		};
		static_assert(sizeof(DoFLatch) == sizeof(DoF::DoFCB) + 16);

		using SampleTable = std::array<BokehResources::ShapeSample, BokehResources::GATHER_SAMPLE_COUNT>;

		/** @brief An empty slot is a handle the entry never reads. */
		struct Slots
		{
			Bind out, focus, coc, tile;  // u0..u3
			Bind color, previousFocus, depth, cocInput, farBlur, nearBlur, postSmoothInput, bokehShape, cocHalf, cocTile, cocTileDilated;
			std::array<Bind, kPyramidLevels> gatherColor, gatherCoC;
			Bind reduceCoCInput;
		};

		std::uint32_t Groups(std::uint32_t a_size) { return (a_size + 7) >> 3; }
		std::uint32_t Half(std::uint32_t a_size) { return (std::max)(1u, a_size / 2); }
		std::uint32_t HalfUp(std::uint32_t a_size) { return (std::max)(1u, (a_size + 1) / 2); }

		/** @brief What one build's passes are: the gather path, its ring count, post smoothing and whether it binds a custom shape. */
		struct DoFShape
		{
			bool adaptiveGather = false;
			bool postSmoothing = false;
			bool customShape = false;
			std::size_t gatherQuality = 0;
		};

		/** @brief A custom aperture with the samples made from it, and the constants of the last frame that used it. */
		struct CustomAperture
		{
			std::shared_ptr<GraphResources::Texture2D> texture;
			SampleTable samples{};
			DoF::DoFCB constants{};
		};

		/**
		* @brief The key holds only what changes the pass list. The rest, the sample table included, is latched, so a blade or shape change needs
		* no build. The focus history stays on the GPU in a 1x1 texture owned here.
		*/
		class DoFEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature& a_feature, RenderGraph::Frame::Dependencies& a_dependencies) override
			{
				const auto& settings = static_cast<DoF&>(a_feature).settings;
				std::ranges::copy(RenderGraph::Frame::DependsOn(settings.UseAdaptiveGather, settings.GatherQuality, settings.BokehMode, settings.HighlightShape), std::back_inserter(a_dependencies));
			}

			void Key(const RenderGraph::Frame::Inputs& a_values, const PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_key) override
			{
				const auto& settings = static_cast<const DoF&>(a_feature).settings;
				a_key.push_back(a_values.Get(settings.UseAdaptiveGather) ? 1u : 0u);
				a_key.push_back(static_cast<std::uint64_t>(std::clamp(a_values.Get(settings.GatherQuality), 0, 1)));
				a_key.push_back(static_cast<std::uint64_t>(std::clamp(a_values.Get(settings.BokehMode), 0, 1)));
				a_key.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_values.Get(settings.HighlightShape))));
			}

			void Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>& a_key) override
			{
				auto& dof = static_cast<DoF&>(a_feature);
				// Sized for the image the chain draws: the display's adopted size.
				const auto display = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::DisplaySize());
				// Target Focus without a target gives whole constants too, but the frame then runs only the copy (Commit).
				frame = dof.PrepareFrame(static_cast<float>(display.width), static_cast<float>(display.height));

				std::shared_ptr<GraphResources::Texture2D> custom;
				if (frame.constants.BokehMode == 1) {
					// PrepareFrame names only a loaded shape.
					custom = dof.owner->bokehResources.GetShape(frame.customShapeIndex);
					if (aperture.texture != custom) {
						aperture.texture = custom;
						aperture.samples = dof.BokehSamples(frame);
					}
					aperture.constants = frame.constants;
				}

				// The settings come from the revision (Key). These are not frame variables.
				a_key.push_back(frame.cameraLens);
				a_key.push_back(frame.postSmoothing);
				a_key.push_back(reinterpret_cast<std::uintptr_t>(custom.get()));
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs& a_inputs) override
			{
				const DoFShape built = Built(a_inputs);
				if (!focus) {
					CD3D11_TEXTURE2D_DESC desc(kFocusFormat, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
					focus = std::make_unique<GraphResources::Texture2D>(desc, "PostProcessing::DoF::Focus",
						GraphResources::Options{ .lifetime = GraphResources::Lifetime::History });
				}
				a_builder.Register(*focus);
				a_builder.Publish(Published::kDoFFocus, Image{ focus->Graph(), kFocusFormat });

				const auto& size = a_builder.GetShape();
				const DXGI_FORMAT colorFormat = size.mainCopyFormat;  // kMAIN_COPY's
				const std::uint32_t width = size.width, height = size.height;
				const std::uint32_t halfWidth = Half(width), halfHeight = Half(height);
				const std::uint32_t tileWidth = (std::max)(1u, (halfWidth + 7) / 8), tileHeight = (std::max)(1u, (halfHeight + 7) / 8);
				constexpr UINT uav = D3D11_BIND_UNORDERED_ACCESS;
				const auto image = [&](const char* a_name, DXGI_FORMAT a_format, std::uint32_t a_width, std::uint32_t a_height) {
					return a_builder.CreateImage(std::format("PostProcessing::DoF::{}", a_name), a_format, uav, a_width, a_height);
				};

				const Image input = a_builder.Current();
				const Image output = image("Output", colorFormat, width, height);
				const Image coc = image("FullCoC", kCoCFormat, width, height);
				const Image setupColor = image("SetupColor", kLayerFormat, halfWidth, halfHeight);
				const Image setupCoC = image("SetupCoC", kCoCFormat, halfWidth, halfHeight);
				const Image farLayer = image("FarLayer", colorFormat, halfWidth, halfHeight);
				const Image nearLayer = image("NearLayer", kLayerFormat, halfWidth, halfHeight);
				const Image farFiltered = image("FarFiltered", colorFormat, halfWidth, halfHeight);
				const Image cocTile = image("CoCTile", kTileFormat, tileWidth, tileHeight);
				const Image cocTileTemporary = image("CoCTileTemporary", kTileFormat, tileWidth, tileHeight);
				const Image cocTileDilated = image("CoCTileDilated", kTileFormat, tileWidth, tileHeight);
				std::array<Image, kPyramidLevels> gatherColor, gatherCoC;
				std::array<std::array<std::uint32_t, 2>, kPyramidLevels> gatherSize{};
				if (built.adaptiveGather) {
					std::uint32_t levelWidth = halfWidth, levelHeight = halfHeight;
					for (std::size_t i = 0; i < kPyramidLevels; ++i) {
						levelWidth = HalfUp(levelWidth);
						levelHeight = HalfUp(levelHeight);
						gatherSize[i] = { levelWidth, levelHeight };
						gatherColor[i] = image(std::format("GatherColor{}", i + 1).c_str(), colorFormat, levelWidth, levelHeight);
						gatherCoC[i] = image(std::format("GatherCoC{}", i + 1).c_str(), kCoCFormat, levelWidth, levelHeight);
					}
				}

				const auto constants = a_builder.Latch<DoFLatch>();
				const auto samples = a_builder.Latch<SampleTable>();
				const auto entry = [&](const wchar_t* a_entry) { return Shader{ kShader, a_entry }; };
				const auto gather = [&](const wchar_t* a_entry) { return Shader{ kShader, a_entry, { { "GATHER_RING_COUNT", built.gatherQuality == 0 ? "4" : "5" } } }; };
				// A frame opens either the blur's dispatches or untouched, which copies the image.
				const auto blurs = a_builder.When(), measures = a_builder.When(), untouched = a_builder.When();
				const auto dispatch = [&](const char* a_name, Shader a_shader, const Slots& a_slots,
										  std::uint32_t a_groupsX, std::uint32_t a_groupsY, std::optional<Condition> a_when = {}) {
					std::vector<Bind> bindings{ Bind::Shared(), a_slots.out, a_slots.focus, a_slots.coc, a_slots.tile, Bind::Sampler(ShaderBindings::SamplerPreset::LinearMirror),
						a_slots.color, a_slots.previousFocus, a_slots.depth, a_slots.cocInput, a_slots.farBlur, a_slots.nearBlur,
						a_slots.postSmoothInput, a_slots.bokehShape, a_slots.cocHalf, a_slots.cocTile, a_slots.cocTileDilated };
					bindings.insert(bindings.end(), a_slots.gatherColor.begin(), a_slots.gatherColor.end());
					bindings.insert(bindings.end(), a_slots.gatherCoC.begin(), a_slots.gatherCoC.end());
					bindings.push_back(a_slots.reduceCoCInput);
					bindings.push_back(Bind::Latch(constants));
					bindings.push_back(Bind::Latch(samples));
					a_builder.Dispatch({ .name = a_name, .shader = std::move(a_shader), .bindings = std::move(bindings), .groups = { a_groupsX, a_groupsY, 1 }, .when = a_when.value_or(blurs) });
				};
				const auto bound = built.customShape ? aperture : CustomAperture{};
				if (bound.texture)
					a_builder.Register(*bound.texture);
				const Bind shapeBind = bound.texture ? Bind::Srv(*bound.texture) : Bind::Unused();
				const auto gatherInputs = [&](Slots& a_slots) {
					if (!built.adaptiveGather)
						return;
					for (std::size_t i = 0; i < kPyramidLevels; ++i) {
						a_slots.gatherColor[i] = Bind::Srv(gatherColor[i]);
						a_slots.gatherCoC[i] = Bind::Srv(gatherCoC[i]);
					}
				};

				dispatch("untouched", entry(L"CS_Untouched"), { .out = Bind::Uav(output), .color = Bind::Srv(input) }, Groups(width), Groups(height), untouched);
				dispatch("focus", entry(L"CS_UpdateFocus"), { .focus = Bind::Uav(focus->Graph()), .color = Bind::Srv(input), .depth = Bind::Srv(a_inputs.depth) }, 1, 1, measures);
				dispatch("coc", entry(L"CS_CalculateCoC"),
					{ .coc = Bind::Uav(coc), .color = Bind::Srv(input), .previousFocus = Bind::Srv(focus->Graph()), .depth = Bind::Srv(a_inputs.depth) },
					Groups(width), Groups(height));
				dispatch("downsample", entry(built.adaptiveGather ? L"CS_Downsample" : L"CS_DownsampleLegacy"),
					{ .out = Bind::Uav(setupColor), .coc = Bind::Uav(setupCoC), .color = Bind::Srv(input), .cocInput = Bind::Srv(coc) },
					Groups(halfWidth), Groups(halfHeight));
				// The CoC-aware colour pyramid for the fixed gather.
				if (built.adaptiveGather) {
					for (std::size_t i = 0; i < kPyramidLevels; ++i) {
						dispatch(std::format("reduce-{}", i + 1).c_str(), entry(L"CS_ReduceColorCoC"),
							{ .out = Bind::Uav(gatherColor[i]), .coc = Bind::Uav(gatherCoC[i]), .color = Bind::Srv(i == 0 ? setupColor : gatherColor[i - 1]), .reduceCoCInput = Bind::Srv(i == 0 ? setupCoC : gatherCoC[i - 1]) },
							Groups(gatherSize[i][0]), Groups(gatherSize[i][1]));
					}
				}
				// Flatten, then the separable dilation.
				dispatch("tile-flatten", entry(L"CS_CoCTileFlatten"), { .tile = Bind::Uav(cocTile), .cocInput = Bind::Srv(coc) }, Groups(tileWidth), Groups(tileHeight));
				dispatch("tile-dilate-h", entry(L"CS_CoCTileDilateH"), { .tile = Bind::Uav(cocTileTemporary), .cocTile = Bind::Srv(cocTile) },
					Groups(tileWidth), Groups(tileHeight));
				dispatch("tile-dilate-v", entry(L"CS_CoCTileDilateV"), { .tile = Bind::Uav(cocTileDilated), .cocTile = Bind::Srv(cocTileTemporary) },
					Groups(tileWidth), Groups(tileHeight));
				{
					Slots slots{ .out = Bind::Uav(farLayer), .color = Bind::Srv(setupColor), .bokehShape = shapeBind, .cocHalf = Bind::Srv(setupCoC), .cocTile = Bind::Srv(cocTile) };
					gatherInputs(slots);
					dispatch("far", built.adaptiveGather ? gather(L"CS_FarGather") : entry(L"CS_FarBlur"), slots, Groups(halfWidth), Groups(halfHeight));
				}
				// The near gather reads a colour-only pyramid of the far result.
				if (built.adaptiveGather) {
					for (std::size_t i = 0; i < kPyramidLevels; ++i) {
						dispatch(std::format("reduce-near-{}", i + 1).c_str(), entry(L"CS_ReduceColor"),
							{ .out = Bind::Uav(gatherColor[i]), .color = Bind::Srv(i == 0 ? farLayer : gatherColor[i - 1]) }, Groups(gatherSize[i][0]),
							Groups(gatherSize[i][1]));
					}
				}
				{
					Slots slots{ .out = Bind::Uav(nearLayer), .color = Bind::Srv(farLayer), .bokehShape = shapeBind, .cocHalf = Bind::Srv(setupCoC), .cocTileDilated = Bind::Srv(cocTileDilated) };
					gatherInputs(slots);
					dispatch("near", built.adaptiveGather ? gather(L"CS_NearGather") : entry(L"CS_NearBlur"), slots, Groups(halfWidth), Groups(halfHeight));
				}
				// The setup colour takes the filtered near layer.
				dispatch("postfilter", entry(L"CS_GatherPostfilter"),
					{ .out = Bind::Uav(farFiltered), .tile = Bind::Uav(setupColor), .color = Bind::Srv(farLayer), .nearBlur = Bind::Srv(nearLayer) },
					Groups(halfWidth), Groups(halfHeight));
				// Straight into the output unless post smoothing follows.
				const Image smooth = built.postSmoothing ? image("PostSmooth", colorFormat, width, height) : Image{};
				dispatch("combine", entry(L"CS_Combiner"),
					{ .out = Bind::Uav(built.postSmoothing ? smooth : output), .color = Bind::Srv(input), .cocInput = Bind::Srv(coc), .farBlur = Bind::Srv(farFiltered), .nearBlur = Bind::Srv(setupColor) },
					Groups(width), Groups(height));
				if (built.postSmoothing) {
					const Image smooth2 = image("PostSmooth2", colorFormat, width, height);
					dispatch("smooth-1", entry(L"CS_PostSmoothing1"), { .out = Bind::Uav(smooth2), .color = Bind::Srv(smooth), .cocInput = Bind::Srv(coc) },
						Groups(width), Groups(height));
					dispatch("smooth-2", entry(L"CS_PostSmoothing2AndFocusing"),
						{ .out = Bind::Uav(output), .color = Bind::Srv(smooth), .cocInput = Bind::Srv(coc), .postSmoothInput = Bind::Srv(smooth2) },
						Groups(width), Groups(height));
				}
				a_builder.SetCurrent(output);
				// bound keeps the custom aperture while the build runs.
				return MakeRun([this, built, constants, samples, blurs, measures, untouched, bound](const CommitContext& a_commit, PostProcessFeature& a_feature) {
					// The chain commits only frames it runs, after Update. Until the revision with a new build is adopted, the frame's
					// constants may name a shape this build does not bind, so they keep to the build's.
					DoF::Frame committed = frame;
					if (!built.customShape) {
						committed.constants.BokehMode = 0;
						committed.constants.HighlightShape = 0;
					}
					// Another aperture's samples and sizes do not fit the texture bound here.
					const bool newerShape = committed.constants.BokehMode == 1 && aperture.texture != bound.texture;
					if (newerShape) {
						committed.constants.HighlightShape = bound.constants.HighlightShape;
						committed.constants.CustomShapeRadiusScale = bound.constants.CustomShapeRadiusScale;
						committed.constants.BokehMaxRadius = bound.constants.BokehMaxRadius;
						committed.constants.TileDilateRadius = bound.constants.TileDilateRadius;
						committed.constants.NearMaxReachPx = bound.constants.NearMaxReachPx;
					}
					// The focus snaps when DoF did not run the previous frame or the history resets.
					const bool resetFocus = !focusHistory.Valid();
					FrameAnchors::AfterSubmit([this] { focusHistory.Written(); });
					// Without a target the focus stays where it was, so a new target eases in from there. Physical Lens may read it before the first
					// target, so a reset always writes it.
					if (committed.run || resetFocus)
						a_commit.Open(measures);
					a_commit.Open(committed.run ? blurs : untouched);
					a_commit.Write(constants, DoFLatch{ .cb = committed.constants, .resetFocus = resetFocus ? 1u : 0u });
					a_commit.Write(samples, newerShape ? bound.samples : static_cast<DoF&>(a_feature).BokehSamples(committed));
				});
			}

		private:
			/** @brief The build's passes, from Key's 4 words and Update's 3. */
			static DoFShape Built(const EffectInputs& a_inputs)
			{
				// A Cinematic Camera lens always gathers, since the compatibility blur cannot draw its aperture, and draws no custom shape.
				DoFShape built;
				const bool cameraLens = a_inputs.observed[0] != 0;
				built.adaptiveGather = cameraLens || a_inputs.key[0] != 0;
				built.gatherQuality = static_cast<std::size_t>(a_inputs.key[1]);
				built.postSmoothing = a_inputs.observed[1] != 0;
				built.customShape = !cameraLens && a_inputs.key[2] == 1 && a_inputs.observed[2] != 0;
				return built;
			}

			CustomAperture aperture;  // the last one used. Kept while none is, since a build may be for older words
			// Focus distance in km, updated in place each frame. Physical Lens reads it as a plain resource, so it is not declared.
			std::unique_ptr<GraphResources::Texture2D> focus;
			DoF::Frame frame;                                  // this frame's, from Update
			RenderGraph::Frame::TemporalHistory focusHistory;  // the last commit's focus, for the focus snap
		};
	}

	std::unique_ptr<Effect> MakeDoF() { return std::make_unique<DoFEffect>(); }
}
