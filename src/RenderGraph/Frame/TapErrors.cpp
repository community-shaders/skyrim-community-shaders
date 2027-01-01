#include "RenderGraph/Frame/TapErrors.h"

#include "RenderGraph/Backend.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"

#include <ORGModuleServices/ViolationPolicy.h>

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <set>

namespace RenderGraph::Frame::Driver
{
	namespace
	{
		constexpr std::uint32_t kErrors = static_cast<std::uint32_t>(TapError::Count);

		/** @brief Set at Begin. Any thread reads it for a message, so its fields may be of two frames. */
		struct ReportedFrame
		{
			std::atomic<std::uint64_t> number{ 0 };
			std::atomic<Kind> kind{ Kind::MainMenu };
			std::atomic<std::uint32_t> slot{ 0 };
		};

		ReportedFrame& Reported()
		{
			static ReportedFrame frame;
			return frame;
		}

		struct TapErrorText
		{
			TapError error;
			std::string_view name;
			std::string_view meaning;
		};
		constexpr std::array<TapErrorText, kErrors> kTapErrors{ {
			{ TapError::NotDeclared, "not declared", "a segment's tap fired in a frame whose description does not contain the segment" },
			{ TapError::Repeated, "repeated", "a segment's tap fired a second time in one frame" },
			{ TapError::NotInDescription, "not in the description", "a client had work at a tap whose passes the frame's description turned off" },
			{ TapError::Missing, "missing", "the frame declared a segment, and its tap did not fire by the next Begin" },
			{ TapError::SlotMismatch, "slot mismatch", "a segment's run was not the frame slot's published copy" },
			{ TapError::StaleRecording, "stale recording", "a recording bound a version that a slot replaced while it was made, so its work that frame is dropped" },
			{ TapError::HostMissing, "host missing", "a clear was still waiting for its host epoch at the next Begin" },
			{ TapError::LostToBuild, "lost to a build", "a build of a segment's graph took back its held ticket between two taps" },
			{ TapError::InstanceNotDeclared, "instance not declared", "a step's hook fired more often in one segment run than the frame declared instances of its client" },
			{ TapError::NoPass, "no CS pass", "an engine effect step fired, and CS has no pass for that step" },
			{ TapError::Refused, "refused", "a client could not draw the engine's work at its hook" },
			{ TapError::Untappable, "not tappable", "a step's client is not in the build its stage runs, and no build with it is coming" },
			{ TapError::Starved, "staged build starved", "a staged build's recordings were asked for again and again, so it would never switch in" },
			{ TapError::Unbacked, "unbacked engine target used", "GPU work reached an engine target that has no memory" },
			{ TapError::NotExecuted, "run not executed", "a skeleton clear or copy run did not execute what it took" },
			{ TapError::OwnEpoch, "own epoch", "work came at an anchor where no open stage of the frame has a place for it" },
			{ TapError::MissedSettingsWriter, "missed settings writer", "a bound setting changed with no settings event" },
			{ TapError::OutsideAdoption, "outside the adoption point", "a version was adopted or a build attached outside the frame's adoption point" },
			{ TapError::ClientInputChanged, "client input changed after it drew", "what a client's graphs are built for changed after it first drew" },
			{ TapError::LateChange, "late change", "a registration or structural build request came inside the frame, outside its adoption point" },
			{ TapError::EngineDraw, "engine draw", "an engine draw reached the context CS hands the engine, which has no path for it" },
			{ TapError::EngineWork, "engine work", "engine work (a clear, copy, map or query) reached the context CS hands the engine, which has no place for it" },
			{ TapError::Uncovered, "uncovered epoch", "work DCLF must draw was not drawn while DCLF draws" },
			{ TapError::SceneMismatch, "scene mismatch", "a Drawcall Limit Fix scene check found tracked state that the scene does not match" },
			{ TapError::DrawInputs, "draw inputs incomplete", "a Drawcall Limit Fix draw's inputs were incomplete" },
			{ TapError::Untaken, "one-time work not taken", "work that must happen once was due, and the frame had no pass that took it" },
		} };
		static_assert([] {
			for (std::uint32_t i = 0; i < kErrors; ++i)
				if (kTapErrors[i].error != static_cast<TapError>(i))
					return false;
			return true;
		}(),
			"kTapErrors lists every tap error in the enum's order");
	}

	const char* ModeName()
	{
		return ::RenderGraph::Backend::IsD3D12() ? "native D3D12 mode" : "native Vulkan mode";
	}

	namespace
	{
		/** @brief Counts tap errors by kind, or stops the game at the first with MismatchFatal. */
		org::services::ViolationPolicy& Violations()
		{
			static org::services::ViolationPolicy s_policy({
				.kinds = kErrors,
				.fatal = MismatchFatal(),
				.onFatal = [](std::string_view a_message) {
					RenderGraph::Fatal("frame tap error", fmt::format("{} Development builds stop here (CS_ORG_MISMATCH_FATAL=0 logs it instead).", a_message));
				},
				.errorLabel = "[ORG] frame tap error",
				.firstNote = "Its work is not drawn. Later errors of this kind are counted, not logged.",
				.warningLabel = "[ORG] rule violation warning raised",
				.warningNote = "The menu shows it until the game exits",
			});
			return s_policy;
		}
	}

	void RaiseViolationWarning(std::string_view a_kind)
	{
		Violations().RaiseWarning(a_kind);
	}

	std::vector<std::string> ViolationWarnings()
	{
		return Violations().Warnings();
	}

	bool MismatchFatal()
	{
		static const bool fatal = [] {
#if defined(CS_STOP_ON_MISMATCH)
			bool on = true;
#else
			bool on = false;
#endif
			if (Switches::IsSet("CS_ORG_MISMATCH_FATAL"))
				on = !Switches::Off("CS_ORG_MISMATCH_FATAL");
			logger::info("[ORG] declared frame: a mismatch between the schedule and the engine {} (CS_ORG_MISMATCH_FATAL=0/1)",
				on ? "stops the game" : "is logged once per kind, raises a menu warning, and its work is not drawn");
			return on;
		}();
		return fatal;
	}

	std::string SiteOf(const std::source_location& a_where)
	{
		std::string_view file = a_where.file_name();
		for (const std::string_view root : { "src/", "src\\" })
			if (const auto at = file.rfind(root); at != std::string_view::npos) {
				file.remove_prefix(at + root.size());
				break;
			}
		return fmt::format("{}:{}", file, a_where.line());
	}

	void NoteTapError(TapError a_error, SegmentId a_segment, std::string_view a_what, const std::source_location& a_where)
	{
		const auto& frame = Reported();
		const auto& text = kTapErrors[static_cast<std::size_t>(a_error)];
		const auto where = a_segment < SegmentId::Count ? fmt::format("{} segment", SegmentName(a_segment)) : std::string("hosted work");
		const auto message = fmt::format("{}: {} (tap error: {}). Frame {} ({}, slot {}), {}: {}. Raised at {}.", ModeName(),
			text.meaning, text.name, frame.number.load(std::memory_order_relaxed),
			KindName(frame.kind.load(std::memory_order_relaxed)), frame.slot.load(std::memory_order_relaxed), where, a_what,
			SiteOf(a_where));
		if (Violations().Note(static_cast<std::uint32_t>(a_error), message) == org::services::ViolationPolicy::Outcome::First)
			RaiseViolationWarning(fmt::format("tap error: {}", text.name));
	}

	void NoteUnbackedUse(std::string_view a_target, std::string_view a_what, const std::source_location& a_where)
	{
		if (!MismatchFatal()) {
			static std::mutex lock;
			static std::set<std::string, std::less<>> logged;
			std::scoped_lock guard(lock);
			if (logged.size() < 64 && logged.emplace(a_target).second)
				logger::error("[ORG] unbacked engine target used: {}; the operation is skipped (logged once per target)", a_what);
		}
		NoteTapError(TapError::Unbacked, SegmentId::Count, a_what, a_where);
	}

	void SetTapErrorFrame(const Description& a_frame)
	{
		auto& frame = Reported();
		frame.number.store(a_frame.frame, std::memory_order_relaxed);
		frame.kind.store(a_frame.kind, std::memory_order_relaxed);
		frame.slot.store(a_frame.slot, std::memory_order_relaxed);
	}
}
