#include "Input/PollRecord.h"

#include "Input/Seqlock.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Clocks.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <utility>

namespace Input::PollRecord
{
	namespace
	{
		/** @brief One poll runs at a time, and the listener runs inside it, so the writer's copy needs no lock. */
		struct State
		{
			Value writer;
			Seqlock<Value> published;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		Device DeviceOf(const RE::InputEvent& a_event)
		{
			switch (a_event.GetDevice()) {
			case RE::INPUT_DEVICE::kKeyboard:
				return Device::Keyboard;
			case RE::INPUT_DEVICE::kMouse:
				return Device::Mouse;
			case RE::INPUT_DEVICE::kGamepad:
				return Device::Gamepad;
			default:
				return Device::Other;
			}
		}

		void Count(Events& a_events, const RE::InputEvent& a_event)
		{
			if (const auto type = static_cast<std::size_t>(a_event.GetEventType()); type < a_events.size())
				++a_events[type];
		}

		/** @brief a_slots is a vtable's address. */
		bool HasVtable(const void* a_object, REL::VariantID a_slots) { return *static_cast<const std::uintptr_t*>(a_object) == a_slots.address(); }

		Pad ReadPad(RE::BSInputDeviceManager& a_manager)
		{
			Pad pad;
			const auto* handler = a_manager.GetGamepadHandler();
			const auto* device = handler ? handler->GetRuntimeData().currentPCGamePadDelegate : nullptr;
			if (!device)
				return pad;
			const auto& common = static_cast<const RE::BSGamepadDevice*>(device)->GetRuntimeData();
			pad.connected = common.connected;
			pad.user = common.userIndex;
			if (HasVtable(device, RE::VTABLE_BSPCOrbisGamepadDevice[0])) {
				pad.kind = PadKind::PlayStation;
				return pad;
			}
			if (!HasVtable(device, RE::VTABLE_BSWin32GamepadDevice[0])) {
				pad.kind = PadKind::Replaced;
				return pad;
			}
			pad.kind = PadKind::XInput;
			const auto& read = static_cast<const RE::BSWin32GamepadDevice*>(device)->GetRuntimeData();
			pad.buttons = static_cast<std::uint16_t>(read.currentState.gamepad.buttons);
			pad.leftTrigger = read.currentLT;
			pad.rightTrigger = read.currentRT;
			pad.leftX = read.currentLX;
			pad.leftY = read.currentLY;
			pad.rightX = read.currentRX;
			pad.rightY = read.currentRY;
			return pad;
		}

		Mouse ReadMouse(RE::BSInputDeviceManager& a_manager)
		{
			Mouse mouse;
			const auto* device = a_manager.GetMouse();
			if (!device)
				return mouse;
			const auto& read = device->GetRuntimeData().dInputNextState;
			mouse.present = true;
			mouse.background = a_manager.IsMouseBackground();
			mouse.x = read.x;
			mouse.y = read.y;
			mouse.wheel = read.z;
			for (std::size_t i = 0; i < std::size(read.rgbButtons); ++i)
				if (read.rgbButtons[i] & 0x80)
					mouse.buttons |= static_cast<std::uint8_t>(1u << i);
			return mouse;
		}

		/** @brief Through the engine's function, since plugins that switch between the devices change its answer. */
		bool UsesGamepad(RE::BSInputDeviceManager* a_manager)
		{
			static const auto used = reinterpret_cast<bool (*)(RE::BSInputDeviceManager*)>(GamepadUsedFunction());
			return used(a_manager);
		}

		void ReadControls(Value& a_value)
		{
			if (const auto* map = RE::ControlMap::GetSingleton()) {
				const auto& data = map->GetRuntimeData();
				a_value.contextCount = static_cast<std::uint32_t>(std::min<std::size_t>(data.contextPriorityStack.size(), Value::kMaxContexts));
				for (std::uint32_t i = 0; i < a_value.contextCount; ++i)
					a_value.contexts[i] = static_cast<std::int32_t>(data.contextPriorityStack[i]);
				const std::size_t all = REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_6_1130) ? RE::ControlMap::InputContextID::kAETotal : RE::ControlMap::InputContextID::kTotal;
				a_value.missingContexts = static_cast<std::uint32_t>(std::count(&map->controlMap[0], &map->controlMap[0] + all, nullptr));
				a_value.enabledControls = data.enabledControls.underlying();
				a_value.textEntry = data.textEntryCount;
				a_value.ignoresKeyboardAndMouse = data.ignoreKeyboardMouse;
				a_value.gamepadLayout = data.gamePadMapType.underlying();
			}
			if (const auto* menus = RE::MenuControls::GetSingleton()) {
				a_value.menuHandlers = menus->handlers.size();
				a_value.menuRemap = menus->GetRuntimeData().remapMode;
			}
			if (const auto* player = RE::PlayerControls::GetSingleton()) {
				a_value.playerHandlers = player->handlers.size();
				a_value.playerRemap = player->data.remapMode;
				a_value.playerBlocked = player->GetRuntimeData().blockPlayerInput;
			}
		}

		struct Listener final : RE::BSTEventSink<RE::InputEvent*>
		{
			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_events, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				if (!a_events || !*a_events)
					return RE::BSEventNotifyControl::kContinue;
				auto& state = Get();
				const auto now = Util::ClockTicks();
				for (const auto* event = *a_events; event; event = event->next) {
					auto& device = state.writer.devices[static_cast<std::size_t>(DeviceOf(*event))];
					Count(device.reached, *event);
					device.lastReached = now;
				}
				state.published.Store(state.writer);
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	void Install()
	{
		static Listener listener;
		if (auto* manager = RE::BSInputDeviceManager::GetSingleton())
			manager->AddEventSink(&listener);
	}

	void OnPoll(const RE::InputEvent* a_events, bool a_held)
	{
		auto& state = Get();
		auto& value = state.writer;
		const auto now = Util::ClockTicks();
		++value.polls;
		value.lastPoll = now;
		if (!FrameAnchors::IsMainThread())
			++value.pollsOffMainThread;
		if (a_events)
			++value.pollsWithEvents;
		bool heldAny = false;
		for (const auto* event = a_events; event; event = event->next) {
			auto& device = value.devices[static_cast<std::size_t>(DeviceOf(*event))];
			Count(device.made, *event);
			device.lastMade = now;
			if (a_held && event->GetDevice() != RE::INPUT_DEVICE::kGamepad)
				Count(device.held, *event), heldAny = true;
			if (const auto* mapped = event->AsIDEvent(); mapped && mapped->QUserEvent().empty())
				++device.unmapped;
		}
		if (heldAny)
			++value.pollsHeld;
		if (auto* manager = RE::BSInputDeviceManager::GetSingleton()) {
			value.pad = ReadPad(*manager);
			value.mouse = ReadMouse(*manager);
			value.keyboardPresent = manager->GetKeyboard() != nullptr;
			if (const bool used = UsesGamepad(manager); std::exchange(value.gamepadUsed, used) != used)
				++value.gamepadUsedChanges;
		}
		static const auto* enabled = reinterpret_cast<const bool*>(REL::RelocationID(511901, 388465).address());
		value.gamepadEnabled = CS_ENGINE_READ(Ini, *enabled);
		ReadControls(value);
		state.published.Store(value);
	}

	std::uintptr_t GamepadUsedFunction()
	{
		return Util::VersionedRelocation::ResolveID(67321, 68624, 443396);
	}

	Value Read() { return Get().published.Load(); }
}
