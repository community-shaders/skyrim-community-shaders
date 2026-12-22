// frame/contents: what the passes of chosen epochs wrote, copied right after each pass in one run (org::capture::ContentsRequest).

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SectionsInternal.h"

#include "Features/RenderDoc.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Capture.h>

namespace Diagnostics::Sections
{
	namespace
	{
		using Segment = RenderGraphRuntime::Segment;

		// For an epoch's run with copies. The section's deadline leaves the worker time for the files after it.
		constexpr std::chrono::milliseconds kPatience{ 6000 };

		// For a test that compares the copies with a replay of the same run.
		bool WithRenderDoc()
		{
			static const bool on = Switches::On("CS_TEST_CONTENTS_RENDERDOC");
			return on;
		}
		void AroundRun(bool a_begins)
		{
			auto& renderDoc = globals::features::renderDoc;
			a_begins ? renderDoc.BeginSpan() : renderDoc.EndSpan();
		}

		std::string EpochName(std::uint32_t a_epoch)
		{
			for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Segment::Count); ++i)
				if (RenderGraphRuntime::EpochOf(static_cast<Segment>(i)) == a_epoch)
					return RenderGraphRuntime::SegmentName(static_cast<Segment>(i));
			return {};
		}

		struct Chosen
		{
			std::vector<std::uint32_t> epochs;
			std::vector<std::string> full;
			bool fullAliased = false;
			std::string unknown;
		};

		/** @brief CS_CAPTURE_CONTENTS: epoch names, and full:<part of a texture's name> or full:* for the textures copied whole, with ; between. */
		Chosen Choose(std::string_view a_text)
		{
			Chosen chosen;
			while (!a_text.empty()) {
				const auto end = (std::min)(a_text.find(';'), a_text.size());
				const std::string entry(a_text.substr(0, end));
				a_text.remove_prefix((std::min)(end + 1, a_text.size()));
				if (entry.empty())
					continue;
				if (entry == "full:*")
					chosen.fullAliased = true;
				else if (entry.starts_with("full:"))
					chosen.full.push_back(entry.substr(5));
				else {
					bool found = false;
					for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Segment::Count) && !found; ++i)
						if (found = RenderGraphRuntime::SegmentName(static_cast<Segment>(i)) == entry; found)
							chosen.epochs.push_back(RenderGraphRuntime::EpochOf(static_cast<Segment>(i)));
					if (!found)
						chosen.unknown += (chosen.unknown.empty() ? "" : ", ") + entry;
				}
			}
			return chosen;
		}

		const std::string& Setting()
		{
			static const std::string text = Switches::Value("CS_CAPTURE_CONTENTS");
			return text;
		}

		org::capture::ReduceProgram Reduce(const std::shared_ptr<const ComputeProgram>& a_program)
		{
			return { a_program->layout->GetHandle(), a_program->CurrentPipeline(), a_program };
		}

		class FrameContents final : public Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				if (!RenderGraph::Mode::Native())
					return "only the native modes record their epochs ahead";
				if (!RenderGraphRuntime::Get().Host())
					return "the render graph is not running";
				return {};
			}

			void Begin(Capture::Context&) override
			{
				record.reset();
				failure.clear();
				armed = asked = settled = false;
				chosen = Choose(Setting());
				if (chosen.epochs.empty()) {
					failure = "no epoch is named";
					return;
				}
				const auto program = [](std::vector<std::pair<std::wstring, std::wstring>> a_defines) {
					return RenderGraph::Programs::Queue("Capture",
						ComputeProgram::Desc{ .source = "Capture/ContentsReduce.cs.hlsl", .constantWords = 4, .defines = std::move(a_defines) });
				};
				static const auto floats = program({}), integers = program({ { L"INTEGER", L"1" } });
				programs = { floats, integers };
				armed = true;
			}

			bool Poll(Capture::Context& a_context) override
			{
				auto* host = RenderGraphRuntime::Get().Host();
				if (!armed || !host)
					return true;
				if (!asked) {
					if (!programs[0].Ready() || !programs[1].Ready()) {
						if (!a_context.LastPoll())
							return false;
						failure = "its shaders were not built in time";
						armed = false;
						return true;
					}
					org::capture::ContentsRequest request{
						.worker =
							[](std::function<void()> a_job) {
								return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "frame contents", std::move(a_job));
							},
						.epochName = &EpochName,
						.deviceOwner = RenderGraphRuntime::Get().DeviceOwner(),
						.epochs = chosen.epochs,
						.reduce = Reduce(programs[0].Get()),
						.reduceInteger = Reduce(programs[1].Get()),
						.full = chosen.full,
						.fullAliased = chosen.fullAliased,
						.around = WithRenderDoc() ? &AroundRun : nullptr,
					};
					asked = org::capture::BeginContents(*host, std::move(request), failure);
					armed = asked;
					began = a_context.Now().renderFrame;
					beganAt = lastPoll = std::chrono::steady_clock::now();
					longest = {};
					patience = std::chrono::steady_clock::now() + (WithRenderDoc() ? 10 * kPatience : kPatience);
					return !armed;
				}
				const auto now = std::chrono::steady_clock::now();
				longest = (std::max)(longest, now - std::exchange(lastPoll, now));
				auto state = org::capture::PollContents(*host);
				if (state == org::capture::State::Taking && !settled && now > patience) {
					// An epoch may have no run now (water out of sight). The others' copies are worth having.
					settled = true;
					org::capture::SettleContents(*host);
					state = org::capture::PollContents(*host);
				}
				if (state == org::capture::State::Ready) {
					record = org::capture::TakeContents(*host);
					frames = a_context.Now().renderFrame - began;
					lasted = now - beganAt;
				} else if (state == org::capture::State::Failed)
					failure = org::capture::ContentsFailure();
				else if (a_context.LastPoll()) {
					failure = "the copies were not ready in time";
					org::capture::CancelContents(*host);
				} else
					return false;
				armed = false;
				return true;
			}

			void Cancel() override
			{
				if (std::exchange(armed, false) && asked)
					if (auto* host = RenderGraphRuntime::Get().Host())
						org::capture::CancelContents(*host);
				record.reset();
			}

			bool Armed() const override { return armed; }

			void Write(Capture::Writer& a_writer) override
			{
				const auto taken = std::exchange(record, nullptr);
				if (!taken) {
					a_writer.Note("frame/contents", fmt::format("failed: {}", failure.empty() ? "nothing was taken" : failure));
					return;
				}
				for (const auto& file : taken->files) {
					if (a_writer.Cancelled())
						return;
					const auto name = "frame/" + file.name;
					if (file.name.ends_with(".bin"))
						a_writer.Binary(name, file.bytes, "frame/contents files");
					else
						a_writer.Text(name, file.bytes, "frame/contents files");
				}
				std::string left = chosen.unknown.empty() ? "" : fmt::format("; no epoch {}", chosen.unknown);
				for (const auto& each : taken->failed)
					left += "; without " + each;
				a_writer.Note("frame/contents", fmt::format("{}{} copies of {} passes ({} skipped the run), {} left out, {:.1f} MB device and {:.1f} MB host memory, recorded in {:.1f} ms; {} frames in {:.0f} ms, the longest {:.0f} ms{}",
													taken->failed.size() == chosen.epochs.size() ? "failed: " : "ok, ", taken->copies, taken->passes, taken->skipped, taken->left,
													static_cast<double>(taken->deviceBytes) / 1048576.0, static_cast<double>(taken->hostBytes) / 1048576.0, taken->recordMilliseconds, frames, Milliseconds(lasted), Milliseconds(longest), left));
			}

		private:
			static double Milliseconds(std::chrono::steady_clock::duration a_time) { return std::chrono::duration<double, std::milli>(a_time).count(); }

			Chosen chosen;
			std::array<RenderGraph::Programs::Fixed<ComputeProgram>, 2> programs;
			std::shared_ptr<const org::capture::ContentsRecord> record;
			std::string failure;
			std::uint64_t began = 0, frames = 0;
			std::chrono::steady_clock::time_point patience, beganAt, lastPoll;
			std::chrono::steady_clock::duration longest{}, lasted{};
			bool armed = false, asked = false, settled = false;
		};
	}

	void RegisterFrameContents()
	{
		if (Setting().empty())
			return;
		// Before the screen buffers, which build stages again.
		Capture::Register({ .name = "frame/contents", .stage = Capture::Stage::Contents, .perturbs = Capture::Perturbs::Yes, .maxBytes = 2ull << 30, .deadline = std::chrono::milliseconds(WithRenderDoc() ? 90000 : 10000), .order = -5 },
			std::make_unique<FrameContents>());
	}
}
