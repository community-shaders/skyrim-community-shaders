#include "Utils/MenuState.h"

#include "Diagnostics/History/History.h"
#include "Diagnostics/History/MemoryHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>

namespace Util::MenuState
{
	namespace
	{
		constexpr auto kCount = static_cast<std::size_t>(Menu::kCount);

		// The engine's menu names, in Menu's order.
		constexpr std::array<std::string_view, kCount> kNames{ RE::MainMenu::MENU_NAME, RE::LoadingMenu::MENU_NAME, RE::MapMenu::MENU_NAME,
			RE::StatsMenu::MENU_NAME, RE::Console::MENU_NAME, RE::CursorMenu::MENU_NAME, RE::DialogueMenu::MENU_NAME, RE::RaceSexMenu::MENU_NAME,
			RE::InventoryMenu::MENU_NAME, RE::MagicMenu::MENU_NAME, RE::TweenMenu::MENU_NAME, RE::JournalMenu::MENU_NAME, RE::ContainerMenu::MENU_NAME,
			RE::BarterMenu::MENU_NAME, RE::GiftMenu::MENU_NAME, RE::LockpickingMenu::MENU_NAME, RE::BookMenu::MENU_NAME, RE::SleepWaitMenu::MENU_NAME,
			RE::LevelUpMenu::MENU_NAME, RE::FavoritesMenu::MENU_NAME, RE::TrainingMenu::MENU_NAME, RE::CraftingMenu::MENU_NAME,
			RE::MessageBoxMenu::MENU_NAME };

		std::array<std::atomic<bool>, kCount> g_open{};
		std::array<std::atomic<std::uint32_t>, kCount> g_openings{};
		std::atomic<bool> g_watched{ false };

		struct Sink final : RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (!a_event)
					return RE::BSEventNotifyControl::kContinue;
				for (std::size_t i = 0; i < kCount; ++i)
					if (a_event->menuName == kNames[i]) {
						if (a_event->opening)
							g_openings[i].fetch_add(1, std::memory_order_relaxed);
						g_open[i].store(a_event->opening, std::memory_order_release);
						// The cursor comes with other menus.
						if (const auto menu = static_cast<Menu>(i); menu != Menu::Cursor) {
							Diagnostics::History::Note(Diagnostics::History::Kind::Menu, kNames[i], a_event->opening ? "opened" : "closed");
							if (menu == Menu::Main || menu == Menu::Loading)
								Diagnostics::History::Memory::NoteMenu(kNames[i], a_event->opening);
						}
						break;
					}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	bool Watch()
	{
		static Sink sink;
		if (g_watched.load(std::memory_order_acquire))
			return true;
		if (!::FrameAnchors::IsMainThread())
			return false;
		auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
		if (!ui)
			return false;
		ui->AddEventSink<RE::MenuOpenCloseEvent>(&sink);
		for (std::size_t i = 0; i < kCount; ++i)
			g_open[i].store(ui->IsMenuOpen(kNames[i]), std::memory_order_release);
		g_watched.store(true, std::memory_order_release);
		return true;
	}

	bool Open(Menu a_menu) noexcept
	{
		return g_open[static_cast<std::size_t>(a_menu)].load(std::memory_order_acquire);
	}

	std::uint32_t Openings(Menu a_menu) noexcept
	{
		return g_openings[static_cast<std::size_t>(a_menu)].load(std::memory_order_relaxed);
	}
}
