#include "Utils/NativeHooks.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Testing/Testing.h"

#	include <string>
#	include <string_view>

namespace NativeHooks
{
	namespace
	{
		// Declarations are only added, so a reader walks the list without a lock.
		constinit std::atomic<Entry*> declaredHooks{ nullptr };
		constinit std::atomic<bool> worldDrawn{ false };

		std::string HookName(const std::type_info& a_hook)
		{
			std::string_view name = a_hook.name();
			for (const std::string_view keyword : { std::string_view("struct "), std::string_view("class ") })
				if (name.starts_with(keyword))
					name.remove_prefix(keyword.size());
			return std::string(name);
		}

		/** @brief At exit: the Reached hooks that never ran, once the driver has drawn the world. */
		void ReportHooks()
		{
			if (!worldDrawn.load(std::memory_order_relaxed)) {
				logger::info("[Native hooks] no world frame was drawn by CS's driver; nothing to check");
				return;
			}
			std::size_t declared = 0;
			std::size_t reached = 0;
			auto missed = nlohmann::json::array();
			auto notSeen = nlohmann::json::object();
			for (const auto* entry = declaredHooks.load(std::memory_order_acquire); entry; entry = entry->next) {
				++declared;
				if (entry->status.load(std::memory_order_relaxed) != Status::Reached)
					continue;
				if (entry->fired.load(std::memory_order_relaxed)) {
					++reached;
					continue;
				}
				const auto name = HookName(*entry->hook);
				if (entry->detail) {
					notSeen[name] = entry->detail;
					logger::info("[Native hooks] {} did not run; it runs with: {}", name, entry->detail);
				} else {
					missed.push_back(name);
					logger::warn("[Native hooks] {} is declared as reached in native, but never ran while the world was drawn", name);
				}
			}
			logger::info("[Native hooks] {} declared, {} ran, {} missed, {} without their condition", declared, reached, missed.size(), notSeen.size());
			::Testing::SetReport("native_hooks", { { "declared", declared }, { "ran", reached }, { "missed", std::move(missed) }, { "not_seen", std::move(notSeen) } });
		}
	}

	void Declare(Entry& a_entry, const std::type_info& a_hook, Status a_status, const char* a_detail)
	{
		auto undeclared = Status::Undeclared;
		if (!a_entry.status.compare_exchange_strong(undeclared, a_status, std::memory_order_relaxed))
			return;
		a_entry.hook = &a_hook;
		a_entry.detail = a_detail;
		a_entry.next = declaredHooks.load(std::memory_order_relaxed);
		while (!declaredHooks.compare_exchange_weak(a_entry.next, &a_entry, std::memory_order_release, std::memory_order_relaxed)) {}
		static const bool registered = [] {
			::Testing::RegisterExitReport(&ReportHooks);
			return true;
		}();
		(void)registered;
	}

	void NoteWorldFrame()
	{
		if (!worldDrawn.load(std::memory_order_relaxed))
			worldDrawn.store(true, std::memory_order_relaxed);
	}
}

#endif
