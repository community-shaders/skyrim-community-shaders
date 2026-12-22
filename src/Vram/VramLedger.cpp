// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Snapshot/EngineReads.h"
#include "Vram/VramLedger.h"

#include "Globals.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Revision.h"
#include "Utils/D3D.h"
#include "Vram/Attribution.h"
#include "Vram/Debug.h"
#include "Vram/DxvkMemory.h"
#include "Vram/OrgMemory.h"
#include "Vram/OwnImages.h"
#include <BasicTelemetry/ProcessMemory.h>

#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/DeviceMemory.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/MemoryIntrospectionAPI.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/IStatisticsService.h>
#include <Resources/MemoryGroup.h>
#include <Resources/Relocation.h>
#include <Resources/RelocationRecord.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>

namespace Vram
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		double MiB(std::uint64_t a_bytes) { return double(a_bytes) / (1024.0 * 1024.0); }

		std::int64_t Signed(std::uint64_t a_bytes) { return static_cast<std::int64_t>(a_bytes); }

		std::uint64_t Clamp(std::int64_t a_bytes) { return a_bytes > 0 ? static_cast<std::uint64_t>(a_bytes) : 0; }

		// ORG's part: its tracked resources, and its allocator's totals.
		struct OrgPart
		{
			std::vector<Row> rows;
			bool present = false;
			bool allocatorValid = false;
			std::uint64_t blockBytes = 0;
			std::uint64_t allocationBytes = 0;
			bool hasLedger = false;
			std::uint64_t ledgerBytes = 0;        // device-local vkAllocateMemory, exact (BasicRHI's live ledger)
			std::uint64_t ledgerSystemBytes = 0;  // the same ledger's system memory
			// Device-local memory no vkAllocateMemory shows, by what it is for: the driver's own report. Empty without it.
			std::vector<std::pair<std::string, std::uint64_t>> driver;
			std::uint64_t driverDeviceMemory = 0;  // the report's "device memory": every vkAllocateMemory on the device
		};

		// This DLL's file name, lower case: frames in it are CS's.
		const std::string& OwnModule()
		{
			static const std::string name = [] {
				HMODULE module = nullptr;
				wchar_t path[MAX_PATH]{};
				if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
						reinterpret_cast<LPCWSTR>(&OwnModule), &module) &&
					::GetModuleFileNameW(module, path, MAX_PATH)) {
					auto file = std::filesystem::path(path).filename().string();
					std::ranges::transform(file, file.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					return file;
				}
				return std::string();
			}();
			return name;
		}

		// A D3D11 resource's creation call site. Cached by cookie (a stack never changes).
		const Debug::CallSite& CreationSite(std::uint64_t a_cookie)
		{
			static std::unordered_map<std::uint64_t, Debug::CallSite> cache;
			auto it = cache.find(a_cookie);
			if (it == cache.end()) {
				if (cache.size() > 200000)
					cache.clear();
				it = cache.emplace(a_cookie, Debug::DxvkCreationSite(a_cookie)).first;
			}
			return it->second;
		}

		// An unattributed D3D11 resource's creator, from its creation stack.
		// What an unnamed D3D11 resource is, from its Vulkan usage (DXVK derives it from the D3D11 bind flags): "vertex buffer",
		// "render target", ...; a_origin ("D3D11 buffer") where the usage says nothing more.
		std::string UsageKind(const DxvkMemoryResourceRow& a_row)
		{
			if (a_row.isImage) {
				if (a_row.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
					return "depth stencil";
				if (a_row.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
					return "render target";
				if (a_row.usage & VK_IMAGE_USAGE_STORAGE_BIT)
					return "UAV texture";
			} else {
				if (a_row.usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
					return "vertex buffer";
				if (a_row.usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
					return "index buffer";
				if (a_row.usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)
					return "constant buffer";
				if (a_row.usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)
					return "structured buffer";
			}
			return a_row.origin ? a_row.origin : "resource";
		}

		void AttributeByCallSite(Row& a_row, std::string_view a_origin, std::string_view a_kind)
		{
			const auto& site = CreationSite(a_row.uid);
			if (site.module.empty())
				return;
			a_row.callsite = site.text;
			if (site.module == "skyrimse.exe" || site.module == "skyrimvr.exe") {
				// The game's meshes (BSGraphics' geometry creation) are its vertex and index buffers.
				if (a_kind == "vertex buffer" || a_kind == "index buffer")
					a_row.owner = fmt::format("Game/Geometry/{}s", a_kind);
				else
					a_row.owner = fmt::format("Game/Unscoped/{}", a_origin);
				a_row.flags &= ~kRowUnattributed;
			} else if (site.module == OwnModule()) {
				a_row.owner = "CS/Unscoped";  // still a gap: CS code that creates outside any owner scope and without a name
			} else {
				a_row.owner = "Plugin/" + site.module;
				a_row.flags &= ~kRowUnattributed;
			}
		}

		// BasicRHI's live ledger: every vkAllocateMemory it made and has not freed, by site and memory kind. It is the one count of the
		// graph's device memory, in native and guest mode alike. Listed by site (not counted: the resources' rows count it).
		void ReadOrgLedger(OrgPart& a_part)
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			const auto live = org::host::Device(*host).LiveMemoryStats();
			if (!live.counted)
				return;
			a_part.hasLedger = true;
			static constexpr const char* kSites[] = { "root-constant pages", "preprocess pages", "descriptor heaps", "buffers", "textures", "heaps", "imports", "other" };
			static constexpr const char* kKinds[] = { "device-local", "ReBAR", "system memory" };
			static_assert(std::size(kSites) == static_cast<std::size_t>(LiveMemorySite::Count));
			static_assert(std::size(kKinds) == static_cast<std::size_t>(LiveMemoryKind::Count));
			for (std::size_t site = 0; site < std::size(kSites); ++site)
				for (std::size_t kind = 0; kind < std::size(kKinds); ++kind) {
					const auto bytes = live.bytes[site][kind];
					if (!bytes)
						continue;
					// Device-local and ReBAR memory are both in the device-local heap.
					const bool deviceLocal = kind != static_cast<std::size_t>(LiveMemoryKind::System);
					if (deviceLocal)
						a_part.ledgerBytes += bytes;
					else
						a_part.ledgerSystemBytes += bytes;
					Row row;
					row.name = fmt::format("BasicRHI {} ({})", kSites[site], kKinds[kind]);
					row.owner = "ORG/Device memory";
					row.type = "Device memory";
					row.source = "ORG";
					row.category = "ORG/Device memory";
					row.detail = fmt::format("{} allocations", live.allocations[site][kind]);
					row.bytes = bytes;
					row.deviceLocal = deviceLocal;
					row.flags = kRowNotCounted | kRowInternal;
					a_part.rows.push_back(std::move(row));
				}
		}

		/** @brief The images made with memory of their own: the ledger counts them, and no tracked resource does. */
		void AppendOwnImages(OrgPart& a_part)
		{
			auto images = OwnImages();
			std::ranges::move(RenderGraph::Engine::Native::OwnImages(), std::back_inserter(images));
			for (auto& image : images) {
				Row row;
				row.owner = OwnerFromOrgName(image.name);
				if (row.owner.empty())
					row.owner = OwnerFromD3DName(image.name);
				if (row.owner.empty()) {
					row.owner = "Unattributed/Own images";
					row.flags |= kRowUnattributed;
				}
				row.name = image.name.empty() ? "(unnamed image)" : std::move(image.name);
				row.detail = std::move(image.detail);
				row.type = "Texture";
				row.source = "ORG";
				row.category = "ORG/Committed texture";
				row.bytes = image.bytes;
				a_part.rows.push_back(std::move(row));
			}
		}

		/** @brief The driver's device memory report. Its "device memory" is the ledger's and that of others on the device, such as DLSS. */
		void ReadDriverReport(OrgPart& a_part)
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			const auto device = org::host::Device(*host);
			const auto objects = device.DriverObjectStats();
			if (!objects.memoryReport || !vkGetPhysicalDeviceMemoryProperties)
				return;
			VkPhysicalDeviceMemoryProperties memory{};
			vkGetPhysicalDeviceMemoryProperties(rhi::vulkan::get_physical_device(device), &memory);
			for (std::uint32_t i = 0; i < objects.reportEntries; ++i) {
				const auto& entry = objects.report[i];
				if (entry.heapIndex >= memory.memoryHeapCount || !(memory.memoryHeaps[entry.heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
					continue;
				if (std::string_view(entry.objectType) == "device memory")
					a_part.driverDeviceMemory += entry.bytes;
				else
					a_part.driver.emplace_back(fmt::format("{} ({})", entry.objectType, entry.count), entry.bytes);
			}
		}

		const char* OrgType(rhi::ResourceType a_type)
		{
			switch (a_type) {
			case rhi::ResourceType::Buffer:
				return "Buffer";
			case rhi::ResourceType::Texture1D:
			case rhi::ResourceType::Texture2D:
			case rhi::ResourceType::Texture3D:
				return "Texture";
			case rhi::ResourceType::AccelerationStructure:
				return "AccelStruct";
			default:
				return "Memory";
			}
		}

		OrgPart ReadOrg()
		{
			OrgPart part;
			auto* host = RenderGraphRuntime::Get().Host();
			auto* graph = host ? org::host::Graph(*host) : nullptr;
			if (!graph)
				return part;
			part.present = true;

			std::vector<org::memory::ResourceMemoryRecord> records;
			graph->GetMemorySnapshotProvider().BuildSnapshot(records);
			part.rows.reserve(records.size());
			for (const auto& record : records) {
				Row row;
				row.name = !record.resourceName.empty() ? record.resourceName :
				           !record.identifier.empty()   ? record.identifier :
				           !record.usage.empty()        ? fmt::format("{} {}", record.usage, record.resourceID) :
				                                          "Resource " + std::to_string(record.resourceID);
				row.type = OrgType(record.resourceType);
				row.source = "ORG";
				row.category = "ORG/" + row.type;
				row.bytes = record.bytes;
				row.uid = record.resourceID;
				row.deviceLocal = record.heapType != rhi::HeapType::Upload && record.heapType != rhi::HeapType::Readback &&
				                  record.heapType != rhi::HeapType::HostCached;
				if (record.width)
					row.detail = fmt::format("{}x{}x{} mips {} format {}", record.width, record.height, record.arraySize, record.mipLevels,
						static_cast<int>(record.format));

				const bool aliasPool = record.resourceID == 0 && record.usage == "RenderGraph alias pools";
				if (!record.owner.empty())
					row.owner = record.owner;
				else if (aliasPool)
					row.owner = "ORG/Alias pools";
				else
					row.owner = OwnerFromOrgName(record.resourceName);
				// CS features name graph resources the D3D11 way too ("SSGI::Radiance").
				if (row.owner.empty())
					row.owner = OwnerFromD3DName(record.resourceName);
				if (row.owner.empty()) {
					row.owner = "Unattributed/ORG";
					row.flags |= kRowUnattributed;
				}
				if (aliasPool)
					row.flags |= kRowInternal;
				if (!record.CountsTowardTotal())
					row.flags |= kRowAliased | kRowNotCounted;
				part.rows.push_back(std::move(row));
			}

			if (const auto* stats = graph->GetStatisticsService()) {
				const auto budget = stats->GetMemoryBudgetStats();
				part.allocatorValid = budget.valid;
				part.blockBytes = budget.localBlockBytes;
				part.allocationBytes = budget.localAllocationBytes;
			}
			return part;
		}

		std::string ImageDetail(const DxvkMemoryResourceRow& a_row)
		{
			if (!a_row.isImage)
				return {};
			return fmt::format("{}x{}x{} mips {} layers {} VkFormat {}", a_row.width, a_row.height, a_row.depth, a_row.mipLevels, a_row.layers,
				a_row.format);
		}

		// DXVK's rows, attributed. Imported storage is another allocator's (ORG's buffers wrapped for D3D11): ORG's rows count it.
		std::vector<Row> AttributeDxvk(const std::vector<DxvkMemoryResourceRow>& a_rows, const std::vector<Heap>& a_heaps)
		{
			std::unordered_map<std::uint64_t, const DxvkMemoryResourceRow*> byCookie;
			byCookie.reserve(a_rows.size());
			for (const auto& row : a_rows)
				byCookie.emplace(row.cookie, &row);

			std::vector<Row> out;
			out.reserve(a_rows.size());
			for (const auto& src : a_rows) {
				Row row;
				row.bytes = src.size;
				row.idleFrames = src.idleFrames;
				row.uid = src.cookie;
				row.heapIndex = src.heapIndex;
				row.deviceLocal = src.heapIndex >= a_heaps.size() || a_heaps[src.heapIndex].deviceLocal;
				row.type = src.isImage ? "Texture" : "Buffer";
				row.detail = ImageDetail(src);

				// A texture's mapped subresource buffers are the texture's memory.
				const DxvkMemoryResourceRow* parent = nullptr;
				if (src.parentCookie)
					if (const auto it = byCookie.find(src.parentCookie); it != byCookie.end())
						parent = it->second;
				std::string name = src.name[0] ? std::string(src.name) : parent && parent->name[0] ? std::string(parent->name) :
				                                                                                     std::string();
				const char* scopeOwner = src.owner ? src.owner : parent ? parent->owner :
				                                                          nullptr;

				if (src.flags & DXVK_MEMORY_RESOURCE_IMPORTED)
					row.flags |= kRowImported | kRowNotCounted;

				if (!src.origin) {
					// DXVK's own resource: its kind, and the scope that caused it if any (a staging buffer for a feature's upload).
					row.source = "DXVK";
					row.flags |= kRowInternal;
					row.owner = std::string("DXVK/") + (src.kind ? src.kind : "Other");
					row.name = name.empty() ? (src.kind ? src.kind : "DXVK resource") : name;
					if (scopeOwner)
						row.name += fmt::format(" (during {})", scopeOwner);
				} else {
					row.source = "D3D11";
					const std::string kind = UsageKind(src);
					row.name = name.empty() ? fmt::format("(unnamed {} {})", kind, src.cookie) : name;
					// The developer's prefix is the most specific; then the scope it was created in.
					row.owner = OwnerFromD3DName(name);
					if (row.owner.empty())
						row.owner = OwnerFromOrgName(name);  // a D3D11 view of a render graph buffer (RenderGraphRuntime::WrapBuffer)
					if (row.owner.empty() && scopeOwner)
						row.owner = scopeOwner;
					if (row.owner.empty()) {
						row.owner = std::string("Unattributed/") + src.origin;
						row.flags |= kRowUnattributed;
						AttributeByCallSite(row, src.origin, kind);
					} else if (name.empty()) {
						// Owned but unnamed: where it was created names it.
						row.callsite = CreationSite(row.uid).text;
					}
				}
				row.category = row.source + "/" + row.type;
				out.push_back(std::move(row));
			}
			return out;
		}

		std::vector<Heap> ReadHeaps()
		{
			std::vector<Heap> heaps;
			for (const auto& report : DxvkHeapReports()) {
				Heap heap;
				heap.index = report.heapIndex;
				heap.deviceLocal = report.heapFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
				heap.hasBudget = report.hasVkBudget;
				heap.size = report.heapSize;
				heap.usage = report.hasVkBudget ? report.vkUsage : report.dxvkAllocated;
				heap.budget = report.hasVkBudget ? report.vkBudget : report.heapSize;
				heap.dxvkAllocated = report.dxvkAllocated;
				heap.dxvkUsed = report.dxvkUsed;
				heap.dxvkCache = report.cacheBytes;
				heap.dxvkOrgRetired = report.orgRetiredBytes;
				// AMD reports a device-local heap's usage as its budget at most: at the budget, the real usage cannot be read.
				heap.usageAtBudget = heap.deviceLocal && report.hasVkBudget && report.vkBudget && report.vkUsage >= report.vkBudget;
				heaps.push_back(heap);
			}
			return heaps;
		}

		/**
		 * @brief CS_ORG_VRAM_SOURCE=org: the heaps are BasicRHI's two segment groups (index 0 video memory, 1 system memory), with DXVK's
		 * totals summed into them. DXVK's rows move to the group of their heap. False when BasicRHI cannot report, and the DXVK heaps stay.
		 */
		bool UseOrgHeaps(Snapshot& a_snapshot)
		{
			const auto org = Org::ReadHeaps();
			if (!org.local.valid)
				return false;
			std::vector<Heap> heaps(2);
			for (std::uint32_t index = 0; index < 2; ++index) {
				const auto& segment = index == 0 ? org.local : org.system;
				auto& heap = heaps[index];
				heap.index = index;
				heap.deviceLocal = index == 0;
				heap.hasBudget = segment.valid;
				heap.size = segment.capacity ? segment.capacity : segment.budget;
				heap.usage = segment.usage;
				heap.budget = segment.budget;
				heap.usageAtBudget = segment.usageAtBudget;
			}
			for (const auto& dxvk : a_snapshot.heaps) {
				auto& heap = heaps[dxvk.deviceLocal ? 0 : 1];
				heap.dxvkAllocated += dxvk.dxvkAllocated;
				heap.dxvkUsed += dxvk.dxvkUsed;
				heap.dxvkCache += dxvk.dxvkCache;
				heap.dxvkOrgRetired += dxvk.dxvkOrgRetired;
			}
			for (auto& row : a_snapshot.rows)
				if (row.heapIndex != ~0u)
					row.heapIndex = row.deviceLocal ? 0u : 1u;
			a_snapshot.heaps = std::move(heaps);
			return true;
		}

		/** @brief Whether ORG made the label for one of its memory groups ("[Mapped]", "scope [PerFrame]"): a tracked buffer's. */
		bool IsGroupLabel(std::string_view a_label)
		{
			for (const auto group : { org::MemoryGroup::PerFrame, org::MemoryGroup::Mapped, org::MemoryGroup::MappedLarge })
				if (a_label.ends_with(fmt::format("[{}]", org::MemoryGroupName(group))))
					return true;
			return false;
		}

		/**
		 * @brief ORG's allocator by owner label, as rows. Host code that allocates outside ORG's tracked resources
		 * (org::memory::CreateAllocatedResource: texture streaming's windows) sets a label, and such a row counts: no tracked row has those
		 * bytes. ORG's memory groups label their buffers too, which are tracked: listed only. The unlabelled row is ORG's own memory,
		 * which the tracked rows and the "not tracked" residual already account for: listed only.
		 */
		void AppendOrgOwners(OrgPart& a_part)
		{
			for (const auto& owner : Org::ReadOwners()) {
				const bool counted = !owner.label.empty() && !IsGroupLabel(owner.label);
				for (const bool video : { true, false }) {
					const auto bytes = video ? owner.videoBytes : owner.systemBytes;
					if (!bytes)
						continue;
					Row row;
					row.owner = Org::OwnerPath(owner.label);
					row.name = fmt::format("{} ({} allocations{})", row.owner, owner.count, video ? "" : ", system memory");
					row.type = "Allocation";
					row.source = "ORG";
					row.category = "ORG/Allocator";
					row.bytes = bytes;
					row.deviceLocal = video;
					if (!video)
						row.heapIndex = 1;  // system memory (UseOrgHeaps); video rows go to heap 0 with ORG's other rows
					if (!video && owner.spilledBytes)
						row.detail = fmt::format("{:.1f} MB spilled from video memory", MiB(owner.spilledBytes));
					row.flags = counted ? 0u : (kRowNotCounted | kRowInternal);
					a_part.rows.push_back(std::move(row));
				}
			}
		}

		// From the driver's usage of the device-local heaps down to resources. Each total's children add up to it, with the part
		// nothing accounts for as an explicit residual.
		std::vector<Line> Reconcile(const Snapshot& a_snapshot, const OrgPart& a_org)
		{
			std::uint64_t usage = 0, allocated = 0, used = 0, cache = 0, retired = 0;
			bool anyHeap = false, atBudget = false;
			for (const auto& heap : a_snapshot.heaps) {
				if (!heap.deviceLocal)
					continue;
				anyHeap = true;
				atBudget = atBudget || heap.usageAtBudget;
				usage += heap.usage;
				allocated += heap.dxvkAllocated;
				used += heap.dxvkUsed;
				cache += heap.dxvkCache;
				retired += heap.dxvkOrgRetired;
			}

			std::uint64_t d3dAttributed = 0, d3dUnattributed = 0, dxvkInternal = 0, orgCounted = 0, orgAliasPools = 0;
			for (const auto& row : a_snapshot.rows) {
				if (!row.deviceLocal || (row.flags & kRowNotCounted))
					continue;
				if (row.source == "ORG") {
					orgCounted += row.bytes;
					if (row.flags & kRowInternal)
						orgAliasPools += row.bytes;
				} else if (row.flags & kRowInternal)
					dxvkInternal += row.bytes;
				else if (row.flags & kRowUnattributed)
					d3dUnattributed += row.bytes;
				else
					d3dAttributed += row.bytes;
			}

			std::vector<Line> lines;
			const std::uint64_t live = d3dAttributed + d3dUnattributed + dxvkInternal;
			const std::int64_t inFlight = Signed(used) - Signed(live) - Signed(cache) - Signed(retired);

			std::uint64_t orgAllocated = orgCounted;
			std::uint64_t orgSlack = 0, orgOutside = 0, orgUntracked = 0;
			if (a_org.allocatorValid) {
				orgSlack = Clamp(Signed(a_org.blockBytes) - Signed(a_org.allocationBytes));
				orgOutside = Clamp(Signed(orgCounted) - Signed(a_org.allocationBytes));
				orgUntracked = Clamp(Signed(a_org.allocationBytes) - Signed(orgCounted));
				orgAllocated = a_org.blockBytes + orgOutside;
			}
			// The ledger is exact: what tracked resources and the allocator's slack leave of it is untracked.
			std::int64_t orgOver = 0;
			if (a_org.hasLedger) {
				orgAllocated = a_org.ledgerBytes;
				orgOutside = 0;
				const auto left = Signed(a_org.ledgerBytes) - Signed(orgCounted) - Signed(orgSlack);
				orgUntracked = Clamp(left);
				orgOver = -left;
			}

			if (anyHeap)
				lines.push_back({ "Device-local heap usage (driver)", usage, Kind::Total, 0,
					atBudget ? "at the driver's budget: AMD reports no more than the budget, so the real usage may be higher" :
							   "VK_EXT_memory_budget's process-wide usage of the device-local heaps" });

			if (a_snapshot.hasDxvk) {
				lines.push_back({ "DXVK allocated", allocated, Kind::Total, 1, "VkDeviceMemory in DXVK's chunks and dedicated allocations" });
				lines.push_back({ "D3D11 resources, attributed", d3dAttributed, Kind::Attributed, 2, {} });
				lines.push_back({ "D3D11 resources, unattributed", d3dUnattributed, Kind::Residual, 2,
					"live resources created outside any owner scope and without a CS name; the list gives each one's call site" });
				lines.push_back({ "DXVK internal resources", dxvkInternal, Kind::Attributed, 2, "staging, descriptor heaps, scratch, ..." });
				lines.push_back({ "Allocation caches", cache, Kind::Residual, 2, "freed allocations DXVK keeps for reuse" });
				lines.push_back({ "Storages retired to ORG", retired, Kind::Residual, 2, "old storages of relocated resources ORG still holds" });
				lines.push_back({ "Renamed / in flight", Clamp(inFlight), Kind::Residual, 2,
					inFlight < 0 ? fmt::format("live resources exceed DXVK's used total by {:.1f} MB: the snapshot and the totals were sampled apart",
									   MiB(Clamp(-inFlight))) :
								   "discarded storages the GPU may still read, and local allocation caches" });
				lines.push_back({ "Free in chunks", Clamp(Signed(allocated) - Signed(used)), Kind::Residual, 2, "fragmentation and chunk headroom" });
			}

			if (a_org.present) {
				lines.push_back({ "ORG allocated", orgAllocated, Kind::Total, 1,
					a_org.hasLedger      ? "every device-local vkAllocateMemory BasicRHI made and has not freed (its live ledger)" :
					a_org.allocatorValid ? "its allocator's blocks, plus tracked resources outside them" :
										   "tracked resources (no allocator statistics)" });
				lines.push_back({ "ORG resources", orgCounted - orgAliasPools, Kind::Attributed, 2, {} });
				// Old backings of moved resources stay allocated until the GPU is done with them.
				const auto relocation = org::relocation::GetStats();
				if (relocation.awaitingRetirement)
					lines.push_back({ "Relocations awaiting retirement", relocation.awaitingRetirementBytes, Kind::Residual, 3,
						fmt::format("{} old backings of moved resources the GPU may still read; part of the line above", relocation.awaitingRetirement) });
				if (relocation.poisonKept)
					lines.push_back({ "Poisoned ranges kept", relocation.poisonKeptBytes, Kind::Residual, 3,
						fmt::format("{} freed allocations held after their poison fill (org.relocation_poison); part of the line above",
							relocation.poisonKept) });
				lines.push_back({ "ORG alias pools", orgAliasPools, Kind::Attributed, 2, "memory placed resources alias; they are listed but not counted" });
				if (a_org.allocatorValid || a_org.hasLedger) {
					if (a_org.allocatorValid)
						lines.push_back({ "Allocator slack", orgSlack, Kind::Residual, 2, "free space in the allocator's blocks" });
					lines.push_back({ "Allocations not tracked", orgUntracked, Kind::Residual, 2,
						orgOver > 0     ? fmt::format("the rows above claim {:.1f} MB more than was allocated: some memory is counted twice", MiB(Clamp(orgOver))) :
						a_org.hasLedger ? "device memory no resource claims (descriptor heaps, buffers made outside the graph); the list's ORG/Device memory rows give each site" :
										  "allocator allocations without a tracked resource (descriptor heaps, scratch, ...); CS_VRAM_DEBUG lists them" });
					if (orgOutside)
						lines.push_back({ "Tracked outside the allocator", orgOutside, Kind::Attributed, 2, "committed resources" });
				}
			}

			if (anyHeap) {
				const std::uint64_t accounted = (a_snapshot.hasDxvk ? allocated : 0) + orgAllocated;
				const std::int64_t opaque = Signed(usage) - Signed(accounted);
				lines.push_back({ "Not accounted by DXVK or ORG", Clamp(opaque), Kind::Opaque, 1,
					opaque < 0 ? fmt::format("DXVK and ORG account for {:.1f} MB more than the driver reports", MiB(Clamp(-opaque))) :
								 "swapchain, pipelines, descriptor and query pools, the driver's own, other APIs in the process" });
				for (const auto& [what, bytes] : a_org.driver)
					lines.push_back({ "Driver: " + what, bytes, Kind::Opaque, 2, "from the driver's device memory report; part of the line above" });
				if (a_org.driverDeviceMemory) {
					std::int64_t rest = opaque;
					for (const auto& [what, bytes] : a_org.driver)
						rest -= Signed(bytes);
					const std::int64_t others = Signed(a_org.driverDeviceMemory) - Signed(orgAllocated);
					lines.push_back({ "Device memory of others", Clamp(others), Kind::Opaque, 2,
						"allocations on the device that BasicRHI did not make: the upscaler, frame generation, the swapchain; part of the line above" });
					lines.push_back({ "Outside the device", Clamp(rest - others), Kind::Opaque, 2,
						"the kernel counts it for the process and the device reports nothing: other devices in the process, the driver's own; part of the line above" });
				}
			}
			return lines;
		}

		// The same for the heaps that are not device-local: system memory the GPU reads (upload, readback and spilled memory).
		std::vector<Line> ReconcileNonLocal(const Snapshot& a_snapshot, const OrgPart& a_org)
		{
			std::uint64_t usage = 0, allocated = 0;
			bool anyHeap = false, atBudget = false;
			for (const auto& heap : a_snapshot.heaps) {
				if (heap.deviceLocal)
					continue;
				anyHeap = true;
				atBudget = atBudget || heap.usage >= heap.budget;
				usage += heap.usage;
				allocated += heap.dxvkAllocated;
			}
			std::uint64_t dxvkRows = 0, orgRows = 0;
			for (const auto& row : a_snapshot.rows) {
				if (row.deviceLocal || (row.flags & kRowNotCounted))
					continue;
				(row.source == "ORG" ? orgRows : dxvkRows) += row.bytes;
			}
			std::vector<Line> lines;
			if (!anyHeap)
				return lines;
			lines.push_back({ "System-memory heap usage (driver)", usage, Kind::Total, 0,
				atBudget ? "at or past the driver's budget for system memory the GPU maps" :
						   "VK_EXT_memory_budget's process-wide usage of the heaps that are not device-local" });
			std::uint64_t accounted = 0;
			if (a_snapshot.hasDxvk) {
				accounted += allocated;
				lines.push_back({ "DXVK allocated", allocated, Kind::Total, 1, "VkDeviceMemory in DXVK's chunks in these heaps" });
				lines.push_back({ "D3D11 and DXVK resources", dxvkRows, Kind::Attributed, 2, "staging, dynamic and readback buffers, and resources DXVK placed here" });
				lines.push_back({ "Free in chunks and caches", Clamp(Signed(allocated) - Signed(dxvkRows)), Kind::Residual, 2, {} });
			}
			if (a_org.hasLedger) {
				accounted += a_org.ledgerSystemBytes;
				lines.push_back({ "ORG allocated", a_org.ledgerSystemBytes, Kind::Total, 1, "every system-memory vkAllocateMemory BasicRHI made and has not freed" });
				lines.push_back({ "ORG resources", orgRows, Kind::Attributed, 2, {} });
				lines.push_back({ "Allocations not tracked", Clamp(Signed(a_org.ledgerSystemBytes) - Signed(orgRows)), Kind::Residual, 2, {} });
			} else if (orgRows) {
				accounted += orgRows;
				lines.push_back({ "ORG resources", orgRows, Kind::Attributed, 1, "tracked resources (no live ledger)" });
			}
			const std::int64_t opaque = Signed(usage) - Signed(accounted);
			lines.push_back({ "Not accounted by DXVK or ORG", Clamp(opaque), Kind::Opaque, 1,
				opaque < 0 ? fmt::format("DXVK and ORG account for {:.1f} MB more than the driver reports", MiB(Clamp(-opaque))) :
							 "the driver's own, other APIs in the process, memory spilled out of video memory" });
			return lines;
		}

		Snapshot Build()
		{
			Snapshot snapshot;
			snapshot.heaps = ReadHeaps();

			std::vector<DxvkMemoryResourceRow> dxvkRows;
			snapshot.dxvkSerial = ReadDxvkSnapshot(dxvkRows);
			snapshot.hasDxvk = snapshot.dxvkSerial != 0;
			snapshot.rows = AttributeDxvk(dxvkRows, snapshot.heaps);

			auto org = ReadOrg();
			snapshot.hasOrg = org.present;
			snapshot.debug = Debug::Enabled();
			if (org.present) {
				ReadOrgLedger(org);
				if (org.hasLedger)
					AppendOwnImages(org);
				ReadDriverReport(org);
			}
			snapshot.orgSource = Org::Selected() && UseOrgHeaps(snapshot);
			if (snapshot.orgSource && org.present)
				AppendOrgOwners(org);

			// ORG's rows carry no heap index: its device-local memory goes to the largest device-local heap.
			std::uint32_t orgHeap = ~0u;
			std::uint64_t largest = 0;
			for (const auto& heap : snapshot.heaps)
				if (heap.deviceLocal && heap.size > largest) {
					largest = heap.size;
					orgHeap = heap.index;
				}
			for (auto& row : org.rows) {
				if (row.deviceLocal)
					row.heapIndex = orgHeap;
				snapshot.rows.push_back(row);
			}

			for (const auto& row : snapshot.rows)
				if (!(row.flags & kRowNotCounted) && row.heapIndex < snapshot.heaps.size())
					snapshot.heaps[row.heapIndex].attributed += row.bytes;

			snapshot.reconciliation = Reconcile(snapshot, org);
			snapshot.nonLocalReconciliation = ReconcileNonLocal(snapshot, org);
			return snapshot;
		}

		std::mutex g_mutex;
		Snapshot g_snapshot;
		Clock::time_point g_built{};
		bool g_hasSnapshot = false;
	}

	Snapshot Current(double a_maxAgeSeconds)
	{
		std::lock_guard lock(g_mutex);
		const auto now = Clock::now();
		if (!g_hasSnapshot || std::chrono::duration<double>(now - g_built).count() >= a_maxAgeSeconds) {
			Debug::ProcessPendingTextures();
			// Targets the game creates later (the volumetric lighting volumes) are labeled here; CS's replacements keep their owners.
			TagGameRenderTargets(false);
			// DXVK's snapshot completes on its CS thread: read the last one, and ask for the next.
			g_snapshot = Build();
			RequestDxvkSnapshot();
			g_built = now;
			g_hasSnapshot = true;
		}
		return g_snapshot;
	}

	void TagGameRenderTargets(bool a_overwrite)
	{
		auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		if (!renderer || !DxvkAvailable())
			return;

		// Owned "Game/<kind>/<name>"; named after the slot unless already named (a CS replacement's own name is kept). No "::"
		// in the name: it would read as a CS prefix (OwnerFromD3DName).
		auto tag = [a_overwrite](ID3D11DeviceChild* a_resource, std::string_view a_kind, std::string_view a_name, std::string_view a_suffix = {}) {
			// Engine target fields can be tripwire handles: DXVK's export takes the wrapped object.
			a_resource = RenderGraph::Engine::Tripwire::Unwrap(a_resource);
			if (!a_resource)
				return;
			SetOwner(a_resource, fmt::format("Game/{}/{}", a_kind, a_name).c_str(), a_overwrite);
			Util::SetResourceNameIfUnnamed(a_resource, fmt::format("{}{}", a_name, a_suffix));
		};

		for (std::size_t i = 0; i < RE::RENDER_TARGETS::kTOTAL; ++i) {
			const auto name = magic_enum::enum_name(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(i));
			const auto& target = renderer->GetRuntimeData().renderTargets[i];
			tag(REX::W32::AsReal(target.texture), "RenderTarget", name);
			tag(REX::W32::AsReal(target.textureCopy), "RenderTarget", name, " copy");
		}
		for (std::size_t i = 0; i < RE::RENDER_TARGETS_CUBEMAP::kTOTAL; ++i)
			tag(REX::W32::AsReal(renderer->GetRendererData().cubemapRenderTargets[i].texture), "Cubemap",
				magic_enum::enum_name(static_cast<RE::RENDER_TARGETS_CUBEMAP::RENDER_TARGET_CUBEMAP>(i)));
		// Texture3DTargetData's first member is the texture (the game's 3D target creation, AE 0x140e453b0, writes it there).
		for (std::size_t i = 0; i < RE::RENDER_TARGETS_3D::kTOTAL; ++i)
			tag(reinterpret_cast<ID3D11Texture3D*>(renderer->GetRendererData().texture3DRenderTargets[i].unk00), "RenderTarget3D",
				magic_enum::enum_name(static_cast<RE::RENDER_TARGETS_3D::RENDER_TARGET_3D>(i)));
		for (std::size_t i = 0; i < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL; ++i)
			tag(REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[i].texture), "DepthStencil",
				magic_enum::enum_name(static_cast<RE::RENDER_TARGETS_DEPTHSTENCIL::RENDER_TARGET_DEPTHSTENCIL>(i)));

		if (auto* swapChain = reinterpret_cast<IDXGISwapChain*>(renderer->GetRuntimeData().renderWindows[0].swapChain)) {
			winrt::com_ptr<ID3D11Texture2D> backBuffer;
			if (SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))))
				tag(backBuffer.get(), "SwapChain", "Back buffer");
		}
	}

	namespace
	{
		// ORG's relocation counters: moves, ignored moves by reason, retirements, owner records by class.
		nlohmann::json RelocationJson()
		{
			using namespace org::relocation;
			const auto stats = GetStats();
			nlohmann::json json;
			json["moved"] = stats.moved;
			json["movedBytes"] = stats.movedBytes;
			json["retired"] = stats.retired;
			json["retiredBytes"] = stats.retiredBytes;
			json["awaitingRetirement"] = stats.awaitingRetirement;
			json["awaitingRetirementBytes"] = stats.awaitingRetirementBytes;
			json["journalHead"] = stats.journalHead;
			json["stress"] = Service::Get().Stress();
			json["ignored"] = nlohmann::json::object();
			for (std::size_t i = 0; i < stats.ignored.size(); ++i)
				json["ignored"][IgnoreReasonName(static_cast<IgnoreReason>(i))] = stats.ignored[i];
			json["records"] = nlohmann::json::object();
			for (std::size_t i = 0; i < stats.records.size(); ++i)
				json["records"][ClassName(static_cast<Class>(i))] = { { "count", stats.records[i] }, { "bytes", stats.recordBytes[i] } };
			json["poison"] = { { "kept", stats.poisonKept }, { "keptBytes", stats.poisonKeptBytes } };
			// The memory groups with pools of their own. Only StaticTextures' blocks hold relocation sources and targets.
			json["memoryGroups"] = nlohmann::json::object();
			for (const auto group : { org::MemoryGroup::PerFrame, org::MemoryGroup::Mapped, org::MemoryGroup::MappedLarge, org::MemoryGroup::StaticTextures,
					 org::MemoryGroup::EngineTextures, org::MemoryGroup::PinnedBuffers }) {
				rhi::ma::Statistics groupStats{};
				if (org::memory::MemoryGroupStatistics(group, groupStats))
					json["memoryGroups"][org::MemoryGroupName(group)] = { { "blocks", groupStats.blockCount }, { "blockBytes", groupStats.blockBytes },
						{ "allocations", groupStats.allocationCount }, { "allocationBytes", groupStats.allocationBytes } };
			}
			return json;
		}

		/**
		 * @brief Every engine texture in graph mode, oldest first, with what holds it. Its ORG rows are joined by uid: more than one is
		 * a retired backing still waiting for the GPU. The histogram counts textures by their holder counts. Most share the mode's
		 * usual count, and the rest are held by something more (a feature's binding, a kept list, a retired handle).
		 */
		nlohmann::json EngineTexturesJson(const Snapshot& a_snapshot)
		{
			namespace Textures = RenderGraph::Engine::Textures;
			nlohmann::json json;
			const auto stats = Textures::GetStats();
			json["active"] = Textures::Active();
			json["stats"] = { { "created", stats.created }, { "live", stats.live }, { "handles", stats.handles }, { "leftToEngine", stats.left },
				{ "failed", stats.failed } };

			std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint64_t>> orgRows;
			for (const auto& row : a_snapshot.rows)
				if (row.source == "ORG" && row.uid) {
					auto& [count, bytes] = orgRows[row.uid];
					++count;
					bytes += row.bytes;
				}

			auto live = Textures::Live();
			std::ranges::sort(live, [](const auto& a, const auto& b) { return a.ageSeconds > b.ageSeconds; });
			struct Bucket
			{
				std::uint32_t count = 0;
				std::uint64_t bytes = 0;
			};
			std::map<std::pair<long, long>, Bucket> byReferences;
			std::uint64_t totalBytes = 0;
			json["textures"] = nlohmann::json::array();
			for (const auto& texture : live) {
				const auto rows = orgRows.find(texture.resourceId);
				auto& bucket = byReferences[{ texture.recordReferences, texture.graphReferences }];
				++bucket.count;
				bucket.bytes += texture.bytes;
				totalBytes += texture.bytes;
				json["textures"].push_back({ { "name", texture.name }, { "uid", texture.resourceId }, { "bytes", texture.bytes },
					{ "ageSeconds", std::round(texture.ageSeconds * 10.0) / 10.0 }, { "recordRefs", texture.recordReferences },
					{ "graphRefs", texture.graphReferences }, { "orgRows", rows == orgRows.end() ? 0u : rows->second.first },
					{ "orgBytes", rows == orgRows.end() ? 0ull : rows->second.second }, { "width", texture.desc.Width }, { "height", texture.desc.Height },
					{ "depthOrArray", texture.desc.ArraySize }, { "mips", texture.desc.MipLevels }, { "format", static_cast<int>(texture.desc.Format) },
					{ "is3D", texture.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D },
					{ "cube", (texture.desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0 } });
			}
			json["count"] = live.size();
			json["bytes"] = totalBytes;
			json["byReferences"] = nlohmann::json::array();
			for (const auto& [refs, bucket] : byReferences)
				json["byReferences"].push_back({ { "recordRefs", refs.first }, { "graphRefs", refs.second }, { "count", bucket.count }, { "bytes", bucket.bytes } });
			return json;
		}

		/** @brief The replaced graph versions something still holds, longest held first. */
		nlohmann::json HeldVersionsJson()
		{
			auto held = RenderGraph::Frame::Revision::HeldReplacedVersions();
			std::ranges::sort(held, [](const auto& a, const auto& b) { return a.framesHeld > b.framesHeld; });
			nlohmann::json json = nlohmann::json::array();
			for (const auto& version : held)
				json.push_back({ { "name", version.name }, { "bytes", version.bytes }, { "framesHeld", version.framesHeld }, { "references", version.references } });
			return json;
		}
	}

	std::uint64_t DeviceLocalUsage()
	{
		if (Org::Selected())
			return Org::ReadHeaps().local.usage;
		const auto reports = DxvkHeapReports();
		// Plain D3D11 has no Vulkan heaps: the kernel's figure for this process.
		if (reports.empty())
			return basic_telemetry::process_memory::ReadGpu().localUsage;
		std::uint64_t usage = 0;
		for (const auto& report : reports)
			if (report.heapFlags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
				usage += report.hasVkBudget ? report.vkUsage : report.dxvkAllocated;
		return usage;
	}

	std::filesystem::path WriteJson(const std::filesystem::path& a_directory, std::string_view a_fileName)
	{
		const auto snapshot = Current(0.0);
		nlohmann::json json;
		json["dxvkSerial"] = snapshot.dxvkSerial;
		json["heapSource"] = snapshot.orgSource ? "org" : "dxvk";
		for (const auto& heap : snapshot.heaps)
			json["heaps"].push_back({ { "index", heap.index }, { "deviceLocal", heap.deviceLocal }, { "size", heap.size }, { "usage", heap.usage },
				{ "budget", heap.budget }, { "dxvkAllocated", heap.dxvkAllocated }, { "dxvkUsed", heap.dxvkUsed }, { "dxvkCache", heap.dxvkCache },
				{ "dxvkOrgRetired", heap.dxvkOrgRetired }, { "attributed", heap.attributed }, { "usageAtBudget", heap.usageAtBudget } });
		for (const auto& line : snapshot.reconciliation)
			json["reconciliation"].push_back({ { "label", line.label }, { "bytes", line.bytes }, { "depth", line.depth },
				{ "kind", static_cast<int>(line.kind) }, { "note", line.note } });
		for (const auto& line : snapshot.nonLocalReconciliation)
			json["nonLocalReconciliation"].push_back({ { "label", line.label }, { "bytes", line.bytes }, { "depth", line.depth },
				{ "kind", static_cast<int>(line.kind) }, { "note", line.note } });
		// The kernel's figures for this process, which do not depend on the API: compare them with the heaps' usage.
		if (const auto gpu = basic_telemetry::process_memory::ReadGpu(); gpu.valid)
			json["kernel"] = { { "localUsage", gpu.localUsage }, { "localBudget", gpu.localBudget }, { "nonLocalUsage", gpu.nonLocalUsage },
				{ "nonLocalBudget", gpu.nonLocalBudget } };
		// The process's memory: private bytes count driver commit that is not in RAM; the working set is what is.
		if (const auto process = basic_telemetry::process_memory::ReadProcess(); process.valid)
			json["process"] = { { "privateBytes", process.privateBytes }, { "workingSet", process.workingSet }, { "peakWorkingSet", process.peakWorkingSet } };
		json["relocation"] = RelocationJson();
		json["engineTextures"] = EngineTexturesJson(snapshot);
		json["heldVersions"] = HeldVersionsJson();
		for (const auto& row : snapshot.rows)
			json["rows"].push_back({ { "name", row.name }, { "owner", row.owner }, { "type", row.type }, { "source", row.source },
				{ "detail", row.detail }, { "callsite", row.callsite }, { "bytes", row.bytes }, { "uid", row.uid }, { "flags", row.flags }, { "deviceLocal", row.deviceLocal },
				{ "heap", row.heapIndex }, { "idle", row.idleFrames } });

		const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		auto path = a_directory / (a_fileName.empty() ? fmt::format("CommunityShaders-VRAM-{}.json", stamp) : std::string(a_fileName));
		std::ofstream file(path, std::ios::binary);
		if (!file)
			return {};
		file << json.dump(1, '\t', false, nlohmann::json::error_handler_t::replace);
		return file ? path : std::filesystem::path();
	}
}
