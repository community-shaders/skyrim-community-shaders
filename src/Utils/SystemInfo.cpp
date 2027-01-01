#include "Utils/SystemInfo.h"

#include "Utils/Format.h"

#include <array>
#include <cstring>
#include <dxgi1_4.h>
#include <intrin.h>

namespace Util::SystemInfo
{
	std::string CpuName()
	{
		std::array<int, 4> regs{};
		__cpuidex(regs.data(), static_cast<int>(0x80000000u), 0);
		if (static_cast<std::uint32_t>(regs[0]) < 0x80000004u)
			return "unknown";
		// Three leaves of 16 characters each, padded with zeros or spaces.
		char name[49]{};
		for (std::uint32_t leaf = 0; leaf < 3; ++leaf) {
			__cpuidex(regs.data(), static_cast<int>(0x80000002u + leaf), 0);
			std::memcpy(name + leaf * sizeof(regs), regs.data(), sizeof(regs));
		}
		std::string text(name);
		const auto first = text.find_first_not_of(' ');
		if (first == std::string::npos)
			return "unknown";
		return text.substr(first, text.find_last_not_of(' ') - first + 1);
	}

	WindowOutput WindowOutputOf(HWND a_window, std::uint64_t a_gameAdapterLuid)
	{
		WindowOutput found;
		const HMONITOR monitor = ::MonitorFromWindow(a_window, MONITOR_DEFAULTTONEAREST);
		winrt::com_ptr<IDXGIFactory1> factory;
		if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
			return found;
		winrt::com_ptr<IDXGIAdapter1> adapter;
		for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, adapter.put())); ++i, adapter = nullptr) {
			DXGI_ADAPTER_DESC1 described{};
			if (FAILED(adapter->GetDesc1(&described)))
				continue;
			const auto luid = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(described.AdapterLuid.HighPart)) << 32) | described.AdapterLuid.LowPart;
			const bool game = luid == a_gameAdapterLuid;
			if (game)
				found.gameAdapter = Util::WStringToString(described.Description);
			winrt::com_ptr<IDXGIOutput> output;
			for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, output.put())); ++o, output = nullptr) {
				found.gameAdapterOutputs += game ? 1 : 0;
				DXGI_OUTPUT_DESC desc{};
				if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor)
					continue;
				found.output = Util::WStringToString(desc.DeviceName);
				found.adapter = Util::WStringToString(described.Description);
				found.onGameAdapter = game;
			}
		}
		return found;
	}

	std::string WindowOutput::Describe() const
	{
		const std::string game = gameAdapter.empty() ? "a GPU DXGI does not list" : fmt::format("'{}'", gameAdapter);
		if (output.empty())
			return fmt::format("the window's monitor belongs to no GPU's outputs; the game renders on {}, which has {} output(s)", game, gameAdapterOutputs);
		if (onGameAdapter)
			return fmt::format("the window is on {}, an output of the GPU the game renders on, {}", output, game);
		return fmt::format("the window is on {}, an output of '{}', not of the GPU the game renders on, {}, which has {} output(s)", output, adapter, game,
			gameAdapterOutputs);
	}
}
