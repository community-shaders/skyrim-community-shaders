#include "Features/DrawcallLimitFix/Core/Render/Dropped.h"

#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Mode.h"

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <string>

namespace DCLF
{
	namespace
	{
		// Names logged per family and reason. Past them only the count is logged, at each power of ten.
		constexpr std::size_t kNamesPerReason = 8;

		struct Reason
		{
			std::uint64_t count = 0;
			std::set<std::string, std::less<>> names;
		};

		std::mutex lock;
		std::map<std::string, Reason, std::less<>> reasons;  // keyed "family: reason"
		std::atomic<std::uint64_t> total{ 0 };

		bool PowerOfTen(std::uint64_t a_value)
		{
			for (; a_value >= 10 && a_value % 10 == 0; a_value /= 10) {}
			return a_value == 1;
		}
	}

	bool DropsNoted()
	{
		static const bool graph = ::RenderGraph::Mode::Graph();
		return graph;
	}

	const char* LeftOutPhrase(bool a_plural)
	{
		if (DropsNoted())
			return a_plural ? "are not drawn" : "is not drawn";
		return a_plural ? "stay the engine's" : "stays the engine's";
	}

	bool CoverageStrict()
	{
		static const bool strict = SwitchEnabled(Switch::CoverageStrict);
		return strict;
	}

	std::uint64_t DroppedCount() { return total.load(std::memory_order_relaxed); }

	void NoteDropped(std::string_view a_family, std::string_view a_reason, std::string_view a_name)
	{
		if (!DropsNoted())
			return;
		total.fetch_add(1, std::memory_order_relaxed);
		{
			std::scoped_lock guard(lock);
			auto& reason = reasons[fmt::format("{}: {}", a_family, a_reason)];
			++reason.count;
			if (reason.names.size() < kNamesPerReason && reason.names.emplace(a_name).second)
				logger::warn("[DCLF] {}: '{}' is not drawn: {}{}", a_family, a_name, a_reason,
					reason.names.size() == kNamesPerReason ? " (further ones of this reason are counted, not named)" : "");
			else if (PowerOfTen(reason.count) && reason.count >= 10)
				logger::warn("[DCLF] {}: {} objects not drawn so far: {}", a_family, reason.count, a_reason);
		}
		if (CoverageStrict())
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Refused, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("{}: '{}' is not drawn: {}", a_family, a_name, a_reason));
	}
}
