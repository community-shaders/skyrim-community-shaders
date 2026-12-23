#if !defined(CS_RELEASE_PROFILE)  // Release builds compile the GPU counters out (GpuCounters.h).

// volk must precede every Vulkan header in this translation unit.
#	include <rhi_interop_vulkan.h>

#	include "Features/RemoteControl/GpuCountersBackend.h"

#	include "RenderGraph/BuildManager.h"
#	include "RenderGraph/DxvkOrgInterop.h"

#	include <OpenRenderGraph/Host/GraphHostClass.h>

#	include <algorithm>
#	include <array>
#	include <atomic>
#	include <cmath>
#	include <cstring>
#	include <format>
#	include <limits>
#	include <map>
#	include <memory>
#	include <mutex>
#	include <set>
#	include <string>
#	include <string_view>
#	include <vector>

/*
 * Intel's backend: the driver's own counters (VK_KHR_performance_query) on the native Vulkan device. It needs no library and no
 * elevated rights, but the extension must be enabled when the device is created (NativeDevice.cpp, when CS_INTEL_GPU_CAPTURE or a
 * headless capture asks for it).
 *
 * A query pool counts one fixed set of counters. A set that needs several hardware passes would need every command buffer submitted
 * once per pass, so the capture's counters are split into groups of one pass each, and every group is measured in frames of its own:
 * - Arming: the group's pool is made and the graph is rebuilt, so the recordings it keeps across frames (DCLF's epochs) are
 *   recorded again with a query around each selected pass.
 * - Measuring: the new recordings run for as many frames as the host has frame slots.
 * - Draining: the graph is rebuilt without queries. Once every command buffer that holds one has finished, the results are read.
 * The host replaces the graphs of a frame's epochs at different times, so a rebuild has happened when every epoch's graph is a new
 * one. A graph already being built when the rebuild is asked for counts as one too, and may still hold the old queries: a pool is
 * destroyed only after another whole rebuild, since the GPU faults on a destroyed pool.
 * A recording that runs again writes its queries again, so its results are those of its last run. A pass has a recording per frame
 * slot, so its row is the average of its measured runs.
 *
 * The driver allows one performance query at a time, and one pool, in a command buffer. A selected range inside an open one is not
 * measured: select either a pass or the ranges inside it.
 */
namespace GpuCounters::detail
{
	namespace
	{
		constexpr const char* kQueueName = "Graphics";
		constexpr const char* kTimeCounter = "GpuTime";
		constexpr std::uint64_t kArmTimeoutFrames = 600;
		// Every pass of a frame, once per frame slot and recorded variant.
		constexpr std::uint32_t kMaxQueries = 16384;
		constexpr const char* kRunsMetric = "RunsMeasured";
		constexpr std::uint32_t kNotMeasured = std::numeric_limits<std::uint32_t>::max();

		/** @brief A counter the capture measures: its name in Intel's Windows driver, and its names in Mesa's Linux driver, which differ by GPU. */
		struct CounterNames
		{
			std::string_view name, mesa, mesaOther = {};
		};

		// Time and clocks; whether the vector engines work, stall or lack threads; the threads each stage started (with the
		// pixel counts, the average SIMD width); the instruction mix; what depth tests and blending did; the samplers and
		// the memory behind them. The set differs between GPU generations: a counter this one lacks is reported, not measured.
		// Mesa's names are in its src/intel/perf/oa-*.xml.
		constexpr CounterNames kCounters[]{
			{ "GpuTime", "GPU Time Elapsed" },
			{ "GpuCoreClocks", "GPU Core Clocks" },
			{ "AvgGpuCoreFrequencyMHz", "AVG GPU Core Frequency", "AvgGpuCoreFrequency" },
			{ "XveActive", "XVE Active" },
			{ "XveStall", "XVE Stall" },
			{ "XveThreadOccupancy", "XVE Thread Occupancy" },
			{ "XveAvgIpcRate", "XVE AVG IPC Rate" },
			{ "VsThreads", "VS Threads Dispatched" },
			{ "PsThreads", "FS Threads Dispatched", "PS Threads Dispatched" },
			{ "CsThreads", "CS Threads Dispatched" },
			{ "PsFpuActive", "FS FPU Pipe Active" },
			{ "PsEmActive", "FS EM Pipe Active" },
			{ "PsSendActive", "FS Send Pipe Active" },
			{ "VsFpuActive", "VS FPU Pipe Active" },
			{ "VsSendActive", "VS Send Pipe Active" },
			{ "RasterizedPixels", "Rasterized Pixels" },
			{ "HiDepthTestFails", "Early Hi-Depth Test Fails" },
			{ "EarlyDepthTestFails", "Early Depth Test Fails" },
			{ "SamplesKilledInPs", "Samples Killed in FS" },
			{ "PixelsFailingPostPsTests", "Pixels Failing Tests" },
			{ "SamplesWritten", "Samples Written" },
			{ "SamplesBlended", "Samples Blended" },
			{ "SamplerTexels", "Sampler Texels" },
			{ "SamplerTexelMisses", "Sampler Texels Misses" },
			{ "ShaderMemoryAccesses", "Shader Memory Accesses" },
			{ "GtiReadThroughput", "GTI Read Throughput" },
			{ "GtiWriteThroughput", "GTI Write Throughput" },
			{ "SamplersBusy", "Samplers Busy" },
			{ "SamplerBottleneck", "Samplers Bottleneck" },
			{ "NonSamplerShader00AccessStalledOnL3", "Slice0 Xe Core0 Non-sampler Shader Access Stalled On L3" },
			{ "XVE_INST_EXECUTED_ALU0_ALL", "XVE INST EXECUTED ALU0 ALL" },
			{ "XVE_INST_EXECUTED_ALU1_ALL", "XVE INST EXECUTED ALU1 ALL" },
			{ "XVE_INST_EXECUTED_SEND_ALL", "XVE INST EXECUTED SEND ALL" },
			{ "XVE_INST_EXECUTED_CONTROL_ALL", "XVE INST EXECUTED CONTROL ALL" },
			{ "XVE_ACTIVE_PS", "XVE Active FS" },
			{ "XVE_ACTIVE_VS", "XVE Active VS" },
			{ "LOAD_STORE_CACHE_BYTE_READ", "LOAD STORE CACHE BYTE READ" },
			{ "LOAD_STORE_CACHE_BYTE_WRITE", "LOAD STORE CACHE BYTE WRITE" },
			{ "SAMPLER_L3_READ", "SAMPLER L3 READ" },
			{ "GPU_MEMORY_BYTE_READ", "GPU MEMORY BYTE READ" },
			{ "GPU_MEMORY_BYTE_WRITE", "GPU MEMORY BYTE WRITE" },
			{ "ICACHE_L3_READ_L3BANK0", "ICACHE L3 READ L3BANK0" },
			{ "L3_STALL_L3BANK0", "L3 BANK STALL L3BANK0", "L3 Stall L3bank0" },
			{ "L3_SUPERQ_FULL_L3BANK0", "L3 SUPERQ FULL L3BANK0" },
			{ "THREAD_DISPATCH_STALL_XECORE0", "THREAD DISPATCH STALL XECORE0" },
			{ "LOAD_STORE_CACHE_ACCESS_XECORE0", "LOAD STORE CACHE ACCESS XECORE0" },
			{ "LOAD_STORE_CACHE_HIT_XECORE0", "LOAD STORE CACHE HIT XECORE0" },
			{ "SAMPLER_MEMORY_LATENCY_STALL_XECORE0", "SAMPLER MEMORY LATENCY STALL XECORE0" },
		};

		/** @brief Equal without regard to case, which Mesa's names differ in between GPU generations. */
		constexpr bool SameName(std::string_view a_left, std::string_view a_right)
		{
			constexpr auto lower = [](char a_char) { return a_char >= 'A' && a_char <= 'Z' ? static_cast<char>(a_char + ('a' - 'A')) : a_char; };
			return std::ranges::equal(a_left, a_right, {}, lower, lower);
		}

		class IntelVulkanBackend;
		// The one backend: the graph host keeps callbacks into it until the process ends.
		IntelVulkanBackend* g_backend = nullptr;
		// The group being recorded. Its recording threads only claim an entry and write that entry; the render thread reads them once
		// the GPU has finished with every command buffer that holds a query.
		struct Group
		{
			struct Query
			{
				std::string name;
				std::atomic<bool> closed{ false };
			};
			VkQueryPool pool = VK_NULL_HANDLE;
			std::atomic<std::uint32_t> claimed{ 0 };
			std::unique_ptr<Query[]> queries = std::make_unique<Query[]>(kMaxQueries);
		};
		// Null: nothing records queries.
		std::atomic<Group*> g_recording{ nullptr };
		// The capture's range filters; written before g_recording is set, unchanged while it is.
		std::vector<std::string> g_filters;

		struct OpenRange
		{
			void* commandBuffer = nullptr;
			Group* group = nullptr;
			std::uint32_t query = kNotMeasured;
		};
		// Per recording thread: the graph passes and the PushCommandBufferRange ranges open on it, innermost last.
		thread_local std::vector<OpenRange> t_passes, t_ranges;

		std::mutex g_otherQueueMutex;
		std::set<std::string> g_otherQueueRanges;

		Step Finished(std::string a_error)
		{
			return Step{ .finished = true, .error = std::move(a_error) };
		}

		bool Summed(const VkPerformanceCounterKHR& a_counter)
		{
			switch (a_counter.unit) {
			case VK_PERFORMANCE_COUNTER_UNIT_NANOSECONDS_KHR:
			case VK_PERFORMANCE_COUNTER_UNIT_BYTES_KHR:
			case VK_PERFORMANCE_COUNTER_UNIT_CYCLES_KHR:
				return true;
			case VK_PERFORMANCE_COUNTER_UNIT_GENERIC_KHR:
				// Counts are integers; a generic floating point counter is a ratio (instructions per clock).
				return a_counter.storage != VK_PERFORMANCE_COUNTER_STORAGE_FLOAT32_KHR && a_counter.storage != VK_PERFORMANCE_COUNTER_STORAGE_FLOAT64_KHR;
			default:
				return false;
			}
		}

		double ToDouble(const VkPerformanceCounterResultKHR& a_value, VkPerformanceCounterStorageKHR a_storage)
		{
			switch (a_storage) {
			case VK_PERFORMANCE_COUNTER_STORAGE_INT32_KHR:
				return a_value.int32;
			case VK_PERFORMANCE_COUNTER_STORAGE_INT64_KHR:
				return static_cast<double>(a_value.int64);
			case VK_PERFORMANCE_COUNTER_STORAGE_UINT32_KHR:
				return a_value.uint32;
			case VK_PERFORMANCE_COUNTER_STORAGE_FLOAT32_KHR:
				return a_value.float32;
			case VK_PERFORMANCE_COUNTER_STORAGE_FLOAT64_KHR:
				return a_value.float64;
			default:
				return static_cast<double>(a_value.uint64);
			}
		}

		class IntelVulkanBackend final : public Backend
		{
		public:
			const char* Name() const noexcept override { return "Vulkan"; }
			const char* Profiler() const noexcept override { return "Intel driver counters"; }

			std::vector<MetricRequest> DefaultMetrics() const override
			{
				std::vector<MetricRequest> metrics;
				for (const auto& counter : kCounters)
					metrics.push_back({ .name = std::string(counter.name), .metricType = kCounter, .rollupOp = kRollupSum });
				return metrics;
			}

			void Register(const DxvkOrgInteropDeviceInfo& a_info, void* a_dxvkModule, org::GraphHost& a_host)
			{
				const auto instanceProc = [&]<class T>(T& a_out, const char* a_name) { a_out = reinterpret_cast<T>(a_info.getInstanceProcAddr(a_info.instance, a_name)); };
				PFN_vkGetPhysicalDeviceProperties getProperties = nullptr;
				PFN_vkGetDeviceProcAddr getDeviceProc = nullptr;
				instanceProc(getProperties, "vkGetPhysicalDeviceProperties");
				instanceProc(getDeviceProc, "vkGetDeviceProcAddr");
				if (getProperties) {
					VkPhysicalDeviceProperties properties{};
					getProperties(a_info.physicalDevice, &properties);
					deviceName = properties.deviceName;
				}
				if (a_dxvkModule || !getDeviceProc) {
					unavailable = "Intel's counters are measured in the native Vulkan mode only";
					return;
				}
				physicalDevice = a_info.physicalDevice;
				device = a_info.device;
				queueFamily = a_info.graphicsQueueFamily;
				instanceProc(enumerateCounters, "vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR");
				instanceProc(getPassCount, "vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR");
				const auto deviceProc = [&]<class T>(T& a_out, const char* a_name) { a_out = reinterpret_cast<T>(getDeviceProc(device, a_name)); };
				deviceProc(acquireLock, "vkAcquireProfilingLockKHR");
				deviceProc(releaseLock, "vkReleaseProfilingLockKHR");
				deviceProc(createPool, "vkCreateQueryPool");
				deviceProc(destroyPool, "vkDestroyQueryPool");
				deviceProc(resetPool, "vkResetQueryPool");
				deviceProc(getResults, "vkGetQueryPoolResults");
				deviceProc(beginQuery, "vkCmdBeginQuery");
				deviceProc(endQuery, "vkCmdEndQuery");
				// The driver returns no entry point of an extension the device was not created with.
				if (!acquireLock || !enumerateCounters || !getPassCount) {
					// Mesa's driver leaves the extension out unless the kernel lets every program read the counters.
					unavailable = DriverCountersRequested() ?
					                  "the graphics driver does not offer its performance counters; on Linux, set dev.i915.perf_stream_paranoid (or "
					                  "dev.xe.observation_paranoid with the xe kernel driver) to 0 with sysctl and restart the game" :
					                  "the device was created without Intel's performance counters; turn on the Intel GPU capture and restart the game";
					if (DriverCountersRequested())
						logger::warn("[Intel counters] not available: {}", unavailable);
					return;
				}
				lead = a_host.FramesInFlight() + 1;
				host = &a_host;
				g_backend = this;
				a_host.SetGpuPassRangeCallbacks(
					[](rhi::CommandList a_commandList, rhi::Queue, const char* a_queueName, const char* a_passName) {
						OpenRange range{};
						if (auto* group = g_recording.load(std::memory_order_acquire); group && a_passName && PerfEventSelected(g_filters, a_passName)) {
							if (a_queueName && std::strcmp(a_queueName, kQueueName) != 0) {
								std::lock_guard lock(g_otherQueueMutex);
								g_otherQueueRanges.emplace(a_passName);
							} else
								range = g_backend->Open(*group, rhi::vulkan::get_cmd_list(a_commandList), a_passName);
						}
						t_passes.push_back(range);
					},
					[](rhi::CommandList, rhi::Queue) {
						if (t_passes.empty())
							return;
						const auto range = t_passes.back();
						t_passes.pop_back();
						g_backend->Close(range);
					});
				logger::info("[Intel counters] registered on the native device's graphics queue");
			}

			bool Probe(DeviceInfo& a_device) override
			{
				a_device.probed = true;
				a_device.deviceName = a_device.chipName = deviceName;
				if (!unavailable.empty()) {
					a_device.error = unavailable;
					return false;
				}
				std::uint32_t count = 0;
				enumerateCounters(physicalDevice, queueFamily, &count, nullptr, nullptr);
				counters.assign(count, { VK_STRUCTURE_TYPE_PERFORMANCE_COUNTER_KHR });
				descriptions.assign(count, { VK_STRUCTURE_TYPE_PERFORMANCE_COUNTER_DESCRIPTION_KHR });
				if (!count || enumerateCounters(physicalDevice, queueFamily, &count, counters.data(), descriptions.data()) != VK_SUCCESS) {
					a_device.error = "the driver lists no performance counters";
					return false;
				}
				counters.resize(count);
				descriptions.resize(count);
				a_device.available = a_device.gpuSupported = true;
				logger::info("[Intel counters] '{}' has {} counters", deviceName, count);
				return true;
			}

			std::string Validate(const CaptureConfiguration& a_configuration) const override
			{
				if (a_configuration.nestingLevels != 1)
					return "Intel's counters measure one nesting level; set nestingLevels to 1";
				return {};
			}

			std::vector<CounterInfo> Counters() const override
			{
				std::vector<CounterInfo> list;
				for (std::size_t i = 0; i < descriptions.size(); ++i)
					list.push_back({ descriptions[i].name, descriptions[i].category, descriptions[i].description });
				return list;
			}

			bool Begin(Capture& a_capture, const std::string&, std::string& a_error) override
			{
				if (phase != Phase::Idle) {
					a_error = "the previous capture is still finishing on the GPU; retry in a few frames";
					return false;
				}
				if (a_error = Validate(a_capture.configuration); !a_error.empty())
					return false;
				if (!BuildSchedule(a_capture, a_error))
					return false;
				// Another program that profiles this GPU holds the lock: the capture fails rather than wait on the render thread.
				VkAcquireProfilingLockInfoKHR lock{ VK_STRUCTURE_TYPE_ACQUIRE_PROFILING_LOCK_INFO_KHR };
				if (const VkResult result = acquireLock(device, &lock); result != VK_SUCCESS) {
					a_error = std::format("the driver refused the profiling lock ({}); is another GPU profiler running?", static_cast<int>(result));
					return false;
				}
				locked = true;
				g_filters = a_capture.configuration.ranges;
				current = 0;
				return true;
			}

			void PresentBegin(Capture* a_capture) override
			{
				++frame;
				// A capture that ended early still has its pool in command buffers: it drains here.
				if (!a_capture && phase == Phase::Draining && Drained())
					Release();
			}

			Step Advance(Capture& a_capture) override
			{
				switch (phase) {
				case Phase::Idle:
					if (std::string error; !Arm(error))
						return Finished(error);
					return Step{ .state = CaptureState::Waiting };
				case Phase::Arming:
					if (Rebuilt() && group->claimed.load(std::memory_order_relaxed)) {
						phase = Phase::Measuring;
						dueFrame = frame + lead;
						return Step{ .state = CaptureState::Capturing };
					}
					if (frame - phaseFrame > kArmTimeoutFrames)
						return Finished(Rebuilt() ?
											"no selected range was recorded within 600 frames; check the range names" :
											"the graph did not rebuild within 600 frames of arming (none builds on a loading screen or the main menu)");
					return Step{ .state = CaptureState::Waiting };
				case Phase::Measuring:
					if (frame < dueFrame)
						return Step{ .state = CaptureState::Capturing };
					a_capture.passesSubmitted = current + 1;
					Disarm();
					return Step{ .state = CaptureState::Decoding };
				case Phase::Draining:
					if (!Drained()) {
						if (frame - phaseFrame > kArmTimeoutFrames)
							return Finished("the graph did not rebuild after the measured frames");
						return Step{ .state = CaptureState::Decoding };
					}
					Read();
					RetireGroup();
					phase = Phase::Idle;
					if (++current >= groups.size()) {
						Emit(a_capture);
						current = 0;
						if (++a_capture.sample >= a_capture.configuration.samples)
							return Finished({});
					}
					return Step{ .state = CaptureState::Waiting };
				}
				return Step{ .state = CaptureState::Waiting };
			}

			void End(Capture&) override
			{
				rows.clear();
				if (phase == Phase::Arming || phase == Phase::Measuring)
					Disarm();
				if (phase == Phase::Idle)
					Release();
			}

			std::vector<std::string> TakeOtherQueueRanges() override
			{
				std::lock_guard lock(g_otherQueueMutex);
				std::vector<std::string> taken(g_otherQueueRanges.begin(), g_otherQueueRanges.end());
				g_otherQueueRanges.clear();
				return taken;
			}

			// Engine perf events record no GPU commands in native mode.
			void PushRange(Capture&, std::string_view) override {}
			void PopRange() override {}

			bool CommandBufferRangesActive() const noexcept override { return g_recording.load(std::memory_order_relaxed) != nullptr; }

			bool PushCommandBufferRange(void* a_commandBuffer, const char* a_name) override
			{
				auto* recording = g_recording.load(std::memory_order_acquire);
				if (!recording || !a_name || !PerfEventSelected(g_filters, a_name))
					return false;
				const auto range = Open(*recording, a_commandBuffer, a_name);
				if (range.query == kNotMeasured)
					return false;
				t_ranges.push_back(range);
				return true;
			}

			void PopCommandBufferRange(void*, bool a_pushed) override
			{
				if (!a_pushed || t_ranges.empty())
					return;
				const auto range = t_ranges.back();
				t_ranges.pop_back();
				Close(range);
			}

		private:
			enum class Phase
			{
				Idle,
				Arming,
				Measuring,
				Draining,
			};

			// The driver's counter of this name: by the name itself, else by the names Mesa's driver has for it.
			std::uint32_t Find(std::string_view a_name) const
			{
				for (std::uint32_t i = 0; i < descriptions.size(); ++i)
					if (a_name == descriptions[i].name)
						return i;
				const auto* const names = std::ranges::find(kCounters, a_name, &CounterNames::name);
				if (names == std::end(kCounters))
					return kNotMeasured;
				for (std::uint32_t i = 0; i < descriptions.size(); ++i)
					if (SameName(names->mesa, descriptions[i].name) || (!names->mesaOther.empty() && SameName(names->mesaOther, descriptions[i].name)))
						return i;
				return kNotMeasured;
			}

			// Splits the requested counters into groups of one hardware pass. GpuTime is in every group: it weights the averages.
			bool BuildSchedule(Capture& a_capture, std::string& a_error)
			{
				metrics.clear();
				metricCounters.clear();
				metricScales.clear();
				groups.clear();
				auto& unsupported = a_capture.result.unsupportedMetrics;
				const std::uint32_t time = Find(kTimeCounter);
				if (time == kNotMeasured) {
					a_error = "this driver has no GpuTime counter; intel/counters.csv in the capture lists the counters it has";
					return false;
				}
				const auto onePass = [&](const std::vector<std::size_t>& a_group) {
					std::vector<std::uint32_t> indices;
					for (const std::size_t m : a_group)
						indices.push_back(metricCounters[m]);
					VkQueryPoolPerformanceCreateInfoKHR info{ VK_STRUCTURE_TYPE_QUERY_POOL_PERFORMANCE_CREATE_INFO_KHR };
					info.queueFamilyIndex = queueFamily;
					info.counterIndexCount = static_cast<std::uint32_t>(indices.size());
					info.pCounterIndices = indices.data();
					std::uint32_t passes = 0;
					getPassCount(physicalDevice, &info, &passes);
					return passes == 1;
				};
				const auto add = [&](const std::string& a_name, std::uint32_t a_counter) {
					metrics.push_back({ .name = a_name, .metricType = Summed(counters[a_counter]) ? kPlainSummed : kPlainAveraged });
					metricCounters.push_back(a_counter);
					// Mesa's driver gives the clock in Hz.
					metricScales.push_back(a_name.ends_with("MHz") && counters[a_counter].unit == VK_PERFORMANCE_COUNTER_UNIT_HERTZ_KHR ? 1e-6 : 1.0);
					return metrics.size() - 1;
				};
				add(kTimeCounter, time);
				for (const auto& request : a_capture.configuration.metrics) {
					if (request.name == kTimeCounter)
						continue;
					const std::uint32_t counter = Find(request.name);
					// A range must not wait for a render pass or a command buffer to end.
					if (counter == kNotMeasured || counters[counter].scope != VK_PERFORMANCE_COUNTER_SCOPE_COMMAND_KHR) {
						unsupported.push_back(request);
						continue;
					}
					const std::size_t metric = add(request.name, counter);
					bool placed = false;
					// Mesa's driver goes through the counters in order and takes the first counter set that has each, unless a set it
					// already took has it. A counter that few sets have must therefore come before those that many have, GpuTime above all:
					// behind them it costs a second pass although one set has them all.
					for (auto& candidate : groups) {
						candidate.push_back(metric);
						if (placed = onePass(candidate); placed)
							break;
						candidate.pop_back();
						candidate.insert(candidate.begin(), metric);
						if (placed = onePass(candidate); placed)
							break;
						candidate.erase(candidate.begin());
					}
					if (placed)
						continue;
					if (std::vector<std::size_t> alone{ metric, 0 }; onePass(alone)) {
						groups.push_back(std::move(alone));
						continue;
					}
					unsupported.push_back(request);
					metrics.pop_back();
					metricCounters.pop_back();
					metricScales.pop_back();
				}
				if (groups.empty())
					groups.push_back({ 0 });
				a_capture.result.metrics = metrics;
				a_capture.result.metrics.push_back({ .name = kRunsMetric, .metricType = kPlainSummed });
				a_capture.passesPerSample = groups.size();
				logger::info("[Intel counters] capture {}: {} metrics in {} groups ({} unsupported)", a_capture.id, metrics.size(), groups.size(), unsupported.size());
				for (const auto& metric : unsupported)
					logger::info("[Intel counters]   not measured on this GPU: {}", metric.name);
				return true;
			}

			bool Arm(std::string& a_error)
			{
				std::vector<std::uint32_t> indices;
				for (const std::size_t m : groups[current])
					indices.push_back(metricCounters[m]);
				VkQueryPoolPerformanceCreateInfoKHR performance{ VK_STRUCTURE_TYPE_QUERY_POOL_PERFORMANCE_CREATE_INFO_KHR };
				performance.queueFamilyIndex = queueFamily;
				performance.counterIndexCount = static_cast<std::uint32_t>(indices.size());
				performance.pCounterIndices = indices.data();
				VkQueryPoolCreateInfo info{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &performance };
				info.queryType = VK_QUERY_TYPE_PERFORMANCE_QUERY_KHR;
				info.queryCount = kMaxQueries;
				group = std::make_unique<Group>();
				if (const VkResult result = createPool(device, &info, nullptr, &group->pool); result != VK_SUCCESS) {
					group.reset();
					a_error = std::format("the driver made no query pool ({})", static_cast<int>(result));
					return false;
				}
				// A performance query may not be reset in the command buffer that uses it.
				resetPool(device, group->pool, 0, kMaxQueries);
				g_recording.store(group.get(), std::memory_order_release);
				AskRebuild();
				phase = Phase::Arming;
				return true;
			}

			// No more queries are recorded, and the recordings that hold some are replaced.
			void Disarm()
			{
				g_recording.store(nullptr, std::memory_order_release);
				AskRebuild();
				dueFrame = 0;
				phase = Phase::Draining;
			}

			void AskRebuild()
			{
				builds.clear();
				for (std::size_t i = 0; i < host->GraphCount(); ++i)
					if (host->GraphAt(i))
						builds.emplace_back(host->EpochAt(i), host->BuildGeneration(host->EpochAt(i)));
				RenderGraph::Builds::Ask({ .all = true }, "Intel GPU counters");
				phaseFrame = frame;
			}

			// Whether every epoch's graph is a newer one than when AskRebuild asked.
			bool Rebuilt() const
			{
				return std::ranges::all_of(builds, [&](const auto& a_build) { return host->BuildGeneration(a_build.first) > a_build.second; });
			}

			// Whether the graph's recordings without queries are in use and the frame slots that ran the old ones have come round.
			bool Drained()
			{
				if (!dueFrame && Rebuilt())
					dueFrame = frame + lead;
				return dueFrame && frame >= dueFrame;
			}

			// After a whole rebuild: the group before this one has now seen two, so nothing can hold its queries.
			void RetireGroup()
			{
				if (!group)
					return;
				if (retired)
					destroyPool(device, retired->pool, nullptr);
				retired = std::move(group);
			}

			void Release()
			{
				RetireGroup();
				if (std::exchange(locked, false))
					releaseLock(device);
				phase = Phase::Idle;
			}

			// Any recording thread. Not measured: a range is already open in the command buffer, or the pool is full.
			OpenRange Open(Group& a_group, void* a_commandBuffer, const char* a_name)
			{
				const auto holds = [&](const std::vector<OpenRange>& a_open) {
					return std::ranges::any_of(a_open, [&](const OpenRange& a_range) { return a_range.commandBuffer == a_commandBuffer && a_range.query != kNotMeasured; });
				};
				if (!a_commandBuffer || holds(t_passes) || holds(t_ranges))
					return {};
				const std::uint32_t query = a_group.claimed.fetch_add(1, std::memory_order_relaxed);
				if (query >= kMaxQueries)
					return {};
				a_group.queries[query].name = a_name;
				beginQuery(static_cast<VkCommandBuffer>(a_commandBuffer), a_group.pool, query, 0);
				return { a_commandBuffer, &a_group, query };
			}

			void Close(const OpenRange& a_range)
			{
				if (a_range.query == kNotMeasured)
					return;
				endQuery(static_cast<VkCommandBuffer>(a_range.commandBuffer), a_range.group->pool, a_range.query);
				a_range.group->queries[a_range.query].closed.store(true, std::memory_order_release);
			}

			// The group's results join the rows of the groups before it, by name.
			void Read()
			{
				const auto& members = groups[current];
				const std::uint32_t claimed = group->claimed.load(std::memory_order_relaxed);
				const std::uint32_t recorded = std::min(claimed, kMaxQueries);
				// Vulkan has the driver write a query's results at the start of the memory it is given. Intel's writes query q's at q
				// strides from there. The memory has room for both, and a group's first counter shows which place was written.
				constexpr std::uint64_t kUnwritten = std::numeric_limits<std::uint64_t>::max();
				const std::size_t stride = members.size() * sizeof(VkPerformanceCounterResultKHR);
				const auto timeMember = static_cast<std::size_t>(std::ranges::find(members, std::size_t{ 0 }) - members.begin());
				std::vector<VkPerformanceCounterResultKHR> results(members.size() * recorded);
				std::map<std::string, std::uint32_t> seen;
				std::uint32_t unread = 0;
				for (std::uint32_t q = 0; q < recorded; ++q) {
					const auto& query = group->queries[q];
					auto* const own = results.data() + members.size() * q;
					results.front().uint64 = own->uint64 = kUnwritten;
					// Not ready: its command buffer was recorded and never ran.
					if (!query.closed.load(std::memory_order_acquire) || getResults(device, group->pool, q, 1, results.size() * sizeof(results[0]), results.data(), stride, 0) != VK_SUCCESS) {
						++unread;
						continue;
					}
					const auto* const values = own->uint64 != kUnwritten ? own : results.data();
					++seen[query.name];
					auto& row = rows.try_emplace(query.name, metrics.size()).first->second;
					const double time = ToDouble(values[timeMember], counters[metricCounters[0]].storage);
					for (std::size_t v = 0; v < members.size(); ++v) {
						const auto& counter = counters[metricCounters[members[v]]];
						// A share or a rate counts for as long as its run took.
						const double weight = Summed(counter) ? 1.0 : time;
						row.sums[members[v]] += ToDouble(values[v], counter.storage) * metricScales[members[v]] * weight;
						row.weights[members[v]] += weight;
					}
					if (current == 0)
						row.runs += 1.0;
				}
				logger::info("[Intel counters] group {} of {}: {} runs of {} passes read, {} recorded and never run{}", current + 1, groups.size(), recorded - unread,
					seen.size(), unread, claimed > kMaxQueries ? std::format(", {} past the pool's end", claimed - kMaxQueries) : "");
			}

			void Emit(Capture& a_capture)
			{
				for (auto& [name, row] : rows) {
					RangeResult range;
					range.sample = a_capture.sample;
					range.name = range.path = name;
					for (std::size_t m = 0; m < metrics.size(); ++m)
						range.values.push_back(row.weights[m] > 0.0 ? row.sums[m] / row.weights[m] : std::nan(""));
					range.values.push_back(row.runs);
					a_capture.result.rangeResults.push_back(std::move(range));
				}
				rows.clear();
			}

			// A pass's results so far, per metric: the runs' values by weight, and the weights.
			struct Row
			{
				explicit Row(std::size_t a_metrics) : sums(a_metrics), weights(a_metrics) {}
				std::vector<double> sums, weights;
				double runs = 0.0;  // measured in the first group
			};

			// Registration.
			std::string deviceName, unavailable;
			VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
			VkDevice device = VK_NULL_HANDLE;
			std::uint32_t queueFamily = 0;
			std::uint64_t lead = 4;
			org::GraphHost* host = nullptr;
			PFN_vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR enumerateCounters = nullptr;
			PFN_vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR getPassCount = nullptr;
			PFN_vkAcquireProfilingLockKHR acquireLock = nullptr;
			PFN_vkReleaseProfilingLockKHR releaseLock = nullptr;
			PFN_vkCreateQueryPool createPool = nullptr;
			PFN_vkDestroyQueryPool destroyPool = nullptr;
			PFN_vkResetQueryPool resetPool = nullptr;
			PFN_vkGetQueryPoolResults getResults = nullptr;
			PFN_vkCmdBeginQuery beginQuery = nullptr;
			PFN_vkCmdEndQuery endQuery = nullptr;

			// The driver's counters, from Probe.
			std::vector<VkPerformanceCounterKHR> counters;
			std::vector<VkPerformanceCounterDescriptionKHR> descriptions;

			// Render thread: the capture's schedule and progress.
			std::vector<MetricRequest> metrics;
			std::vector<std::uint32_t> metricCounters;     // per metric, its index in counters
			std::vector<double> metricScales;              // per metric, from the driver's unit to the one its name gives
			std::vector<std::vector<std::size_t>> groups;  // metrics counted together, in the order the driver is given them; metric 0 is GpuTime
			std::size_t current = 0;
			std::unique_ptr<Group> group, retired;
			Phase phase = Phase::Idle;
			bool locked = false;
			std::uint64_t frame = 0, phaseFrame = 0, dueFrame = 0;
			std::vector<std::pair<std::uint32_t, std::uint64_t>> builds;  // per epoch with a graph, its build when AskRebuild asked
			std::map<std::string, Row> rows;                              // by pass name
		};
	}

	std::unique_ptr<Backend> MakeIntelVulkanBackend(const DxvkOrgInteropDeviceInfo& a_info, void* a_dxvkModule, org::GraphHost& a_host)
	{
		auto backend = std::make_unique<IntelVulkanBackend>();
		backend->Register(a_info, a_dxvkModule, a_host);
		return backend;
	}
}

#endif
