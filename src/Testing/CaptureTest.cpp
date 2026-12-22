#include "Testing/CaptureTest.h"

#ifndef CS_RELEASE_PROFILE

#	include "Diagnostics/Capture/Capture.h"
#	include "Diagnostics/Capture/Section.h"
#	include "Diagnostics/Sections/Recovery.h"
#	include "Testing/Testing.h"
#	include "Utils/Switches.h"

#	include <Render/Runtime/EventQueue.h>

#	include <algorithm>
#	include <array>
#	include <atomic>
#	include <charconv>
#	include <optional>
#	include <stdexcept>
#	include <thread>

namespace Testing::CaptureTest
{
	namespace
	{
		namespace Capture = Diagnostics::Capture;
		using Capture::Phase;

		constexpr std::array<std::string_view, 6> kPhases{ "idle", "armed", "priming", "recording", "finishing", "packaging" };

		struct Order
		{
			enum class Kind : std::uint8_t
			{
				Capture,
				LastSession,
				CancelIn,
				CheckArmed  // the cancelled capture's folder is gone
			};
			Kind kind = Kind::Capture;
			float seconds = 0.0f;
			Phase phase = Phase::Idle;
			std::string section;  // cancel while it is armed, in whatever phase, instead of in phase
			std::uint32_t presents = 0;
		};

		struct Answer
		{
			enum class Kind : std::uint8_t
			{
				Cancelled,
				Checked
			};
			Kind kind = Kind::Cancelled;
			std::string error;
		};

		// Never destroyed: a thread may still push while the process ends.
		auto& orders = *new org::runtime::EventQueue<Order, 16>;    // steps to render
		auto& answers = *new org::runtime::EventQueue<Answer, 16>;  // render to steps
		std::atomic<std::uint32_t> taken{ 0 };                      // orders the render thread took

		// The render thread's.
		std::optional<Order> cancelling;
		std::uint32_t reachedPresents = 0;  // since what cancelling waits for came

		// The steps'.
		std::uint32_t sent = 0;
		bool cancelled = false, checkSent = false, checked = false;
		std::string cancelError;

		void Send(Order a_order)
		{
			++sent;
			orders.Push(std::move(a_order));
		}

		std::string ArmedNames()
		{
			std::string names;
			for (const auto& name : Capture::StillArmed())
				names += (names.empty() ? "" : ", ") + name;
			return names;
		}

		/** @brief Cancels in the asked phase and says what is still armed right after. */
		void CancelStep()
		{
			const auto now = Capture::CurrentPhase();
			const auto& section = cancelling->section;
			if (now == Phase::Idle) {
				answers.Push({ Answer::Kind::Cancelled, fmt::format("the capture ended without '{}' lasting that long", section.empty() ? kPhases[static_cast<std::size_t>(cancelling->phase)] : std::string_view(section)) });
				cancelling.reset();
				return;
			}
			const bool reached = section.empty() ? now == cancelling->phase : std::ranges::contains(Capture::StillArmed(), section);
			if (!reached || reachedPresents++ < cancelling->presents)
				return;
			logger::info("[TEST] cancelling the capture while {}, armed: {}", kPhases[static_cast<std::size_t>(now)], ArmedNames());
			Capture::Cancel();
			const auto left = ArmedNames();
			answers.Push({ Answer::Kind::Cancelled, left.empty() ? "" : fmt::format("still armed right after the cancel: {}", left) });
			cancelling.reset();
		}

		/** @brief Whether a capture's folder is in the log folder. */
		bool FolderThere()
		{
			const auto root = logger::log_directory();
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(root.value_or(std::filesystem::path{}), error))
				if (entry.is_directory(error) && entry.path().filename().string().starts_with("CS-Capture-"))
					return true;
			return false;
		}

		void TakeAnswers()
		{
			answers.Drain([](const Answer& a_answer) {
				(a_answer.kind == Answer::Kind::Cancelled ? cancelled : checked) = true;
				if (cancelError.empty())
					cancelError = a_answer.error;
			});
		}

		/** @brief A section with one fault. */
		class Faulty final : public Capture::Contributor
		{
		public:
			explicit Faulty(std::string a_fault) :
				fault(std::move(a_fault)) {}

			void Begin(Capture::Context&) override
			{
				armed = true;
				ThrowIn("begin");
			}
			bool Poll(Capture::Context&) override
			{
				ThrowIn("poll");
				return fault != "never";
			}
			void Sample(Capture::Context&) override { ThrowIn("sample"); }
			void End(Capture::Context&) override
			{
				ThrowIn("end");
				armed = false;
			}
			void Cancel() override { armed = armed && fault == "leak"; }
			bool Armed() const override { return armed; }
			void Write(Capture::Writer& a_writer) override
			{
				ThrowIn("write");
				if (fault == "cut-write")
					EndGame("a capture's files are half written");
				if (fault == "cut-zip")
					std::thread([zip = Capture::UnfinishedZip(a_writer.Folder())] {
						std::error_code error;
						while (std::filesystem::file_size(zip, error) < (1u << 20) || error)
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
						EndGame("a capture's zip is half written");
					}).detach();
				if (fault == "large")
					a_writer.Binary("test-large.bin", std::string(4096, 'x'));
			}

		private:
			[[noreturn]] static void EndGame(const char* a_when)
			{
				logger::info("[TEST] the game ends now: {}", a_when);
				spdlog::default_logger()->flush();
				::TerminateProcess(::GetCurrentProcess(), 1);
				std::abort();  // not reached
			}

			void ThrowIn(std::string_view a_call) const
			{
				if (fault == std::string("throw-").append(a_call))
					throw std::runtime_error("the test's fault");
			}

			const std::string fault;
			bool armed = false;
		};
	}

	void Install()
	{
		for (const auto& fault : ::Switches::List("CS_TEST_CAPTURE_SECTIONS")) {
			Capture::Register({ .name = "test " + fault, .stage = Capture::Stage::Window, .maxBytes = 1024, .deadline = std::chrono::milliseconds(500) },
				std::make_unique<Faulty>(fault));
			logger::info("[TEST] the diagnostic capture has the faulty section '{}'", fault);
		}
	}

	void OnFrameEnd()
	{
		orders.Drain([](const Order& a_order) {
			switch (a_order.kind) {
			case Order::Kind::CancelIn:
				cancelling = a_order;
				reachedPresents = 0;
				[[fallthrough]];
			case Order::Kind::Capture:
				Capture::Request(a_order.seconds, true);
				break;
			case Order::Kind::LastSession:
				if (!Diagnostics::Sections::Recovery::Package())
					logger::error("[TEST] nothing of the last session to package");
				break;
			case Order::Kind::CheckArmed:
				{
					const auto left = ArmedNames();
					answers.Push({ Answer::Kind::Checked, left.empty() ? "" : fmt::format("armed after the cancelled capture's folder went: {}", left) });
					break;
				}
			}
			taken.fetch_add(1, std::memory_order_release);
		});
		if (cancelling)
			CancelStep();
	}

	void Request(float a_seconds) { Send({ .seconds = a_seconds }); }
	void RequestLastSession() { Send({ .kind = Order::Kind::LastSession }); }

	bool RequestCancelled(const std::string& a_order, std::string& a_error)
	{
		const auto colon = a_order.find(':');
		const auto what = a_order.substr(0, colon);
		const auto phase = std::ranges::find(kPhases, std::string_view(what));
		const auto section = what.starts_with("section=") ? what.substr(8) : std::string{};
		std::uint32_t presents = 0;
		if (colon != std::string::npos)
			std::from_chars(a_order.data() + colon + 1, a_order.data() + a_order.size(), presents);
		if (section.empty() && (phase == kPhases.end() || phase == kPhases.begin())) {
			a_error = fmt::format("no capture phase and no section in '{}'", a_order);
			return false;
		}
		cancelled = checkSent = checked = false;
		cancelError.clear();
		Send({ .kind = Order::Kind::CancelIn, .seconds = 2.0f, .phase = section.empty() ? static_cast<Phase>(phase - kPhases.begin()) : Phase::Idle, .section = section, .presents = presents });
		return true;
	}

	bool Done() { return taken.load(std::memory_order_acquire) == sent && Capture::CurrentPhase() == Phase::Idle; }

	bool CancelSettled()
	{
		TakeAnswers();
		if (cancelled && !checkSent && Done() && !FolderThere()) {
			checkSent = true;
			Send({ .kind = Order::Kind::CheckArmed });
		}
		return checked;
	}

	bool CancelCheck(std::string& a_error)
	{
		a_error = cancelError;
		return a_error.empty();
	}
}

#else

namespace Testing::CaptureTest
{
	void Install() {}
	void OnFrameEnd() {}
	void Request(float) {}
	void RequestLastSession() {}
	bool RequestCancelled(const std::string&, std::string&) { return false; }
	bool Done() { return true; }
	bool CancelSettled() { return true; }
	bool CancelCheck(std::string&) { return true; }
}

#endif
