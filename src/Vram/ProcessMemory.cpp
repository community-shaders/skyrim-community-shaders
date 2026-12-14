#include "Vram/ProcessMemory.h"

#include <Windows.h>
#include <psapi.h>

#include <vector>

namespace Vram::ProcessMemory
{
	namespace
	{
		// D3DKMT's structures, declared here: d3dkmthk.h is a WDK header.
		struct KmtAdapterInfo
		{
			UINT handle;
			LUID luid;
			ULONG sources;
			BOOL precisePresent;
		};
		struct KmtEnumAdapters2
		{
			ULONG count;
			KmtAdapterInfo* adapters;
		};
		struct KmtVideoMemoryInfo
		{
			HANDLE process;
			UINT adapter;
			UINT segmentGroup;  // 0 local, 1 non-local
			UINT64 budget, usage, reservation, available;
			UINT physicalAdapter;
		};
		using KmtEnumFn = LONG(APIENTRY*)(KmtEnumAdapters2*);
		using KmtQueryFn = LONG(APIENTRY*)(KmtVideoMemoryInfo*);
		struct KmtQueryAdapterInfo
		{
			UINT adapter;
			UINT type;
			void* data;
			UINT size;
		};
		using KmtQueryAdapterFn = LONG(APIENTRY*)(const KmtQueryAdapterInfo*);
		constexpr UINT kNodePerfData = 61;     // KMTQAITYPE_NODEPERFDATA
		constexpr UINT kAdapterPerfData = 62;  // KMTQAITYPE_ADAPTERPERFDATA
		struct KmtNodePerfData
		{
			UINT32 node;
			UINT32 physicalAdapter;
			ULONGLONG frequency, maxFrequency, maxFrequencyOC;  // Hz
			ULONG voltage, voltageMax, voltageMaxOC;
			ULONGLONG maxTransitionLatency;
		};
		struct KmtAdapterPerfData
		{
			UINT32 physicalAdapter;
			ULONGLONG memoryFrequency, maxMemoryFrequency, maxMemoryFrequencyOC;  // Hz
			ULONGLONG memoryBandwidth, pcieBandwidth;
			ULONG fanRpm;
			ULONG power;        // tenths of a percent
			ULONG temperature;  // tenths of a degree Celsius
			UCHAR powerStateOverride;
		};

		struct KmtAdapter
		{
			UINT handle = 0;
			LUID luid{};
		};

		struct Kmt
		{
			KmtQueryFn query = nullptr;
			KmtQueryAdapterFn queryAdapter = nullptr;
			std::vector<KmtAdapter> adapters;
		};

		// The adapters are enumerated once: their handles stay open for the process's life.
		const Kmt& Kernel()
		{
			static const Kmt kmt = [] {
				Kmt k;
				const HMODULE gdi = ::LoadLibraryW(L"gdi32.dll");
				if (!gdi)
					return k;
				const auto enumerate = reinterpret_cast<KmtEnumFn>(::GetProcAddress(gdi, "D3DKMTEnumAdapters2"));
				k.query = reinterpret_cast<KmtQueryFn>(::GetProcAddress(gdi, "D3DKMTQueryVideoMemoryInfo"));
				k.queryAdapter = reinterpret_cast<KmtQueryAdapterFn>(::GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
				if (!enumerate || !k.query)
					return k;
				KmtAdapterInfo adapters[16]{};
				KmtEnumAdapters2 list{ 16, adapters };
				if (enumerate(&list) == 0)
					for (ULONG i = 0; i < list.count && i < 16; ++i)
						k.adapters.push_back({ adapters[i].handle, adapters[i].luid });
				return k;
			}();
			return kmt;
		}

		bool Query(const Kmt& a_kmt, UINT a_adapter, UINT a_group, KmtVideoMemoryInfo& a_out)
		{
			a_out = {};
			a_out.process = ::GetCurrentProcess();
			a_out.adapter = a_adapter;
			a_out.segmentGroup = a_group;
			return a_kmt.query(&a_out) == 0;
		}
	}

	Gpu ReadGpu(std::uint32_t a_luidLow, std::int32_t a_luidHigh)
	{
		Gpu gpu;
		const auto& kmt = Kernel();
		if (!kmt.query)
			return gpu;
		const bool byLuid = a_luidLow || a_luidHigh;
		for (const auto& adapter : kmt.adapters) {
			if (byLuid && (adapter.luid.LowPart != a_luidLow || adapter.luid.HighPart != a_luidHigh))
				continue;
			KmtVideoMemoryInfo local{};
			if (!Query(kmt, adapter.handle, 0, local))
				continue;
			// Without a LUID, the adapter this process uses most.
			if (!byLuid && gpu.valid && local.usage <= gpu.localUsage)
				continue;
			gpu = {};
			gpu.valid = true;
			gpu.luidLow = adapter.luid.LowPart;
			gpu.luidHigh = adapter.luid.HighPart;
			gpu.localUsage = local.usage;
			gpu.localBudget = local.budget;
			gpu.localReservation = local.reservation;
			gpu.localAvailable = local.available;
			KmtVideoMemoryInfo nonLocal{};
			if (Query(kmt, adapter.handle, 1, nonLocal)) {
				gpu.nonLocalUsage = nonLocal.usage;
				gpu.nonLocalBudget = nonLocal.budget;
				gpu.nonLocalReservation = nonLocal.reservation;
				gpu.nonLocalAvailable = nonLocal.available;
			}
			if (byLuid)
				break;
		}
		return gpu;
	}

	GpuClocks ReadGpuClocks(std::uint32_t a_luidLow, std::int32_t a_luidHigh)
	{
		GpuClocks clocks;
		const auto& kmt = Kernel();
		if (!kmt.queryAdapter)
			return clocks;
		if (!a_luidLow && !a_luidHigh) {
			const auto gpu = ReadGpu();
			a_luidLow = gpu.luidLow;
			a_luidHigh = gpu.luidHigh;
		}
		for (const auto& adapter : kmt.adapters) {
			if (adapter.luid.LowPart != a_luidLow || adapter.luid.HighPart != a_luidHigh)
				continue;
			// Node 0 is the 3D engine.
			KmtNodePerfData node{};
			const KmtQueryAdapterInfo nodeQuery{ adapter.handle, kNodePerfData, &node, sizeof(node) };
			if (kmt.queryAdapter(&nodeQuery) == 0)
				clocks.engineMHz = static_cast<std::uint32_t>(node.frequency / 1'000'000);
			KmtAdapterPerfData board{};
			const KmtQueryAdapterInfo boardQuery{ adapter.handle, kAdapterPerfData, &board, sizeof(board) };
			if (kmt.queryAdapter(&boardQuery) == 0) {
				clocks.memoryMHz = static_cast<std::uint32_t>(board.memoryFrequency / 1'000'000);
				clocks.powerPercent = static_cast<float>(board.power) / 10.0f;
				clocks.temperatureC = static_cast<float>(board.temperature) / 10.0f;
			}
			break;
		}
		return clocks;
	}

	Process ReadProcess()
	{
		Process process;
		PROCESS_MEMORY_COUNTERS_EX counters{};
		counters.cb = sizeof(counters);
		if (!::K32GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
			return process;
		process.valid = true;
		process.workingSet = counters.WorkingSetSize;
		process.peakWorkingSet = counters.PeakWorkingSetSize;
		process.privateBytes = counters.PrivateUsage;
		process.pagefileUsage = counters.PagefileUsage;
		process.peakPagefileUsage = counters.PeakPagefileUsage;
		process.pageFaults = counters.PageFaultCount;
		return process;
	}

	System ReadSystem()
	{
		System system;
		MEMORYSTATUSEX status{};
		status.dwLength = sizeof(status);
		if (!::GlobalMemoryStatusEx(&status))
			return system;
		system.valid = true;
		system.memoryLoad = status.dwMemoryLoad;
		system.ramTotal = status.ullTotalPhys;
		system.ramAvailable = status.ullAvailPhys;
		system.commitLimit = status.ullTotalPageFile;
		system.commitAvailable = status.ullAvailPageFile;
		system.virtualTotal = status.ullTotalVirtual;
		system.virtualAvailable = status.ullAvailVirtual;
		return system;
	}
}
