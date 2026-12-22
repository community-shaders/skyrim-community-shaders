// frame/: one whole frame as the GPU got it. ORG takes it (OpenRenderGraph/Capture.h). This file drives that from the capture and adds
// Community Shaders' keys.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SectionsInternal.h"

#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "State.h"

#include <OpenRenderGraph/Capture.h>

namespace Diagnostics::Sections
{
	namespace
	{
		std::string EpochName(std::uint32_t a_epoch)
		{
			using Segment = RenderGraphRuntime::Segment;
			for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Segment::Count); ++i)
				if (RenderGraphRuntime::EpochOf(static_cast<Segment>(i)) == a_epoch)
					return RenderGraphRuntime::SegmentName(static_cast<Segment>(i));
			return {};
		}

		/** @brief sizes.json: the sizes the session rendered at. A pass that kept an older one than the frame's is found with them. */
		std::string Sizes()
		{
			const auto history = RenderGraph::Frame::SizeHistory::Take();
			const auto size = [](const RenderGraph::Frame::SizeHistory::Size& a_size) { return json::array({ a_size.width, a_size.height }); };
			json j;
			j["render"] = size(history.render);
			j["display"] = size(history.display);
			j["renderSizes"] = json::array();
			for (const auto& each : history.renderSizes)
				j["renderSizes"].push_back(size(each));
			j["changes"] = json::array();
			for (const auto& change : history.changes)
				j["changes"].push_back({ { "frame", change.frame }, { "variable", change.variable }, { "change", change.change }, { "writer", change.writer } });
			j["dropped"] = history.dropped;
			return j.dump(1);
		}

		// A dropped capture still holds the graphs' runs. Render thread.
		bool releasing = false;

		void Drop()
		{
			if (auto* host = RenderGraphRuntime::Get().Host()) {
				org::capture::Cancel(*host);
				releasing = true;
			}
		}

		class FrameCapture final : public Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				if (!RenderGraph::Mode::Native())
					return fmt::format("the graphics mode is {}: only the native modes submit the whole frame through the render graph", RenderGraph::Mode::Name(RenderGraph::Mode::Current()));
				if (!RenderGraphRuntime::Get().Host())
					return "the render graph is not running";
				return {};
			}

			void Begin(Capture::Context& a_context) override
			{
				record.reset();
				failure.clear();
				const auto keys = a_context.Now();
				org::capture::Request request{
					.worker =
						[](std::function<void()> a_job) {
							return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "frame capture", std::move(a_job));
						},
					.epochName = &EpochName,
					.backend = RenderGraph::Backend::IsD3D12() ? "d3d12" : "vulkan",
					.keys = {
						{ "frame", std::to_string(keys.frame) },
						{ "renderFrame", std::to_string(keys.renderFrame) },
						{ "snapshot", std::to_string(keys.snapshot) },
						{ "qpc", std::to_string(keys.qpc) },
					},
				};
				armed = org::capture::Begin(*RenderGraphRuntime::Get().Host(), std::move(request), failure);
			}

			bool Poll(Capture::Context& a_context) override
			{
				auto* host = RenderGraphRuntime::Get().Host();
				if (!armed || !host)
					return true;
				const auto state = org::capture::Poll(*host);
				if (state == org::capture::State::Ready)
					record = org::capture::Take(*host);
				else if (state == org::capture::State::Failed)
					failure = org::capture::Failure();
				else if (state == org::capture::State::Idle)
					failure = "it was dropped";
				else if (a_context.LastPoll()) {
					failure = state == org::capture::State::Taking ? "the frame did not end in time" : "the frame's files were not ready in time";
					Drop();
				} else
					return false;
				armed = false;
				return true;
			}

			void Cancel() override
			{
				if (std::exchange(armed, false))
					Drop();
				record.reset();
			}

			bool Armed() const override { return armed; }

			void Write(Capture::Writer& a_writer) override
			{
				const auto taken = std::exchange(record, nullptr);
				if (!taken) {
					a_writer.Note("frame/", fmt::format("failed: {}", failure.empty() ? "nothing was taken" : failure));
					return;
				}
				for (const auto& file : taken->files) {
					if (a_writer.Cancelled())
						return;
					const auto name = "frame/" + file.name;
					if (file.name.ends_with(".bin"))
						a_writer.Binary(name, file.bytes, "frame/files");
					else
						a_writer.Text(name, file.bytes, "frame/files");
				}
				a_writer.Text("frame/sizes.json", Sizes(), "frame/files");
				a_writer.Note("frame/", fmt::format("ok, {} submissions, {} lists, {} recordings, {} passes, {} commands, {} opaque{}{}", taken->submissions, taken->lists,
											taken->recordings, taken->passes, taken->commands, taken->opaque,
											taken->unlogged ? fmt::format("; {} lists without their commands", taken->unlogged) : "",
											taken->cut ? fmt::format("; {} recordings over the log's limit", taken->cut) : ""));
			}

		private:
			std::shared_ptr<const org::capture::FrameRecord> record;
			std::string failure;
			bool armed = false;
		};
	}

	void ReleaseFrameCapture()
	{
		if (!releasing)
			return;
		auto* host = RenderGraphRuntime::Get().Host();
		releasing = host && org::capture::Poll(*host) != org::capture::State::Idle;
	}

	void RegisterFrameCapture()
	{
		// The frame as played, before any other section disturbs the frames.
		Capture::Register({ .name = "frame/", .stage = Capture::Stage::AsPlayed, .maxBytes = 512ull << 20, .deadline = std::chrono::milliseconds(8000), .order = -10 },
			std::make_unique<FrameCapture>());
	}
}
