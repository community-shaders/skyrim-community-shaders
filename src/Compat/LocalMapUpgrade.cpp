#include "Compat/LocalMapUpgrade.h"

#include "Compat/Compat.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace Compat::LocalMapUpgrade
{
	namespace
	{
		constexpr const char* kSender = "LocalMapUpgrade";
		constexpr const char* kSettings = "Data\\SKSE\\Plugins\\LocalMapUpgrade.ini";

		/** @brief The message's data. */
		struct Functions
		{
			void (*set)(std::int32_t a_shape, std::int32_t a_style) = nullptr;
			void (*get)(std::int32_t& a_shape, std::int32_t& a_style) = nullptr;
		};
		constexpr std::uint32_t kFunctionsMessage = 0;
		constexpr std::int32_t kRound = 1;   // the shape: 0 is square
		constexpr std::int32_t kColour = 1;  // the style: 0 is black and white

		Functions g_functions;
		float g_minOpacity = 0.0f;

		void OnMessage(SKSE::MessagingInterface::Message* a_message)
		{
			if (!a_message || a_message->type != kFunctionsMessage || !a_message->data || a_message->dataLen != sizeof(Functions))
				return;
			Functions functions;
			std::memcpy(&functions, a_message->data, sizeof(functions));
			if (!functions.get)
				return;
			g_functions = functions;
			ReadSettings();
			const auto look = Read();
			logger::info("[Compat] Local Map Upgrade: Community Shaders draws its local map: {}, {}, lowest opacity {}", look.colour ? "colour" : "black and white",
				look.round ? "round" : "square", look.minOpacity);
		}
	}

	void Listen()
	{
		if (!IsLoaded(Mod::LocalMapUpgrade))
			return;
		if (!SKSE::GetMessagingInterface()->RegisterListener(kSender, OnMessage))
			logger::warn("[Compat] Local Map Upgrade: its messages can't be read; the local map is drawn as without it");
	}

	bool Heard() { return g_functions.get != nullptr; }

	LocalMapLook Read()
	{
		if (!Heard())
			return {};
		std::int32_t shape = 0, style = 0;
		g_functions.get(shape, style);
		return { .colour = style == kColour, .round = shape == kRound, .minOpacity = g_minOpacity };
	}

	void ReadSettings()
	{
		if (!Heard())
			return;
		// Not the Windows profile functions: a plugin that caches them would give the values from the game's start.
		CSimpleIniA ini;
		ini.SetUnicode();
		const bool read = ini.LoadFile(kSettings) >= 0;
		const auto value = read ? static_cast<float>(ini.GetDoubleValue("MapMenu", "fMapLocalMinOpacity", 0.0)) : 0.0f;
		g_minOpacity = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
	}
}
