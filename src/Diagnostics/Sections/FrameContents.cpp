// The capture's anchor frame (Anchor.h): frame/contents.*, what every pass of it wrote, copied right after the pass
// (org::capture::ContentsRequest), and frame/b/, the submissions that made it.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Anchor.h"
#include "ContentsFile.h"
#include "FrameRecords.h"

#include "Features/RenderDoc.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"
#include "Utils/Switches.h"

#include <Render/RenderGraph/ScheduleTrace.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <tuple>

namespace Diagnostics::Anchor
{
	namespace
	{
		std::vector<std::unique_ptr<Client>>& Clients()
		{
			static std::vector<std::unique_ptr<Client>> clients;
			return clients;
		}
		// Whoever reads the result keeps it. The section lets go once its own files are written.
		std::weak_ptr<const Result> last;
	}

	void Add(std::unique_ptr<Client> a_client) { Clients().push_back(std::move(a_client)); }
	std::shared_ptr<const Result> Last() { return last.lock(); }
}

namespace Diagnostics::Sections
{
	namespace
	{
		using Segment = RenderGraphRuntime::Segment;
		using Clock = std::chrono::steady_clock;
		namespace Contents = org::capture;

		// For the clients, and then for every epoch's recording with copies. An epoch without one by then is reported.
		constexpr std::chrono::milliseconds kClientPatience{ 20000 }, kPatience{ 8000 };
		constexpr std::uint64_t kMegabyte = 1ull << 20;
		// Of the host memory for the copies: a picture for each pass that runs and of what each epoch leaves, and some buffers. A tester uploads
		// what it leaves in the zip, and more of it goes to whole textures and to the later pictures of passes that write several.
		constexpr std::uint64_t kBudget = 512 * kMegabyte;
		// A buffer up to this size is taken whole, when there is room.
		constexpr std::uint64_t kWholeBuffer = 4 * kMegabyte;

		// The order of the full copies (org::capture::CopyChoice). The first number comes before the reduced pictures.
		constexpr std::uint8_t kFirst = 1, kInputs = 2, kNamed = 3, kPart = 4, kBuffers = 5;

		// The frame's depth, motion and final image after their last writes. The composite's inputs have the rest that is wanted whole.
		constexpr std::array<std::string_view, 4> kNamedTextures{ "Engine::Depth::kMAIN", "Engine::kMOTION_VECTOR", "HDR::OutputTexture", "Engine::kFRAMEBUFFER" };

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

		struct Chosen
		{
			std::vector<std::uint32_t> epochs;  // empty: every one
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

		std::uint64_t Budget()
		{
			const auto text = Switches::Value("CS_CAPTURE_BUDGET_MB");
			std::uint64_t megabytes = 0;
			const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), megabytes);
			return error == std::errc{} && end == text.data() + text.size() ? megabytes * kMegabyte : kBudget;
		}

		Contents::ReduceProgram Reduce(const std::shared_ptr<const ComputeProgram>& a_program)
		{
			return { a_program->layout->GetHandle(), a_program->CurrentPipeline(), a_program };
		}

		/**
		 * @brief What the passes read that wrote the deferred composite's inputs, and what those read, by the stages' schedules. A shading
		 * pattern starts in one of them: the shadow mask, its screen-space shadows and depth, the ambient occlusion, the normals.
		 */
		std::set<std::string, std::less<>> CompositeFeeds()
		{
			std::vector<std::pair<std::set<std::string>, std::set<std::string>>> passes;  // what each reads and writes, up to the composite
			std::set<std::string> frontier;
			for (const auto& stage : RenderGraph::Frame::Recipes::StageTraces()) {
				if (!stage.trace)
					continue;
				std::vector<const org::ScheduleTrace::Pass*> ordered;
				for (const auto& pass : stage.trace->passes)
					ordered.push_back(&pass);
				std::ranges::stable_sort(ordered, [](const auto* a_left, const auto* a_right) { return std::tie(a_left->batch, a_left->position) < std::tie(a_right->batch, a_right->position); });
				for (const auto* pass : ordered) {
					auto& [reads, writes] = passes.emplace_back();
					for (const auto& access : pass->accesses)
						if (access.resource < stage.trace->resources.size() && stage.trace->resources[access.resource].hasLayout)
							(access.write ? writes : reads).insert(stage.trace->resources[access.resource].name);
					if (pass->name == Anchor::kComposite) {
						frontier = reads;
						break;
					}
				}
				if (!frontier.empty())
					break;
			}
			std::set<std::string, std::less<>> feeds(frontier.begin(), frontier.end());
			for (int level = 0; level < 2; ++level) {
				std::set<std::string> next;
				// Every writer, since the schedule does not say which of them run in the frame.
				for (const auto& [reads, writes] : passes)
					if (std::ranges::any_of(writes, [&](const std::string& a_name) { return frontier.contains(a_name); }))
						for (const auto& name : reads)
							if (feeds.insert(name).second)
								next.insert(name);
				frontier = std::move(next);
			}
			return feeds;
		}

		/** @brief What to take of each write. Asked on the render graph's host thread. */
		struct Policy
		{
			Chosen chosen;
			std::set<std::string, std::less<>> feeds;
			std::uint32_t displayWidth = 0, displayHeight = 0;
			// Whole textures around the composite, not only their middle: with more room than the default gives.
			bool whole = false;

			/** @brief A reduced grid's worth of display pixels at the middle of the screen, in a_info's texels. */
			Contents::CopyChoice::Part Middle(const Contents::WriteInfo& a_info) const
			{
				const auto part = [](std::uint32_t a_size, std::uint32_t a_display, std::uint32_t a_pixels, std::uint32_t& a_at, std::uint32_t& a_length) {
					a_length = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::lround(double(a_pixels) * a_size / a_display)), 1u, a_size);
					a_at = (a_size - a_length) / 2;
				};
				Contents::CopyChoice::Part middle;
				if (displayWidth && displayHeight) {
					part(a_info.width, displayWidth, Contents::ContentsRequest::kGridWidth, middle.x, middle.width);
					part(a_info.height, displayHeight, Contents::ContentsRequest::kGridHeight, middle.y, middle.height);
				}
				return middle;
			}

			Contents::CopyChoice operator()(const Contents::WriteInfo& a_info) const
			{
				for (const auto& client : Anchor::Clients())
					if (const auto choice = client->Choose(a_info))
						return *choice;
				Contents::CopyChoice choice;
				const auto take = [&](std::uint8_t a_order) {
					choice.full = whole ? a_order : kPart;
					if (!whole)
						choice.part = Middle(a_info);
				};
				if (!a_info.texture) {
					choice.full = !a_info.input && a_info.bytes <= kWholeBuffer ? kBuffers : 0;
					return choice;
				}
				if ((chosen.fullAliased && a_info.aliased && !a_info.input) ||
					std::ranges::any_of(chosen.full, [&](const std::string& a_part) { return !a_info.input && a_info.name.find(a_part) != std::string_view::npos; })) {
					choice.full = kFirst;
				} else if (a_info.pass == Anchor::kComposite) {
					if (a_info.input && std::ranges::find(Anchor::kSurface, a_info.name) != Anchor::kSurface.end())
						choice.full = kFirst;
					else
						take(kInputs);
				} else if (!a_info.input && a_info.last && std::ranges::find(kNamedTextures, a_info.name) != kNamedTextures.end()) {
					take(kNamed);
				} else if (!a_info.input && a_info.last && feeds.contains(a_info.name) &&
						   (whole || std::uint64_t{ a_info.width } * a_info.height <= std::uint64_t{ displayWidth } * displayHeight)) {
					// Of a depth texture D3D12 copies no part, so a shadow map would come whole.
					choice.full = kPart;
					choice.part = Middle(a_info);
				}
				return choice;
			}
		};

		bool TakesInputs(std::string_view a_pass)
		{
			return a_pass == Anchor::kComposite || std::ranges::any_of(Anchor::Clients(), [&](const auto& a_client) { return a_client->WantsInputs(a_pass); });
		}

		/** @brief A pass's name with its lone 0s and 1s as one: the halves of a history pair take turns. */
		std::string FamilyOf(std::string_view a_pass)
		{
			const auto digit = [&](std::size_t a_at) { return a_at < a_pass.size() && a_pass[a_at] >= '0' && a_pass[a_at] <= '9'; };
			std::string family(a_pass);
			for (std::size_t i = 0; i < family.size(); ++i)
				if (family[i] == '1' && !digit(i + 1) && !(i && digit(i - 1)))
					family[i] = '0';
			return family;
		}

		/** @brief Which passes did not run in a_played, the frame of frame/, nor the other half of their pair. Null without that frame. */
		std::function<bool(std::string_view)> IdleSince(const Contents::FrameRecord* a_played)
		{
			if (!a_played || a_played->ran.empty())
				return {};
			auto ran = std::make_shared<std::set<std::string>>();
			for (const auto& pass : a_played->ran)
				ran->insert(FamilyOf(pass));
			return [ran](std::string_view a_pass) { return !ran->contains(FamilyOf(a_pass)); };
		}

		bool OnWorker(std::function<void()> a_job)
		{
			return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "frame contents", std::move(a_job));
		}

		Anchor::CameraNote CameraNow()
		{
			const auto& camera = Snapshot::FrameCamera::Main();
			const auto& eye = camera.GetCameraPosAdjust();
			const auto rows = [](const DirectX::SimpleMath::Matrix& a_matrix) {
				std::array<float, 16> out;
				std::memcpy(out.data(), &a_matrix, sizeof(out));
				return out;
			};
			return { .frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0,
				.ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()),
				.eye = { eye.x, eye.y, eye.z },
				.view = rows(camera.GetCameraView()),
				.viewProjection = rows(camera.GetCameraViewProj()) };
		}

		class AnchorFrame final : public Capture::Contributor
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

			void Begin(Capture::Context& a_context) override
			{
				result = std::make_shared<Anchor::Result>();
				result->played = PlayedFrame();
				result->firstFrame = a_context.Now().renderFrame;
				began = lastPoll = Clock::now();
				longest = {};
				frames = 0;
				copying = framing = false;
				step = Step::Clients;
				patience = began + kClientPatience;
				unknown.clear();
				const auto program = [](std::vector<std::pair<std::wstring, std::wstring>> a_defines) {
					return RenderGraph::Programs::Queue("Capture",
						ComputeProgram::Desc{ .source = "Capture/ContentsReduce.cs.hlsl", .constantWords = 4, .defines = std::move(a_defines) });
				};
				static const auto floats = program({}), integers = program({ { L"INTEGER", L"1" } }), volumes = program({ { L"VOLUME", L"1" } });
				programs = { floats, integers, volumes };
				for (const auto& client : Anchor::Clients())
					client->Begin();
			}

			bool Poll(Capture::Context& a_context) override
			{
				auto* host = RenderGraphRuntime::Get().Host();
				if (step == Step::Done || !host)
					return true;
				const auto now = Clock::now();
				longest = (std::max)(longest, now - std::exchange(lastPoll, now));
				++frames;
				if (step == Step::Clients) {
					const bool late = now > patience || a_context.LastPoll();
					bool ready = std::ranges::all_of(programs, [](const auto& a_program) { return a_program.Ready(); });
					if (!ready && late)
						result->noContents = "its shaders were not built in time";
					for (const auto& client : Anchor::Clients())
						ready = client->Ready(late) && ready;
					if (!ready && !late)
						return false;
					// After the clients, whose passes make the graphs' next revision: the request's memory is given out once.
					if (result->noContents.empty())
						AskForContents(*host);
					patience = now + (WithRenderDoc() ? 10 * kPatience : kPatience);
					step = Step::Recordings;
					return false;
				}
				if (step == Step::Recordings) {
					const auto state = copying ? Contents::PollContents(*host) : Contents::State::Prepared;
					bool ready = state != Contents::State::Taking;
					const bool late = now > patience || a_context.LastPoll();
					for (const auto& client : Anchor::Clients())
						ready = client->Ready(late) && ready;
					// An epoch may have no recording with copies now. The others' are worth having.
					if (ready || late)
						Arm(*host, a_context, state);
					return false;
				}
				if (step == Step::Armed) {
					result->anchorFrame = a_context.Now().renderFrame;
					result->cameras.push_back(CameraNow());
					for (const auto& client : Anchor::Clients())
						client->Taken();
					step = Step::Files;
				}
				const bool last = a_context.LastPoll();
				if (copying) {
					const auto state = Contents::PollContents(*host);
					if (state == Contents::State::Ready)
						result->contents = Contents::TakeContents(*host);
					else if (state == Contents::State::Failed)
						result->noContents = Contents::ContentsFailure();
					else if (last) {
						result->noContents = "the copies were not ready in time";
						Contents::CancelContents(*host);
					}
					copying = !result->contents && result->noContents.empty();
				}
				if (framing) {
					const auto state = Contents::Poll(*host);
					if (state == Contents::State::Ready)
						result->frame = Contents::Take(*host);
					else if (state == Contents::State::Failed)
						result->noFrame = Contents::Failure();
					else if (state == Contents::State::Idle)
						result->noFrame = "it was dropped";
					else if (last) {
						result->noFrame = "the frame's files were not ready in time";
						DropFrameCapture();
					}
					framing = !result->frame && result->noFrame.empty();
				}
				if (copying || framing)
					return false;
				result->presents = frames;
				result->milliseconds = Milliseconds(now - began);
				step = Step::Done;
				Anchor::last = result;
				return true;
			}

			void Cancel() override
			{
				if (auto* host = RenderGraphRuntime::Get().Host()) {
					if (std::exchange(copying, false))
						Contents::CancelContents(*host);
					if (std::exchange(framing, false))
						DropFrameCapture();
				}
				if (result)
					for (const auto& client : Anchor::Clients())
						client->Cancel();
				step = Step::Done;
				result.reset();
			}

			bool Armed() const override { return copying || framing || (result && step != Step::Done); }

			void Write(Capture::Writer& a_writer) override
			{
				const auto taken = std::exchange(result, nullptr);
				if (!taken)
					return;
				a_writer.Manifest("anchorRenderFrame", taken->anchorFrame);
				if (taken->frame) {
					WriteFiles(a_writer, taken->frame->files, "frame/b/", "frame/b/files");
					a_writer.Note("frame/b/", FrameNote(*taken->frame));
				} else
					a_writer.Note("frame/b/", fmt::format("failed: {}", taken->noFrame.empty() ? "nothing was taken" : taken->noFrame));
				if (!taken->contents) {
					a_writer.Note("frame/contents", fmt::format("failed: {}", taken->noContents.empty() ? "nothing was taken" : taken->noContents));
					return;
				}
				const auto& contents = *taken->contents;
				const auto packed = PackContents(contents);
				WriteFiles(a_writer, packed.files, "frame/", "frame/contents files");
				a_writer.Manifest("contents", { { "budgetBytes", budget }, { "hostBytes", contents.hostBytes }, { "deviceBytes", contents.deviceBytes }, { "repeats", packed.repeats }, { "elsewhere", packed.elsewhere }, { "overBudget", contents.overBudget } });
				std::string left = unknown.empty() ? "" : fmt::format("; no epoch {}", unknown);
				if (!contents.overBudget.empty())
					left += fmt::format("; {} copies over the budget of {} MB", contents.overBudget.size(), budget / kMegabyte);
				for (const auto& each : contents.failed)
					left += "; without " + each;
				const auto megabytes = [](std::uint64_t a_bytes) { return static_cast<double>(a_bytes) / kMegabyte; };
				a_writer.Note("frame/contents", fmt::format("{}{} copies of {} passes in {} epochs ({} skipped the run), {} left out, {:.1f} MB device and {:.1f} MB host memory, recorded in {:.1f} ms; {} frames in {:.0f} ms, the longest {:.0f} ms{}",
													contents.epochs ? "ok, " : "failed: ", contents.copies, contents.passes, contents.epochs, contents.skipped, contents.left, megabytes(contents.deviceBytes),
													megabytes(contents.hostBytes), contents.recordMilliseconds, taken->presents, taken->milliseconds, Milliseconds(longest), left));
			}

		private:
			enum class Step : std::uint8_t
			{
				Clients,     // and the shaders
				Recordings,  // with copies, of every epoch that runs
				Armed,       // the frame that runs now is the anchor
				Files,
				Done
			};

			static double Milliseconds(Clock::duration a_time) { return std::chrono::duration<double, std::milli>(a_time).count(); }

			void AskForContents(org::GraphHost& a_host)
			{
				auto policy = std::make_shared<Policy>();
				policy->chosen = Choose(Setting());
				unknown = policy->chosen.unknown;
				policy->feeds = CompositeFeeds();
				const auto display = RenderGraph::Frame::SizeHistory::Display();
				policy->displayWidth = display.width;
				policy->displayHeight = display.height;
				budget = Budget();
				policy->whole = budget > kBudget;
				Contents::ContentsRequest request{
					.worker = &OnWorker,
					.epochName = &EpochName,
					.deviceOwner = RenderGraphRuntime::Get().DeviceOwner(),
					.epochs = policy->chosen.epochs,
					.reduce = Reduce(programs[0].Get()),
					.reduceInteger = Reduce(programs[1].Get()),
					.reduceVolume = Reduce(programs[2].Get()),
					.policy = [policy](const Contents::WriteInfo& a_info) { return (*policy)(a_info); },
					.inputs = &TakesInputs,
					.idle = IdleSince(result->played.get()),
					.hostBytes = budget,
					.around = WithRenderDoc() ? &AroundRun : nullptr,
				};
				copying = Contents::BeginContents(a_host, std::move(request), result->noContents);
			}

			void Arm(org::GraphHost& a_host, Capture::Context& a_context, Contents::State a_state)
			{
				// Without an epoch that can take copies the request ended already, and Files gets what it says.
				if (copying && (a_state == Contents::State::Prepared || a_state == Contents::State::Taking))
					(void)Contents::ArmContents(a_host);
				const auto keys = a_context.Now();
				framing = Contents::Begin(a_host, FrameRequest(keys, keys.renderFrame + 1), result->noFrame);
				result->cameras.push_back(CameraNow());
				for (const auto& client : Anchor::Clients())
					client->Armed(a_context);
				step = Step::Armed;
			}

			std::shared_ptr<Anchor::Result> result;
			std::array<RenderGraph::Programs::Fixed<ComputeProgram>, 3> programs;
			Step step = Step::Done;
			bool copying = false, framing = false;
			std::string unknown;
			std::uint64_t budget = 0;
			std::uint32_t frames = 0;
			Clock::time_point began, patience, lastPoll;
			Clock::duration longest{};
		};
	}

	void RegisterFrameContents()
	{
		if (Switches::Off("CS_CAPTURE_CONTENTS"))
			return;
		// First of its stage: the others there read it, or change the frames.
		Capture::Register({ .name = "frame/contents", .stage = Capture::Stage::Contents, .perturbs = Capture::Perturbs::Yes, .maxBytes = 2ull << 30, .deadline = std::chrono::milliseconds(WithRenderDoc() ? 120000 : 45000), .order = -5 },
			std::make_unique<AnchorFrame>());
	}
}
