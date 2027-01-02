#include "Aftermath.h"
#include "Utils/Hash.h"

#ifdef CS_ENABLE_AFTERMATH

#	include "Globals.h"
#	include "Utils/FileSystem.h"
#	include "Utils/Switches.h"

// Before the SDK's headers, which declare their D3D12 functions only after it.
#	include <d3d12.h>

#	include <GFSDK_Aftermath.h>
#	include <GFSDK_Aftermath_Defines.h>
#	include <GFSDK_Aftermath_GpuCrashDump.h>
#	include <GFSDK_Aftermath_GpuCrashDumpDecoding.h>

#	include <atomic>
#	include <algorithm>
#	include <array>
#	include <chrono>
#	include <cstring>
#	include <filesystem>
#	include <fstream>
#	include <mutex>
#	include <string>
#	include <thread>

namespace
{
	std::mutex g_mutex;
	std::atomic<bool> g_enabled{ false };
	std::filesystem::path g_dumpDir;
	uint32_t g_dumpCount = 0u;
	constexpr std::uintptr_t kGraphMarkerTag = std::uintptr_t{ 1 } << 62;
	constexpr std::size_t kGraphMarkerCapacity = 65536;
	struct GraphMarker
	{
		std::atomic<std::uint64_t> hash{ 0 };  // of the name that has the slot, 0 while it is free
		std::array<char, 160> text{};
		std::atomic<bool> published{ false };
	};
	std::array<GraphMarker, kGraphMarkerCapacity> g_graphMarkers{};
	std::atomic<std::uint32_t> g_lostGraphMarkers{ 0 };

	// One timestamp per incident, so that the names of its dump and its shader files sort together.
	std::string g_incidentStamp;

	// Callers hold g_mutex.
	const std::string& IncidentStamp()
	{
		if (g_incidentStamp.empty()) {
			const auto now = std::chrono::system_clock::now();
			g_incidentStamp = std::format("{:%Y-%m-%d-%H-%M-%S}",
				std::chrono::floor<std::chrono::seconds>(std::chrono::current_zone()->to_local(now)));
		}
		return g_incidentStamp;
	}

	// The SDK's DLL is in CommunityShaders/bin, which the loader does not search, so it is loaded by its path. Without it no Aftermath
	// function may be called: the delay-load helper would end the process.
	bool LoadRuntime()
	{
		static const bool s_loaded = [] {
			const auto dir = Util::PathHelpers::GetRuntimeDir();
			if (dir.empty())
				return false;
			const auto path = dir / L"GFSDK_Aftermath_Lib.x64.dll";
			if (::LoadLibraryW(path.c_str()))
				return true;
			logger::warn("[Aftermath] {} could not be loaded (error {}); GPU crash dumps unavailable",
				Util::PathHelpers::ToUtf8(path), ::GetLastError());
			return false;
		}();
		return s_loaded;
	}

	// Beside CommunityShaders.log, where players look for logs.
	std::filesystem::path ResolveDumpDirectory()
	{
		const auto dir = logger::log_directory();
		if (!dir)
			return {};
		std::error_code ec;
		std::filesystem::create_directories(*dir, ec);
		return ec ? std::filesystem::path{} : *dir;
	}

	bool WriteFile(const std::filesystem::path& a_path, const void* a_data, size_t a_size)
	{
		std::ofstream out(a_path, std::ios::out | std::ios::binary);
		if (!out)
			return false;
		out.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_size));
		return out.good();
	}

	void OnCrashDump(const void* a_dump, uint32_t a_size, void*)
	{
		std::lock_guard lock(g_mutex);
		if (g_dumpDir.empty())
			return;
		const auto index = ++g_dumpCount;
		const auto name = index > 1u ?
		                      std::format("gpu-crash-{}-{}.nv-gpudmp", IncidentStamp(), index) :
		                      std::format("gpu-crash-{}.nv-gpudmp", IncidentStamp());
		const auto path = g_dumpDir / name;
		if (WriteFile(path, a_dump, a_size))
			logger::critical("[Aftermath] GPU crash dump written to {}", Util::PathHelpers::ToUtf8(path));
		else
			logger::error("[Aftermath] failed to write GPU crash dump to {}", Util::PathHelpers::ToUtf8(path));
		if (const auto lost = g_lostGraphMarkers.load(std::memory_order_relaxed))
			logger::warn("[Aftermath] {} ORG checkpoints were omitted: the table of their names is full", lost);
		spdlog::default_logger()->flush();
	}

	void OnShaderDebugInfo(const void* a_info, uint32_t a_size, void*)
	{
		std::lock_guard lock(g_mutex);
		if (g_dumpDir.empty())
			return;

		GFSDK_Aftermath_ShaderDebugInfoIdentifier identifier{};
		if (GFSDK_Aftermath_GetShaderDebugInfoIdentifier(GFSDK_Aftermath_Version_API,
				a_info, a_size, &identifier) != GFSDK_Aftermath_Result_Success)
			return;

		// The decoder finds a faulting shader's file by the identifier in its name.
		const auto name = std::format("gpu-crash-{}-shader-{:016x}{:016x}.nvdbg",
			IncidentStamp(), identifier.id[0], identifier.id[1]);
		if (!WriteFile(g_dumpDir / name, a_info, a_size))
			logger::error("[Aftermath] failed to write shader debug info {}", name);
	}

	// Shown by the decoder: which build the dump is of.
	void OnDescription(PFN_GFSDK_Aftermath_AddGpuCrashDumpDescription a_add, void*)
	{
		a_add(GFSDK_Aftermath_GpuCrashDumpDescriptionKey_ApplicationName, Plugin::NAME.data());
		a_add(GFSDK_Aftermath_GpuCrashDumpDescriptionKey_ApplicationVersion, Plugin::VERSION.string().c_str());
	}

	// As the SDK calls it since 2025.5. An older SDK does not know the last type, so the build stops here.
	void OnResolveMarker(const void* a_marker, uint32_t a_markerSize, void*, PFN_GFSDK_Aftermath_ResolveMarker a_resolve)
	{
		// ORG's Vulkan checkpoints are tagged indexes, not string pointers.
		if (a_markerSize || !a_resolve)
			return;
		const auto id = reinterpret_cast<std::uintptr_t>(a_marker);
		if (!(id & kGraphMarkerTag))
			return;
		const auto index = id & ~kGraphMarkerTag;
		if (index && index <= kGraphMarkerCapacity) {
			const auto& marker = g_graphMarkers[index - 1];
			if (marker.published.load(std::memory_order_acquire))
				a_resolve(marker.text.data(), static_cast<uint32_t>(std::strlen(marker.text.data()) + 1));
		}
	}
}

bool Aftermath::Enable()
{
	if (g_enabled.load(std::memory_order_acquire))
		return true;

	if (!LoadRuntime())
		return false;

	g_dumpDir = ResolveDumpDirectory();
	if (g_dumpDir.empty()) {
		logger::error("[Aftermath] could not create a crash dump directory; GPU crash dumps disabled");
		return false;
	}

	std::uint32_t watched = GFSDK_Aftermath_GpuCrashDumpWatchedApiFlags_Vulkan;
	if (Switches::On("CS_D3D12_AFTERMATH"))
		watched |= GFSDK_Aftermath_GpuCrashDumpWatchedApiFlags_DX;
	// DeferDebugInfoCallbacks hands the shaders' debug info over only with a dump. Without it every shader compile would write a file.
	const GFSDK_Aftermath_Result result = GFSDK_Aftermath_EnableGpuCrashDumps(
		GFSDK_Aftermath_Version_API,
		watched,
		GFSDK_Aftermath_GpuCrashDumpFeatureFlags_DeferDebugInfoCallbacks,
		&OnCrashDump,
		&OnShaderDebugInfo,
		&OnDescription,
		&OnResolveMarker,
		nullptr);

	if (!GFSDK_Aftermath_SUCCEED(result)) {
		// Ordinary on other vendors' cards, and when Nsight's own crash dump monitor has the process.
		logger::warn("[Aftermath] GPU crash dumps unavailable (result {:#x}); continuing without them",
			static_cast<uint32_t>(result));
		g_dumpDir.clear();
		return false;
	}

	g_enabled.store(true, std::memory_order_release);
	logger::info("[Aftermath] GPU crash dumps armed; dumps will be written to {}", Util::PathHelpers::ToUtf8(g_dumpDir));
	return true;
}

bool Aftermath::IsEnabled()
{
	return g_enabled.load(std::memory_order_acquire);
}

void Aftermath::InitializeD3D12(void* a_device)
{
	if (!Switches::On("CS_D3D12_AFTERMATH"))
		return;
	if (!g_enabled.load(std::memory_order_acquire)) {
		logger::warn("[Aftermath] CS_D3D12_AFTERMATH: GPU crash dumps are not on, so the D3D12 device writes none");
		return;
	}
	// The debug info names the faulting shader's lines, and the error reporting says what the shader's threads did.
	const auto result = GFSDK_Aftermath_DX12_Initialize(GFSDK_Aftermath_Version_API,
		GFSDK_Aftermath_FeatureFlags_EnableResourceTracking | GFSDK_Aftermath_FeatureFlags_GenerateShaderDebugInfo |
			GFSDK_Aftermath_FeatureFlags_EnableShaderErrorReporting,
		static_cast<ID3D12Device*>(a_device));
	if (GFSDK_Aftermath_SUCCEED(result))
		logger::info("[Aftermath] GPU crash dumps armed on the D3D12 device");
	else
		logger::warn("[Aftermath] the D3D12 device writes no GPU crash dumps (result {:#x})", static_cast<std::uint32_t>(result));
}

const void* Aftermath::RegisterGraphCheckpoint(void*, const char* a_name) noexcept
{
	if (!g_enabled.load(std::memory_order_acquire))
		return nullptr;
	const char* source = a_name ? a_name : "ORG unnamed";
	const auto length = std::min(std::strlen(source), sizeof(GraphMarker::text) - 1);
	// One slot a name, found by its hash. It is never given to another name: lists recorded hours ago are still submitted.
	std::uint64_t hash = Util::Fnv1a{}.Bytes(source, length).Value();
	hash = hash ? hash : 1;
	constexpr std::size_t kProbes = 64;
	for (std::size_t probe = 0; probe < kProbes; ++probe) {
		const std::size_t index = (hash + probe) % kGraphMarkerCapacity;
		auto& marker = g_graphMarkers[index];
		std::uint64_t owner = 0;
		if (marker.hash.compare_exchange_strong(owner, hash, std::memory_order_relaxed)) {
			std::memcpy(marker.text.data(), source, length);
			marker.text[length] = '\0';
			marker.published.store(true, std::memory_order_release);
		} else if (owner != hash) {
			continue;
		}
		return reinterpret_cast<const void*>(kGraphMarkerTag | (std::uintptr_t{ index } + 1));
	}
	g_lostGraphMarkers.fetch_add(1, std::memory_order_relaxed);
	return nullptr;
}

void Aftermath::WaitForDump()
{
	if (!g_enabled.load(std::memory_order_acquire))
		return;
	// The driver's thread collects the dump and calls back while the process still runs.
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	GFSDK_Aftermath_CrashDump_Status status = GFSDK_Aftermath_CrashDump_Status_Unknown;
	while (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GetCrashDumpStatus(&status)) && status != GFSDK_Aftermath_CrashDump_Status_Finished &&
		   status != GFSDK_Aftermath_CrashDump_Status_CollectingDataFailed && std::chrono::steady_clock::now() < end)
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

#else

bool Aftermath::Enable() { return false; }
bool Aftermath::IsEnabled() { return false; }
void Aftermath::InitializeD3D12(void*) {}
const void* Aftermath::RegisterGraphCheckpoint(void*, const char*) noexcept { return nullptr; }
void Aftermath::WaitForDump() {}

#endif
