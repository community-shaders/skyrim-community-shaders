
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/FrameCamera.h"

#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "State.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>

#include <array>
#include <atomic>
#include <cstring>
#include <span>
#include <vector>

namespace SharedConstants
{
	namespace
	{
		enum Block : std::uint32_t
		{
			kFrameBuffer,
			kSharedData,
			kFeatureData,
			kBlocks
		};

		constexpr std::array<const char*, kBlocks> kNames{ "cs.shared.frame-buffer", "cs.shared.shared-data", "cs.shared.feature-data" };

		constexpr std::uint32_t Align256(std::uint32_t a_bytes) { return (a_bytes + 255u) & ~255u; }

		// One per step of a segment. A step past the last would read another's values.
		constexpr auto kUploadPoints = static_cast<std::uint32_t>(RenderGraph::Frame::Recipes::Table::kMaxSteps);

		using PointBuffers = std::array<std::shared_ptr<org::Buffer>, kBlocks>;

		struct Buffers
		{
			std::array<std::vector<PointBuffers>, RenderGraph::Frame::kSegments> points;  // per segment, a set per step
			std::array<std::uint32_t, kBlocks> bytes{};
			std::array<std::uint32_t, kBlocks> offsets{};                         // offset in a latch region
			std::array<std::shared_ptr<org::LatchBlock>, kUploadPoints> latches;  // per upload point; a run allocates its region on request
		};

		std::shared_ptr<const Buffers>& Shared()
		{
			static std::shared_ptr<const Buffers> s_buffers;
			return s_buffers;
		}

		/** @brief The drawn frame's own camera. The engine's block holds whatever view it set last. Passes with another camera use their own
		*  constants. */
		const globals::FrameBuffer& FrameOf(RenderGraph::Frame::SegmentId a_segment)
		{
			using RenderGraph::Frame::SegmentId;
			// The engine sets the main camera unjittered for the sun's query and for the post chain.
			const bool post = a_segment == SegmentId::Sun || a_segment == SegmentId::Ui;
			return post ? Snapshot::FrameCamera::Post().data : Snapshot::FrameCamera::Main().data;
		}

		/** @brief The bytes of each block now, empty where CS has not uploaded one yet. */
		std::array<std::span<const std::byte>, kBlocks> Sources(RenderGraph::Frame::SegmentId a_segment)
		{
			std::array<std::span<const std::byte>, kBlocks> sources{};
			const auto& frame = FrameOf(a_segment);
			sources[kFrameBuffer] = std::as_bytes(std::span(&frame, 1));
			if (auto* state = globals::state) {
				sources[kSharedData] = std::as_bytes(std::span(&state->lastSharedData, 1));
				sources[kFeatureData] = state->lastFeatureData;
			}
			return sources;
		}

		struct UploadBindings
		{
			std::vector<std::pair<std::uint32_t, std::array<org::ResourceBindingToken, kBlocks>>> targets;  // by upload point
		};

		struct UploadFrame
		{
			std::shared_ptr<const Buffers> buffers;
		};

		class UploadPass final : public org::TypedRenderGraphPass<UploadPass, UploadFrame, UploadBindings>
		{
		public:
			UploadPass(std::shared_ptr<const Buffers> a_buffers, std::uint32_t a_segment, std::uint64_t a_points) :
				buffers(std::move(a_buffers)), segment(a_segment), points(a_points) {}

			UploadBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				UploadBindings bindings{};
				for (std::uint32_t point = 0; point < kUploadPoints; ++point) {
					if (!(points >> point & 1u))
						continue;
					auto& targets = bindings.targets.emplace_back(point, std::array<org::ResourceBindingToken, kBlocks>{}).second;
					for (std::uint32_t i = 0; i < kBlocks; ++i)
						targets[i] = a_builder.CopyDestination(buffers->points[segment].at(point)[i]);
				}
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>& a_out) const
			{
				a_out.push_back(reinterpret_cast<std::uintptr_t>(buffers.get()));
				a_out.push_back(points);
			}

			UploadFrame Prepare(const UploadBindings&, const org::PassPrepareContext&) const { return { buffers }; }

			static void Record(const UploadBindings& a_bindings, const UploadFrame& a_frame, org::PassRecordContext& a_recording)
			{
				for (const auto& [point, targets] : a_bindings.targets) {
					const auto region = a_frame.buffers->latches[point]->At(a_recording.Run());
					const auto source = region.buffer->GetAPIResource().GetHandle();
					for (std::uint32_t i = 0; i < kBlocks; ++i)
						a_recording.Commands().CopyBufferRegion(a_recording.Resolve(targets[i]).GetHandle(), 0, source,
							region.offset + a_frame.buffers->offsets[i], a_frame.buffers->bytes[i]);
				}
			}

		private:
			std::shared_ptr<const Buffers> buffers;
			std::uint32_t segment = 0;
			std::uint64_t points = 0;
		};
	}

	Bindings Declare(org::PassBuilder& a_builder)
	{
		// 0: the pass is not in a stage's step.
		const auto tag = a_builder.HostTag();
		if (!tag)
			throw std::logic_error("shared constants declared by a pass outside a stage's steps");
		const auto& buffers = Shared()->points.at((tag - 1) / kUploadPoints).at((tag - 1) % kUploadPoints);
		return {
			a_builder.ConstantBuffer(buffers[kFrameBuffer]).View(),
			a_builder.ConstantBuffer(buffers[kSharedData]).View(),
			a_builder.ConstantBuffer(buffers[kFeatureData]).View(),
		};
	}

	Handles Index(const org::RecordingContext& a_recording, const Bindings& a_bindings)
	{
		return { a_recording.Index(a_bindings.frameBuffer), a_recording.Index(a_bindings.sharedData), a_recording.Index(a_bindings.featureData) };
	}

	void Make()
	{
		if (Shared())
			RenderGraph::Fatal("shared constants", "made twice");
		auto* cs = globals::state;
		if (!RenderGraphRuntime::Get().Host() || !RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("shared constants", "the render graph does not run at setup");
		if (!cs || !cs->featureDataBytes)
			RenderGraph::Fatal("shared constants", "FeatureData was not sized before the render graph's setup (State::SetupResources)");
		try {
			auto buffers = std::make_shared<Buffers>();
			buffers->bytes = { static_cast<std::uint32_t>(sizeof(globals::FrameBuffer)),
				static_cast<std::uint32_t>(sizeof(::State::SharedDataCB)), cs->featureDataBytes };
			std::uint32_t regionBytes = 0;
			for (std::uint32_t i = 0; i < kBlocks; ++i) {
				buffers->offsets[i] = regionBytes;
				regionBytes += Align256(buffers->bytes[i]);
			}
			for (std::uint32_t segment = 0; segment < buffers->points.size(); ++segment)
				for (std::uint32_t point = 0; point < RenderGraph::Frame::Recipes::Table::StepCount(RenderGraph::Frame::Recipes::Table::CsStage(segment)); ++point) {
					auto& set = buffers->points[segment].emplace_back();
					for (std::uint32_t i = 0; i < kBlocks; ++i) {
						// D3D12's CBV range is whole 256-byte rows.
						const std::uint32_t size = Align256(buffers->bytes[i]);
						auto buffer = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Transient, rhi::HeapType::DeviceLocal, size);
						org::BufferBase::DescriptorRequirements views{};
						views.createCBV = true;
						views.cbvDesc = { 0, size };
						buffer->SetDescriptorRequirements(views);
						buffer->SetName(fmt::format("{}.{}.{}", kNames[i], segment, point));
						buffer->Materialize();
						set[i] = std::move(buffer);
					}
				}
			for (std::uint32_t point = 0; point < kUploadPoints; ++point)
				buffers->latches[point] = std::make_shared<org::LatchBlock>(point ? fmt::format("cs.shared.latch.{}", point) : std::string("cs.shared.latch"), regionBytes);
			const auto& bytes = buffers->bytes;
			logger::info("[ORG] Shared constants for graph passes: FrameBuffer {} B, SharedData {} B, FeatureData {} B", bytes[kFrameBuffer], bytes[kSharedData],
				bytes[kFeatureData]);
			Shared() = std::move(buffers);
		} catch (const std::exception& e) {
			RenderGraph::Fatal("shared constants", fmt::format("the buffers could not be made: {}", e.what()));
		}
	}

	bool Ready()
	{
		return Shared() != nullptr;
	}

	std::uint64_t TagOf(RenderGraph::Frame::SegmentId a_segment, std::uint32_t a_point)
	{
		return std::uint64_t{ 1 } + static_cast<std::uint32_t>(a_segment) * kUploadPoints + a_point;
	}

	std::shared_ptr<org::RenderPass> MakeUploadPass(RenderGraph::Frame::SegmentId a_segment, std::uint64_t a_points)
	{
		return std::make_shared<UploadPass>(Shared(), static_cast<std::uint32_t>(a_segment), a_points);
	}

	void Commit(RenderGraph::Frame::SegmentId a_segment, std::uint32_t a_point)
	{
		const auto& buffers = *Shared();
		const auto run = org::host::CurrentRun(*RenderGraphRuntime::Get().Host());
		const auto sources = Sources(a_segment);
		for (std::uint32_t i = 0; i < kBlocks; ++i) {
			// Left unwritten, a block reads zero. One that grew is cut to the buffer.
			const auto bytes = sources[i].first((std::min)(sources[i].size(), std::size_t{ buffers.bytes[i] }));
			if (!bytes.empty())
				buffers.latches[a_point]->Write(run, buffers.offsets[i], bytes);
		}
	}
}
