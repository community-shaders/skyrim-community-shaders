// The capture's memory sections and environment.json's device part.
#include "SectionsInternal.h"

#include "Diagnostics/Memory/AddressSpace.h"
#include "Globals.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/Holders.h"
#include "TextureStreaming/Streamer.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/SystemInfo.h"
#include "Vram/Target.h"
#include "Vram/VramLedger.h"

#include <BasicTelemetry/ProcessMemory.h>

#include <dxgi1_6.h>

#include <algorithm>

namespace Diagnostics::Sections
{
	namespace
	{
		constexpr double kMiB = 1024.0 * 1024.0;

		/** @brief Any thread. */
		std::string MemoryJson()
		{
			using namespace basic_telemetry::process_memory;
			const auto [low, high] = GameAdapter();
			const auto process = ReadProcess();
			const auto system = ReadSystem();
			const auto gpu = ReadGpu(low, high);
			json j;
			j["summary"] = { { "note",
								 "MB. vram: this process's video memory as the kernel counts it; sharedGpu: system memory the GPU maps for it; private: "
								 "the process's commit charge (RAM and page file, sharedGpu included); workingSet: its pages in RAM now" },
				{ "vramMB", gpu.localUsage / kMiB }, { "vramBudgetMB", gpu.localBudget / kMiB }, { "sharedGpuMB", gpu.nonLocalUsage / kMiB },
				{ "sharedGpuBudgetMB", gpu.nonLocalBudget / kMiB }, { "privateMB", process.privateBytes / kMiB }, { "peakPrivateMB", process.peakPagefileUsage / kMiB },
				{ "workingSetMB", process.workingSet / kMiB }, { "ramTotalMB", system.ramTotal / kMiB }, { "ramAvailableMB", system.ramAvailable / kMiB },
				{ "commitLimitMB", system.commitLimit / kMiB }, { "commitAvailableMB", system.commitAvailable / kMiB } };
			return Capture::JsonText(j);
		}

		/** @brief Any thread. */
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
				{ "other", stats.otherBytes }, { "outsideAllocators", stats.outsideBytes } };
			j["windows"] = { { "allowance", stats.allowanceBytes }, { "resident", stats.residentBytes }, { "wanted", stats.wantedBytes }, { "wantedOnScreen", stats.visibleBytes },
				{ "full", stats.fullBytes }, { "distancePullback", stats.distancePullback }, { "onScreenPullback", stats.visiblePullback } };
			j["textures"] = { { "streamed", stats.textures }, { "withWindow", stats.withWindow }, { "pinned", stats.pinned },
				{ "upgrades", stats.upgrades }, { "downgrades", stats.downgrades }, { "failed", stats.loadFailures },
				{ "leftToTheEngine", stats.passedThrough } };
			j["settings"] = { { "distance", settings.distance }, { "feedback", settings.feedback }, { "budgetMB", settings.budgetMB }, { "rateMB", settings.rateMB },
				{ "onScreenOffset", settings.visibleOffset } };
			return Capture::JsonText(j);
		}

		/** @brief After the window, since summing Windows' heaps holds up the threads that allocate. */
		class OwnedMemory final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				a_context.RunOn(Capture::Thread::Worker, "end/memory-owners.json", [](Capture::Answer& a_answer) {
					const auto space = Memory::WalkAddressSpace();
					a_answer.File("end/memory-owners.json", Memory::OwnersJson(space, Memory::SumHeaps()));
					a_answer.File("end/address-space.csv", Memory::AddressSpaceCsv(space));
				});
			}
		};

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

		/** @brief Counted on each side over the frames after the window's start and end. */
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

	}

	Luid GameAdapter()
	{
		const auto luid = RenderGraph::Engine::Native::AdapterLuid();
		return { static_cast<std::uint32_t>(luid), static_cast<std::int32_t>(luid >> 32) };
	}

	void RegisterMemory()
	{
		using Capture::Moment, Capture::Thread;
		Capture::RegisterSnapshot("memory.json", Thread::Worker, Moment::StartAndEnd, [](std::string_view) { return MemoryJson(); });
		Capture::Register({ .name = "memory owners", .stage = Capture::Stage::Finish }, std::make_unique<OwnedMemory>());
		Capture::Register({ .name = "texture-streaming" }, std::make_unique<StreamedTextures>());
		Capture::RegisterSnapshot("vram.json", Thread::Render, Moment::StartAndEnd, [](std::string_view) { return Vram::JsonText(); });
		Capture::Register({ .name = "holders" }, std::make_unique<HolderTable>());
	}

	json DeviceJson()
	{
		json j;
		const auto [low, high] = GameAdapter();
		winrt::com_ptr<IDXGIFactory4> factory;
		winrt::com_ptr<IDXGIAdapter1> adapter;
		if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) && SUCCEEDED(factory->EnumAdapterByLuid({ low, high }, IID_PPV_ARGS(adapter.put())))) {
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
		j["cpu"] = Util::SystemInfo::CpuName();
		const auto window = Util::SystemInfo::WindowOutputOf(RenderGraph::Engine::Native::Window(), RenderGraph::Engine::Native::AdapterLuid());
		j["windowOutput"] = { { "output", window.output }, { "adapter", window.adapter }, { "onGameAdapter", window.onGameAdapter },
			{ "gameAdapterOutputs", window.gameAdapterOutputs } };
		j["nativeBackend"] = RenderGraph::Backend::Name(RenderGraph::Backend::Active());
		return j;
	}
}
