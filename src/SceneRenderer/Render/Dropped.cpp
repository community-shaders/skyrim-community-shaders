#include "SceneRenderer/Render/Dropped.h"

#include "RenderGraph/Frame/TapErrors.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace SceneRenderer
{
	namespace
	{
		// Per family and reason. Past them only the count is logged, at each power of ten.
		constexpr std::size_t kNamesPerReason = 8;

		struct Reason
		{
			std::uint64_t count = 0;
			std::array<std::string, kNamesPerReason> names;
			std::size_t named = 0;  // of names
		};

		// The render thread takes it too, so what allocates, frees or logs runs outside it.
		std::mutex lock;
		std::map<std::string, Reason, std::less<>> reasons;  // keyed "family: reason", those of hidden objects apart

		bool PowerOfTen(std::uint64_t a_value)
		{
			for (; a_value >= 10 && a_value % 10 == 0; a_value /= 10) {}
			return a_value == 1;
		}
	}

	void NoteDropped(std::string_view a_family, std::string_view a_reason, std::string_view a_name, bool a_hidden)
	{
		decltype(reasons) noted;
		noted.try_emplace(fmt::format("{}: {}{}", a_family, a_reason, a_hidden ? " (hidden)" : ""));
		auto entry = noted.extract(noted.begin());
		std::string name(a_name);
		std::uint64_t count = 0;
		std::size_t named = 0;  // how many names the reason has, or 0 when this one is not new
		{
			std::scoped_lock guard(lock);
			auto held = reasons.insert(std::move(entry));
			entry = std::move(held.node);  // freed after the lock
			auto& reason = held.position->second;
			count = ++reason.count;
			const auto end = reason.names.begin() + reason.named;
			if (reason.named < kNamesPerReason && std::find(reason.names.begin(), end, name) == end) {
				*end = std::move(name);
				named = ++reason.named;
			}
		}
		if (named)
			logger::warn("[DCLF] {}: '{}' {}: {}{}", a_family, a_name, a_hidden ? "is hidden now and would not be drawn" : "is not drawn", a_reason,
				named == kNamesPerReason ? " (further ones of this reason are counted, not named)" : "");
		else if (!a_hidden && PowerOfTen(count) && count >= 10)
			logger::warn("[DCLF] {}: {} objects not drawn so far: {}", a_family, count, a_reason);
	}
}
