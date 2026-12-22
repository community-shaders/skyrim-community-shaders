#include "RenderGraph/Frame/SizeHistory.h"

#include "Diagnostics/History/History.h"
#include "Globals.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>

namespace RenderGraph::Frame::SizeHistory
{
	namespace
	{
		// The session's start and its latest changes matter. A slider dragged for long writes many between them.
		constexpr std::size_t kFirst = 64, kLast = 256, kSizes = 64;

		struct State
		{
			std::mutex mutex;
			std::vector<Change> changes;
			std::vector<Size> sizes;
			std::uint64_t dropped = 0;
			std::chrono::steady_clock::time_point start{};
		};

		State& Get()
		{
			// Never destroyed: writers may run during process teardown.
			static auto* state = new State;
			return *state;
		}

		std::atomic<std::uint64_t> render{ 0 }, display{ 0 };

		Size Unpack(std::uint64_t a_value) { return { static_cast<std::uint32_t>(a_value >> 32), static_cast<std::uint32_t>(a_value) }; }
	}

	bool Tracks(std::string_view a_variable)
	{
		static constexpr std::array<std::string_view, 6> kNames{ "DisplaySize", "RenderSize", "RenderScale", "UpscaleMethod", "UpscalerOptions", "PresentationConfig" };
		return std::ranges::find(kNames, a_variable) != kNames.end();
	}

	void Note(std::string_view a_variable, std::string a_change, std::string_view a_writer)
	{
		Diagnostics::History::Note(Diagnostics::History::Kind::Size, a_variable, fmt::format("{} ({})", a_change, a_writer));
		const auto now = std::chrono::steady_clock::now();
		const auto frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		if (state.changes.empty())
			state.start = now;
		if (state.changes.size() == kFirst + kLast) {
			state.changes.erase(state.changes.begin() + kFirst);
			++state.dropped;
		}
		state.changes.push_back({ frame, std::chrono::duration<double>(now - state.start).count(), std::string(a_variable), std::move(a_change), std::string(a_writer) });
	}

	void NoteSize(bool a_display, Size a_size)
	{
		(a_display ? display : render).store(static_cast<std::uint64_t>(a_size.width) << 32 | a_size.height, std::memory_order_relaxed);
		if (a_display || !a_size)
			return;
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		if (state.sizes.size() < kSizes && std::ranges::find(state.sizes, a_size) == state.sizes.end())
			state.sizes.push_back(a_size);
	}

	Size Render() { return Unpack(render.load(std::memory_order_relaxed)); }
	Size Display() { return Unpack(display.load(std::memory_order_relaxed)); }

	History Take()
	{
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		return { Render(), Display(), state.sizes, state.changes, state.dropped };
	}
}
