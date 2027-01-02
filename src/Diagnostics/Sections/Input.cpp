// What the game got from the keyboard, the mouse and the gamepad:
// - start/input.json and end/input.json: the counts since the game started (Input/PollRecord.h) and the devices at the last poll.
// - input-hooks.json: who hooks the way from the device to the game, who listens, and the settings.
// - input-devices.json: the input DLLs, who hooks XInput, and the controllers Windows lists.
// Counts only: nothing here says which key was pressed.

#include "SectionsInternal.h"

#include "EnginePorts/CodeCheck.h"
#include "Hooks.h"
#include "Input/InputThread.h"
#include "Input/PollRecord.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Clocks.h"
#include "Utils/FileSystem.h"
#include "Utils/Modules.h"
#include "Utils/VersionedRelocation.h"

#include <Psapi.h>

#include <algorithm>

namespace Diagnostics::Sections
{
	namespace
	{
		namespace CC = RenderGraph::Engine::CodeCheck;
		namespace Record = Input::PollRecord;

		constexpr std::array kDevices{ "keyboard", "mouse", "gamepad", "other" };
		constexpr std::array kEvents{ "button", "mouseMove", "text", "stick", "connect", "kinect" };
		constexpr std::array kPads{ "none", "XInput", "PlayStation", "replaced by a plugin" };
		static_assert(kDevices.size() == static_cast<std::size_t>(Record::Device::Count) && kEvents.size() == static_cast<std::size_t>(Record::Event::Count));

		json EventCounts(const Record::Events& a_events)
		{
			json counts = json::object();
			for (std::size_t i = 0; i < a_events.size(); ++i)
				if (a_events[i])
					counts[kEvents[i]] = a_events[i];
			return counts;
		}

		/** @brief Null when it never happened. */
		json SecondsSince(std::int64_t a_ticks)
		{
			return a_ticks ? json(std::round(Util::TicksToMs(Util::ClockTicks() - a_ticks)) / 1000.0) : json();
		}

		std::string ContextName(std::int32_t a_context)
		{
			// The Creations menu's context moved the last one in AE 1.6.1130.
			static constexpr std::array kNames{ "Gameplay", "MenuMode", "Console", "ItemMenu", "Inventory", "DebugText", "Favorites", "Map", "Stats", "Cursor", "Book",
				"DebugOverlay", "Journal", "TFCMode", "MapDebug", "Lockpicking" };
			if (a_context >= 0 && a_context < static_cast<std::int32_t>(kNames.size()))
				return kNames[a_context];
			if (a_context == 16 && REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_6_1130))
				return "Marketplace";
			if (a_context == 16 || a_context == 17)
				return "Favor";
			return fmt::format("{}", a_context);
		}

		json PadJson(const Record::Pad& a_pad)
		{
			json pad = { { "object", kPads[static_cast<std::size_t>(a_pad.kind)] }, { "connected", a_pad.connected } };
			if (a_pad.kind == Record::PadKind::XInput)
				pad["xinputSlot"] = a_pad.user, pad["buttons"] = fmt::format("{:04X}", a_pad.buttons), pad["triggers"] = { a_pad.leftTrigger, a_pad.rightTrigger },
				pad["leftStick"] = { a_pad.leftX, a_pad.leftY }, pad["rightStick"] = { a_pad.rightX, a_pad.rightY };
			return pad;
		}

		std::string InputJson()
		{
			const auto value = Record::Read();
			json j;
			j["polls"] = { { "all", value.polls }, { "withEvents", value.pollsWithEvents }, { "heldByCommunityShadersMenu", value.pollsHeld },
				{ "offTheMainThread", value.pollsOffMainThread }, { "secondsSinceLast", SecondsSince(value.lastPoll) } };
			for (std::size_t i = 0; i < kDevices.size(); ++i) {
				const auto& device = value.devices[i];
				j["devices"][kDevices[i]] = { { "eventsMade", EventCounts(device.made) }, { "heldByCommunityShadersMenu", EventCounts(device.held) },
					{ "reachedTheGame", EventCounts(device.reached) }, { "withoutAnAction", device.unmapped }, { "secondsSinceLastMade", SecondsSince(device.lastMade) },
					{ "secondsSinceLastReached", SecondsSince(device.lastReached) } };
			}
			j["devices"]["keyboard"]["present"] = value.keyboardPresent;
			j["devices"]["mouse"]["lastRead"] = { { "present", value.mouse.present }, { "background", value.mouse.background }, { "x", value.mouse.x }, { "y", value.mouse.y },
				{ "wheel", value.mouse.wheel }, { "buttons", fmt::format("{:02X}", value.mouse.buttons) } };
			j["devices"]["gamepad"]["lastRead"] = PadJson(value.pad);
			j["gamepad"] = { { "enabled", value.gamepadEnabled }, { "gameBelievesItIsUsed", value.gamepadUsed }, { "beliefChanges", value.gamepadUsedChanges },
				{ "layout", value.gamepadLayout } };

			json contexts = json::array();
			for (std::uint32_t i = 0; i < value.contextCount; ++i)
				contexts.push_back(ContextName(value.contexts[i]));
			j["controlMap"] = { { "contexts", std::move(contexts) }, { "contextsMissingInTheFile", value.missingContexts }, { "enabledControls", fmt::format("{:08X}", value.enabledControls) }, { "textEntry", value.textEntry },
				{ "ignoresKeyboardAndMouse", value.ignoresKeyboardAndMouse } };
			j["menuControls"] = { { "handlers", value.menuHandlers }, { "remapping", value.menuRemap } };
			j["playerControls"] = { { "handlers", value.playerHandlers }, { "remapping", value.playerRemap }, { "blocked", value.playerBlocked } };

			// Our own thread reads the devices by itself. A gamepad it sees and the game doesn't is the game's or a plugin's loss.
			const auto thread = Input::Thread::Read();
			constexpr std::array kSources{ "not running", "Raw Input", "DirectInput" };
			j["inputThread"] = { { "mouse", kSources[static_cast<std::size_t>(thread.source)] }, { "mouseReports", thread.reports }, { "foreground", thread.foreground },
				{ "xinputGamepad", thread.padConnected }, { "xinputPolls", thread.padPolls }, { "rightStick", { thread.stickX, thread.stickY } } };
			return Capture::JsonText(j);
		}

		/** @brief Who is at a_address. */
		std::string Owner(std::uintptr_t a_address)
		{
			if (!a_address)
				return "none";
			const auto to = CC::FollowJumps(a_address);
			if (CC::InGameCode(to))
				return fmt::format("the game (+{:#x})", CC::Offset(to));
			return fmt::format("{}{}", CC::ModuleName(to), CC::IsOwnCode(to) ? " (Community Shaders)" : "");
		}

		/** @brief Who hooks a_function at its entry or by a call in its first a_size bytes. */
		std::string FunctionOwner(std::uintptr_t a_function, std::size_t a_size)
		{
			if (!CC::InGameCode(CC::FollowJumps(a_function)))
				return Owner(a_function);
			const auto inside = CC::NextBranchOut(a_function, a_function + a_size);
			return inside.site ? fmt::format("the game, with a call in it that leads to {}", Owner(inside.target)) : "the game";
		}

		std::string SlotOwner(const void* a_object, std::size_t a_slot)
		{
			return a_object ? Owner((*static_cast<const std::uintptr_t* const*>(a_object))[a_slot]) : "no object";
		}

		json SettingsJson()
		{
			constexpr std::array kNames{ "bGamepadEnable", "bGamePadRumble:Controls", "fGamepadHeadingSensitivity:Controls", "fGamepadHeadingXScale:Controls",
				"fGamepadHeadingYScale:Controls", "fMouseHeadingSensitivity:Controls", "bBackgroundMouse:Controls", "bAlwaysActive:General" };
			auto* prefs = CS_ENGINE_READ(Ini, RE::INIPrefSettingCollection::GetSingleton());
			auto* ini = CS_ENGINE_READ(Ini, RE::INISettingCollection::GetSingleton());
			json values = json::object();
			for (const auto* name : kNames) {
				const auto* setting = prefs ? prefs->GetSetting(name) : nullptr;
				if (!setting && ini)
					setting = ini->GetSetting(name);
				if (!setting)
					values[name] = nullptr;
				else if (setting->GetType() == RE::Setting::Type::kBool)
					values[name] = setting->data.b;
				else if (setting->GetType() == RE::Setting::Type::kFloat)
					values[name] = setting->data.f;
			}
			return values;
		}

		/** @brief Game thread. */
		std::string HooksJson()
		{
			json j;
			j["settings"] = SettingsJson();
			auto* manager = RE::BSInputDeviceManager::GetSingleton();
			if (!manager)
				return Capture::JsonText(j);
			const auto poll = REL::RelocationID(67315, 68617).address();
			const auto dispatch = Hooks::InputDispatchSite();
			auto& hooks = j["hooks"];
			hooks["input poll"] = FunctionOwner(poll, 0x10);
			hooks["event dispatch call"] = CC::BranchProblem(dispatch, 0xE8).empty() ? Owner(CC::BranchTarget(dispatch)) : "overwritten";
			hooks["event dispatch call, after Community Shaders"] = Owner(Hooks::InputDispatchNext());
			hooks["is a gamepad used"] = FunctionOwner(Record::GamepadUsedFunction(), 0x30);
			hooks["keyboard's poll"] = SlotOwner(manager->GetKeyboard(), 2);
			hooks["mouse's poll"] = SlotOwner(manager->GetMouse(), 2);
			const auto* handler = manager->GetGamepadHandler();
			hooks["gamepad handler's poll"] = SlotOwner(handler, 2);
			hooks["gamepad handler's IsEnabled"] = SlotOwner(handler, 7);
			hooks["gamepad's poll"] = SlotOwner(handler ? handler->GetRuntimeData().currentPCGamePadDelegate : nullptr, 2);

			auto& listeners = j["listeners"] = json::array();
			RE::BSSpinLockGuard lock(manager->lock);
			for (const auto* sink : manager->sinks)
				listeners.push_back(SlotOwner(sink, 1));
			return Capture::JsonText(j);
		}

		/** @brief The game's import of a_dll's function number a_ordinal, or 0. The game imports XInput by number. */
		std::uintptr_t Imported(std::string_view a_dll, std::uint16_t a_ordinal)
		{
			const auto base = REL::Module::get().base();
			const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
			const auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!directory.VirtualAddress)
				return 0;
			for (const auto* import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress); import->Name; ++import) {
				if (_stricmp(reinterpret_cast<const char*>(base + import->Name), a_dll.data()) != 0 || !import->OriginalFirstThunk)
					continue;
				const auto* names = reinterpret_cast<const std::uint64_t*>(base + import->OriginalFirstThunk);
				const auto* addresses = reinterpret_cast<const std::uintptr_t*>(base + import->FirstThunk);
				for (std::size_t i = 0; names[i]; ++i)
					if (IMAGE_SNAP_BY_ORDINAL64(names[i]) && IMAGE_ORDINAL64(names[i]) == a_ordinal)
						return addresses[i];
			}
			return 0;
		}

		json LoadedInputModules()
		{
			// Parts of the names of XInput, DirectInput, the newer input libraries, Steam's hook and the input mods.
			constexpr std::array kParts{ "xinput", "dinput", "gameinput", "inputhost", "scepad", "gameoverlayrenderer", "sdl2", "sdl3", "input", "gamepad", "controller", "hidapi" };
			std::vector<HMODULE> modules(2048);
			DWORD needed = 0;
			json list = json::array();
			if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed))
				return list;
			modules.resize(std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE)));
			for (const auto module : modules) {
				const auto path = Util::ModulePath(module);
				const auto name = Util::ToLower(Util::ModuleFileName(module));
				if (std::ranges::none_of(kParts, [&](std::string_view a_part) { return name.contains(a_part); }))
					continue;
				const auto version = Util::GetDllVersion(path);
				json row = { { "name", name }, { "version", version ? version->string(".") : std::string{} } };
				if (name.starts_with("xinput"))
					if (const auto entry = reinterpret_cast<std::uintptr_t>(GetProcAddress(module, "XInputGetState"))) {
						const auto to = CC::FollowJumps(entry);
						row["XInputGetState"] = Util::ModuleAt(to) == module ? "its own" : Owner(to);
					}
				list.push_back(std::move(row));
			}
			return list;
		}

		/** @brief The game controllers Windows lists, by their vendor and product numbers: 045E is Microsoft, 054C Sony, 28DE Steam's virtual gamepad. */
		json Controllers()
		{
			json list = json::array();
			UINT count = 0;
			if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || !count)
				return list;
			std::vector<RAWINPUTDEVICELIST> devices(count);
			const auto got = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
			if (got == static_cast<UINT>(-1))
				return list;
			devices.resize(got);
			for (const auto& device : devices) {
				RID_DEVICE_INFO info{ .cbSize = sizeof(info) };
				UINT size = sizeof(info);
				if (device.dwType != RIM_TYPEHID || GetRawInputDeviceInfoW(device.hDevice, RIDI_DEVICEINFO, &info, &size) == static_cast<UINT>(-1))
					continue;
				// Generic desktop: joystick, gamepad, multi-axis controller.
				if (info.hid.usUsagePage == 0x01 && (info.hid.usUsage == 0x04 || info.hid.usUsage == 0x05 || info.hid.usUsage == 0x08))
					list.push_back({ { "vendor", fmt::format("{:04X}", info.hid.dwVendorId) }, { "product", fmt::format("{:04X}", info.hid.dwProductId) } });
			}
			return list;
		}

		std::string DevicesJson()
		{
			json j;
			j["controllers"] = Controllers();
			j["game's XInputGetState"] = Owner(Imported("XINPUT1_3.dll", 2));
			j["game's XInputGetCapabilities"] = Owner(Imported("XINPUT1_3.dll", 4));
			j["modules"] = LoadedInputModules();
			return Capture::JsonText(j);
		}
	}

	void RegisterInput()
	{
		using Capture::Moment, Capture::Thread;
		Capture::RegisterSnapshot("input.json", Thread::Render, Moment::StartAndEnd, [](std::string_view) { return InputJson(); });
		Capture::RegisterSnapshot("input-hooks.json", Thread::Game, Moment::End, [](std::string_view) { return HooksJson(); });
		Capture::RegisterSnapshot("input-devices.json", Thread::Worker, Moment::End, [](std::string_view) { return DevicesJson(); });
		Capture::RegisterFrameColumns({ 70, { "input_polls", "gamepad_events_made", "gamepad_events_reached" }, [](Capture::Row& a_row) {
										   const auto value = Record::Read();
										   const auto& pad = value.devices[static_cast<std::size_t>(Record::Device::Gamepad)];
										   const auto all = [](const Record::Events& a_events) { return std::ranges::fold_left(a_events, std::uint64_t{ 0 }, std::plus{}); };
										   a_row.Whole(value.polls);
										   a_row.Whole(all(pad.made));
										   a_row.Whole(all(pad.reached));
									   } });
	}
}
