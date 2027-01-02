// frame/: one whole frame as the GPU got it (OpenRenderGraph/Capture.h).

#include "FrameRecords.h"

#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "State.h"

namespace Diagnostics::Sections
{
	namespace
	{
		/** @brief sizes.json: a pass that kept an older size than the frame's is found with it. */
		std::string Sizes()
		{
			const auto history = RenderGraph::Frame::SizeHistory::Take();
			const auto size = [](const RenderGraph::Frame::SizeHistory::Size& a_size) { return json::array({ a_size.width, a_size.height }); };
			const auto list = [&](const std::vector<RenderGraph::Frame::SizeHistory::Size>& a_sizes) {
				auto out = json::array();
				for (const auto& each : a_sizes)
					out.push_back(size(each));
				return out;
			};
			json j;
			j["render"] = size(history.render);
			j["display"] = size(history.display);
			j["renderSizes"] = list(history.renderSizes);
			j["displaySizes"] = list(history.displaySizes);
			return Capture::JsonText(j);
		}

		std::weak_ptr<const org::capture::FrameRecord> played;

		class FrameCapture final : public Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				return RenderGraphRuntime::Get().Host() ? std::string{} : "the render graph is not running";
			}

			void Begin(Capture::Context& a_context) override
			{
				take.Begin(a_context.Now());
			}

			bool Poll(Capture::Context& a_context) override
			{
				if (!take.Poll(a_context.LastPoll()))
					return false;
				played = take.record;
				return true;
			}

			void Cancel() override
			{
				take.Cancel();
			}

			bool Armed() const override { return take.Running(); }

			void Write(Capture::Writer& a_writer) override
			{
				const auto taken = std::exchange(take.record, nullptr);
				if (!taken) {
					a_writer.Note("frame/", fmt::format("failed: {}", take.failure.empty() ? "nothing was taken" : take.failure));
					return;
				}
				WriteFiles(a_writer, taken->files, "frame/", "frame/files");
				a_writer.Text("frame/sizes.json", Sizes(), "frame/files");
				a_writer.Note("frame/", FrameNote(*taken));
			}

		private:
			FrameTake take;
		};
	}

	std::string EpochName(std::uint32_t a_epoch)
	{
		using Segment = RenderGraphRuntime::Segment;
		for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Segment::Count); ++i)
			if (RenderGraphRuntime::EpochOf(static_cast<Segment>(i)) == a_epoch)
				return RenderGraphRuntime::SegmentName(static_cast<Segment>(i));
		return {};
	}

	void FrameTake::Begin(const Capture::Keys& a_keys)
	{
		record.reset();
		failure.clear();
		org::capture::Request request{
			.worker =
				[](std::function<void()> a_job) {
					return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "frame capture", std::move(a_job));
				},
			.epochName = &EpochName,
			.backend = RenderGraph::Backend::IsD3D12() ? "d3d12" : "vulkan",
			.keys = {
				{ "frame", std::to_string(a_keys.frame) },
				{ "renderFrame", std::to_string(a_keys.renderFrame + 1) },
				{ "snapshot", std::to_string(a_keys.snapshot) },
				{ "qpc", std::to_string(a_keys.qpc) },
			},
		};
		running = org::capture::Begin(*RenderGraphRuntime::Get().Host(), std::move(request), failure);
	}

	bool FrameTake::Poll(bool a_last)
	{
		using org::capture::State;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!running || !host)
			return true;
		const auto state = org::capture::Poll(*host);
		if (state == State::Ready)
			record = org::capture::Take(*host);
		else if (state == State::Failed)
			failure = org::capture::Failure();
		else if (state == State::Idle)
			failure = "it was dropped";
		else if (a_last) {
			failure = state == State::Taking ? "the frame did not end in time" : "the frame's files were not ready in time";
			Cancel();
		} else
			return false;
		running = false;
		return true;
	}

	void FrameTake::Cancel()
	{
		record.reset();
		auto* host = RenderGraphRuntime::Get().Host();
		if (std::exchange(running, false) && host)
			org::capture::Cancel(*host);
	}

	std::string FrameNote(const org::capture::FrameRecord& a_record)
	{
		return fmt::format("ok, {} submissions, {} lists, {} recordings, {} passes, {} commands, {} opaque{}{}", a_record.submissions, a_record.lists, a_record.recordings,
			a_record.passes, a_record.commands, a_record.opaque, a_record.unlogged ? fmt::format("; {} lists without their commands", a_record.unlogged) : "",
			a_record.cut ? fmt::format("; {} recordings over the log's limit", a_record.cut) : "");
	}

	void WriteFiles(Capture::Writer& a_writer, const std::vector<org::capture::FrameRecord::File>& a_files, std::string_view a_folder, std::string_view a_section)
	{
		for (const auto& file : a_files) {
			if (a_writer.Cancelled())
				return;
			const auto name = std::string(a_folder) + file.name;
			if (file.name.ends_with(".bin"))
				a_writer.Binary(name, file.bytes, a_section);
			else
				a_writer.Text(name, file.bytes, a_section);
		}
	}

	std::shared_ptr<const org::capture::FrameRecord> PlayedFrame() { return played.lock(); }

	void RegisterFrameCapture()
	{
		Capture::Register({ .name = "frame/", .stage = Capture::Stage::AsPlayed, .deadline = std::chrono::milliseconds(8000), .order = Capture::kOrderFrame },
			std::make_unique<FrameCapture>());
	}
}
