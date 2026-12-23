// The texture registry, the import lane and the samplers.


// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Snapshot/Holders.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/ImageRegistry.h"
#include "Utils/Zones.h"

#include "EnginePorts/Textures/GpuTextures.h"

#include "Globals.h"
#include "Utils/D3D.h"

#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Relocation/DxvkSource.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "TextureStreaming/Census.h"
#include "EnginePorts/Textures/TextureFeedback.h"
#include "TextureStreaming/Policy.h"
#include "TextureStreaming/Streamer.h"
#include "Vram/OrgMemory.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/ResourceCleanupQueue.h>
#include <Render/BindingTable.h>
#include <Render/Runtime/DescriptorServiceAccess.h>
#include <Render/Runtime/IDescriptorService.h>
#include <Resources/BackedResource.h>
#include <Resources/Resource.h>
#include <rhi_helpers.h>
#include <ORGModuleServices/Async/PublishedValue.h>
#include <Tracy/Tracy.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <format>
#include <map>
#include <set>
#include <span>
#include <vector>

namespace DCLF
{
	namespace
	{
		// Indexed by the shadow state's PSTextureAddressMode and PSTextureFilterMode. The engine's table is [6][5] on AE 1.6.1170 and
		// SE 1.5.97 alike. DCLF uses the first four address modes.
		constexpr std::uint32_t kAddressModes = 4;
		constexpr std::uint32_t kFilterModes = 5;
		const REL::RelocationID kSamplerTable{ 524751, 411366 };
		static_assert(kAddressModes * kFilterModes == GpuTextures::kEngineSamplerCount);
		// Alpha-tested foliage fills most of a shadow map, and each extra anisotropic sample costs fill there. Two keep nearly the
		// coverage of the engine's full anisotropy. Trilinear is cheaper still, but blurs the mask and darkens shadows under trees.
		constexpr UINT kShadowAlphaAnisotropy = 2;

		// 0 is the identity mapping.
		rhi::ComponentMapping MappingOf(const VkComponentMapping& a_components)
		{
			auto source = [](VkComponentSwizzle a_swizzle, std::uint32_t a_identity) -> std::uint32_t {
				switch (a_swizzle) {
				case VK_COMPONENT_SWIZZLE_IDENTITY:
					return a_identity;
				case VK_COMPONENT_SWIZZLE_R:
					return 0;
				case VK_COMPONENT_SWIZZLE_G:
					return 1;
				case VK_COMPONENT_SWIZZLE_B:
					return 2;
				case VK_COMPONENT_SWIZZLE_A:
					return 3;
				case VK_COMPONENT_SWIZZLE_ZERO:
					return 4;
				default:
					return 5;
				}
			};
			const std::uint32_t r = source(a_components.r, 0), g = source(a_components.g, 1), b = source(a_components.b, 2), a = source(a_components.a, 3);
			if (r == 0 && g == 1 && b == 2 && a == 3)
				return 0;
			return r | (g << 3) | (b << 6) | (a << 9) | (1u << 12);
		}

		/** @brief Log a refused format once. Nothing that reads such a view is drawn. */
		void NoteRefusedMapping(rhi::Format a_format, const char* a_why, const rhi::FormatSupport& a_support, VkFormat a_dxvkFormat, rhi::ComponentMapping a_dxvk)
		{
			static std::mutex mutex;
			static std::set<rhi::Format> noted;
			std::lock_guard lock(mutex);
			if (noted.insert(a_format).second)
				logger::warn("[DCLF] Game texture views of format {} refused ({}): BasicRHI stores it as {} (backend {}, swizzle {:X}), DXVK's view format {}, swizzle {:X}; "
							 "their draws are not drawn",
					static_cast<int>(a_format), a_why, static_cast<int>(a_support.storedAs), a_support.backendFormat, a_support.srvSwizzle, static_cast<int>(a_dxvkFormat), a_dxvk);
		}

		/**
		 * @brief The swizzle the view must add on top of BasicRHI's own. DXVK stores some formats as others, such as A8 as R8.
		 * BasicRHI does the same, so usually nothing is added. False when the two disagree.
		 */
		bool ViewMappingOf(const rhi::Device& a_device, rhi::Format a_format, const VkComponentMapping& a_dxvk, VkFormat a_dxvkFormat,
			rhi::ComponentMapping& a_out)
		{
			rhi::FormatSupport support{};
			if (a_device.QueryFormatSupport(a_format, support) != rhi::Result::Ok) {
				NoteRefusedMapping(a_format, "no format support", support, a_dxvkFormat, 0);
				return false;
			}
			if (support.storedAs != rhi::Format::Unknown && a_dxvkFormat != VK_FORMAT_UNDEFINED && support.backendFormat != static_cast<std::uint32_t>(a_dxvkFormat)) {
				NoteRefusedMapping(a_format, "stored differently", support, a_dxvkFormat, 0);
				return false;
			}
			const rhi::ComponentMapping dxvk = MappingOf(a_dxvk);
			if (dxvk == 0 || dxvk == support.srvSwizzle) {
				a_out = 0;
				return true;
			}
			if (support.srvSwizzle == 0) {
				a_out = dxvk;
				return true;
			}
			NoteRefusedMapping(a_format, "swizzles differ", support, a_dxvkFormat, dxvk);
			return false;
		}

		bool DescribeView(const D3D11_SHADER_RESOURCE_VIEW_DESC& a_view, rhi::SrvDesc& a_out)
		{
			a_out.formatOverride = rhi::helpers::ToRHI(a_view.Format);
			switch (a_view.ViewDimension) {
			case D3D11_SRV_DIMENSION_TEXTURE2D:
				a_out.dimension = rhi::SrvDim::Texture2D;
				a_out.tex2D.mostDetailedMip = a_view.Texture2D.MostDetailedMip;
				a_out.tex2D.mipLevels = a_view.Texture2D.MipLevels;
				break;
			case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
				a_out.dimension = rhi::SrvDim::Texture2DArray;
				a_out.tex2DArray.mostDetailedMip = a_view.Texture2DArray.MostDetailedMip;
				a_out.tex2DArray.mipLevels = a_view.Texture2DArray.MipLevels;
				a_out.tex2DArray.firstArraySlice = a_view.Texture2DArray.FirstArraySlice;
				a_out.tex2DArray.arraySize = a_view.Texture2DArray.ArraySize;
				break;
			case D3D11_SRV_DIMENSION_TEXTURECUBE:
				a_out.dimension = rhi::SrvDim::TextureCube;
				a_out.cube.mostDetailedMip = a_view.TextureCube.MostDetailedMip;
				a_out.cube.mipLevels = a_view.TextureCube.MipLevels;
				break;
			case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
				a_out.dimension = rhi::SrvDim::TextureCubeArray;
				a_out.cubeArray.mostDetailedMip = a_view.TextureCubeArray.MostDetailedMip;
				a_out.cubeArray.mipLevels = a_view.TextureCubeArray.MipLevels;
				a_out.cubeArray.first2DArrayFace = a_view.TextureCubeArray.First2DArrayFace;
				a_out.cubeArray.numCubes = a_view.TextureCubeArray.NumCubes;
				break;
			case D3D11_SRV_DIMENSION_TEXTURE3D:
				a_out.dimension = rhi::SrvDim::Texture3D;
				a_out.tex3D.mostDetailedMip = a_view.Texture3D.MostDetailedMip;
				a_out.tex3D.mipLevels = a_view.Texture3D.MipLevels;
				break;
			default:
				return false;  // not used by the eligible Lighting draws
			}
			return a_out.formatOverride != rhi::Format::Unknown;
		}
	}

	struct GpuTextures::Impl
	{
		/** @brief NullOf's binding per view kind and the generation it was resolved in. Immutable once stored. */
		struct NullCache
		{
			Binding binding;
			std::uint32_t generation = ~0u;
		};
		// NullOf runs on the render thread and on the families' preparation jobs, so each kind's cache is swapped whole.
		std::array<org::async::PublishedValue<const NullCache>, 4> nullOf;

		struct Entry;
		struct Registry
		{
			/**
			 * @brief A view's import. Rejections are permanent per device generation, except of a streamed texture that had not loaded
			 * (Reopen), and kept by key without holding the view.
			 * The view is tagged with the slot's serial, so a new view at a freed address is not mistaken for it.
			 */
			struct Slot
			{
				std::weak_ptr<Entry> live;
				bool rejected = false;
				bool retry = false;  // a rejection's: its texture had not loaded, and may still
				std::string why;     // a rejection's
				std::uint64_t serial = 0;
			};
			std::mutex mutex;
			ankerl::unordered_dense::map<ID3D11ShaderResourceView*, Slot> entries;
			std::atomic<std::uint32_t> liveCount{ 0 };
			std::uint64_t nextSerial = 0;
			// Pinless imports by resource. DXVK's moves reach each entry through its registration with Relocation::DxvkSource.
			ankerl::unordered_dense::map<std::uint64_t, std::vector<std::weak_ptr<Entry>>> byCookie;
			// Imports that read a graph texture's own image, by its ID. ORG's moves reach them through FollowMovedTextures.
			ankerl::unordered_dense::map<std::uint64_t, std::vector<std::weak_ptr<Entry>>> byTexture;
			// Superseded imports of streamed windows, for DescribeSuperseded. Expired ones go when it doubles.
			std::vector<std::weak_ptr<Entry>> oldWindows;
			std::size_t oldWindowsPruneAt = 256;
			// Superseded views, oldest first, covering [logEnd - log.size(), logEnd).
			std::deque<ID3D11ShaderResourceView*> log;
			std::uint64_t logEnd = 0;
			std::atomic<std::uint64_t> superseded{ 0 };
			std::atomic<std::uint32_t> pinned{ 0 };
		};
		enum class State : std::uint8_t
		{
			Pending,
			Ready,
			Rejected
		};
		struct ImportedBacking
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			rhi::ResourcePtr image;
			IUnknown* tracked = nullptr;  // untrack the same object
			// The import's registration with Relocation::DxvkSource. It holds the old storage of each move that superseded the import,
			// which its image still reads.
			std::shared_ptr<const void> registration;
			std::shared_ptr<const RenderGraph::Engine::Textures::Texture> engineTexture;
			// Set when the graph moves the image between layouts, so the descriptor must read the graph's own image.
			std::shared_ptr<org::Resource> graphResource;
			// The memory of engineTexture or graphResource the descriptor reads. Held, it stays after a move until the import's owners let
			// go. A frame target gets other memory under the same ID when it leaves its placement.
			std::shared_ptr<const org::BackingVersion> graphMemory;
			~ImportedBacking()
			{
				// Release order matters: the wrapper, then the import, then the storage behind it.
				image = {};
				if (tracked) {
					RenderGraphRuntime::Get().UntrackResources({ &tracked, 1 });
				}
				registration.reset();
			}
		};
		struct Work
		{
			std::uint32_t sourceTag = ~0u;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			Replies* replies = nullptr;
			std::uint64_t cookie = 0;
			std::uint64_t serial = 0;  // its entry in Importer::waiting
			std::chrono::steady_clock::time_point queued = std::chrono::steady_clock::now();
		};
		struct Entry : std::enable_shared_from_this<Entry>
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			rhi::ResourcePtr image;
			org::OwnedDescriptorBinding binding;
			std::uint32_t index = kInvalid;
			Reject reject = Reject::None;
			bool retry = false;  // rejected for want of a window, which the streamer still tries to load
			std::string why;     // what rejected it, and the state it met
			std::weak_ptr<Registry> registry;
			ID3D11ShaderResourceView* key = nullptr;
			std::uint64_t serial = 0;
			std::uint64_t cookie = 0, storageSerial = 0;
			std::uint64_t textureId = 0;  // of the graph texture whose own image it reads
			bool pinned = false;
			// Begun before a pinless import's description, ended once the import registered or failed.
			RenderGraph::Relocation::DxvkSource::Ticket ticket;
			const void* window = nullptr;  // an identity
			std::shared_ptr<const void> graphWindow;
			std::uint32_t sourceTag = ~0u;  // diagnostics
			std::weak_ptr<ImportedBacking> backing;
			// The fields above belong to the importing thread until it stores state with release. Readers load state first.
			std::atomic<State> state{ State::Pending };
			std::atomic<bool> superseded{ false };  // under the registry's lock
			std::vector<Work> waiters;              // requests that met it while pending, under the registry's lock
			~Entry()
			{
				if (auto owner = registry.lock()) {
					if (binding || graphWindow)
						owner->liveCount.fetch_sub(1, std::memory_order_relaxed);
					std::scoped_lock lock(owner->mutex);
					if (const auto found = owner->entries.find(key); found != owner->entries.end() && found->second.serial == serial && !found->second.rejected)
						owner->entries.erase(found);
					if (const auto byCookie = owner->byCookie.find(cookie); cookie && byCookie != owner->byCookie.end()) {
						std::erase_if(byCookie->second, [](const auto& a_entry) { return a_entry.expired(); });
						if (byCookie->second.empty())
							owner->byCookie.erase(byCookie);
					}
					if (const auto byTexture = owner->byTexture.find(textureId); textureId && byTexture != owner->byTexture.end()) {
						std::erase_if(byTexture->second, [](const auto& a_entry) { return a_entry.expired(); });
						if (byTexture->second.empty())
							owner->byTexture.erase(byTexture);
					}
				}
			}
		};
		// Written by both the import lane and the render thread.
		struct Counters
		{
			std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(Reject::Count)> rejected{};
			std::atomic<std::uint32_t> unsupportedLayouts{ 0 };
			std::atomic<std::uint64_t> importedAsync{ 0 };
			// CS_DCLF_STATS: the longest queue wait and answer since the last take, and the slowest answers' steps, under timesLock.
			std::mutex timesLock;
			float queuedMax = 0, answerMax = 0;
			std::vector<std::pair<float, std::string>> slowest;
		};
		// The import lane's step times in ms for the answer in progress, on the thread that runs its pass.
		struct ImportSteps
		{
			float window = 0, track = 0, wrap = 0, view = 0;
		};
		static thread_local ImportSteps t_importSteps;  // defined after Impl: Clang needs its member initializers complete
		/** @brief Adds the scope's time to a step of t_importSteps. */
		struct StepTimer
		{
			float& step;
			std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
			~StepTimer() { step += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count(); }
		};
		// The descriptor service here is retained from the graph, not the epoch's, so imports can run outside any epoch.
		struct ImportContext
		{
			std::shared_ptr<org::runtime::IDescriptorService> service;
			std::shared_ptr<org::runtime::ResourceCleanupQueue> cleanup;
			rhi::Device device;
			std::shared_ptr<const void> deviceOwner;
		};
		// Published by the render thread, immutable.
		struct Published
		{
			ImportContext context;
			std::shared_ptr<Registry> registry;
			std::shared_ptr<Counters> counters;
			std::shared_ptr<const FixedBindings> fixed;  // never null
		};
		// The import lane shares this, so the last owner only stops it and never waits.
		struct Importer
		{
			RenderGraph::Frame::EventQueue<Work, 1024> queue;
			// The lane: one drain at a time on the preparation pool. Not on the blocking lane: that is a short queue in push order, and
			// at a load it holds hundreds of window builds that read files. A request whose base window is ready would wait behind all
			// of them while its material is not drawn. An answer is short: a gated request finds its window made. Only a request
			// whose window went away builds one here, and a guest import waits on DXVK's lock. Wakes coalesce. Never destroyed, as the
			// drain may still be queued when the last owner goes.
			org::async::SerializedTaskPump* lane = nullptr;
			std::atomic<bool> stop{ false };
			// Requests that came before a context was published. The drain's alone.
			std::vector<Work> parked;
			org::async::PublishedValue<const Published> published;
			std::atomic<std::uint32_t> requestsPending{ 0 };
			std::atomic<std::uint64_t> requestsAnswered{ 0 };
			// Requests not answered yet, oldest first, for DescribeWaiting. An entry goes before its request lets go of the view.
			enum class Stage : std::uint8_t
			{
				Gated,     // waiting for the streamed texture's base window
				Queued,    // waiting for the import lane
				Importing  // the import lane is on it
			};
			struct Waiting
			{
				const ID3D11ShaderResourceView* view = nullptr;  // an identity, alive while the entry is
				std::uint32_t sourceTag = ~0u;
				Stage stage = Stage::Queued;
				std::chrono::steady_clock::time_point since;
				std::string path;  // a streamed texture's file
			};
			std::mutex waitingLock;
			std::map<std::uint64_t, Waiting> waiting;
			std::uint64_t nextSerial = 0;  // under waitingLock

			void Enter(std::uint64_t a_serial, Stage a_stage)
			{
				std::scoped_lock lock(waitingLock);
				if (const auto it = waiting.find(a_serial); it != waiting.end()) {
					it->second.stage = a_stage;
					it->second.since = std::chrono::steady_clock::now();
				}
			}

			void Notify()
			{
				(void)lane->Notify();
			}
		};
		enum class Found
		{
			Unknown,
			Ready,
			Pending,
			Retrying,  // rejected for now: NoteViewChanged reopens it when its texture loads
			Rejected
		};
		// Resolve imports inline on any thread that resolves (the render thread, preparation jobs), so these two are swapped atomically.
		org::async::PublishedValue<Registry> registry;
		std::shared_ptr<Counters> counters = std::make_shared<Counters>();
		std::shared_ptr<Importer> importer;
		std::atomic<std::weak_ptr<org::runtime::ResourceCleanupQueue>> cleanup;

		/** @brief Any thread. The registry, made in a_cleanup if there is none yet. Racing callers all get the one that was stored. */
		std::shared_ptr<Registry> RegistryOrMake(org::runtime::ResourceCleanupQueue& a_cleanup)
		{
			return registry.LoadOrPublish([&] { return a_cleanup.Make<Registry>(); });
		}
		std::array<std::uint32_t, kSamplerCount> samplers{};
		std::array<org::OwnedDescriptorBinding, kSamplerCount> samplerBindings{};
		std::array<bool, kSamplerCount> samplerFailed{};
		/** @brief Makes the sampler at a key once, from the engine's state at a_tableKey with its anisotropy capped. */
		std::uint32_t SamplerAt(std::size_t a_key, std::size_t a_tableKey, UINT a_maxAnisotropy, Stats& a_stats);
		org::OwnedDescriptorBinding nullBinding;
		std::uint32_t nullIndex = kInvalid;
		// [0] structured or raw, [1] typed.
		std::array<org::OwnedDescriptorBinding, 2> nullBufferBindings{};
		std::array<std::uint32_t, 2> nullBufferIndices{ kInvalid, kInvalid };

		~Impl()
		{
			if (importer) {
				importer->stop.store(true, std::memory_order_release);
				importer->Notify();
			}
		}

		// The epoch's descriptor service while one prepares, else the graph's retained one for imports outside any epoch.
		static org::runtime::IDescriptorService* ServiceNow(std::shared_ptr<org::runtime::IDescriptorService>& a_retained)
		{
			if (auto* active = org::runtime::GetActiveDescriptorService())
				return active;
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host || !org::host::Graph(*host))
				return nullptr;
			a_retained = org::host::Graph(*host)->RetainDescriptorService();
			return a_retained.get();
		}

		static bool MakeContext(ImportContext& a_context)
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host || !org::host::Graph(*host))
				return false;
			a_context.service = org::host::Graph(*host)->RetainDescriptorService();
			auto* active = org::runtime::GetActiveDescriptorService();
			a_context.cleanup = active ? active->GetResourceCleanupQueue() : org::host::ResourceCleanup(*host);
			a_context.device = org::host::Device(*host);
			a_context.deviceOwner = RenderGraphRuntime::Get().DeviceOwner();
			return a_context.service && a_context.cleanup && a_context.deviceOwner;
		}

		// {8B1E3F52-6C0D-4E2A-9A61-3D5C2F7B4E10} tags a view DCLF rejected with a RejectedToken.
		static constexpr GUID kRejectedTag = { 0x8b1e3f52, 0x6c0d, 0x4e2a, { 0x9a, 0x61, 0x3d, 0x5c, 0x2f, 0x7b, 0x4e, 0x10 } };
		// Set while MarkRejected tags a view under the registry lock: a token the tag replaces must not take the lock again.
		static inline thread_local bool t_tagging = false;
		/**
		 * @brief A rejected view's private data: its slot's serial, so a new view at a freed address is not mistaken for it. The view
		 * releases it when it dies, which erases the slot, so a rejection lasts as long as its view.
		 */
		struct RejectedToken final : IUnknown
		{
			std::atomic<ULONG> references{ 1 };
			std::weak_ptr<Registry> registry;
			ID3D11ShaderResourceView* key = nullptr;  // an address only
			std::uint64_t serial = 0;

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_iid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_iid != __uuidof(IUnknown)) {
					*a_out = nullptr;
					return E_NOINTERFACE;
				}
				AddRef();
				*a_out = static_cast<IUnknown*>(this);
				return S_OK;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return references.fetch_add(1, std::memory_order_relaxed) + 1; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = references.fetch_sub(1, std::memory_order_acq_rel) - 1;
				if (!left) {
					if (!t_tagging)
						if (const auto owner = registry.lock()) {
							std::scoped_lock lock(owner->mutex);
							if (const auto found = owner->entries.find(key); found != owner->entries.end() && found->second.rejected && found->second.serial == serial)
								owner->entries.erase(found);
						}
					delete this;
				}
				return left;
			}
		};
		/** @brief Record a rejection by tagging the view, without holding the entry. Call under the registry lock. */
		static void MarkRejected(Registry::Slot& a_slot, const Entry& a_entry)
		{
			if (a_slot.rejected)
				return;
			a_slot.rejected = true;
			a_slot.retry = a_entry.retry;
			a_slot.why = a_entry.why;
			if (!a_entry.view)
				return;
			auto* token = new RejectedToken();
			token->registry = a_entry.registry;
			token->key = a_entry.key;
			token->serial = a_slot.serial;
			t_tagging = true;
			a_entry.view->SetPrivateDataInterface(kRejectedTag, token);
			t_tagging = false;
			token->Release();
		}
		static bool Tagged(ID3D11ShaderResourceView* a_view, std::uint64_t a_serial)
		{
			if (!a_view)
				return false;
			winrt::com_ptr<IUnknown> stored;
			UINT size = sizeof(IUnknown*);
			if (FAILED(a_view->GetPrivateData(kRejectedTag, &size, stored.put_void())) || size != sizeof(IUnknown*) || !stored)
				return false;
			return static_cast<RejectedToken*>(stored.get())->serial == a_serial;
		}

		static constexpr std::size_t kRelocationLogEntries = std::size_t(1) << 14;

		/**
		 * @brief The entry's storage moved, or its window changed. The view leaves the registry, so the next lookup imports it again.
		 * The entry stays valid for its owners: its registration holds the old storage. Call under the registry lock.
		 */
		static void Supersede(Registry& a_registry, Entry& a_entry)
		{
			if (a_entry.superseded.exchange(true, std::memory_order_acq_rel))
				return;
			a_registry.superseded.fetch_add(1, std::memory_order_relaxed);
			if (const auto found = a_registry.entries.find(a_entry.key); found != a_registry.entries.end() && found->second.serial == a_entry.serial)
				a_registry.entries.erase(found);
			if (a_entry.graphWindow) {
				if (a_registry.oldWindows.size() >= a_registry.oldWindowsPruneAt) {
					std::erase_if(a_registry.oldWindows, [](const auto& a_old) { return a_old.expired(); });
					a_registry.oldWindowsPruneAt = std::max<std::size_t>(256, a_registry.oldWindows.size() * 2);
				}
				a_registry.oldWindows.push_back(a_entry.weak_from_this());
			}
			LogChanged(a_registry, a_entry.key);
		}

		/** @brief Tells RelocatedViews' readers to resolve a view again. Call under the registry lock. */
		static void LogChanged(Registry& a_registry, ID3D11ShaderResourceView* a_key)
		{
			a_registry.log.push_back(a_key);
			++a_registry.logEnd;
			while (a_registry.log.size() > kRelocationLogEntries)
				a_registry.log.pop_front();
		}

		/** @brief Forgets the rejection of a view whose texture has loaded after all, so the next lookup imports it. Call under the registry lock. */
		static void Reopen(Registry& a_registry, ID3D11ShaderResourceView* a_key)
		{
			const auto found = a_registry.entries.find(a_key);
			if (found == a_registry.entries.end() || !found->second.rejected || !found->second.retry)
				return;
			a_registry.entries.erase(found);
			LogChanged(a_registry, a_key);
		}

		/** @brief Whether the graph texture the entry reads has other memory since it was imported. */
		static bool GraphTextureMoved(const Entry& a_entry)
		{
			const auto backing = a_entry.backing.lock();
			if (!backing || !backing->graphMemory || !backing->graphMemory->MovedAway())
				return false;
			static std::atomic<std::uint32_t> s_logged{ 0 };
			if (backing->graphResource && s_logged.fetch_add(1, std::memory_order_relaxed) < 8)
				logger::info("[DCLF] '{}' got other memory under the same ID; its import is made again", backing->graphResource->GetName());
			return true;
		}

		/** @brief After a relocation commit: the imports of the graph textures it moved are superseded. Not complete: every import is checked. */
		static void FollowMovedTextures(Registry& a_registry, std::span<const std::uint64_t> a_ids, bool a_complete)
		{
			// Entries locked here may be the last references, and an Entry's end takes the registry's lock.
			std::vector<std::shared_ptr<Entry>> held;
			std::scoped_lock lock(a_registry.mutex);
			const auto follow = [&](const std::vector<std::weak_ptr<Entry>>& a_entries) {
				for (const auto& weak : a_entries)
					if (auto entry = weak.lock()) {
						if (GraphTextureMoved(*entry))
							Supersede(a_registry, *entry);
						held.push_back(std::move(entry));
					}
			};
			if (!a_complete) {
				for (const auto& [id, entries] : a_registry.byTexture)
					follow(entries);
				return;
			}
			for (const auto id : a_ids)
				if (const auto found = a_registry.byTexture.find(id); found != a_registry.byTexture.end())
					follow(found->second);
		}

		/**
		 * @brief Register a settled import with Relocation::DxvkSource, and one of a graph texture's own image for FollowMovedTextures. A move
		 * after its description supersedes it, now if the move came before this. Call under the registry lock, before the entry's ticket ends.
		 */
		static void Register(Registry& a_registry, const std::shared_ptr<Entry>& a_entry)
		{
			if (a_entry->textureId) {
				// Listed first: a move before this is seen here, and a later one finds the entry.
				a_registry.byTexture[a_entry->textureId].push_back(a_entry);
				if (GraphTextureMoved(*a_entry))
					Supersede(a_registry, *a_entry);
			}
			if (!a_entry->cookie)
				return;
			if (a_entry->pinned) {
				a_registry.pinned.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			a_registry.byCookie[a_entry->cookie].push_back(a_entry);
			const auto backing = a_entry->backing.lock();
			if (!backing)
				return;
			// Runs on the committing thread, which holds no lock of ours.
			auto superseded = [registry = a_entry->registry, weak = std::weak_ptr<Entry>(a_entry)] {
				const auto owner = registry.lock();
				const auto entry = weak.lock();
				if (!owner || !entry)
					return;
				std::scoped_lock lock(owner->mutex);
				Supersede(*owner, *entry);
			};
			auto registration = RenderGraph::Relocation::DxvkSource::Hold(a_entry->cookie, a_entry->storageSerial, std::move(superseded));
			if (registration && registration->Superseded())
				Supersede(a_registry, *a_entry);
			backing->registration = std::move(registration);
		}

		static Found Find(Registry& a_registry, ID3D11ShaderResourceView* a_view, Binding& a_binding)
		{
			const auto found = a_registry.entries.find(a_view);
			if (found == a_registry.entries.end())
				return Found::Unknown;
			auto& slot = found->second;
			if (auto live = slot.live.lock()) {
				switch (live->state.load(std::memory_order_acquire)) {
				case State::Pending:
					a_binding.index = kInvalid;
					a_binding.owner = std::move(live);
					a_binding.pending = true;
					return Found::Pending;
				case State::Rejected:
					MarkRejected(slot, *live);
					a_binding = { kInvalid, {} };
					return slot.retry && TextureStreaming::TriesAgain(a_view) ? Found::Retrying : Found::Rejected;
				case State::Ready:
					a_binding.index = live->index;
					a_binding.owner = live->index == kInvalid ? std::shared_ptr<const void>{} : std::move(live);
					return Found::Ready;
				}
			}
			if (slot.rejected) {
				if (Tagged(a_view, slot.serial)) {
					a_binding = { kInvalid, {} };
					return slot.retry && TextureStreaming::TriesAgain(a_view) ? Found::Retrying : Found::Rejected;
				}
				// Another view at a released one's address.
				a_registry.entries.erase(found);
			}
			return Found::Unknown;
		}

		// A streamed shell has no storage of its own, so import its current window. An ungated view makes its base now. False if no window exists.
		// a_graph gets an owner when the render graph owns the window.
		static bool StreamedWindow(Entry& a_entry, winrt::com_ptr<ID3D11ShaderResourceView>& a_window, TextureStreaming::GraphWindow& a_graph)
		{
			a_window.attach(TextureStreaming::CurrentWindow(a_entry.view.get(), a_graph));
			if (!a_window) {
				const auto streamed = TextureStreaming::IdOf(a_entry.view.get());
				if (!streamed)
					return true;
				TextureStreaming::BuildWindow(streamed, TextureStreaming::kBaseTop);
				a_window.attach(TextureStreaming::CurrentWindow(a_entry.view.get(), a_graph));
				if (!a_window)
					return false;
			}
			a_entry.window = a_window.get();
			return true;
		}

		static void NoteImported(ID3D11ShaderResourceView* a_view, [[maybe_unused]] std::uint32_t a_sourceTag, [[maybe_unused]] const void* a_image)
		{
			TextureStreaming::Census::NoteRendererUse(a_view);
			TracyPlot("CS.DCLF.Texture.ImportSource", static_cast<std::int64_t>(a_sourceTag));
		}

		/** @brief A texture for a log line: its file or name, and its shape. */
		struct TextureText
		{
			std::string name, shape;
		};
		static TextureText Describe(ID3D11ShaderResourceView* a_view)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			a_view->GetDesc(&view);
			DXGI_FORMAT stored = view.Format;
			std::uint32_t width = 0, height = 0, depth = 0, mips = 0;
			winrt::com_ptr<ID3D11Resource> resource;
			a_view->GetResource(resource.put());
			if (const auto texture = resource.try_as<ID3D11Texture2D>()) {
				D3D11_TEXTURE2D_DESC desc{};
				texture->GetDesc(&desc);
				stored = desc.Format;
				width = desc.Width, height = desc.Height, depth = desc.ArraySize, mips = desc.MipLevels;
			} else if (const auto volume = resource.try_as<ID3D11Texture3D>()) {
				D3D11_TEXTURE3D_DESC desc{};
				volume->GetDesc(&desc);
				stored = desc.Format;
				width = desc.Width, height = desc.Height, depth = desc.Depth, mips = desc.MipLevels;
			}
			// The file of a streamed or engine texture, else the debug name.
			std::string name;
			std::uint32_t residentTop = 0, wantedTop = 0;
			if (!TextureStreaming::Describe(a_view, name, residentTop, wantedTop)) {
				if (const auto engine = RenderGraph::Engine::Textures::Find(a_view)) {
					name = engine->name;
				} else if (resource) {
					char text[512];
					UINT size = sizeof(text);
					if (resource->GetPrivateData(Util::WKPDID_D3DDebugObjectNameT, &size, text) == S_OK)
						name.assign(text, strnlen(text, (std::min<std::size_t>)(size, sizeof(text))));
				}
			}
			const auto kind = [&]() -> std::string_view {
				switch (view.ViewDimension) {
				case D3D11_SRV_DIMENSION_TEXTURE2D:
					return "2D";
				case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
					return "2D array";
				case D3D11_SRV_DIMENSION_TEXTURECUBE:
				case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
					return "cube";
				case D3D11_SRV_DIMENSION_TEXTURE3D:
					return "3D";
				case D3D11_SRV_DIMENSION_BUFFER:
				case D3D11_SRV_DIMENSION_BUFFEREX:
					return "buffer";
				default:
					return "unusual view";
				}
			}();
			auto shape = std::format("{} {}", kind, Util::FormatName(view.Format));
			if (stored != view.Format)
				shape += std::format(" view of {}", Util::FormatName(stored));
			if (width)
				shape += std::format(", {}x{}{}, {} mips", width, height, depth > 1 ? std::format("x{}", depth) : "", mips);
			return { name.empty() ? "unnamed texture" : std::move(name), std::move(shape) };
		}

		/** @brief The Vulkan image of a D3D11 texture, for a log line. */
		static std::string Describe(const DxvkOrgInteropImageInfo& a_image)
		{
			return std::format("image {:#x}, Vulkan format {} viewed as {}, {}x{}x{}, {} mips, {} layers, usage {:#x}, flags {:#x}, layout {}",
				reinterpret_cast<std::uintptr_t>(a_image.image), static_cast<int>(a_image.format), static_cast<int>(a_image.viewFormat), a_image.extent.width,
				a_image.extent.height, a_image.extent.depth, a_image.mipLevels, a_image.arrayLayers, static_cast<std::uint32_t>(a_image.usage),
				static_cast<std::uint32_t>(a_image.flags), static_cast<int>(a_image.layout));
		}

		/**
		 * @brief Why a_image got no descriptor. The descriptor service does not return the error, so the same view is tried again in a slot of
		 * its own, which nothing reads.
		 */
		static std::string DescriptorError(const ImportContext& a_context, const rhi::Resource& a_image, const rhi::SrvDesc& a_srv)
		{
			const auto slot = a_context.service->AllocateDescriptorSlot(rhi::DescriptorHeapType::CbvSrvUav, true);
			auto device = a_context.device;
			const auto result = device.CreateShaderResourceView(slot, a_image.GetHandle(), a_srv);
			a_context.service->RetireDescriptorSlot(slot);
			return std::format("{}; the view: format {}, dimension {}, from mip {}, {} mips, swizzle {:#x}",
				result == rhi::Result::Ok ? std::string("a second try succeeded") : std::format("error {} ({})", magic_enum::enum_name(result), static_cast<std::uint32_t>(result)),
				static_cast<int>(a_srv.formatOverride), magic_enum::enum_name(a_srv.dimension), a_srv.dimension == rhi::SrvDim::Texture2D ? a_srv.tex2D.mostDetailedMip : 0,
				a_srv.dimension == rhi::SrvDim::Texture2D ? a_srv.tex2D.mipLevels : 0, static_cast<std::uint32_t>(a_srv.componentMapping));
		}

		/**
		 * @brief Records why the import was rejected, for DescribeFailure, with the streaming and video memory state at that moment: a
		 * rejection lasts, so a later report would show a state that had no part in it. Also logged here, since the draw that
		 * reports it may come much later, or never.
		 */
		static Reject Refused(Entry& a_entry, Reject a_reject, std::string a_why)
		{
			if (const auto streamed = TextureStreaming::DescribeState(a_entry.view.get()); !streamed.empty())
				a_why += std::format("; {}", streamed);
			else
				a_why += "; not streamed";
			if (const auto memory = Vram::Org::ReadHeaps().local; memory.valid)
				a_why += std::format("; video memory {} of {} MB", memory.usage >> 20, memory.budget >> 20);
			static constexpr std::uint32_t kLogged = 64;
			static std::atomic<std::uint32_t> s_logged{ 0 };
			if (const auto count = s_logged.fetch_add(1, std::memory_order_relaxed); count < kLogged) {
				const auto texture = Describe(a_entry.view.get());
				logger::warn("[DCLF] Game texture '{}' ({}) was rejected ({}) and is {}, asked for by {}: {}{}", texture.name, texture.shape,
					magic_enum::enum_name(a_reject), a_entry.retry ? "imported once it loads" : "not tried again", SourceName(a_entry.sourceTag), a_why, count + 1 == kLogged ? " (further rejections are not logged)" : "");
			}
			a_entry.why = std::move(a_why);
			return a_reject;
		}

		/** @brief An engine texture ORG owns. It needs no tracking by DXVK. ORG may move one written once (FollowMovedTextures). */
		static Reject ImportEngineTexture(Entry& a_entry, std::shared_ptr<const RenderGraph::Engine::Textures::Texture> a_texture,
			const ImportContext& a_context, std::uint32_t a_sourceTag)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
			a_entry.view->GetDesc(&viewDesc);
			rhi::SrvDesc srv{};
			if (!DescribeView(viewDesc, srv) || !a_texture->graph)
				return Refused(a_entry, Reject::View, "this kind of view is not supported, or its render graph texture is gone");
			const VkComponentMapping components{ static_cast<VkComponentSwizzle>(a_texture->components[0]), static_cast<VkComponentSwizzle>(a_texture->components[1]),
				static_cast<VkComponentSwizzle>(a_texture->components[2]), static_cast<VkComponentSwizzle>(a_texture->components[3]) };
			if (!ViewMappingOf(a_context.device, srv.formatOverride, components, VK_FORMAT_UNDEFINED, srv.componentMapping))
				return Refused(a_entry, Reject::View, "BasicRHI cannot read its format the way the engine does");
			// The image and what keeps it, from one capture: a commit may move the texture on another thread at any point here.
			auto memory = org::CaptureBackingVersion(*a_texture->graph);
			const auto image = memory ? memory->allocation.resource : a_texture->graph->GetAPIResource();
			auto backing = a_context.cleanup->Make<ImportedBacking>();
			backing->view.copy_from(a_entry.view.get());
			if (memory)
				a_entry.textureId = a_texture->graph->GetGlobalResourceID();
			backing->graphMemory = std::move(memory);
			backing->engineTexture = std::move(a_texture);
			a_entry.backing = backing;
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.CreateView");
				a_entry.binding = a_context.service->CreateOwnedShaderResourceView(a_context.deviceOwner, image, backing, srv);
			}
			if (!a_entry.binding)
				return Refused(a_entry, Reject::View, std::format("the descriptor of its render graph texture could not be created: {}", DescriptorError(a_context, image, srv)));
			a_entry.index = a_entry.binding.Index();
			NoteImported(a_entry.view.get(), a_sourceTag, nullptr);
			return Reject::None;
		}

		// Marks the image stable in DXVK, which is a synchronous CS chunk, then imports it. The entry is the caller's until Settle.
		static Reject Import(Entry& a_entry, const ImportContext& a_context, Counters& a_counters, [[maybe_unused]] std::uint32_t a_sourceTag)
		{
			a_entry.sourceTag = a_sourceTag;
			// A view of an engine texture may be a tripwire handle, which DXVK must never see.
			if (auto engine = RenderGraph::Engine::Textures::Find(a_entry.view.get()))
				return ImportEngineTexture(a_entry, std::move(engine), a_context, a_sourceTag);
			winrt::com_ptr<ID3D11ShaderResourceView> window;
			TextureStreaming::GraphWindow graph;
			{
				StepTimer timer{ t_importSteps.window };
				if (!StreamedWindow(a_entry, window, graph)) {
					a_entry.retry = TextureStreaming::TriesAgain(a_entry.view.get());
					return Refused(a_entry, Reject::NotImage, "no part of its file is loaded, and building its smallest window gave none");
				}
			}
			if (graph.owner) {
				a_entry.graphWindow = std::move(graph.owner);
				a_entry.index = graph.index;
				NoteImported(window.get(), a_sourceTag, nullptr);
				return Reject::None;
			}
			// A tripwire handle must be unwrapped before DXVK sees it.
			auto* view = RenderGraph::Engine::Tripwire::Unwrap(window ? window.get() : a_entry.view.get());
			D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
			view->GetDesc(&viewDesc);
			rhi::SrvDesc srv{};
			winrt::com_ptr<ID3D11Resource> bufferResource;
			const bool structured = viewDesc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER && viewDesc.Format == DXGI_FORMAT_UNKNOWN;
			if (structured) {
				view->GetResource(bufferResource.put());
				auto buffer = bufferResource.try_as<ID3D11Buffer>();
				D3D11_BUFFER_DESC desc{};
				if (!buffer)
					return Refused(a_entry, Reject::View, "it is a structured view without a buffer");
				buffer->GetDesc(&desc);
				if (!desc.StructureByteStride || desc.StructureByteStride % 4)
					return Refused(a_entry, Reject::View, "its structure size is not a multiple of 4 bytes");
				// Vulkan structured and raw SRVs both use storage-buffer descriptors. The range is in words so DXVK's suballocation offset
				// need not be a multiple of the structure stride.
				srv.dimension = rhi::SrvDim::Buffer;
				srv.buffer.kind = rhi::BufferViewKind::Raw;
				srv.buffer.firstElement = std::uint64_t(viewDesc.Buffer.FirstElement) * desc.StructureByteStride / 4;
				srv.buffer.numElements = viewDesc.Buffer.NumElements * (desc.StructureByteStride / 4);
			} else if (!DescribeView(viewDesc, srv)) {
				if (a_counters.rejected[static_cast<std::size_t>(Reject::View)].load(std::memory_order_relaxed) < 8)
					logger::info("[DCLF] Game texture view not supported: format {}, dimension {}", static_cast<int>(viewDesc.Format), static_cast<int>(viewDesc.ViewDimension));
				return Refused(a_entry, Reject::View, "its format or kind of view is not supported");
			}

			DxvkOrgInteropResourceInfo info{};
			std::shared_ptr<org::Resource> graphResource;
			// A pinless import is tracked. Its backing ends the tracking once made, otherwise this does.
			struct Tracking
			{
				IUnknown* object = nullptr;
				~Tracking()
				{
					if (object)
						RenderGraphRuntime::Get().UntrackResources({ &object, 1 });
				}
			} tracking;
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.DescribeResource");
				StepTimer timer{ t_importSteps.track };
				auto& runtime = RenderGraphRuntime::Get();
				// DXVK accepts image views, but buffer imports must name the underlying resource.
				IUnknown* object = structured ? static_cast<IUnknown*>(bufferResource.get()) : view;
				if (runtime.PinlessImports()) {
					// Held until the import registers, so a move in between reaches it.
					a_entry.ticket = RenderGraph::Relocation::DxvkSource::Begin();
					DxvkOrgInteropTrackedResource tracked{};
					HRESULT result = E_FAIL;
					if (!runtime.TrackResources({ &object, 1 }, { &tracked, 1 }, { &result, 1 }) || FAILED(result))
						return Refused(a_entry, Reject::NotImage, std::format("the D3D11 device gave no GPU resource for it (error {:#010x})", static_cast<std::uint32_t>(result)));
					tracking.object = object;
					info = tracked.info;
					a_entry.cookie = tracked.cookie;
					a_entry.storageSerial = tracked.storageSerial;
					a_entry.pinned = (tracked.flags & DXVK_ORG_TRACKED_PINNED) != 0;
				} else if (!runtime.DescribeResource(object, info)) {
					return Refused(a_entry, Reject::NotImage,
						RenderGraph::Engine::Native::Active() ?
							std::format("native mode could not describe its {}: {}", window ? "window" : "view", RenderGraph::Engine::Native::WhyNotDescribed(object)) :
							std::string("the D3D11 device could not describe its GPU resource"));
				}
				if (info.kind != (structured ? DXVK_ORG_INTEROP_RESOURCE_BUFFER : DXVK_ORG_INTEROP_RESOURCE_IMAGE))
					return Refused(a_entry, Reject::NotImage, std::format("its view is {} but its GPU resource is kind {}", structured ? "a buffer's" : "an image's", static_cast<int>(info.kind)));
			}
			if (structured && ::RenderGraph::Backend::IsD3D12()) {
				// On D3D12 the description carries the ID3D12Resource in the VkBuffer's place.
				const auto& buffer = info.buffer;
				if (buffer.offset % 4)
					return Refused(a_entry, Reject::Import, "its buffer offset is not a multiple of 4");
				a_entry.image = RenderGraph::ImportD3D12Resource(a_context.device, reinterpret_cast<void*>(buffer.buffer), "DCLF imported structured buffer");
				if (!a_entry.image)
					return Refused(a_entry, Reject::Import, "its D3D12 buffer could not be imported");
				srv.buffer.firstElement += buffer.offset / 4;
			} else if (structured) {
				const auto& buffer = info.buffer;
				if (buffer.offset % 4 || !(buffer.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT))
					return Refused(a_entry, Reject::Import, "its buffer has a bad offset or no device address");
				rhi::vulkan::ImportedBufferDesc import{};
				import.buffer = buffer.buffer;
				import.size = buffer.offset + buffer.size;
				import.usage = buffer.usage;
				import.debugName = "DCLF imported structured buffer";
				if (rhi::vulkan::import_buffer(a_context.device, import, a_entry.image) != rhi::Result::Ok || !a_entry.image)
					return Refused(a_entry, Reject::Import, "its Vulkan buffer could not be imported");
				srv.buffer.firstElement += buffer.offset / 4;
			} else {
				const auto& image = info.image;
				// The descriptor names the layout DXVK rests the image in. The graph never moves these images.
				if (!RenderGraph::HomeLayoutOf(image.layout)) {
					if (a_counters.unsupportedLayouts.fetch_add(1, std::memory_order_relaxed) == 0)
						logger::warn("[DCLF] A game texture is in Vulkan layout {}, which BasicRHI cannot import; such textures stay native",
							static_cast<int>(image.layout));
					return Refused(a_entry, Reject::Import, std::format("its image is in Vulkan layout {}, which BasicRHI cannot import", static_cast<int>(image.layout)));
				}

				// Aftermath reports Vulkan object names at a fault, so name imports by DXVK image and game SRV.
				const auto importName = std::format("DCLF texture image {:#x} SRV {:#x}",
					reinterpret_cast<std::uintptr_t>(image.image), reinterpret_cast<std::uintptr_t>(view));
				// A raw import of a GENERAL image names GENERAL, but a graph that moves images holds it in a read-only layout during the read.
				// So the view is made on the graph resource's own image instead.
				// Outside native mode an import is DXVK's image shared with the graph, and no ledger follows it for raw work.
				if (image.layout == VK_IMAGE_LAYOUT_GENERAL && (RenderGraph::NativeGraphMovesImages() || RenderGraph::RawAccess::On()))
					if (auto entry = RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(image.image));
						entry && entry->resource && (entry->kind != RenderGraph::ImageRegistry::Kind::Import || RenderGraph::NativeGraphMovesImages()) &&
						!entry->resource->CommonLayoutOnly())
						graphResource = std::move(entry->resource);
				if (graphResource && RenderGraph::NativeGraphMovesImages()) {
					RenderGraph::RawAccess::Count(RenderGraph::RawAccess::Kind::ViewFromGraph);
				} else {
					if (graphResource) {
						RenderGraph::RawAccess::Count(RenderGraph::RawAccess::Kind::ViewGeneral);
						if (RenderGraph::RawAccess::LogOnce(reinterpret_cast<std::uint64_t>(image.image)))
							logger::info(
								"[ORG raw access] DCLF's view of '{}' names GENERAL, but the graph moves the image between layouts; a pass that "
								"declares the read holds it in the read-only layout",
								graphResource->GetName());
						graphResource.reset();
					}
					DCLF_ZONE("CS.DCLF.Texture.Import.WrapImage");
					StepTimer timer{ t_importSteps.wrap };
					a_entry.image = RenderGraph::ImportDxvkImage(a_context.device, image, importName.c_str());
					if (!a_entry.image)
						return Refused(a_entry, Reject::Import, std::format("BasicRHI could not import its image ({})", Describe(image)));
				}

				if (!ViewMappingOf(a_context.device, srv.formatOverride, image.components, image.viewFormat, srv.componentMapping))
					return Refused(a_entry, Reject::View, std::format("BasicRHI and the D3D11 device store its format differently ({})", Describe(image)));
			}
			auto backing = a_context.cleanup->Make<ImportedBacking>();
			backing->view.copy_from(view);
			backing->image = std::move(a_entry.image);
			if (graphResource) {
				// The image and what keeps it, from one capture, as for an engine texture.
				backing->graphMemory = org::CaptureBackingVersion(*graphResource);
				if (backing->graphMemory)
					a_entry.textureId = graphResource->GetGlobalResourceID();
			}
			backing->graphResource = std::move(graphResource);
			backing->tracked = std::exchange(tracking.object, nullptr);
			a_entry.backing = backing;
			const rhi::Resource viewed = backing->graphMemory ? backing->graphMemory->allocation.resource :
			                             backing->graphResource ? backing->graphResource->GetAPIResource() :
			                                                      backing->image.Get();
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.CreateView");
				StepTimer timer{ t_importSteps.view };
				a_entry.binding = a_context.service->CreateOwnedShaderResourceView(a_context.deviceOwner, viewed, backing, srv);
			}
			if (!a_entry.binding)
				return Refused(a_entry, Reject::View, std::format("its descriptor could not be created: {}; {}",
					DescriptorError(a_context, viewed, srv),
					structured ? std::string("a structured buffer") : Describe(info.image)));
			a_entry.index = a_entry.binding.Index();
			NoteImported(view, a_sourceTag, structured ? nullptr : reinterpret_cast<const void*>(info.image.image));
			return Reject::None;
		}

		// Store the fields first, then the state with release.
		static void Settle(Entry& a_entry, Reject a_reject, Counters& a_counters)
		{
			a_entry.reject = a_reject;
			if (a_reject != Reject::None)
				a_counters.rejected[static_cast<std::size_t>(a_reject)].fetch_add(1, std::memory_order_relaxed);
			else if (auto owner = a_entry.registry.lock())
				owner->liveCount.fetch_add(1, std::memory_order_relaxed);
			a_entry.state.store(a_reject == Reject::None ? State::Ready : State::Rejected, std::memory_order_release);
		}

		static Binding AnswerOf(const std::shared_ptr<Entry>& a_entry, Reject a_reject)
		{
			if (a_reject != Reject::None || a_entry->index == kInvalid)
				return { kInvalid, {} };
			return { a_entry->index, a_entry };
		}

		static void Answered(Importer& a_importer, std::uint64_t a_serial, Replies& a_replies, ID3D11ShaderResourceView* a_view, std::uint64_t a_cookie,
			Binding a_binding)
		{
			{
				std::scoped_lock lock(a_importer.waitingLock);
				a_importer.waiting.erase(a_serial);
			}
			Reply reply;
			reply.view = a_view;
			reply.cookie = a_cookie;
			reply.binding = std::move(a_binding);
			a_replies.Push(std::move(reply));
			a_importer.requestsPending.fetch_sub(1, std::memory_order_relaxed);
			a_importer.requestsAnswered.fetch_add(1, std::memory_order_relaxed);
		}

		/** @brief Whether a streamed texture has a window now. */
		static bool HasWindow(ID3D11ShaderResourceView* a_view)
		{
			winrt::com_ptr<ID3D11ShaderResourceView> window;
			window.attach(TextureStreaming::CurrentWindow(a_view));
			return window != nullptr;
		}

		/** @brief An entry for a_view that the registry's lookups do not find. Call under the registry lock. */
		static std::shared_ptr<Entry> MakeEntry(const std::shared_ptr<Registry>& a_registry, const ImportContext& a_context, ID3D11ShaderResourceView* a_view)
		{
			auto entry = a_context.cleanup->Make<Entry>();
			entry->view.copy_from(a_view);  // keeps the SRV alive, so its address is not reused, while imported
			entry->registry = a_registry;
			entry->key = a_view;
			entry->serial = ++a_registry->nextSerial;
			return entry;
		}

		/**
		 * @brief Puts a pending entry for a_view, which Find did not know, in the registry: whoever asks from here on finds the import being
		 * done rather than making another. The caller passes it to ImportAndRegister. Call under the registry lock.
		 */
		static std::shared_ptr<Entry> Begin(const std::shared_ptr<Registry>& a_registry, const ImportContext& a_context, ID3D11ShaderResourceView* a_view)
		{
			auto entry = MakeEntry(a_registry, a_context, a_view);
			auto& slot = a_registry->entries[a_view];
			slot = {};
			slot.live = entry;
			slot.serial = entry->serial;
			return entry;
		}

		/**
		 * @brief The one way a view is imported, on the lane and inline: makes the import, settles the entry, registers it for what may
		 * supersede it, and puts the requests that met it while pending back in the lane's queue. Not under the registry lock.
		 */
		static Reject ImportAndRegister(Importer& a_importer, Registry& a_registry, const ImportContext& a_context, Counters& a_counters,
			const std::shared_ptr<Entry>& a_entry, std::uint32_t a_sourceTag)
		{
			Reject reject = Reject::Import;
			try {
				reject = Import(*a_entry, a_context, a_counters, a_sourceTag);
			} catch (const std::exception& e) {
				reject = Refused(*a_entry, Reject::Import, std::format("importing it failed: {}", e.what()));
				logger::error("[DCLF] A game texture could not be imported; its draws stay native: {}", e.what());
			}
			Settle(*a_entry, reject, a_counters);
			std::vector<Work> waiters;
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.Register");
				std::scoped_lock lock(a_registry.mutex);
				if (reject != Reject::None) {
					if (const auto found = a_registry.entries.find(a_entry->key); found != a_registry.entries.end() && found->second.serial == a_entry->serial) {
						MarkRejected(found->second, *a_entry);
						// The texture loaded between the import and here, so NoteViewChanged found nothing to reopen.
						if (a_entry->retry && HasWindow(a_entry->key))
							Reopen(a_registry, a_entry->key);
					}
				} else {
					Register(a_registry, a_entry);
					// The window changed between the import and here, so no listener could supersede the entry.
					if (a_entry->window) {
						winrt::com_ptr<ID3D11ShaderResourceView> window;
						window.attach(TextureStreaming::CurrentWindow(a_entry->key));
						if (window.get() != a_entry->window)
							Supersede(a_registry, *a_entry);
					}
				}
				waiters.swap(a_entry->waiters);
			}
			a_entry->ticket = {};
			for (auto& work : waiters)
				a_importer.queue.Push(std::move(work));
			if (!waiters.empty())
				a_importer.Notify();
			return reject;
		}

		static void Answer(Importer& a_importer, Work& a_work, const Published& a_published)
		{
			DCLF_ZONE("CS.DCLF.Texture.Answer");
			const auto started = std::chrono::steady_clock::now();
			t_importSteps = {};
			// Records the answer's times when it took long, after the reply is pushed.
			struct Timing
			{
				const Work& work;
				const Published& published;
				std::chrono::steady_clock::time_point started;
				std::uint32_t sourceTag;
				~Timing()
				{
					if (!GpuTextures::sceneHooks.statistics || !GpuTextures::sceneHooks.statistics())
						return;
					const auto ms = [](std::chrono::steady_clock::duration a_span) { return std::chrono::duration<float, std::milli>(a_span).count(); };
					const float queued = ms(started - work.queued), answer = ms(std::chrono::steady_clock::now() - started);
					auto& counters = *published.counters;
					std::scoped_lock lock(counters.timesLock);
					counters.queuedMax = (std::max)(counters.queuedMax, queued);
					counters.answerMax = (std::max)(counters.answerMax, answer);
					if (answer < 20.0f)
						return;
					const auto& s = t_importSteps;
					counters.slowest.emplace_back(answer, std::format("{:.0f} ms (queued {:.0f} ms; window {:.0f}, track {:.0f}, wrap {:.0f}, view {:.0f}; tag {})", answer, queued,
															  s.window, s.track, s.wrap, s.view, sourceTag));
					std::ranges::sort(counters.slowest, std::greater{}, &std::pair<float, std::string>::first);
					if (counters.slowest.size() > 6)
						counters.slowest.resize(6);
				}
			} timing{ a_work, a_published, started, a_work.sourceTag };
			a_importer.Enter(a_work.serial, Importer::Stage::Importing);
			auto* key = a_work.view.get();
			if (!key) {
				Answered(a_importer, a_work.serial, *a_work.replies, nullptr, a_work.cookie, a_published.fixed->null);
				return;
			}
			auto& table = *a_published.registry;
			Binding binding{ kInvalid, {} };
			std::shared_ptr<Entry> entry;
			// Held past the reply: the check after it reads the view.
			const auto view = a_work.view;
			bool retrying = false;
			{
				std::scoped_lock lock(table.mutex);
				const auto found = Find(table, key, binding);
				if (found == Found::Pending) {
					// A thread that resolves is importing it right now. It puts the request back in the queue when it is done.
					if (const auto importing = table.entries.find(key)->second.live.lock()) {
						a_importer.Enter(a_work.serial, Importer::Stage::Queued);
						importing->waiters.push_back(std::move(a_work));
						return;
					}
				}
				retrying = found == Found::Retrying;
				if (found == Found::Unknown)
					entry = Begin(a_published.registry, a_published.context, key);
			}
			if (entry) {
				const auto reject = ImportAndRegister(a_importer, table, a_published.context, *a_published.counters, entry, a_work.sourceTag);
				if (reject == Reject::None)
					a_published.counters->importedAsync.fetch_add(1, std::memory_order_relaxed);
				binding = AnswerOf(entry, reject);
				retrying = reject != Reject::None && entry->retry;
			}
			Answered(a_importer, a_work.serial, *a_work.replies, key, a_work.cookie, std::move(binding));
			// The texture may have loaded before the reply was out, when its asker had nothing to match the log's line with yet.
			if (retrying && HasWindow(key)) {
				std::scoped_lock lock(table.mutex);
				LogChanged(table, key);
			}
		}

		// One pass of the import lane: what was parked once a context is published, then what is queued.
		static void DrainImports(Importer& a_importer)
		{
			if (a_importer.stop.load(std::memory_order_acquire))
				return;
			const auto published = a_importer.published.Load();
			if (published && !a_importer.parked.empty()) {
				for (auto& work : a_importer.parked)
					Answer(a_importer, work, *published);
				a_importer.parked.clear();
			}
			// References the requests held are let go here, on the lane.
			a_importer.queue.Drain([&](Work&& a_work) {
				if (published)
					Answer(a_importer, a_work, *published);
				else
					a_importer.parked.push_back(std::move(a_work));
			});
		}

		void Queue(Work&& a_work)
		{
			importer->queue.Push(std::move(a_work));
			importer->Notify();
		}
	};
	thread_local GpuTextures::Impl::ImportSteps GpuTextures::Impl::t_importSteps;

	GpuTextures::GpuTextures() :
		impl(std::make_unique<Impl>())
	{
		impl->samplers.fill(kInvalid);
		impl->samplerFailed.fill(false);
		// Started up front so Request never races a lazy start.
		impl->importer = std::make_shared<Impl::Importer>();
		impl->importer->lane = &RenderGraph::Frame::MakeLane({ "DCLF texture import", RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu },
			[state = impl->importer] { Impl::DrainImports(*state); });
		RenderGraph::Relocation::AddTextureMovesListener([this](std::span<const std::uint64_t> a_ids, bool a_complete) {
			if (const auto registry = impl->registry.Load())
				Impl::FollowMovedTextures(*registry, a_ids, a_complete);
		});
	}

	GpuTextures::~GpuTextures() = default;

	std::string GpuTextures::SourceName(std::uint32_t a_tag)
	{
		// Highest first, since a tag is its source's first value plus a slot.
		static constexpr std::pair<Source, const char*> kSources[] = { { Source::DeferredComposite, "deferred composite" },
			{ Source::VolumetricClouds, "volumetric clouds" }, { Source::PhysicalSky, "physical sky" }, { Source::CloudMaps, "cloud maps" },
			{ Source::Scaleform, "Scaleform" }, { Source::ImGui, "ImGui" },
			{ Source::ShadowDiffuse, "shadow diffuse" }, { Source::FamilyNull, "family null view" }, { Source::FamilyHeader, "family header" },
			{ Source::FrameSlot, "frame slot" }, { Source::Mask, "pipeline mask" }, { Source::Projected, "projected decal" },
			{ Source::Feature, "material feature" }, { Source::Material, "material slot" } };
		if (a_tag == ~0u)
			return "ResolveBinding";
		for (const auto& [source, name] : kSources) {
			const auto first = static_cast<std::uint32_t>(source);
			if (a_tag >= first)
				return a_tag > first ? fmt::format("ResolveBinding {} {}", name, a_tag - first) : fmt::format("ResolveBinding {}", name);
		}
		return fmt::format("ResolveBinding tag {}", a_tag);
	}

	GpuTextures& GpuTextures::Get()
	{
		static GpuTextures textures;
		return textures;
	}

	Util::Resolved<GpuTextures::Binding> GpuTextures::ResolveBinding(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where)
	{
		return Resolve(a_view, a_sourceTag, a_where, true);
	}

	Util::Resolved<GpuTextures::Binding> GpuTextures::ResolveFollowingWindow(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where)
	{
		return Resolve(a_view, a_sourceTag, a_where, false);
	}

	Util::Resolved<GpuTextures::Binding> GpuTextures::Resolve(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where, bool a_pinFull)
	{
		if (!a_view)
			return Util::Resolved<Binding>::Empty();
		// A frame's resolves mostly repeat (the reflection faces, the sky's layers, a family's shared textures), so a ready binding is
		// kept for the rest of the frame. It is found again only while its import lives, which holds its view, so a freed view's address
		// cannot name another texture. The cache holds no import itself: a worker thread may not resolve again for a long time, and what
		// it held would keep replaced textures and their memory blocks. Entries are per call site, so the undeclared access check still
		// sees each site's first resolve.
		struct FrameCached
		{
			const ID3D11ShaderResourceView* view = nullptr;  // an identity
			const char* file = nullptr;
			std::uint_least32_t line = 0;
			bool pinFull = false;
			std::uint32_t index = kInvalid;
			std::weak_ptr<const void> owner;
		};
		thread_local std::vector<FrameCached> t_frameCache;
		thread_local std::uint64_t t_cacheFrame = ~0ull;
		thread_local std::uint32_t t_cacheGeneration = ~0u;
		const std::uint64_t frame = ::RenderGraph::Frame::Driver::Current().frame;
		if (t_cacheFrame != frame || t_cacheGeneration != Generation()) {
			t_frameCache.clear();
			t_cacheFrame = frame;
			t_cacheGeneration = Generation();
		}
		for (const auto& entry : t_frameCache)
			if (entry.view == a_view && entry.line == a_where.line() && entry.file == a_where.file_name() && entry.pinFull == a_pinFull)
				if (auto owner = entry.owner.lock(); owner && !Superseded(owner.get()))
					return Util::Resolved<Binding>::Ready({ entry.index, std::move(owner) });
		// A cached answer has no zone, so a capture counts only the resolves that do work.
		DCLF_ZONE("CS.DCLF.Texture.ResolveBinding");
		// The caller, so a capture shows who resolves: "Grass/GrassTables.cpp" and its line as the zone's value. Not formatted, since
		// this runs a few dozen times a frame.
		if (TracyIsConnected) {
			std::string_view file = a_where.file_name();
			const auto slash = file.find_last_of("/\\");
			if (slash != std::string_view::npos && slash > 0) {
				const auto parent = file.find_last_of("/\\", slash - 1);
				file.remove_prefix(parent == std::string_view::npos ? 0 : parent + 1);
			}
			ZoneText(file.data(), file.size());
			ZoneValue(a_where.line());
		}
		const auto keep = [&](const Binding& a_binding) {
			if (a_binding.index != kInvalid && a_binding.owner && !a_binding.pending && t_frameCache.size() < 256) {
				auto& entry = t_frameCache.emplace_back();
				entry.view = a_view;
				entry.file = a_where.file_name();
				entry.line = a_where.line();
				entry.pinFull = a_pinFull;
				entry.index = a_binding.index;
				entry.owner = a_binding.owner;
			}
			return a_binding;
		};
		// A second import means no pass declared what the index reads.
		if (RenderGraph::UndeclaredAccess::On())
			RenderGraph::UndeclaredAccess::NoteView(a_view, SourceName(a_sourceTag), a_where);
		// ResolveBinding's holders keep the full window and do not follow a swap. They ask again until it exists.
		if (a_pinFull && !TextureStreaming::PinFull(a_view, a_where.file_name()))
			return Util::Resolved<Binding>::Pending(Util::Wake::WindowInstalled, "it is still loading at full size");
		using Result = Util::Resolved<Binding>;
		// An answer the registry has. False for a view it does not know.
		const auto known = [&](Impl::Found a_found, const Binding& a_binding, Result& a_out) {
			switch (a_found) {
			case Impl::Found::Unknown:
				return false;
			case Impl::Found::Pending:
				a_out = Result::Pending(Util::Wake::ImportAnswered, "it is still being imported");
				return true;
			case Impl::Found::Retrying:
				a_out = Result::Failed(Util::Wake::WindowInstalled, "its load failed and is tried again");
				return true;
			case Impl::Found::Rejected:
				a_out = Result::Never("it was rejected");
				return true;
			case Impl::Found::Ready:
				a_out = a_binding.index == kInvalid ? Result::Never("its import succeeded but gave no descriptor index") : Result::Ready(keep(a_binding));
				return true;
			}
			return false;
		};
		Result answer = Result::Never("no reason recorded");
		auto registry = impl->registry.Load();
		if (registry) {
			DCLF_ZONE("CS.DCLF.Texture.RegistryLookup");
			Binding binding;
			std::scoped_lock lock(registry->mutex);
			// A pending import is not waited for. The caller asks again.
			if (known(impl->Find(*registry, a_view, binding), binding, answer))
				return answer;
		}
		// Imports are legal only inside an epoch. Do not cache that as a rejection, since the view may import fine at the next epoch.
		Impl::ImportContext context;
		if (!Impl::MakeContext(context))
			return Result::Pending(Util::Wake::ContextPublished, "it was asked for outside a frame's recording, where nothing can be imported");
		{
			DCLF_ZONE("CS.DCLF.Texture.Import");
			impl->cleanup.store(context.cleanup, std::memory_order_release);
			if (!registry)
				registry = impl->RegistryOrMake(*context.cleanup);
			std::shared_ptr<Impl::Entry> entry;
			{
				Binding binding;
				std::scoped_lock lock(registry->mutex);
				// Another thread may have begun the import since the lookup.
				if (known(impl->Find(*registry, a_view, binding), binding, answer))
					return answer;
				entry = Impl::Begin(registry, context, a_view);
			}
			if (Impl::ImportAndRegister(*impl->importer, *registry, context, *impl->counters, entry, a_sourceTag) != Reject::None)
				return entry->retry ? Result::Failed(Util::Wake::WindowInstalled, "its load failed and is tried again") : Result::Never("it was rejected");
			return entry->index == kInvalid ? Result::Never("its import succeeded but gave no descriptor index") : Result::Ready(keep({ entry->index, entry }));
		}
	}

	ID3D11ShaderResourceView* GpuTextures::NullView(ViewKind a_kind)
	{
		if (a_kind == ViewKind::Buffer)
			return nullptr;
		// Made once on the render thread. The null descriptor is a 2D view.
		struct NullViews
		{
			winrt::com_ptr<ID3D11ShaderResourceView> texture2D, texture2DArray, texture3D, cube;
		};
		static const NullViews nulls = [] {
			NullViews out;
			auto* device = globals::d3d::device;
			if (!device)
				return out;
			const float zero[4 * 6]{};
			std::array<D3D11_SUBRESOURCE_DATA, 6> data{};
			for (auto& slice : data)
				slice = { .pSysMem = zero, .SysMemPitch = 16, .SysMemSlicePitch = 16 };
			const auto make2D = [&](std::uint32_t a_slices, std::uint32_t a_misc, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_view, const char* a_name,
									winrt::com_ptr<ID3D11ShaderResourceView>& a_out) {
				const D3D11_TEXTURE2D_DESC desc{ .Width = 1,
					.Height = 1,
					.MipLevels = 1,
					.ArraySize = a_slices,
					.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
					.SampleDesc = { .Count = 1 },
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE,
					.MiscFlags = a_misc };
				winrt::com_ptr<ID3D11Texture2D> texture;
				if (FAILED(device->CreateTexture2D(&desc, data.data(), texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), a_view, a_out.put())))
					return;
				Util::SetResourceName(texture.get(), a_name);
			};
			make2D(1, 0, nullptr, "DCLF::GpuTextures::Null2D", out.texture2D);
			D3D11_SHADER_RESOURCE_VIEW_DESC arrayView{ .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY };
			arrayView.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = 1 };
			make2D(1, 0, &arrayView, "DCLF::GpuTextures::Null2DArray", out.texture2DArray);
			make2D(6, D3D11_RESOURCE_MISC_TEXTURECUBE, nullptr, "DCLF::GpuTextures::NullCube", out.cube);
			const D3D11_TEXTURE3D_DESC volume{ .Width = 1,
				.Height = 1,
				.Depth = 1,
				.MipLevels = 1,
				.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE };
			winrt::com_ptr<ID3D11Texture3D> texture3D;
			if (SUCCEEDED(device->CreateTexture3D(&volume, data.data(), texture3D.put())) &&
				SUCCEEDED(device->CreateShaderResourceView(texture3D.get(), nullptr, out.texture3D.put())))
				Util::SetResourceName(texture3D.get(), "DCLF::GpuTextures::Null3D");
			if (!out.texture2D || !out.texture2DArray || !out.cube || !out.texture3D)
				logger::error("[DCLF] textures: the null views by kind could not be made; a family's draw with an empty slot is refused");
			return out;
		}();
		return a_kind == ViewKind::Cube           ? nulls.cube.get() :
		       a_kind == ViewKind::Texture3D      ? nulls.texture3D.get() :
		       a_kind == ViewKind::Texture2DArray ? nulls.texture2DArray.get() :
		                                            nulls.texture2D.get();
	}

	GpuTextures::Binding GpuTextures::NullOf(ViewKind a_kind)
	{
		if (a_kind == ViewKind::Buffer)
			return { .index = NullBufferIndex(false) };
		// The null views never change: an empty slot of every draw reuses the one binding until the device's generation moves.
		// Two threads that miss together both resolve; either result is valid, and the last one stored stays.
		auto& cached = impl->nullOf[static_cast<std::size_t>(a_kind)];
		if (const auto hit = cached.Read();
			hit && hit->binding.index != kInvalid && hit->generation == Generation() && !Superseded(hit->binding.owner.get()))
			return hit->binding;
		auto* view = NullView(a_kind);
		Impl::ImportContext context;
		if (!view || !Impl::MakeContext(context))
			return {};
		impl->cleanup.store(context.cleanup, std::memory_order_release);
		const auto registry = impl->RegistryOrMake(*context.cleanup);
		std::shared_ptr<Impl::Entry> entry;
		{
			// An entry of its own, which no other thread can meet while it is pending: a null view is never waited for.
			std::scoped_lock lock(registry->mutex);
			entry = Impl::MakeEntry(registry, context, view);
		}
		if (Impl::ImportAndRegister(*impl->importer, *registry, context, *impl->counters, entry, Tag(Source::FamilyNull, static_cast<std::uint32_t>(a_kind))) != Reject::None ||
			entry->index == kInvalid)
			return {};
		Binding binding{ entry->index, entry };
		cached.Publish(std::make_shared<const Impl::NullCache>(Impl::NullCache{ binding, Generation() }));
		return binding;
	}

	Util::Resolved<GpuTextures::Binding> GpuTextures::OrNull(Util::Resolved<Binding> a_resolved, ViewKind a_kind)
	{
		if (a_resolved.State().Ready() || a_resolved.State().Waits())
			return a_resolved;
		auto null = NullOf(a_kind);
		return null ? Util::Resolved<Binding>::Ready(std::move(null)) : Util::Resolved<Binding>::Never("the null view of its kind could not be made");
	}

	std::string GpuTextures::DescribeFailure(ID3D11ShaderResourceView* a_view, std::uint32_t a_slot, const Util::Outcome& a_outcome)
	{
		if (!a_view)
			return std::format("texture slot t{} is empty", a_slot);
		const auto texture = Impl::Describe(a_view);
		std::string why = a_outcome.why;
		if (a_outcome.answer == Util::Answer::Never || a_outcome.answer == Util::Answer::Failed) {
			if (const auto registry = Get().impl->registry.Load()) {
				std::scoped_lock lock(registry->mutex);
				if (const auto found = registry->entries.find(a_view); found != registry->entries.end() && found->second.rejected && !found->second.why.empty())
					why = found->second.why;
			}
		}
		// Outside a recording nothing is on its way.
		if (a_outcome.Waits() && a_outcome.wake != Util::Wake::ContextPublished)
			why += std::format(" ({})", kLaterBatch);
		return std::format("'{}' in slot t{} ({}): {}", texture.name, a_slot, texture.shape, why);
	}

	void GpuTextures::Request(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, Replies& a_replies, std::uint64_t a_cookie)
	{
		Impl::Work work;
		work.view.copy_from(a_view);  // held until the import takes it or the request is answered
		work.sourceTag = a_sourceTag;
		work.replies = &a_replies;
		work.cookie = a_cookie;
		auto& importer = *impl->importer;
		importer.requestsPending.fetch_add(1, std::memory_order_relaxed);
		const auto streamed = TextureStreaming::IdOf(a_view);
		const bool gate = streamed && !TextureStreaming::BaseReady(a_view);
		{
			Impl::Importer::Waiting waiting{ a_view, a_sourceTag, gate ? Impl::Importer::Stage::Gated : Impl::Importer::Stage::Queued, std::chrono::steady_clock::now(), {} };
			std::uint32_t resident = 0, wanted = 0;
			if (streamed)
				TextureStreaming::Describe(a_view, waiting.path, resident, wanted);
			std::scoped_lock lock(importer.waitingLock);
			work.serial = ++importer.nextSerial;
			importer.waiting.emplace(work.serial, std::move(waiting));
		}
		// A streamed texture is answered once its base window exists. Until then its objects are not admitted.
		if (gate) {
			TextureStreaming::RequestBase(a_view);
			auto gated = std::make_shared<Impl::Work>(std::move(work));
			const auto gateRun = [impl = impl.get(), gated] {
				impl->importer->Enter(gated->serial, Impl::Importer::Stage::Queued);
				impl->Queue(std::move(*gated));
			};
			if (GpuTextures::sceneHooks.postGate && GpuTextures::sceneHooks.postGate(streamed, TextureStreaming::kBaseRevision, gateRun))
				return;
			work = std::move(*gated);
			importer.Enter(work.serial, Impl::Importer::Stage::Queued);
		}
		impl->Queue(std::move(work));
	}

	void GpuTextures::PublishImportContext()
	{
		Impl::ImportContext context;
		if (!Impl::MakeContext(context))
			return;
		// Must run before any material row is packed. A row is written once and names the feedback buffer.
		if (TextureStreaming::Enabled() && !TextureStreaming::FullMode())
			TextureFeedback::Ensure();
		impl->cleanup.store(context.cleanup, std::memory_order_release);
		const auto registry = impl->RegistryOrMake(*context.cleanup);
		// The samplers read the engine's table, which is a render thread read. The scene work only takes these from Fixed.
		FixedBindings fixed;
		fixed.null = NullBinding();
		for (std::uint32_t address = 0; address < kAddressModes; ++address)
			for (std::uint32_t filter = 0; filter < kFilterModes; ++filter)
				fixed.samplers[address * kFilterModes + filter] = SamplerBinding(address, filter);
		fixed.samplers[kShadowAlphaSampler] = ShadowAlphaSamplerBinding();
		auto same = [](const Binding& a_a, const Binding& a_b) { return a_a.index == a_b.index && a_a.owner == a_b.owner; };
		auto& importer = *impl->importer;
		const auto current = importer.published.Load();
		const bool sameFixed = current && same(current->fixed->null, fixed.null) &&
		                       std::equal(fixed.samplers.begin(), fixed.samplers.end(), current->fixed->samplers.begin(), same);
		if (current && sameFixed && current->context.service == context.service && current->context.cleanup == context.cleanup &&
			current->context.deviceOwner == context.deviceOwner && current->registry == registry && current->counters == impl->counters)
			return;
		auto next = std::make_shared<Impl::Published>();
		next->context = std::move(context);
		next->registry = registry;
		next->counters = impl->counters;
		next->fixed = sameFixed ? current->fixed : std::make_shared<const FixedBindings>(std::move(fixed));
		importer.published.Publish(std::move(next));
		// Wake requests parked for want of a context.
		importer.Notify();
	}

	std::shared_ptr<const GpuTextures::FixedBindings> GpuTextures::Fixed() const
	{
		const auto published = impl->importer->published.Load();
		return published ? published->fixed : nullptr;
	}

	std::shared_ptr<const void> GpuTextures::Seal(std::vector<std::shared_ptr<const void>> a_owners) const
	{
		const auto published = impl->importer->published.Load();
		if (!published)
			return {};  // nothing was answered yet, so nothing holds an owner
		return org::ExecutionResourceLease::Create(published->context.cleanup, std::move(a_owners)).Owner();
	}

	std::uint32_t GpuTextures::NullIndex()
	{
		if (impl->nullIndex != kInvalid)
			return impl->nullIndex;
		std::shared_ptr<org::runtime::IDescriptorService> retained;
		auto* service = Impl::ServiceNow(retained);
		if (!service)
			return kInvalid;
		impl->nullBinding = service->Null(RenderGraphRuntime::Get().DeviceOwner(), org::runtime::NullViewKind::Texture2D);
		if (!impl->nullBinding) {
			logger::warn("[DCLF] Null texture descriptors are unsupported (VK_EXT_robustness2 nullDescriptor)");
			return kInvalid;
		}
		impl->nullIndex = impl->nullBinding.Index();
		return impl->nullIndex;
	}

	std::uint32_t GpuTextures::NullBufferIndex(bool a_typed)
	{
		auto& index = impl->nullBufferIndices[a_typed ? 1 : 0];
		if (index != kInvalid)
			return index;
		std::shared_ptr<org::runtime::IDescriptorService> retained;
		auto* service = Impl::ServiceNow(retained);
		if (!service)
			return kInvalid;
		auto& binding = impl->nullBufferBindings[a_typed ? 1 : 0];
		binding = service->Null(RenderGraphRuntime::Get().DeviceOwner(),
			a_typed ? org::runtime::NullViewKind::TypedBuffer : org::runtime::NullViewKind::StructuredBuffer);
		if (!binding) {
			logger::warn("[DCLF] Null buffer descriptors are unsupported (VK_EXT_robustness2 nullDescriptor)");
			return kInvalid;
		}
		index = binding.Index();
		return index;
	}

	std::uint32_t GpuTextures::NullIndexFor(ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return NullIndex();
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		a_view->GetDesc(&desc);
		if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX)
			return NullBufferIndex(false);
		if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER)
			return NullBufferIndex(desc.Format != DXGI_FORMAT_UNKNOWN);
		return NullIndex();
	}

	GpuTextures::Binding GpuTextures::NullBinding()
	{
		return { NullIndex(), impl->nullBinding.Owner() };
	}

	std::uint32_t GpuTextures::Impl::SamplerAt(std::size_t a_key, std::size_t a_tableKey, UINT a_maxAnisotropy, Stats& a_stats)
	{
		auto& index = samplers[a_key];
		if (index != kInvalid)
			return index;
		std::shared_ptr<org::runtime::IDescriptorService> retained;
		auto* service = ServiceNow(retained);
		const auto* table = reinterpret_cast<ID3D11SamplerState* const*>(kSamplerTable.address());
		auto* state = table[a_tableKey];
		if (!service || !state)
			return kInvalid;
		// A sampler the backend cannot create is never handed out, so its draws are skipped. Not retried, since the engine's table is fixed.
		if (samplerFailed[a_key])
			return kInvalid;
		D3D11_SAMPLER_DESC desc{};
		state->GetDesc(&desc);
		desc.MaxAnisotropy = (std::min)(desc.MaxAnisotropy, a_maxAnisotropy);
		try {
			samplerBindings[a_key] = service->CreateOwnedSampler(RenderGraphRuntime::Get().DeviceOwner(), ShaderBindings::SamplerFromD3D11(desc));
			if (!samplerBindings[a_key])
				throw std::runtime_error("owned sampler creation failed");
			index = samplerBindings[a_key].Index();
		} catch (const std::exception& e) {
			samplerFailed[a_key] = true;
			logger::error("[DCLF] Sampler {} (engine address mode {}, filter mode {}) could not be created; draws that sample with it are skipped: {}", a_key,
				a_tableKey / kFilterModes, a_tableKey % kFilterModes, e.what());
			return kInvalid;
		}
		++a_stats.samplers;
		return index;
	}

	std::uint32_t GpuTextures::Sampler(std::uint32_t a_addressMode, std::uint32_t a_filterMode)
	{
		if (a_addressMode >= kAddressModes || a_filterMode >= kFilterModes)
			return kInvalid;
		const std::size_t key = a_addressMode * kFilterModes + a_filterMode;
		return impl->SamplerAt(key, key, D3D11_MAX_MAXANISOTROPY, stats);
	}

	GpuTextures::Binding GpuTextures::SamplerBinding(std::uint32_t a_addressMode, std::uint32_t a_filterMode)
	{
		const auto index = Sampler(a_addressMode, a_filterMode);
		return { index, index == kInvalid ? std::shared_ptr<const void>{} : impl->samplerBindings[a_addressMode * kFilterModes + a_filterMode].Owner() };
	}

	GpuTextures::Binding GpuTextures::ShadowAlphaSamplerBinding()
	{
		constexpr std::size_t kWrapAnisotropic = static_cast<std::size_t>(RE::BSGraphics::TextureAddressMode::kWrapSWrapT) * kFilterModes +
		                                         static_cast<std::size_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic);
		const auto index = impl->SamplerAt(kShadowAlphaSampler, kWrapAnisotropic, kShadowAlphaAnisotropy, stats);
		return { index, index == kInvalid ? std::shared_ptr<const void>{} : impl->samplerBindings[kShadowAlphaSampler].Owner() };
	}

	bool GpuTextures::RelocatedViews(std::uint64_t& a_cursor, std::vector<ID3D11ShaderResourceView*>& a_out) const
	{
		const auto published = impl->importer->published.Load();
		if (!published || !published->registry)
			return true;
		auto& registry = *published->registry;
		std::scoped_lock lock(registry.mutex);
		const std::uint64_t first = registry.logEnd - registry.log.size();
		const bool complete = a_cursor >= first;
		for (std::uint64_t at = std::max(a_cursor, first); at < registry.logEnd; ++at)
			a_out.push_back(registry.log[static_cast<std::size_t>(at - first)]);
		a_cursor = registry.logEnd;
		return complete;
	}

	void GpuTextures::NoteViewChanged(const ID3D11ShaderResourceView* a_view)
	{
		const auto published = impl->importer->published.Load();
		if (!published || !published->registry)
			return;
		auto& registry = *published->registry;
		auto* key = const_cast<ID3D11ShaderResourceView*>(a_view);
		// Before the lock: this may be the last reference, and an Entry's end takes the registry's lock.
		std::shared_ptr<Impl::Entry> entry;
		std::scoped_lock lock(registry.mutex);
		const auto found = registry.entries.find(key);
		if (found == registry.entries.end())
			return;
		entry = found->second.live.lock();
		if (found->second.rejected)
			Impl::Reopen(registry, key);
		else if (entry)
			Impl::Supersede(registry, *entry);
	}

	bool GpuTextures::Superseded(const void* a_owner)
	{
		return a_owner && static_cast<const Impl::Entry*>(a_owner)->superseded.load(std::memory_order_acquire);
	}

	const void* GpuTextures::ImportedWindow(const void* a_owner)
	{
		return a_owner ? static_cast<const Impl::Entry*>(a_owner)->window : nullptr;
	}

	std::uint32_t GpuTextures::ImportedIndex(const void* a_owner)
	{
		return a_owner ? static_cast<const Impl::Entry*>(a_owner)->index : kInvalid;
	}

	std::string GpuTextures::DescribeSuperseded() const
	{
		const auto registry = impl->registry.Load();
		if (!registry)
			return {};
		std::map<std::uint32_t, std::uint32_t> counts;
		std::uint32_t total = 0;
		std::map<std::string, std::uint32_t> windows;
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> shells;  // of the replaced windows, a few to name
		{
			std::scoped_lock lock(registry->mutex);
			for (const auto& weak : registry->oldWindows)
				if (const auto entry = weak.lock()) {
					++windows[SourceName(entry->sourceTag)];
					if (shells.size() < 8)
						shells.push_back(entry->view);
				}
		}
		std::string names;
		for (const auto& shell : shells) {
			std::string path;
			std::uint32_t resident = 0, wanted = 0;
			TextureStreaming::Describe(shell.get(), path, resident, wanted);
			names += std::format("\n    {}: {}", path, TextureStreaming::DescribeState(shell.get()));
		}
		std::scoped_lock lock(registry->mutex);
		for (const auto& [cookie, entries] : registry->byCookie) {
			for (const auto& weak : entries) {
				if (const auto entry = weak.lock(); entry && entry->superseded.load(std::memory_order_acquire)) {
					++counts[entry->sourceTag];
					++total;
				}
			}
		}
		std::string text = std::format("{} alive, by first requester's tag:", total);
		for (const auto& [tag, count] : counts)
			text += std::format(" {}={}", tag, count);
		text += "; streamed windows replaced and still held:";
		for (const auto& [name, count] : windows)
			text += std::format(" {} first asked for by {},", count, name);
		return text + names;
	}

	GpuTextures::ImportTimes GpuTextures::TakeImportTimes()
	{
		auto& counters = *impl->counters;
		std::scoped_lock lock(counters.timesLock);
		ImportTimes out;
		out.queuedMax = std::exchange(counters.queuedMax, 0.0f);
		out.answerMax = std::exchange(counters.answerMax, 0.0f);
		for (auto& [ms, text] : std::exchange(counters.slowest, {}))
			out.slowest.push_back(std::move(text));
		return out;
	}

	std::string GpuTextures::DescribeWaiting(std::size_t a_max) const
	{
		auto& importer = *impl->importer;
		static constexpr const char* kStages[] = { "waiting for its base window", "queued for the import lane", "being imported" };
		const auto now = std::chrono::steady_clock::now();
		std::array<std::size_t, 3> byStage{};
		std::string listed;
		std::size_t shown = 0;
		std::scoped_lock lock(importer.waitingLock);
		if (importer.waiting.empty())
			return "none";
		for (const auto& [serial, waiting] : importer.waiting) {
			const auto stage = static_cast<std::size_t>(waiting.stage);
			++byStage[stage];
			if (shown++ >= a_max)
				continue;
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - waiting.since).count();
			const std::string texture = waiting.path.empty() ? std::format("view {}", static_cast<const void*>(waiting.view)) : waiting.path;
			std::string window;
			if (const auto streamed = TextureStreaming::IdOf(waiting.view))
				window = std::format("; base ready {}, {}", TextureStreaming::BaseReady(waiting.view), (GpuTextures::sceneHooks.describeWindow ? GpuTextures::sceneHooks.describeWindow(streamed) : std::string("no scene gate")));
			listed += std::format("{}[{}] {} ({}) {} for {} ms{}", listed.empty() ? "" : "; ", serial, texture, SourceName(waiting.sourceTag), kStages[stage], ms, window);
		}
		// Where the import lane stands, and the queues ahead of the requests: the lane's own pool for queued ones, and the streaming
		// workers (the window builds) for those waiting for a base window.
		const auto lane = importer.lane->GetStats();
		const auto scheduler = ::RenderGraph::Frame::SharedExecutor().GetStatistics();
		const auto jobs = [&](org::async::TaskClass a_class) {
			const auto row = static_cast<std::size_t>(a_class.domain);
			return std::format("{} queued, {} running", row < scheduler.queued.size() ? scheduler.queued[row] : 0, row < scheduler.active.size() ? scheduler.active[row] : 0);
		};
		return std::format("{} requests ({} waiting for a base window, {} queued, {} being imported); import lane: {}, context {}, epochs {} asked {} drained, "
						   "{} passes; preparation jobs: {}; streaming jobs: {}; oldest: {}",
			importer.waiting.size(), byStage[0], byStage[1], byStage[2], lane.runnerActive ? "scheduled or running" : "idle",
			importer.published.Load() ? "published" : "not published", lane.requestedEpoch, lane.drainedEpoch, lane.drainPasses,
			jobs(::RenderGraph::Frame::Executor::Preparation), jobs(::RenderGraph::Frame::Executor::Streaming), listed);
	}

	GpuTextures::Stats GpuTextures::GetStats() const
	{
		auto result = stats;
		const auto& counters = *impl->counters;
		for (std::size_t i = 0; i < result.rejected.size(); ++i)
			result.rejected[i] = counters.rejected[i].load(std::memory_order_relaxed);
		result.unsupportedLayouts = counters.unsupportedLayouts.load(std::memory_order_relaxed);
		result.importedAsync = counters.importedAsync.load(std::memory_order_relaxed);
		result.requestsPending = impl->importer->requestsPending.load(std::memory_order_relaxed);
		result.requestsAnswered = impl->importer->requestsAnswered.load(std::memory_order_relaxed);
		if (const auto registry = impl->registry.Load()) {
			result.cached = registry->liveCount.load(std::memory_order_relaxed);
			result.superseded = registry->superseded.load(std::memory_order_relaxed);
			result.pinned = registry->pinned.load(std::memory_order_relaxed);
			std::scoped_lock lock(registry->mutex);
			result.registrySlots = static_cast<std::uint32_t>(registry->entries.size());
		}
		if (const auto cleanup = impl->cleanup.load(std::memory_order_acquire).lock())
			result.cleanupPending = cleanup->Pending();
		return result;
	}

	void GpuTextures::Clear()
	{
		++generation;
		impl->registry.Publish(nullptr);
		// Imports in flight settle into the old registry and counters, which their requests hold.
		impl->counters = std::make_shared<Impl::Counters>();
		impl->samplers.fill(kInvalid);
		impl->samplerBindings = {};
		impl->samplerFailed.fill(false);
		impl->nullIndex = kInvalid;
		impl->nullBinding = {};
		impl->nullBufferIndices.fill(kInvalid);
		impl->nullBufferBindings = {};
		stats = {};
	}

	namespace
	{
		[[maybe_unused]] const bool g_gpuTextureHolders = ::Snapshot::Holders::Register({ .name = "GpuTextures.Cached", .bound = ::Snapshot::Holders::Bound::Process,
			.side = ::Snapshot::Holders::Side::Any,
			.count = [] { return ::Snapshot::Holders::Count{ .items = GpuTextures::Get().GetStats().registrySlots }; },
			.limit = "a live entry dies with its object, a rejected view's slot with its view", .varies = "the views of the textures loaded now",
			.holds = "a texture view's import (weak), or a rejected view's slot keyed by its raw pointer" });
		[[maybe_unused]] const bool g_gpuTextureCleanupHolders = ::Snapshot::Holders::Register({ .name = "GpuTextures.CleanupPending", .bound = ::Snapshot::Holders::Bound::Frame,
			.side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = GpuTextures::Get().GetStats().cleanupPending }; },
			.holds = "an ORG resource in the cleanup queue, waiting for the GPU" });
	}
}
