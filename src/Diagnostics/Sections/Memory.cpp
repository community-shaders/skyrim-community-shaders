// The capture's memory and device sections: memory.json (the process's, the machine's and the GPU's memory, from the kernel and
// from every allocator that reports), address-space.csv (a walk of the process's virtual memory), vram.json, the streamed textures, the
// holder table, the driver files (BasicRHI's driver objects, the driver's memory report and the live memory CSVs) and environment.json's
// device section.
// volk must precede every Vulkan header in this translation unit (DxvkOrgInterop.h includes vulkan.h).
#include <rhi_interop_vulkan.h>

#include "SectionsInternal.h"

#include "Globals.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/Holders.h"
#include "TextureStreaming/Streamer.h"
#include "Utils/FileSystem.h"
#include "Vram/DxvkMemory.h"
#include "Vram/OrgMemory.h"
#include "Vram/Target.h"
#include "Vram/VramLedger.h"

#include <BasicTelemetry/ProcessMemory.h>
#include <OpenRenderGraph/Host/HostAccess.h>

#include <dxgi1_6.h>

#include <algorithm>
#include <map>
#include <optional>
#include <unordered_map>

namespace Diagnostics::Sections
{
	namespace
	{
		constexpr double kMiB = 1024.0 * 1024.0;

		/** @brief The graph device, null without the graph. */
		std::optional<rhi::Device> GraphDevice()
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.IsActive() ? runtime.Host() : nullptr;
			if (!host)
				return std::nullopt;
			return org::host::Device(*host);
		}

		/** @brief The game's D3D11 device's DXGI adapter. */
		winrt::com_ptr<IDXGIAdapter1> GameDxgiAdapter()
		{
			winrt::com_ptr<IDXGIAdapter1> adapter;
			if (!globals::d3d::device)
				return adapter;
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			winrt::com_ptr<IDXGIAdapter> base;
			if (FAILED(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) || FAILED(dxgiDevice->GetAdapter(base.put())))
				return adapter;
			return base.try_as<IDXGIAdapter1>();
		}

		json LedgerJson(const LiveMemoryFeatureInfo& a_live)
		{
			static constexpr const char* kSites[] = { "root-constant pages", "preprocess pages", "descriptor heaps", "buffers", "textures", "heaps", "imports", "other" };
			static constexpr const char* kKinds[] = { "device-local", "ReBAR", "system" };
			static_assert(std::size(kSites) == static_cast<std::size_t>(LiveMemorySite::Count));
			static_assert(std::size(kKinds) == static_cast<std::size_t>(LiveMemoryKind::Count));
			json ledger = json::array();
			for (std::size_t site = 0; site < std::size(kSites); ++site)
				for (std::size_t kind = 0; kind < std::size(kKinds); ++kind)
					if (a_live.allocations[site][kind])
						ledger.push_back({ { "site", kSites[site] }, { "kind", kKinds[kind] }, { "allocations", a_live.allocations[site][kind] },
							{ "bytes", a_live.bytes[site][kind] } });
			return ledger;
		}

		std::string ProtectText(DWORD a_protect)
		{
			std::string text;
			switch (a_protect & 0xFF) {
			case PAGE_NOACCESS:
				text = "NOACCESS";
				break;
			case PAGE_READONLY:
				text = "R";
				break;
			case PAGE_READWRITE:
				text = "RW";
				break;
			case PAGE_WRITECOPY:
				text = "WC";
				break;
			case PAGE_EXECUTE:
				text = "X";
				break;
			case PAGE_EXECUTE_READ:
				text = "RX";
				break;
			case PAGE_EXECUTE_READWRITE:
				text = "RWX";
				break;
			case PAGE_EXECUTE_WRITECOPY:
				text = "WCX";
				break;
			default:
				text = fmt::format("{:#x}", a_protect & 0xFF);
				break;
			}
			if (a_protect & PAGE_GUARD)
				text += "+GUARD";
			if (a_protect & PAGE_NOCACHE)
				text += "+NOCACHE";
			if (a_protect & PAGE_WRITECOMBINE)
				text += "+WRITECOMBINE";
			return text;
		}

		const char* RegionType(DWORD a_type)
		{
			switch (a_type) {
			case MEM_PRIVATE:
				return "private";
			case MEM_MAPPED:
				return "mapped";
			case MEM_IMAGE:
				return "image";
			default:
				return "other";
			}
		}

		/** @brief The file name of the module at a_base, empty when none is loaded there. */
		std::string ModuleAt(const void* a_base)
		{
			HMODULE module = nullptr;
			if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_base), &module) ||
				!module)
				return {};
			wchar_t path[MAX_PATH]{};
			if (!::GetModuleFileNameW(module, path, MAX_PATH))
				return {};
			return Util::PathHelpers::ToUtf8(std::filesystem::path(path).filename());
		}

		std::string CsvField(std::string a_text)
		{
			std::ranges::replace(a_text, ',', ';');
			return a_text;
		}

		/** @brief The process's, the machine's and the GPU's memory now, from the kernel and every allocator that reports. Any thread. */
		std::string MemoryJson(Luid a_adapter)
		{
			using namespace basic_telemetry::process_memory;
			json j;
			const auto process = ReadProcess();
			const auto system = ReadSystem();
			auto gpu = ReadGpu(a_adapter.low, a_adapter.high);
			// The game's adapter may not be one the kernel lists by that LUID (a translation layer's own): the one used most then.
			if (!gpu.valid && (a_adapter.low || a_adapter.high))
				gpu = ReadGpu();
			j["summary"] = { { "note",
								 "MB. vram: this process's video memory as the kernel counts it; sharedGpu: system memory the GPU maps for it; private: "
								 "the process's commit charge (RAM and page file, sharedGpu included); workingSet: its pages in RAM now" },
				{ "vramMB", gpu.localUsage / kMiB }, { "vramBudgetMB", gpu.localBudget / kMiB }, { "sharedGpuMB", gpu.nonLocalUsage / kMiB },
				{ "sharedGpuBudgetMB", gpu.nonLocalBudget / kMiB }, { "privateMB", process.privateBytes / kMiB }, { "workingSetMB", process.workingSet / kMiB },
				{ "ramAvailableMB", system.ramAvailable / kMiB }, { "commitAvailableMB", system.commitAvailable / kMiB } };
			if (process.valid)
				j["process"] = { { "workingSet", process.workingSet }, { "peakWorkingSet", process.peakWorkingSet }, { "privateBytes", process.privateBytes },
					{ "pagefileUsage", process.pagefileUsage }, { "peakPagefileUsage", process.peakPagefileUsage }, { "pageFaults", process.pageFaults } };
			if (system.valid)
				j["system"] = { { "memoryLoadPercent", system.memoryLoad }, { "ramTotal", system.ramTotal }, { "ramAvailable", system.ramAvailable },
					{ "commitLimit", system.commitLimit }, { "commitAvailable", system.commitAvailable }, { "virtualTotal", system.virtualTotal },
					{ "virtualAvailable", system.virtualAvailable } };
			if (gpu.valid)
				j["kernelGpu"] = { { "luid", fmt::format("{:08X}:{:08X}", static_cast<std::uint32_t>(gpu.luidHigh), gpu.luidLow) }, { "localUsage", gpu.localUsage },
					{ "localBudget", gpu.localBudget }, { "localReservation", gpu.localReservation }, { "localAvailable", gpu.localAvailable },
					{ "nonLocalUsage", gpu.nonLocalUsage }, { "nonLocalBudget", gpu.nonLocalBudget }, { "nonLocalReservation", gpu.nonLocalReservation },
					{ "nonLocalAvailable", gpu.nonLocalAvailable } };
			else
				j["kernelGpu"] = "unavailable: D3DKMTQueryVideoMemoryInfo did not answer";
			// DXVK's Vulkan heaps: the driver's view per heap (VK_EXT_memory_budget) and DXVK's share.
			json heaps = json::array();
			for (const auto& report : Vram::DxvkHeapReports())
				heaps.push_back({ { "index", report.heapIndex }, { "deviceLocal", (report.heapFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 }, { "size", report.heapSize },
					{ "hasBudget", report.hasVkBudget != 0 }, { "usage", report.vkUsage }, { "budget", report.vkBudget }, { "dxvkBudget", report.dxvkBudget },
					{ "dxvkAllocated", report.dxvkAllocated }, { "dxvkUsed", report.dxvkUsed }, { "cache", report.cacheBytes }, { "orgRetired", report.orgRetiredBytes },
					{ "usageAtBudget", report.hasVkBudget && report.vkBudget && report.vkUsage >= report.vkBudget } });
			if (!heaps.empty())
				j["dxvkHeaps"] = std::move(heaps);
			// BasicRHI's segment groups (the graph device's budget query) and its live ledger.
			const auto org = Vram::Org::ReadHeaps();
			const auto segment = [](const Vram::Org::Segment& a_segment) {
				return json{ { "capacity", a_segment.capacity }, { "usage", a_segment.usage }, { "budget", a_segment.budget }, { "usageAtBudget", a_segment.usageAtBudget },
					{ "allocatorBlocks", a_segment.allocatorBlocks }, { "allocatorUsed", a_segment.allocatorUsed } };
			};
			if (org.local.valid)
				j["graphDevice"] = { { "local", segment(org.local) }, { "system", segment(org.system) } };
			if (const auto device = GraphDevice()) {
				const auto live = device->LiveMemoryStats();
				if (live.counted)
					j["basicRhiLedger"] = LedgerJson(live);
			}
			return j.dump(1);
		}

		/**
		 * @brief The process's committed virtual memory by type and protection, images by module, and the largest private and mapped
		 * allocations. Any thread; a walk of every region, so a worker's.
		 */
		std::string AddressSpaceCsv()
		{
			struct Group
			{
				std::uint64_t regions = 0, committed = 0;
			};
			struct Allocation
			{
				const void* base = nullptr;
				DWORD type = 0;
				DWORD protect = 0;
				std::uint64_t regions = 0, committed = 0;
			};
			std::map<std::pair<DWORD, std::string>, Group> byType;
			std::unordered_map<const void*, Allocation> byBase;
			std::uint64_t reserved = 0, committedTotal = 0, regionsTotal = 0;
			SYSTEM_INFO info{};
			::GetSystemInfo(&info);
			auto* address = static_cast<const std::byte*>(info.lpMinimumApplicationAddress);
			const auto* end = static_cast<const std::byte*>(info.lpMaximumApplicationAddress);
			MEMORY_BASIC_INFORMATION region{};
			while (address < end && ::VirtualQuery(address, &region, sizeof(region)) == sizeof(region)) {
				const auto size = static_cast<std::uint64_t>(region.RegionSize);
				if (region.State == MEM_RESERVE)
					reserved += size;
				else if (region.State == MEM_COMMIT) {
					++regionsTotal;
					committedTotal += size;
					auto& group = byType[{ region.Type, ProtectText(region.Protect) }];
					++group.regions;
					group.committed += size;
					auto& allocation = byBase[region.AllocationBase];
					if (!allocation.regions) {
						allocation.base = region.AllocationBase;
						allocation.type = region.Type;
						allocation.protect = region.Protect;
					}
					++allocation.regions;
					allocation.committed += size;
				}
				const auto* next = static_cast<const std::byte*>(region.BaseAddress) + region.RegionSize;
				if (next <= address)
					break;
				address = next;
			}

			std::string out = "section,name,type,protect,regions,committed_bytes,base\n";
			out += fmt::format("total,committed,,,{},{},\n", regionsTotal, committedTotal);
			out += fmt::format("total,reserved,,,,{},\n", reserved);
			for (const auto& [key, group] : byType)
				out += fmt::format("type,,{},{},{},{},\n", RegionType(key.first), key.second, group.regions, group.committed);

			// Images by module; private and mapped allocations by size, each named by the module at its base when there is one.
			std::map<std::string, Group> byModule;
			std::vector<Allocation> allocations;
			allocations.reserve(byBase.size());
			for (const auto& [base, allocation] : byBase) {
				if (allocation.type == MEM_IMAGE) {
					auto& group = byModule[ModuleAt(base)];
					group.regions += allocation.regions;
					group.committed += allocation.committed;
				} else
					allocations.push_back(allocation);
			}
			std::vector<std::pair<std::string, Group>> modules(byModule.begin(), byModule.end());
			std::ranges::sort(modules, [](const auto& a, const auto& b) { return a.second.committed > b.second.committed; });
			for (const auto& [name, group] : modules)
				out += fmt::format("module,{},image,,{},{},\n", CsvField(name.empty() ? std::string("(unknown)") : name), group.regions, group.committed);
			std::ranges::sort(allocations, [](const Allocation& a, const Allocation& b) { return a.committed > b.committed; });
			constexpr std::size_t kTopAllocations = 200;
			for (std::size_t i = 0; i < allocations.size() && i < kTopAllocations; ++i) {
				const auto& allocation = allocations[i];
				out += fmt::format("allocation,{},{},{},{},{},{:#x}\n", CsvField(ModuleAt(allocation.base)), RegionType(allocation.type),
					ProtectText(allocation.protect), allocation.regions, allocation.committed, reinterpret_cast<std::uintptr_t>(allocation.base));
			}
			if (allocations.size() > kTopAllocations) {
				Group rest;
				for (std::size_t i = kTopAllocations; i < allocations.size(); ++i) {
					rest.regions += allocations[i].regions;
					rest.committed += allocations[i].committed;
				}
				out += fmt::format("allocation,(the {} smaller private and mapped allocations),,,{},{},\n", allocations.size() - kTopAllocations, rest.regions, rest.committed);
			}
			return out;
		}

		/** @brief The budget, the target and what the streaming controller made of them at its last tick. Any thread. */
		std::string StreamingJson()
		{
			const auto stats = TextureStreaming::GetStats();
			const auto settings = TextureStreaming::GetSettings();
			json j;
			j["note"] =
				"Bytes, as of the controller's last tick. budget: the driver's; target: the most the process may use; used: what it uses, free space in "
				"memory blocks included; other: of that, what is not windows, smoothed; allowance: what the windows are fitted to; pull-back: mips held back";
			j["memory"] = { { "card", stats.cardBytes }, { "driverBudget", stats.driverBudgetBytes }, { "budget", stats.budgetBytes }, { "target", stats.targetBytes },
				{ "targetPercent", Vram::Target().Percent() }, { "overTarget", Vram::Target().Over() }, { "used", stats.usedBytes }, { "inSystemMemory", stats.overflowBytes },
				{ "other", stats.otherBytes }, { "outsideAllocators", stats.outsideBytes }, { "cellsReleasing", Vram::Target().Releasing() } };
			j["windows"] = { { "allowance", stats.allowanceBytes }, { "resident", stats.residentBytes }, { "wanted", stats.wantedBytes }, { "wantedOnScreen", stats.visibleBytes },
				{ "full", stats.fullBytes }, { "distancePullback", stats.distancePullback }, { "onScreenPullback", stats.visiblePullback } };
			j["textures"] = { { "streamed", stats.textures }, { "withWindow", stats.withWindow }, { "pinned", stats.pinned }, { "fullForNativeDraws", stats.nativeFull },
				{ "upgrades", stats.upgrades }, { "downgrades", stats.downgrades }, { "pressureDowngrades", stats.pressureDowngrades }, { "failed", stats.loadFailures },
				{ "leftToTheEngine", stats.passedThrough } };
			j["settings"] = { { "distance", settings.distance }, { "feedback", settings.feedback }, { "budgetMB", settings.budgetMB }, { "rateMB", settings.rateMB },
				{ "onScreenOffset", settings.visibleOffset } };
			return j.dump(1);
		}

		/** @brief end/'s driver-memory.json and BasicRHI's live memory CSVs, each noted. Render thread. */
		void WriteDriverFiles(Capture::Context& a_context)
		{
			const auto device = GraphDevice();
			if (!device) {
				a_context.Note("end/driver-memory.json", "skipped: no render graph device (plain D3D11)");
				a_context.Note("end/live-memory.csv", "skipped: no render graph device (plain D3D11)");
				return;
			}
			const bool adopted = !RenderGraph::Engine::Native::Active();
			json j;
			j["backend"] = RenderGraph::Backend::Name(RenderGraph::Backend::Active());
			j["adoptedDevice"] = adopted;
			const auto objects = device->DriverObjectStats();
			if (objects.counted)
				j["objects"] = { { "pipelines", objects.pipelines }, { "commandPools", objects.commandPools }, { "commandBuffers", objects.commandBuffers },
					{ "queryPools", objects.queryPools }, { "queries", objects.queries } };
			else
				j["objects"] = "not counted by this backend";
			std::string reportNote;
			if (objects.memoryReport) {
				json report = json::array();
				for (std::uint32_t i = 0; i < objects.reportEntries && i < DriverObjectsFeatureInfo::kMaxReportEntries; ++i) {
					const auto& entry = objects.report[i];
					report.push_back({ { "objectType", entry.objectType }, { "heap", entry.heapIndex }, { "count", entry.count }, { "bytes", entry.bytes } });
				}
				j["deviceMemoryReport"] = std::move(report);
				if (objects.reportEntriesLeftOut)
					j["deviceMemoryReportLeftOut"] = objects.reportEntriesLeftOut;
				reportNote = "ok";
			} else if (adopted)
				reportNote = "skipped: adopted device (DXVK created it without VK_EXT_device_memory_report)";
			else if (RenderGraph::Backend::IsD3D12())
				reportNote = "skipped: D3D12 has no device memory report";
			else
				reportNote = "skipped: the device has no VK_EXT_device_memory_report, or BASICRHI_DEVICE_MEMORY_REPORT=0 turned it off";
			j["deviceMemoryReportState"] = reportNote;
			const auto folder = a_context.Folder("end");
			const auto written = Util::FileHelpers::WriteFileAtomically(folder / "driver-memory.json", j.dump(1), "capture");
			a_context.Note("end/driver-memory.json", written ? "ok" : "failed: could not write the file");
			a_context.Note("end/driver-memory.json/deviceMemoryReport", reportNote);

			const auto csv = folder / "live-memory.csv";
			const auto result = device->WriteLiveMemoryCsv(Util::PathHelpers::ToUtf8(csv).c_str());
			if (result == rhi::Result::Ok)
				a_context.Note("end/live-memory.csv", "ok (and live-memory.csv.resources.csv)");
			else if (result == rhi::Result::Unsupported)
				a_context.Note("end/live-memory.csv", "skipped: the backend writes no live memory files");
			else
				a_context.Note("end/live-memory.csv", "failed: BasicRHI could not write the files");
		}

		/** @brief memory.json and address-space.csv, at the window's start and end. */
		class ProcessMemory final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override { Take(a_context, "start"); }
			void End(Capture::Context& a_context) override { Take(a_context, "end"); }

		private:
			static void Take(Capture::Context& a_context, std::string a_label)
			{
				a_context.RunOn(Capture::Thread::Worker, a_label + "/memory.json",
					[a_label, adapter = GameAdapter()](Capture::Answer& a_answer) { a_answer.File(a_label + "/memory.json", MemoryJson(adapter)); });
				a_context.RunOn(Capture::Thread::Worker, a_label + "/address-space.csv",
					[a_label](Capture::Answer& a_answer) { a_answer.File(a_label + "/address-space.csv", AddressSpaceCsv()); });
			}
		};

		/** @brief texture-streaming.json and .tsv: the controller's figures and every streamed texture, at the window's start and end. */
		class StreamedTextures final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override { Take(a_context, "start", "a capture began"); }
			void End(Capture::Context& a_context) override { Take(a_context, "end", "a capture ended"); }

		private:
			// The log gets the memory report with each: it is written before the answer, so before the capture copies the log.
			static void Take(Capture::Context& a_context, const std::string& a_label, const char* a_report)
			{
				const auto name = a_label + "/texture-streaming";
				const auto answer = a_context.Expect(name);
				const auto done = [answer, name](std::size_t) {
					try {
						answer->File(name + ".json", StreamingJson(), name);
					} catch (const std::exception& e) {
						answer->Note(name, fmt::format("failed: {}", e.what()));
					}
					answer->Done();
				};
				const bool asked = TextureStreaming::RequestDump(a_context.Folder(a_label) / "texture-streaming.tsv", done, a_report);
				if (!asked) {
					answer->Note(name, "skipped: no texture is streamed this session");
					answer->Done();
				}
			}
		};

		/**
		 * @brief vram.json at the window's start and end. With DXVK each waits for a new DXVK snapshot, since the last one may be from long
		 * before, or never taken. Without DXVK every part is read at once.
		 */
		class VideoMemory final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				label = nullptr;
				Ask(a_context, "start");
			}
			void Sample(Capture::Context& a_context) override
			{
				if (label && Current())
					Take(a_context, true);
			}
			void End(Capture::Context& a_context) override
			{
				if (label)
					Take(a_context, Current());
				Ask(a_context, "end");
			}
			bool Poll(Capture::Context& a_context) override
			{
				if (label && (Current() || a_context.LastPoll()))
					Take(a_context, Current());
				return !label;
			}
			void Cancel() override { label = nullptr; }
			bool Armed() const override { return label != nullptr; }

		private:
			bool Current() const { return Vram::DxvkSnapshotSerial() != serial; }

			void Ask(Capture::Context& a_context, const char* a_label)
			{
				label = a_label;
				if (!Vram::DxvkAvailable())
					return Take(a_context, true);
				serial = Vram::DxvkSnapshotSerial();
				Vram::RequestDxvkSnapshot();
			}

			void Take(Capture::Context& a_context, bool a_current)
			{
				const std::string from = std::exchange(label, nullptr);
				const auto name = from + "/vram";
				try {
					if (Vram::WriteJson(a_context.Folder(from), "vram.json").empty())
						a_context.Note(name, "failed: not written");
					else
						a_context.Note(name, a_current ? "ok" : "ok, but its D3D11 rows are from an older DXVK snapshot: the requested one did not complete in time");
				} catch (const std::exception& e) {
					a_context.Note(name, fmt::format("failed: {}", e.what()));
				}
			}

			const char* label = nullptr;  // the one that waits for DXVK's snapshot
			std::uint64_t serial = 0;
		};

		/** @brief holders.json: the holder table, counted on each side over the frames after the window's start and end. */
		class HolderTable final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override { Take(a_context, "start"); }
			void End(Capture::Context& a_context) override { Take(a_context, "end"); }
			bool Poll(Capture::Context& a_context) override
			{
				const bool written = Snapshot::Holders::CensusWritten();
				if (!written && a_context.LastPoll())
					a_context.Note("end/holders.json", "timed out: the holder census was not written");
				return written || a_context.LastPoll();
			}

		private:
			static void Take(Capture::Context& a_context, const char* a_label)
			{
				Snapshot::Holders::RequestCensus(a_context.Folder(a_label) / "holders.json", a_context.Hold());
			}
		};

		class DriverFiles final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override { WriteDriverFiles(a_context); }
		};
	}

	Luid GameAdapter()
	{
		const auto adapter = GameDxgiAdapter();
		DXGI_ADAPTER_DESC1 desc{};
		if (!adapter || FAILED(adapter->GetDesc1(&desc)))
			return {};
		return { desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart };
	}

	void RegisterMemory()
	{
		using namespace std::chrono_literals;
		Capture::Register({ .name = "memory" }, std::make_unique<ProcessMemory>());
		Capture::Register({ .name = "texture-streaming" }, std::make_unique<StreamedTextures>());
		// DXVK's snapshot normally comes a frame or two after the request.
		Capture::Register({ .name = "vram", .deadline = 2s }, std::make_unique<VideoMemory>());
		Capture::Register({ .name = "holders" }, std::make_unique<HolderTable>());
		Capture::Register({ .name = "driver files", .stage = Capture::Stage::Finish }, std::make_unique<DriverFiles>());
	}

	json DeviceJson()
	{
		json j;
		if (const auto adapter = GameDxgiAdapter()) {
			DXGI_ADAPTER_DESC1 desc{};
			if (SUCCEEDED(adapter->GetDesc1(&desc))) {
				LARGE_INTEGER umd{};
				const bool hasUmd = SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd));
				j["dxgiAdapter"] = { { "description", Util::PathHelpers::ToUtf8(std::filesystem::path(desc.Description)) }, { "vendorId", desc.VendorId },
					{ "deviceId", desc.DeviceId }, { "subSysId", desc.SubSysId }, { "revision", desc.Revision }, { "dedicatedVideoMemory", desc.DedicatedVideoMemory },
					{ "dedicatedSystemMemory", desc.DedicatedSystemMemory }, { "sharedSystemMemory", desc.SharedSystemMemory },
					{ "luid", fmt::format("{:08X}:{:08X}", static_cast<std::uint32_t>(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart) },
					{ "umdVersion", hasUmd ? fmt::format("{}.{}.{}.{}", HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart)) : std::string() } };
			}
		}
		const auto graph = RenderGraphRuntime::Describe();
		if (!graph.backend.empty())
			j["graphDevice"] = { { "backend", graph.backend }, { "name", graph.name }, { "vendorId", graph.vendorId }, { "deviceId", graph.deviceId },
				{ "driverVersion", graph.driverVersion }, { "driver", graph.driver }, { "apiVersion", graph.apiVersion },
				{ "timestampPeriodNs", graph.timestampPeriodNs }, { "dedicatedVideoMemory", graph.dedicatedVideoMemory },
				{ "gpuMsPerTick", RenderGraphRuntime::Get().GpuMillisecondsPerTick() } };
		j["nativeBackend"] = RenderGraph::Engine::Native::Active() ? RenderGraph::Backend::Name(RenderGraph::Backend::Active()) : "none";
		return j;
	}
}
