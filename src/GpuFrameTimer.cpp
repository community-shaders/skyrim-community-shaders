#include "GpuFrameTimer.h"

#include "Globals.h"
#include "RenderGraph/GpuTimingSource.h"
#include "State.h"
#include "Utils/D3D.h"

#include <array>
#include <optional>

namespace GpuFrameTimer
{
	namespace
	{
		constexpr std::size_t kFrames = 8;
		constexpr std::uint32_t kMaxStamps = 2048;
		constexpr std::uint32_t kNone = ~0u;
		constexpr const char* kOutside = "Engine, other";

		struct OpenRange
		{
			std::string name;
			const char* section = "";
			std::uint32_t begin = kNone, end = kNone;
			std::uint32_t parent = kNone;
		};

		struct SectionMark
		{
			const char* name = "";
			std::uint32_t stamp = kNone;
		};

		struct Slot
		{
			winrt::com_ptr<ID3D11Query> disjoint;
			std::vector<winrt::com_ptr<ID3D11Query>> stamps;  // grown as frames need them, then reused
			std::uint32_t used = 0;
			std::uint32_t endStamp = kNone;
			std::uint64_t renderFrame = 0;
			bool inFlight = false;
			std::vector<SectionMark> marks;
			std::vector<OpenRange> ranges;
		};

		struct Timer
		{
			std::array<Slot, kFrames> slots;
			std::size_t write = 0, read = 0;
			std::uint64_t serial = 0;  // the open frame's, so a scope that outlives its frame is not closed in the next one
			bool open = false;
			DWORD thread = 0;
			std::vector<const char*> sections;
			std::vector<std::uint32_t> rangeStack;
			std::vector<Frame> finished;
			std::uint64_t missed = 0;
		};
		std::optional<Timer> timer;

		bool Recording() { return timer && timer->open && timer->thread == ::GetCurrentThreadId(); }

		std::uint32_t Stamp(Slot& a_slot, bool a_last = false)
		{
			// The last stamp is kept free for the frame's end.
			if (a_slot.used >= kMaxStamps - (a_last ? 0u : 1u))
				return kNone;
			if (a_slot.used == a_slot.stamps.size()) {
				winrt::com_ptr<ID3D11Query> query;
				const D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP, 0 };
				if (FAILED(globals::d3d::device->CreateQuery(&desc, query.put())))
					return kNone;
				Util::SetResourceName(query.get(), "GpuFrameTimer::Timestamp");
				a_slot.stamps.push_back(std::move(query));
			}
			globals::d3d::context->End(a_slot.stamps[a_slot.used].get());
			return a_slot.used++;
		}

		void MarkSection(const char* a_name)
		{
			auto& slot = timer->slots[timer->write];
			if (const auto stamp = Stamp(slot); stamp != kNone)
				slot.marks.push_back({ a_name, stamp });
		}

		Frame Resolve(const Slot& a_slot, const std::vector<std::uint64_t>& a_ticks, double a_msPerTick)
		{
			const auto ms = [&](std::uint32_t a_from, std::uint32_t a_to) {
				return a_ticks[a_to] > a_ticks[a_from] ? static_cast<double>(a_ticks[a_to] - a_ticks[a_from]) * a_msPerTick : 0.0;
			};
			Frame frame;
			frame.renderFrame = a_slot.renderFrame;
			frame.ms = ms(a_slot.marks.front().stamp, a_slot.endStamp);
			for (std::size_t i = 0; i < a_slot.marks.size(); ++i) {
				const auto& mark = a_slot.marks[i];
				const double length = ms(mark.stamp, i + 1 < a_slot.marks.size() ? a_slot.marks[i + 1].stamp : a_slot.endStamp);
				const auto known = std::ranges::find_if(frame.sections, [&](const auto& a_section) { return std::string_view(a_section.name) == mark.name; });
				if (known != frame.sections.end())
					known->ms += length;
				else
					frame.sections.push_back({ mark.name, length });
			}
			std::vector<double> exclusive(a_slot.ranges.size(), 0.0);
			for (std::size_t i = 0; i < a_slot.ranges.size(); ++i) {
				const auto& range = a_slot.ranges[i];
				if (range.end == kNone)
					continue;
				const double length = ms(range.begin, range.end);
				exclusive[i] += length;
				if (range.parent != kNone)
					exclusive[range.parent] -= length;
			}
			for (std::size_t i = 0; i < a_slot.ranges.size(); ++i) {
				const auto& range = a_slot.ranges[i];
				if (range.end != kNone)
					frame.ranges.push_back({ range.name, range.section, ms(range.begin, range.end), (std::max)(0.0, exclusive[i]) });
			}
			return frame;
		}

		void Collect()
		{
			auto* context = globals::d3d::context;
			std::vector<std::uint64_t> ticks;
			for (; timer->slots[timer->read].inFlight; timer->read = (timer->read + 1) % kFrames) {
				auto& slot = timer->slots[timer->read];
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
				if (context->GetData(slot.disjoint.get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
					return;
				ticks.assign(slot.used, 0);
				for (std::uint32_t i = 0; i < slot.used; ++i)
					if (context->GetData(slot.stamps[i].get(), &ticks[i], sizeof(ticks[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
						return;
				slot.inFlight = false;
				if (disjoint.Disjoint || !disjoint.Frequency || slot.marks.empty() || slot.endStamp == kNone)
					++timer->missed;
				else
					timer->finished.push_back(Resolve(slot, ticks, 1000.0 / static_cast<double>(disjoint.Frequency)));
			}
		}
	}

	std::string Start()
	{
		if (timer)
			return {};
		if (GpuTimingSource::SelectedTimers() != GpuTimingSource::Timers::D3D11)
			return "D3D11 queries are not used this session (CS_GPU_TIMERS=graph)";
		if (!globals::d3d::device || !globals::d3d::context)
			return "no D3D11 device";
		timer.emplace();
		for (auto& slot : timer->slots) {
			const D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			if (FAILED(globals::d3d::device->CreateQuery(&desc, slot.disjoint.put()))) {
				timer.reset();
				return "the device made no timestamp query";
			}
			Util::SetResourceName(slot.disjoint.get(), "GpuFrameTimer::Disjoint");
		}
		detail::running = true;
		return {};
	}

	void Stop()
	{
		if (!timer)
			return;
		if (timer->open)
			globals::d3d::context->End(timer->slots[timer->write].disjoint.get());
		detail::running = false;
		timer.reset();
	}

	std::vector<Frame> Take()
	{
		return timer ? std::exchange(timer->finished, {}) : std::vector<Frame>{};
	}

	std::uint64_t Missed() { return timer ? timer->missed : 0; }

	void EndFrame()
	{
		if (!Recording())
			return;
		auto& slot = timer->slots[timer->write];
		slot.endStamp = Stamp(slot, true);
		globals::d3d::context->End(slot.disjoint.get());
		slot.renderFrame = globals::state->frameCount;
		slot.inFlight = true;
		timer->write = (timer->write + 1) % kFrames;
		timer->open = false;
	}

	void BeginFrame()
	{
		if (!timer)
			return;
		EndFrame();
		// Another thread's Present (a loading screen's) while a frame is open: that frame goes on.
		if (timer->open)
			return;
		Collect();
		auto& slot = timer->slots[timer->write];
		if (slot.inFlight) {
			++timer->missed;
			return;
		}
		slot.used = 0;
		slot.endStamp = kNone;
		slot.marks.clear();
		slot.ranges.clear();
		timer->rangeStack.clear();
		timer->sections.assign(1, kOutside);
		timer->thread = ::GetCurrentThreadId();
		++timer->serial;
		timer->open = true;
		globals::d3d::context->Begin(slot.disjoint.get());
		MarkSection(kOutside);
	}

	namespace detail
	{
		std::uint64_t EnterSection(const char* a_name)
		{
			if (!Recording())
				return 0;
			timer->sections.push_back(a_name);
			MarkSection(a_name);
			return timer->serial;
		}

		void LeaveSection(std::uint64_t a_frame)
		{
			if (!Recording() || timer->serial != a_frame || timer->sections.size() < 2)
				return;
			timer->sections.pop_back();
			MarkSection(timer->sections.back());
		}

		void NameSection(const char* a_name)
		{
			if (!Recording())
				return;
			timer->sections.back() = a_name;
			MarkSection(a_name);
		}

		void BeginRange(std::string_view a_name)
		{
			if (!Recording())
				return;
			auto& slot = timer->slots[timer->write];
			const auto stamp = Stamp(slot);
			// Pushed even without a stamp, so its end does not close the range around it.
			if (stamp == kNone) {
				timer->rangeStack.push_back(kNone);
				return;
			}
			const auto parent = timer->rangeStack.empty() ? kNone : timer->rangeStack.back();
			timer->rangeStack.push_back(static_cast<std::uint32_t>(slot.ranges.size()));
			slot.ranges.push_back({ std::string(a_name), timer->sections.back(), stamp, kNone, parent });
		}

		void EndRange()
		{
			if (!Recording() || timer->rangeStack.empty())
				return;
			const auto index = timer->rangeStack.back();
			timer->rangeStack.pop_back();
			if (index == kNone)
				return;
			auto& slot = timer->slots[timer->write];
			slot.ranges[index].end = Stamp(slot);
		}
	}
}
