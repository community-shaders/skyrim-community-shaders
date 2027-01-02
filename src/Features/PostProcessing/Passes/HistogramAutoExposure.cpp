
#include "Features/PostProcessing/PostEffect.h"

#include "Features/DrawcallLimitFix.h"
#include "Features/PostProcessing/HistogramAutoExposure.h"
#include "Globals.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/GraphResources.h"
#include "State.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace PostChain
{
	namespace
	{
		constexpr const char* kShader = "PostProcessing/HistogramAutoExposure/histogram.cs.hlsl";
		constexpr std::uint32_t kBins = 256;

		enum Part : std::uint32_t
		{
			kHistogramPart,
			kAdaptationPart,
		};

		D3D11_BUFFER_DESC StructuredDesc(UINT a_count, UINT a_stride)
		{
			return CD3D11_BUFFER_DESC(a_count * a_stride, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, a_stride);
		}

		/** @brief The histogram and adaptation are kept for the session, and their first frame opens a gated CS_Reset. The readback copies every run. */
		class HistogramAutoExposureEffect final : public Effect
		{
		public:
			void Declare(PostProcessFeature&, RenderGraph::Frame::Dependencies&) override
			{
				using namespace RenderGraph::Frame;
				// The chain binds their graph resources, so they keep one version for the session.
				const GraphResources::Options history{ .lifetime = GraphResources::Lifetime::History };
				histogram = DeclareBuffer("PostProcessing::HistogramAutoExposure::Histogram", {}, [](const Inputs&) { return StructuredDesc(kBins, sizeof(std::uint32_t)); }, history);
				adaptation = DeclareBuffer("PostProcessing::HistogramAutoExposure::Adaptation", {}, [](const Inputs&) { return StructuredDesc(1, sizeof(float)); }, history);
				fill.Request();
			}

			void Update(PostProcessFeature& a_feature, std::vector<std::uint64_t>&) override
			{
				if (std::exchange(static_cast<HistogramAutoExposure&>(a_feature).restartRequested, false))
					restart.Request();
			}

			std::shared_ptr<Run> BuildRun(Builder& a_builder, const EffectInputs&) override
			{
				if (!readback)
					readback = MakeReadback("PostProcessing::HistogramAutoExposure::Readback",
						{ kBins * static_cast<std::uint32_t>(sizeof(std::uint32_t)), static_cast<std::uint32_t>(sizeof(float)) });
				a_builder.Register(*histogram);
				a_builder.Register(*adaptation);

				const auto constants = a_builder.ConstantLatch<HistogramAutoExposure::AutoExposureCB>();
				const auto input = a_builder.Current();
				const auto shape = a_builder.GetShape();
				const auto groups = HistogramAutoExposure::HistogramGroups(shape.width, shape.height);

				// Open on the buffers' first frame only.
				const auto resets = a_builder.When();
				a_builder.Dispatch({ .name = "reset",
					.shader = { kShader, L"CS_Reset" },
					.bindings = { Bind::Shared(), Bind::Unused(), Bind::Uav(histogram->Graph()), Bind::Uav(adaptation->Graph()), Bind::Latch(constants) },
					.when = resets });
				a_builder.Dispatch({ .name = "histogram",
					.shader = { kShader, L"CS_Histogram" },
					.bindings = { Bind::Shared(), Bind::Srv(input), Bind::Uav(histogram->Graph()), Bind::Uav(adaptation->Graph()), Bind::Latch(constants) },
					.groups = { groups[0], groups[1], 1 } });
				// Before CS_Average clears the histogram.
				a_builder.AddReadback("histogram-readback", *readback, kHistogramPart, histogram->Graph());
				a_builder.Dispatch({ .name = "average",
					.shader = { kShader, L"CS_Average" },
					.bindings = { Bind::Shared(), Bind::Unused(), Bind::Uav(histogram->Graph()), Bind::Uav(adaptation->Graph()), Bind::Latch(constants) } });
				a_builder.AddReadback("adaptation-readback", *readback, kAdaptationPart, adaptation->Graph());
				a_builder.Publish(Published::kAdaptation, Image{ adaptation->Graph(), DXGI_FORMAT_UNKNOWN });
				a_builder.PublishLatch(Published::kAutoExposureConstants, constants);
				return MakeRun(
					[this, constants, resets](const CommitContext& a_commit, PostProcessFeature& a_feature) {
						auto& exposure = static_cast<HistogramAutoExposure&>(a_feature);
						const bool filling = fill.Due(), restarting = restart.Due();
						if (filling) {
							a_commit.Open(resets);
							fill.Take();
						}
						if (restarting)
							restart.Take();
						// A menu keeps one picture of the world, the last one drawn before the load hold ends. The eye must be adapted in it, as
						// it cannot adapt later: the map opened in a dark room would stay overexposed.
						const bool stillPicture = RenderGraph::Frame::Driver::Current().kind == RenderGraph::Frame::Kind::FrozenWorld && DrawcallLimitFix::PresentsHeld();
						a_commit.Write(constants, exposure.Constants(filling || restarting || stillPicture));
						readback->Commit(a_commit.Run());
						TakeReadbacks(exposure);
					},
					[this] { readback->Executed(); });
			}

		private:
			/** @brief The arrived readbacks, for the menu and the pre-exposure (State::UpdateSharedData). */
			void TakeReadbacks(HistogramAutoExposure& a_exposure)
			{
				if (const auto bins = readback->Take(kHistogramPart); bins.size() >= sizeof(std::uint32_t) * kBins)
					std::memcpy(a_exposure.histogramData.data(), bins.data(), sizeof(std::uint32_t) * kBins);
				if (const auto adapted = readback->Take(kAdaptationPart); adapted.size() >= sizeof(float)) {
					float value = 0.0f;
					std::memcpy(&value, adapted.data(), sizeof(value));
					if (std::isfinite(value) && value > 0.0f)
						a_exposure.meteredLuminance = value;
					a_exposure.adaptationReadbackFrame = static_cast<int64_t>(globals::state->frameCount);
				}
			}

			RenderGraph::Frame::DeclaredBuffer histogram;
			RenderGraph::Frame::DeclaredBuffer adaptation;
			std::shared_ptr<org::RunReadback> readback;
			RenderGraph::Frame::OneShot fill{ "the auto exposure buffers' first fill" };
			RenderGraph::Frame::OneShot restart{ "the auto exposure's restart" };  // the adaptation starts over, as after a shader recompile
		};
	}

	std::unique_ptr<Effect> MakeHistogramAutoExposure() { return std::make_unique<HistogramAutoExposureEffect>(); }
}
