#include "Snapshot/Holders.h"
// volk must come before every Vulkan header.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/ImageRegistry.h"
#include "Utils/Zones.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Textures/ImportRetry.h"

#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/PrivateData.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Textures/SideTextures.h"
#include "EnginePorts/Textures/SlotView.h"
#include "EnginePorts/Textures/TextureFeedback.h"
#include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "TextureStreaming/Policy.h"
#include "TextureStreaming/Streamer.h"
#include "Vram/GraphMemory.h"

#include <ORGModuleServices/Async/PublishedValue.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/BindingTable.h>
#include <Render/DescriptorHeap.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/DescriptorServiceAccess.h>
#include <Render/Runtime/IDescriptorService.h>
#include <Render/Runtime/ResourceCleanupQueue.h>
#include <Resources/BackedResource.h>
#include <Resources/Resource.h>
#include <Tracy/Tracy.hpp>
#include <rhi_helpers.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <vector>

namespace DCLF
{
	namespace SideTextures = RenderGraph::Engine::SideTextures;

	namespace
	{
		// Indexed by the shadow state's PSTextureAddressMode and PSTextureFilterMode. The engine's table is [6][5], and DCLF uses the first four rows.
		constexpr std::uint32_t kAddressModes = 4;
		constexpr std::uint32_t kFilterModes = 5;
		static_assert(kAddressModes * kFilterModes == GpuTextures::kEngineSamplerCount);
		// Alpha-tested foliage fills most of a shadow map, so each anisotropic sample costs there. Two keep nearly the coverage of the engine's full
		// anisotropy. Trilinear blurs the mask and darkens shadows under trees.
		constexpr UINT kShadowAlphaAnisotropy = 2;

		// 0 is the identity mapping.
		rhi::ComponentMapping MappingOf(const VkComponentMapping& a_components)
		{
			auto source = [](VkComponentSwizzle a_swizzle, std::uint32_t a_identity) -> std::uint32_t {
				if (a_swizzle == VK_COMPONENT_SWIZZLE_IDENTITY)
					return a_identity;
				if (a_swizzle >= VK_COMPONENT_SWIZZLE_R && a_swizzle <= VK_COMPONENT_SWIZZLE_A)
					return a_swizzle - VK_COMPONENT_SWIZZLE_R;
				return a_swizzle == VK_COMPONENT_SWIZZLE_ZERO ? 4 : 5;
			};
			const std::uint32_t r = source(a_components.r, 0), g = source(a_components.g, 1), b = source(a_components.b, 2), a = source(a_components.a, 3);
			if (r == 0 && g == 1 && b == 2 && a == 3)
				return 0;
			return r | (g << 3) | (b << 6) | (a << 9) | (1u << 12);
		}

		/** @brief Logged once per format. Nothing that reads such a view is drawn. */
		void NoteRefusedMapping(rhi::Format a_format, const char* a_why, const rhi::FormatSupport& a_support, VkFormat a_viewFormat, rhi::ComponentMapping a_viewSwizzle)
		{
			static std::mutex mutex;
			static std::set<rhi::Format> noted;
			std::lock_guard lock(mutex);
			if (noted.insert(a_format).second)
				logger::warn(
					"[DCLF] Game texture views of format {} refused ({}): BasicRHI stores it as {} (backend {}, swizzle {:X}), the D3D11 view's format is {}, swizzle {:X}; "
					"their draws are not drawn",
					static_cast<int>(a_format), a_why, static_cast<int>(a_support.storedAs), a_support.backendFormat, a_support.srvSwizzle, static_cast<int>(a_viewFormat), a_viewSwizzle);
		}

		/**
		 * @brief The swizzle to add on top of BasicRHI's own, usually none, since BasicRHI stores a format such as A8 the way the D3D11 device does.
		 * False when the two disagree.
		 */
		bool ViewMappingOf(const rhi::Device& a_device, rhi::Format a_format, const VkComponentMapping& a_viewComponents, VkFormat a_viewFormat,
			rhi::ComponentMapping& a_out)
		{
			rhi::FormatSupport support{};
			if (a_device.QueryFormatSupport(a_format, support) != rhi::Result::Ok) {
				NoteRefusedMapping(a_format, "no format support", support, a_viewFormat, 0);
				return false;
			}
			if (support.storedAs != rhi::Format::Unknown && a_viewFormat != VK_FORMAT_UNDEFINED && support.backendFormat != static_cast<std::uint32_t>(a_viewFormat)) {
				NoteRefusedMapping(a_format, "stored differently", support, a_viewFormat, 0);
				return false;
			}
			const rhi::ComponentMapping swizzle = MappingOf(a_viewComponents);
			if (swizzle == 0 || swizzle == support.srvSwizzle) {
				a_out = 0;
				return true;
			}
			if (support.srvSwizzle == 0) {
				a_out = swizzle;
				return true;
			}
			NoteRefusedMapping(a_format, "swizzles differ", support, a_viewFormat, swizzle);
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
		struct Entry;
		struct Importer;
		struct Work
		{
			std::uint32_t sourceTag = ~0u;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			Replies* replies = nullptr;
			std::uint64_t cookie = 0;
			std::uint64_t serial = 0;  // its entry in Importer::waiting
		};
		struct Registry
		{
			/**
			 * @brief A view's import. A failure is kept without holding the view, and lasts until what it failed for is there (Reopen). The view is
			 * tagged with the serial, so a new view at a freed address is not mistaken for it.
			 */
			struct Slot
			{
				std::weak_ptr<Entry> live;
				bool failed = false;
				ImportRetry retry = ImportRetry::Never;
				std::string why;
				std::uint64_t serial = 0;
				std::vector<Work> waiters;  // requests that wait for a failed import to be tried again. They keep the view alive
			};
			std::mutex mutex;
			ankerl::unordered_dense::map<ID3D11ShaderResourceView*, Slot> entries;
			std::atomic<std::uint32_t> liveCount{ 0 };
			std::uint64_t nextSerial = 0;
			// Imports of a graph texture's own image, by its ID, for FollowMovedTextures.
			ankerl::unordered_dense::map<std::uint64_t, std::vector<std::weak_ptr<Entry>>> byTexture;
			// Superseded views, oldest first, covering [logEnd - log.size(), logEnd).
			std::deque<ID3D11ShaderResourceView*> log;
			std::uint64_t logEnd = 0;
			// The views whose import had no room, oldest first. Each import let go of and each freed descriptor slot gives one another try.
			std::deque<ID3D11ShaderResourceView*> noRoom;
			std::atomic<std::uint64_t> letGo{ 0 };  // imports let go of so far
			std::weak_ptr<Importer> importer;
		};
		enum class State : std::uint8_t
		{
			Pending,
			Ready,
			Failed
		};
		/**
		 * @brief The first member of what holds an import's descriptor and memory, so it ends after them. Then an import that had no room is tried
		 * again.
		 */
		struct RoomNote
		{
			std::weak_ptr<Registry> registry;  // set once the import worked: a failed one gives no room back
			~RoomNote()
			{
				const auto owner = registry.lock();
				if (!owner)
					return;
				std::vector<Work> waiters;
				{
					std::scoped_lock lock(owner->mutex);
					owner->letGo.fetch_add(1, std::memory_order_relaxed);
					waiters = ReopenForRoom(*owner);
				}
				if (const auto to = owner->importer.lock())
					Requeue(*to, std::move(waiters));
			}
		};
		struct ImportedBacking
		{
			RoomNote room;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			rhi::ResourcePtr image;
			std::shared_ptr<const RenderGraph::Engine::Textures::Texture> engineTexture;
			// Set when the graph changes the image's layout, so the descriptor must read the graph's own image.
			std::shared_ptr<org::Resource> graphResource;
			// Keeps the memory the descriptor reads after a move, until the import's owners let go.
			std::shared_ptr<const org::BackingVersion> graphMemory;
		};
		struct Entry
		{
			RoomNote room;  // of a graph window's import, which has no backing
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			rhi::ResourcePtr image;
			org::OwnedDescriptorBinding binding;
			std::uint32_t index = kInvalid;
			ImportFailure failure = ImportFailure::None;
			ImportRetry retry = ImportRetry::Never;  // of a failed one
			std::string why;
			std::weak_ptr<Registry> registry;
			ID3D11ShaderResourceView* key = nullptr;
			ViewKind kind = ViewKind::Texture2D;
			std::uint64_t serial = 0;
			std::uint64_t textureId = 0;   // of the graph texture whose own image it reads
			const void* window = nullptr;  // an identity
			std::shared_ptr<const void> graphWindow;
			std::uint32_t sourceTag = ~0u;  // diagnostics
			std::weak_ptr<ImportedBacking> backing;
			// The importing thread owns the fields above until it stores state with release. Readers load state first.
			std::atomic<State> state{ State::Pending };
			std::atomic<bool> superseded{ false };  // under the registry's lock
			std::vector<Work> waiters;              // requests that met it while pending, under the registry's lock
			~Entry()
			{
				if (auto owner = registry.lock()) {
					if (binding || graphWindow)
						owner->liveCount.fetch_sub(1, std::memory_order_relaxed);
					std::scoped_lock lock(owner->mutex);
					if (const auto found = owner->entries.find(key); found != owner->entries.end() && found->second.serial == serial && !found->second.failed)
						owner->entries.erase(found);
					if (const auto byTexture = owner->byTexture.find(textureId); textureId && byTexture != owner->byTexture.end()) {
						std::erase_if(byTexture->second, [](const auto& a_entry) { return a_entry.expired(); });
						if (byTexture->second.empty())
							owner->byTexture.erase(byTexture);
					}
				}
			}
		};
		struct Counters
		{
			std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(ImportFailure::Count)> failedImports{};
			// Textures, each counted once until it is taken over.
			std::atomic<std::uint32_t> failedTextures{ 0 }, givenUpTextures{ 0 }, takenOverLater{ 0 };
			std::atomic<std::uint64_t> importedAsync{ 0 };
		};
		// Retained from the graph, not the epoch, so imports can run outside any epoch.
		struct ImportContext
		{
			std::shared_ptr<org::runtime::IDescriptorService> service;
			std::shared_ptr<org::runtime::ResourceCleanupQueue> cleanup;
			rhi::Device device;
			std::shared_ptr<const void> deviceOwner;
		};
		struct Published
		{
			ImportContext context;
			std::shared_ptr<Registry> registry;
			std::shared_ptr<Counters> counters;
			std::shared_ptr<const FixedBindings> fixed;  // never null
		};
		// Shared with the import lane, so the last owner only stops it and never waits.
		struct Importer
		{
			RenderGraph::Frame::EventQueue<Work, 1024> queue;
			// One drain at a time on the preparation pool. The blocking lane would keep a ready request behind hundreds of window builds that read
			// files. Never destroyed, since a drain may still be queued when the last owner goes.
			org::async::SerializedTaskPump* lane = nullptr;
			std::atomic<bool> stop{ false };
			// Requests from before a context was published. Only the drain touches them.
			std::vector<Work> parked;
			org::async::PublishedValue<const Published> published;
			std::atomic<std::uint32_t> slotsFreed{ 0 };  // descriptor slots that an import waited for and the next drain tries again with
			std::atomic<std::uint32_t> requestsPending{ 0 };
			std::atomic<std::uint64_t> requestsAnswered{ 0 };
			// Requests not answered yet, for DescribeWaiting. An entry goes before its request lets go of the view.
			enum class Stage : std::uint8_t
			{
				Gated,  // on its base window
				Queued,
				Importing,
				Failed  // until it is tried again
			};
			struct Waiting
			{
				ID3D11ShaderResourceView* view = nullptr;  // alive while the entry is
				std::uint32_t sourceTag = ~0u;
				Stage stage = Stage::Queued;
				std::chrono::steady_clock::time_point since;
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

			void Notify() { (void)lane->Notify(); }
			/** @brief Runs the lane's pass here, or leaves it to the pass that runs. For a worker of the lane's class. */
			void Run()
			{
				if (!lane->TryRunInline())
					Notify();
			}
		};
		enum class Found
		{
			Unknown,
			Ready,
			Pending,
			Failed,        // and tried again when its texture loads or its file is given up (NoteViewChanged)
			FailedNoRoom,  // and tried again when another import lets go (RoomNote) or a descriptor slot is freed (WakeOnFreedSlot)
			GivenUp
		};
		// Any thread that resolves imports inline, so these two are swapped atomically.
		org::async::PublishedValue<Registry> registry;
		std::shared_ptr<Counters> counters = std::make_shared<Counters>();
		std::shared_ptr<Importer> importer;
		std::atomic<std::weak_ptr<org::runtime::ResourceCleanupQueue>> cleanup;

		std::shared_ptr<Registry> RegistryOrMake(org::runtime::ResourceCleanupQueue& a_cleanup)
		{
			return registry.LoadOrPublish([&] {
				auto made = a_cleanup.Make<Registry>();
				made->importer = importer;
				return made;
			});
		}
		// All made at the first use after the engine's. Never replaced.
		org::async::PublishedValue<const EngineSamplers> samplers;
		/** @brief Null before the engine and the graph are up. Any thread. */
		std::shared_ptr<const EngineSamplers> Samplers();
		// By NullViewKind. Never replaced.
		std::array<org::async::PublishedValue<const org::OwnedDescriptorBinding>, static_cast<std::size_t>(org::runtime::NullViewKind::Count)> nullViews;
		/** @brief Its owner is no import, so Superseded and KindOf must not be asked about it. Any thread. */
		Binding Null(org::runtime::NullViewKind a_kind);

		~Impl()
		{
			if (importer) {
				importer->stop.store(true, std::memory_order_release);
				importer->Notify();
			}
		}

		// The epoch's service while one prepares, else the graph's.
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

		// Tags the view of a failed import with its FailedToken.
		static constexpr GUID kFailedTag = { 0x8b1e3f52, 0x6c0d, 0x4e2a, { 0x9a, 0x61, 0x3d, 0x5c, 0x2f, 0x7b, 0x4e, 0x10 } };
		// Set while a view is tagged under the registry lock: a token the tag replaces must not take the lock again.
		static inline thread_local bool t_tagging = false;
		/** @brief The private data of a view whose import failed. The view releases it when it dies, which erases the slot. */
		struct FailedToken
		{
			std::weak_ptr<Registry> registry;
			ID3D11ShaderResourceView* key = nullptr;  // an identity
			std::uint64_t serial = 0;
			// What was logged of the texture. Under the registry lock.
			bool givenUp = false, takenOver = false;

			~FailedToken()
			{
				const auto owner = t_tagging ? nullptr : registry.lock();
				if (!owner)
					return;
				std::scoped_lock lock(owner->mutex);
				if (const auto found = owner->entries.find(key); found != owner->entries.end() && found->second.failed && found->second.serial == serial)
					owner->entries.erase(found);
			}
		};
		/** @brief a_use gets the view's FailedToken, if it has one. a_view must be alive. */
		template <class Use>
		static void WithToken(ID3D11ShaderResourceView* a_view, Use&& a_use)
		{
			if (const auto token = Util::PrivateData<FailedToken>::Of(a_view, kFailedTag))
				a_use(token->value);
		}
		/**
		 * @brief Tags a failed import's view. Returns whether to log it: a texture's first failure, and the one that gives it up. Under the registry
		 * lock.
		 */
		static bool TagFailed(const Entry& a_entry, bool a_givenUp, Counters& a_counters)
		{
			bool known = false, knownGivenUp = false;
			WithToken(a_entry.view.get(), [&](const FailedToken& a_token) {
				known = !a_token.takenOver;
				knownGivenUp = known && a_token.givenUp;
			});
			t_tagging = true;
			Util::PrivateData<FailedToken>::Make(a_entry.registry, a_entry.key, a_entry.serial, a_givenUp || knownGivenUp)->Attach(a_entry.view.get(), kFailedTag);
			t_tagging = false;
			if (!known)
				a_counters.failedTextures.fetch_add(1, std::memory_order_relaxed);
			const bool giveUp = a_givenUp && !knownGivenUp;
			if (giveUp)
				a_counters.givenUpTextures.fetch_add(1, std::memory_order_relaxed);
			return !known || giveUp;
		}
		static bool Tagged(ID3D11ShaderResourceView* a_view, std::uint64_t a_serial)
		{
			bool same = false;
			WithToken(a_view, [&](const FailedToken& a_token) { same = a_token.serial == a_serial; });
			return same;
		}

		static constexpr std::size_t kRelocationLogEntries = std::size_t(1) << 14;

		/**
		 * @brief Takes the view out of the registry, so the next lookup imports it again. The entry's owners keep the old memory through its backing.
		 * Under the registry lock.
		 */
		static void Supersede(Registry& a_registry, Entry& a_entry)
		{
			if (a_entry.superseded.exchange(true, std::memory_order_acq_rel))
				return;
			if (const auto found = a_registry.entries.find(a_entry.key); found != a_registry.entries.end() && found->second.serial == a_entry.serial)
				a_registry.entries.erase(found);
			LogChanged(a_registry, a_entry.key);
		}

		/** @brief For RelocatedViews. Under the registry lock. */
		static void LogChanged(Registry& a_registry, ID3D11ShaderResourceView* a_key)
		{
			a_registry.log.push_back(a_key);
			++a_registry.logEnd;
			while (a_registry.log.size() > kRelocationLogEntries)
				a_registry.log.pop_front();
		}

		/**
		 * @brief Forgets a failure that may have passed, so the next lookup imports the view again, and tells who draws the empty texture. Returns
		 * the requests that waited, for Requeue. a_key is an identity. Under the registry lock.
		 */
		static std::vector<Work> Reopen(Registry& a_registry, ID3D11ShaderResourceView* a_key)
		{
			const auto found = a_registry.entries.find(a_key);
			if (found == a_registry.entries.end() || !found->second.failed || found->second.retry == ImportRetry::Never)
				return {};
			auto waiters = std::move(found->second.waiters);
			if (const auto live = found->second.live.lock())
				live->superseded.store(true, std::memory_order_release);
			a_registry.entries.erase(found);
			LogChanged(a_registry, a_key);
			return waiters;
		}

		/** @brief Reopens the views without room, oldest first, up to one that somebody waits for. Returns its requests, for Requeue. Under the registry lock. */
		static std::vector<Work> ReopenForRoom(Registry& a_registry)
		{
			std::vector<Work> waiters;
			while (waiters.empty() && !a_registry.noRoom.empty()) {
				auto* key = a_registry.noRoom.front();
				a_registry.noRoom.pop_front();
				waiters = Reopen(a_registry, key);
			}
			return waiters;
		}

		/**
		 * @brief After an import found the descriptor heap full: the next slot that anything frees gives a view without room another try. The heap
		 * calls from any thread, under any lock, so the lane does it. Outside the registry lock.
		 */
		static void WakeOnFreedSlot(const Registry& a_registry, org::runtime::IDescriptorService& a_service)
		{
			const auto wake = [weak = a_registry.importer] {
				if (const auto to = weak.lock()) {
					to->slotsFreed.fetch_add(1, std::memory_order_release);
					to->Notify();
				}
			};
			// Freed since the import failed.
			if (!a_service.WakeWhenSlotFreed(wake))
				wake();
		}

		/** @brief Outside the registry lock. */
		static void Requeue(Importer& a_importer, std::vector<Work> a_waiters)
		{
			if (a_waiters.empty())
				return;
			for (auto& work : a_waiters) {
				a_importer.Enter(work.serial, Importer::Stage::Queued);
				a_importer.queue.Push(std::move(work));
			}
			a_importer.Notify();
		}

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

		/** @brief After a relocation commit. When not a_complete, every import is checked. */
		static void FollowMovedTextures(Registry& a_registry, std::span<const std::uint64_t> a_ids, bool a_complete)
		{
			// Entries locked here may be the last references: they end after the lock.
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

		/** @brief Lists the import of a graph texture for FollowMovedTextures. Under the registry lock. */
		static void Register(Registry& a_registry, const std::shared_ptr<Entry>& a_entry)
		{
			if (!a_entry->textureId)
				return;
			// Listed first: a move before this is seen here, and a later one finds the entry.
			a_registry.byTexture[a_entry->textureId].push_back(a_entry);
			if (GraphTextureMoved(*a_entry))
				Supersede(a_registry, *a_entry);
		}

		static Found Find(Registry& a_registry, ID3D11ShaderResourceView* a_view, Binding& a_binding)
		{
			const auto found = a_registry.entries.find(a_view);
			if (found == a_registry.entries.end())
				return Found::Unknown;
			auto& slot = found->second;
			const auto failed = [&] {
				a_binding = { kInvalid, {} };
				if (FailedImportAnswer(slot.retry, TextureStreaming::TriesAgain(a_view)) == Util::Answer::Never)
					return Found::GivenUp;
				return slot.retry == ImportRetry::Room ? Found::FailedNoRoom : Found::Failed;
			};
			if (auto live = slot.live.lock()) {
				switch (live->state.load(std::memory_order_acquire)) {
				case State::Failed:
					if (slot.failed)
						return failed();
					// Its importer has yet to enter the failure here, and then sends on who waits.
					[[fallthrough]];
				case State::Pending:
					a_binding.index = kInvalid;
					a_binding.owner = std::move(live);
					a_binding.pending = true;
					return Found::Pending;
				case State::Ready:
					a_binding.index = live->index;
					a_binding.owner = live->index == kInvalid ? std::shared_ptr<const void>{} : std::move(live);
					return Found::Ready;
				}
			}
			if (slot.failed) {
				if (Tagged(a_view, slot.serial))
					return failed();
				// Another view at a released one's address.
				a_registry.entries.erase(found);
			}
			return Found::Unknown;
		}

		static void NoteImported([[maybe_unused]] std::uint32_t a_sourceTag)
		{
			TracyPlot("CS.DCLF.Texture.ImportSource", static_cast<std::int64_t>(a_sourceTag));
		}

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
			return { name.empty() ? std::format("unnamed texture, view {}", static_cast<const void*>(a_view)) : std::move(name), std::move(shape) };
		}

		static std::string Describe(const NativeImageInfo& a_image)
		{
			return std::format("image {:#x}, Vulkan format {} viewed as {}, {}x{}x{}, {} mips, {} layers, usage {:#x}, flags {:#x}, layout {}",
				reinterpret_cast<std::uintptr_t>(a_image.image), static_cast<int>(a_image.format), static_cast<int>(a_image.viewFormat), a_image.extent.width,
				a_image.extent.height, a_image.extent.depth, a_image.mipLevels, a_image.arrayLayers, static_cast<std::uint32_t>(a_image.usage),
				static_cast<std::uint32_t>(a_image.flags), static_cast<int>(a_image.layout));
		}

		/**
		 * @brief Makes the entry's descriptor of a_image, which a_backing keeps. The descriptor service does not return an error, so after a failure
		 * the same view is made in a spare slot. When that works the service is asked once more. False when there is still none, with why in
		 * a_error: then only a lack of memory, or an error that did not repeat, is worth another try later (Entry::retry).
		 */
		static bool MakeDescriptor(Entry& a_entry, const ImportContext& a_context, const rhi::Resource& a_image, const std::shared_ptr<ImportedBacking>& a_backing,
			const rhi::SrvDesc& a_srv, std::string& a_error)
		{
			const auto make = [&] {
				a_entry.binding = a_context.service->CreateOwnedShaderResourceView(a_context.deviceOwner, a_image, a_backing, a_srv);
				return static_cast<bool>(a_entry.binding);
			};
			if (make())
				return true;
			const auto result = TryDescriptor(a_context, a_image, a_srv, a_error);
			if (result == rhi::Result::Ok && make())
				return true;
			if (result == rhi::Result::Ok || result == rhi::Result::OutOfMemory)
				a_entry.retry = ImportRetry::Room;
			return false;
		}

		static rhi::Result TryDescriptor(const ImportContext& a_context, const rhi::Resource& a_image, const rhi::SrvDesc& a_srv, std::string& a_error)
		{
			const auto slot = a_context.service->AllocateDescriptorSlot(rhi::DescriptorHeapType::CbvSrvUav, true);
			auto device = a_context.device;
			const auto result = device.CreateShaderResourceView(slot, a_image.GetHandle(), a_srv);
			a_context.service->RetireDescriptorSlot(slot);
			a_error = std::format("{}; the view: format {}, dimension {}, from mip {}, {} mips, swizzle {:#x}",
				result == rhi::Result::Ok ? std::string("it worked in another slot") : std::format("error {} ({})", magic_enum::enum_name(result), static_cast<std::uint32_t>(result)),
				static_cast<int>(a_srv.formatOverride), magic_enum::enum_name(a_srv.dimension), a_srv.dimension == rhi::SrvDim::Texture2D ? a_srv.tex2D.mostDetailedMip : 0,
				a_srv.dimension == rhi::SrvDim::Texture2D ? a_srv.tex2D.mipLevels : 0, static_cast<std::uint32_t>(a_srv.componentMapping));
			return result;
		}

		/** @brief Records why, with the streaming and video memory state now: a failure can last, and its draw may be reported much later. */
		static ImportFailure FailImport(Entry& a_entry, ImportFailure a_failure, std::string a_why)
		{
			if (const auto streamed = TextureStreaming::DescribeState(a_entry.view.get()); !streamed.empty())
				a_why += std::format("; {}", streamed);
			else
				a_why += "; not streamed";
			if (const auto memory = Vram::GraphMemory::ReadHeaps().local; memory.valid)
				a_why += std::format("; video memory {} of {} MB", memory.usage >> 20, memory.budget >> 20);
			a_entry.why = std::move(a_why);
			return a_failure;
		}

		/** @brief Once when a texture fails, and once when it is given up (TagFailed). */
		static void LogFailure(const Entry& a_entry, bool a_givenUp)
		{
			static constexpr std::uint32_t kLogged = 512;
			static std::atomic<std::uint32_t> s_logged{ 0 };
			const auto count = s_logged.fetch_add(1, std::memory_order_relaxed);
			if (count >= kLogged)
				return;
			const auto texture = Describe(a_entry.view.get());
			const char* next = "It is tried again, and the objects that need it are not drawn until it works";
			if (a_givenUp && a_entry.retry == ImportRetry::Never)
				next = "It is given up: materials read the empty texture instead";
			else if (a_givenUp)
				next = "It is given up for now: materials read the empty texture until its contents can be read after all";
			spdlog::log(a_givenUp ? spdlog::level::err : spdlog::level::warn,
				"[DCLF] FAILURE: the game loaded texture '{}' ({}), but it could not be taken over ({}): {}. {}. Asked for by {}.{}",
				texture.name, texture.shape, magic_enum::enum_name(a_entry.failure), a_entry.why, next, SourceName(a_entry.sourceTag),
				count + 1 == kLogged ? " Further such failures are only counted." : "");
		}

		static ImportFailure ImportEngineTexture(Entry& a_entry, std::shared_ptr<const RenderGraph::Engine::Textures::Texture> a_texture,
			const D3D11_SHADER_RESOURCE_VIEW_DESC& a_view, const ImportContext& a_context, std::uint32_t a_sourceTag)
		{
			rhi::SrvDesc srv{};
			if (!DescribeView(a_view, srv))
				return FailImport(a_entry, ImportFailure::View, "this kind of view is not supported");
			const VkComponentMapping components{ static_cast<VkComponentSwizzle>(a_texture->components[0]), static_cast<VkComponentSwizzle>(a_texture->components[1]),
				static_cast<VkComponentSwizzle>(a_texture->components[2]), static_cast<VkComponentSwizzle>(a_texture->components[3]) };
			if (!ViewMappingOf(a_context.device, srv.formatOverride, components, VK_FORMAT_UNDEFINED, srv.componentMapping))
				return FailImport(a_entry, ImportFailure::View, "BasicRHI cannot read its format the way the engine does");
			// Both from one capture: a commit may move the texture on another thread at any point here.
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
				if (std::string error; !MakeDescriptor(a_entry, a_context, image, backing, srv, error))
					return FailImport(a_entry, ImportFailure::View, std::format("the descriptor of its render graph texture could not be created: {}", error));
			}
			a_entry.index = a_entry.binding.Index();
			NoteImported(a_sourceTag);
			return ImportFailure::None;
		}

		/** @brief A view that another plugin made on a_source, a texture of the game. The plugin's view is on a mirror, so the game's own is read. */
		static ImportFailure ImportPluginView(Entry& a_entry, ID3D11Texture2D& a_source, const ImportContext& a_context, std::uint32_t a_sourceTag)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			a_entry.view->GetDesc(&view);
			const auto slot = RenderGraph::Engine::Textures::SlotViewOf(view);
			// A 2D or cube view can't start at a later slice.
			if (!slot || slot->firstSlice)
				return FailImport(a_entry, ImportFailure::View, "another plugin made this view of a game texture, and it shows a slice that no 2D or cube view can start at");
			auto texture = RenderGraph::Engine::Textures::Find(a_source);
			if (!texture)
				return FailImport(a_entry, ImportFailure::NotImage,
					"another plugin made this view of a texture the game draws into, whose reads the render graph would have to know in advance");
			return ImportEngineTexture(a_entry, std::move(texture), slot->desc, a_context, a_sourceTag);
		}

		// The entry is the caller's until Settle.
		static ImportFailure Import(Entry& a_entry, const ImportContext& a_context, std::uint32_t a_sourceTag)
		{
			a_entry.sourceTag = a_sourceTag;
			if (auto engine = RenderGraph::Engine::Textures::Find(a_entry.view.get())) {
				D3D11_SHADER_RESOURCE_VIEW_DESC view{};
				a_entry.view->GetDesc(&view);
				return ImportEngineTexture(a_entry, std::move(engine), view, a_context, a_sourceTag);
			}
			if (const auto source = RenderGraph::Engine::Tripwire::ForeignDraws::EngineMirrors::EngineTextureOf(a_entry.view.get()))
				return ImportPluginView(a_entry, *source, a_context, a_sourceTag);
			if (SideTextures::Follow(a_entry.view.get())) {
				auto copy = SideTextures::Current(a_entry.view.get());
				if (!copy) {
					a_entry.retry = ImportRetry::Contents;
					return FailImport(a_entry, ImportFailure::NotImage, "another plugin made it, and it could not be copied; the plugin's next write to it tries again");
				}
				a_entry.window = copy.get();
				const auto view = copy->srv;
				return ImportEngineTexture(a_entry, std::move(copy), view, a_context, a_sourceTag);
			}
			// A streamed shell has no storage, so its window is read.
			if (auto streamed = TextureStreaming::CurrentWindow(a_entry.view.get()); streamed.owner) {
				a_entry.window = streamed.owner.get();
				a_entry.index = streamed.index;
				a_entry.graphWindow = std::move(streamed.owner);
				NoteImported(a_sourceTag);
				return ImportFailure::None;
			}
			if (TextureStreaming::IdOf(a_entry.view.get())) {
				a_entry.retry = ImportRetry::Contents;  // also for a file that counts as broken: its window may come much later
				return FailImport(a_entry, ImportFailure::NotImage, "no part of its file could be loaded");
			}
			auto* view = RenderGraph::Engine::Tripwire::Unwrap(a_entry.view.get());
			D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
			view->GetDesc(&viewDesc);
			rhi::SrvDesc srv{};
			if (!DescribeView(viewDesc, srv))
				return FailImport(a_entry, ImportFailure::View,
					std::format("its view's format {} or dimension {} is not supported", static_cast<int>(viewDesc.Format), static_cast<int>(viewDesc.ViewDimension)));

			NativeResourceInfo info{};
			std::shared_ptr<org::Resource> graphResource;
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.DescribeResource");
				if (!RenderGraph::Engine::Native::DescribeResource(view, info))
					return FailImport(a_entry, ImportFailure::NotImage,
						std::format("native could not describe its view: {}", RenderGraph::Engine::Native::WhyNotDescribed(view)));
				if (info.kind != NativeResourceKind::Image)
					return FailImport(a_entry, ImportFailure::NotImage, std::format("its view is an image's but its GPU resource is kind {}", static_cast<int>(info.kind)));
			}
			const auto& image = info.image;
			// The descriptor names the layout the image rests in. The graph never moves these images.
			if (!RenderGraph::HomeLayoutOf(image.layout))
				RenderGraph::Fatal("Texture import", std::format("the image of '{}' rests in Vulkan layout {}, and native keeps its images in GENERAL or SHADER_READ_ONLY",
														 Describe(a_entry.view.get()).name, static_cast<int>(image.layout)));

			// Aftermath reports Vulkan object names at a fault.
			const auto importName = std::format("DCLF texture image {:#x} SRV {:#x}",
				reinterpret_cast<std::uintptr_t>(image.image), reinterpret_cast<std::uintptr_t>(view));
			// A raw import of a GENERAL image names GENERAL, but the graph reads it in a read-only layout, so the graph's own image is viewed.
			if (image.layout == VK_IMAGE_LAYOUT_GENERAL)
				if (auto entry = RenderGraph::ImageRegistry::Find(reinterpret_cast<std::uint64_t>(image.image));
					entry && entry->resource && !entry->resource->CommonLayoutOnly())
					graphResource = std::move(entry->resource);
			if (!graphResource) {
				DCLF_ZONE("CS.DCLF.Texture.Import.WrapImage");
				a_entry.image = RenderGraph::ImportRawImage(a_context.device, image, importName.c_str());
				if (!a_entry.image)
					return FailImport(a_entry, ImportFailure::Import, std::format("BasicRHI could not import its image ({})", Describe(image)));
			}

			if (!ViewMappingOf(a_context.device, srv.formatOverride, image.components, image.viewFormat, srv.componentMapping))
				return FailImport(a_entry, ImportFailure::View, std::format("BasicRHI and the D3D11 device store its format differently ({})", Describe(image)));
			auto backing = a_context.cleanup->Make<ImportedBacking>();
			backing->view.copy_from(view);
			backing->image = std::move(a_entry.image);
			if (graphResource) {
				backing->graphMemory = org::CaptureBackingVersion(*graphResource);
				if (backing->graphMemory)
					a_entry.textureId = graphResource->GetGlobalResourceID();
			}
			backing->graphResource = std::move(graphResource);
			a_entry.backing = backing;
			const rhi::Resource viewed = backing->graphMemory   ? backing->graphMemory->allocation.resource :
			                             backing->graphResource ? backing->graphResource->GetAPIResource() :
			                                                      backing->image.Get();
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.CreateView");
				if (std::string error; !MakeDescriptor(a_entry, a_context, viewed, backing, srv, error))
					return FailImport(a_entry, ImportFailure::View,
						std::format("its descriptor could not be created: {}; {}", error, Describe(image)));
			}
			a_entry.index = a_entry.binding.Index();
			NoteImported(a_sourceTag);
			return ImportFailure::None;
		}

		static void Settle(Entry& a_entry, ImportFailure a_failure, Counters& a_counters)
		{
			a_entry.failure = a_failure;
			if (a_failure != ImportFailure::None) {
				a_counters.failedImports[static_cast<std::size_t>(a_failure)].fetch_add(1, std::memory_order_relaxed);
			} else if (auto owner = a_entry.registry.lock()) {
				owner->liveCount.fetch_add(1, std::memory_order_relaxed);
				if (a_entry.graphWindow)
					a_entry.room.registry = owner;
				else if (const auto backing = a_entry.backing.lock())
					backing->room.registry = owner;
			}
			a_entry.state.store(a_failure == ImportFailure::None ? State::Ready : State::Failed, std::memory_order_release);
		}

		/**
		 * @brief The failed import of a given up view, for its holders to own. It keeps the view, and is superseded when the view loads after all.
		 * Under the registry lock.
		 */
		static std::shared_ptr<Entry> GivenUpEntry(const std::shared_ptr<Registry>& a_registry, const ImportContext& a_context, ID3D11ShaderResourceView* a_view)
		{
			auto& slot = a_registry->entries.find(a_view)->second;
			if (auto live = slot.live.lock())
				return live;
			auto entry = MakeEntry(a_registry, a_context, a_view);
			entry->serial = slot.serial;
			entry->state.store(State::Failed, std::memory_order_release);
			slot.live = entry;
			return entry;
		}

		/** @brief The empty texture of the view's kind, owned by its failed import. kInvalid for a kind that no material reads. */
		static Binding EmptyBinding(const std::shared_ptr<Entry>& a_entry, const FixedBindings& a_fixed)
		{
			if (a_entry->kind == ViewKind::Cube)
				return { a_fixed.nullCube.index, a_entry };
			return { a_entry->kind == ViewKind::Texture2D ? a_fixed.null.index : kInvalid, a_entry };
		}

		static void Answered(Importer& a_importer, std::uint64_t a_serial, Replies& a_replies, ID3D11ShaderResourceView* a_view, std::uint64_t a_cookie,
			Binding a_binding, Util::Answer a_answer = Util::Answer::Ready)
		{
			{
				std::scoped_lock lock(a_importer.waitingLock);
				a_importer.waiting.erase(a_serial);
			}
			a_replies.Push(Reply{ .view = a_view, .cookie = a_cookie, .binding = std::move(a_binding), .answer = a_answer });
			a_importer.requestsPending.fetch_sub(1, std::memory_order_relaxed);
			a_importer.requestsAnswered.fetch_add(1, std::memory_order_relaxed);
		}

		/** @brief What a_view's import would read now, as an identity, or null. */
		static const void* WindowOf(ID3D11ShaderResourceView* a_view)
		{
			if (const auto copy = SideTextures::Current(a_view))
				return copy.get();
			return TextureStreaming::CurrentWindow(a_view).owner.get();
		}

		static bool HasWindow(ID3D11ShaderResourceView* a_view) { return WindowOf(a_view) != nullptr; }

		static ViewKind KindOfView(ID3D11ShaderResourceView& a_view)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			a_view.GetDesc(&desc);
			// Another plugin's: its import reads one slice or cube.
			if (RenderGraph::Engine::Native::Active() && !RenderGraph::Engine::Tripwire::IsHandle(&a_view))
				if (const auto slot = RenderGraph::Engine::Textures::SlotViewOf(desc))
					desc = slot->desc;
			switch (desc.ViewDimension) {
			case D3D11_SRV_DIMENSION_TEXTURECUBE:
				return ViewKind::Cube;
			case D3D11_SRV_DIMENSION_TEXTURE3D:
				return ViewKind::Texture3D;
			case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
			case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
				return ViewKind::Texture2DArray;
			case D3D11_SRV_DIMENSION_BUFFER:
			case D3D11_SRV_DIMENSION_BUFFEREX:
				return ViewKind::Buffer;
			default:
				return ViewKind::Texture2D;
			}
		}

		/** @brief Outside the registry's lookups. Under the registry lock. */
		static std::shared_ptr<Entry> MakeEntry(const std::shared_ptr<Registry>& a_registry, const ImportContext& a_context, ID3D11ShaderResourceView* a_view)
		{
			auto entry = a_context.cleanup->Make<Entry>();
			entry->view.copy_from(a_view);  // so its address is not reused
			entry->registry = a_registry;
			entry->key = a_view;
			entry->kind = KindOfView(*a_view);
			entry->serial = ++a_registry->nextSerial;
			return entry;
		}

		/**
		 * @brief Puts a pending entry in the registry, so whoever asks from here on waits for this import. The caller passes it to ImportAndRegister.
		 * Under the registry lock.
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

		/** @brief The one way a view is imported, on the lane and inline. Requests that met the pending entry go back in the lane's queue. */
		static ImportFailure ImportAndRegister(Importer& a_importer, Registry& a_registry, const ImportContext& a_context, Counters& a_counters,
			const std::shared_ptr<Entry>& a_entry, std::uint32_t a_sourceTag)
		{
			const auto letGo = a_registry.letGo.load(std::memory_order_acquire);
			bool heapFull = false, waitsForRoom = false;
			ImportFailure failure = ImportFailure::Import;
			try {
				failure = Import(*a_entry, a_context, a_sourceTag);
			} catch (const std::exception& e) {
				// A full descriptor heap, or no memory. Both come back as other imports go.
				heapFull = dynamic_cast<const org::DescriptorHeapFull*>(&e) != nullptr;
				a_entry->retry = ImportRetry::Room;
				failure = FailImport(*a_entry, ImportFailure::Import, std::format("importing it failed: {}", e.what()));
			}
			Settle(*a_entry, failure, a_counters);
			const bool failed = failure != ImportFailure::None;
			const bool givenUp = failed && FailedImportAnswer(a_entry->retry, TextureStreaming::TriesAgain(a_entry->key)) == Util::Answer::Never;
			bool log = false;
			std::vector<Work> waiters;
			{
				DCLF_ZONE("CS.DCLF.Texture.Import.Register");
				std::scoped_lock lock(a_registry.mutex);
				if (failed) {
					const auto found = a_registry.entries.find(a_entry->key);
					const bool listed = found != a_registry.entries.end();
					// Not over the tag of a newer import.
					if (!listed || found->second.serial == a_entry->serial)
						log = TagFailed(*a_entry, givenUp, a_counters);
					if (listed && found->second.serial == a_entry->serial) {
						auto& slot = found->second;
						slot.failed = true;
						slot.retry = a_entry->retry;
						slot.why = a_entry->why;
						// What it failed for came since the import, when there was nothing to reopen.
						const bool room = a_entry->retry == ImportRetry::Room;
						if (room ? a_registry.letGo.load(std::memory_order_relaxed) != letGo : a_entry->retry == ImportRetry::Contents && HasWindow(a_entry->key))
							waiters = Reopen(a_registry, a_entry->key);
						else if (room) {
							a_registry.noRoom.push_back(a_entry->key);
							waitsForRoom = true;
						}
					}
				} else {
					WithToken(a_entry->key, [&](FailedToken& a_token) { log = !std::exchange(a_token.takenOver, true); });
					Register(a_registry, a_entry);
					// The window changed since the import, when no listener could supersede the entry.
					if (a_entry->window && WindowOf(a_entry->key) != a_entry->window)
						Supersede(a_registry, *a_entry);
				}
				std::ranges::move(a_entry->waiters, std::back_inserter(waiters));
				a_entry->waiters.clear();
			}
			if (log && failed) {
				LogFailure(*a_entry, givenUp);
			} else if (log) {
				a_counters.takenOverLater.fetch_add(1, std::memory_order_relaxed);
				const auto texture = Describe(a_entry->key);
				logger::info("[DCLF] the game's texture '{}' ({}), which had failed, is taken over after all", texture.name, texture.shape);
			}
			Requeue(a_importer, std::move(waiters));
			if (heapFull && waitsForRoom)
				WakeOnFreedSlot(a_registry, *a_context.service);
			return failure;
		}

		static void Answer(Importer& a_importer, Work& a_work, const Published& a_published)
		{
			DCLF_ZONE("CS.DCLF.Texture.Answer");
			a_importer.Enter(a_work.serial, Importer::Stage::Importing);
			auto* key = a_work.view.get();
			if (!key) {
				Answered(a_importer, a_work.serial, *a_work.replies, nullptr, a_work.cookie, a_published.fixed->null);
				return;
			}
			auto& table = *a_published.registry;
			Binding binding{ kInvalid, {} };
			std::shared_ptr<Entry> entry;
			auto found = Found::Unknown;
			{
				std::scoped_lock lock(table.mutex);
				found = Find(table, key, binding);
				if (found == Found::Pending) {
					// A resolving thread is importing it. It puts the request back when done.
					if (const auto importing = table.entries.find(key)->second.live.lock()) {
						a_importer.Enter(a_work.serial, Importer::Stage::Queued);
						importing->waiters.push_back(std::move(a_work));
						return;
					}
				}
				if (found == Found::Failed || found == Found::FailedNoRoom) {
					// Answered once it loads or is given up. Reopen puts the request back.
					a_importer.Enter(a_work.serial, Importer::Stage::Failed);
					table.entries.find(key)->second.waiters.push_back(std::move(a_work));
					return;
				}
				if (found == Found::Unknown)
					entry = Begin(a_published.registry, a_published.context, key);
				else if (found == Found::GivenUp)
					entry = GivenUpEntry(a_published.registry, a_published.context, key);
			}
			if (found == Found::Unknown) {
				if (ImportAndRegister(a_importer, table, a_published.context, *a_published.counters, entry, a_work.sourceTag) == ImportFailure::None) {
					a_published.counters->importedAsync.fetch_add(1, std::memory_order_relaxed);
					binding = { entry->index, entry };
				} else if (entry->retry != ImportRetry::Never) {
					// Looked up again: it waits with the failure, or is told that it is given up.
					std::vector<Work> again;
					again.push_back(std::move(a_work));
					Requeue(a_importer, std::move(again));
					return;
				}
			}
			const bool never = binding.index == kInvalid;
			if (never && entry)
				binding = EmptyBinding(entry, *a_published.fixed);
			Answered(a_importer, a_work.serial, *a_work.replies, key, a_work.cookie, std::move(binding), never ? Util::Answer::Never : Util::Answer::Ready);
		}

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
			if (const auto registry = published ? published->registry : nullptr)
				for (auto freed = a_importer.slotsFreed.exchange(0, std::memory_order_acq_rel); freed; --freed) {
					std::vector<Work> waiters;
					{
						std::scoped_lock lock(registry->mutex);
						waiters = ReopenForRoom(*registry);
					}
					Requeue(a_importer, std::move(waiters));
				}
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

	GpuTextures::GpuTextures() :
		impl(std::make_unique<Impl>())
	{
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
		// Highest first: a tag is its source's first value plus an offset.
		static constexpr std::pair<Source, const char*> kSources[] = { { Source::DeferredComposite, "deferred composite" },
			{ Source::VolumetricClouds, "volumetric clouds" }, { Source::PhysicalSky, "physical sky" }, { Source::CloudMaps, "cloud maps" },
			{ Source::Scaleform, "Scaleform" }, { Source::ImGui, "ImGui" },
			{ Source::ShadowDiffuse, "shadow diffuse" }, { Source::FamilyHeader, "family header" },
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
		// An import without a window fails.
		if (a_view && !TextureStreaming::BaseReady(a_view)) {
			TextureStreaming::RequestBase(a_view);
			return Util::Resolved<Binding>::Pending(Util::Wake::WindowInstalled, "it is streaming in");
		}
		return Resolve(a_view, a_sourceTag, a_where, false);
	}

	Util::Resolved<GpuTextures::Binding> GpuTextures::Resolve(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where, bool a_pinFull)
	{
		if (!a_view)
			return Util::Resolved<Binding>::Empty();
		// A frame's resolves mostly repeat, so a ready binding is kept for the frame. It is held weakly: a worker may not resolve again for a long
		// time, and would keep replaced textures. A live import holds its view, so the address names no other texture. Entries are per call site
		// for the undeclared access check.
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
		const std::uint64_t frame = ::RenderGraph::Frame::Driver::Current().frame;
		if (t_cacheFrame != frame) {
			t_frameCache.clear();
			t_cacheFrame = frame;
		}
		for (const auto& entry : t_frameCache)
			if (entry.view == a_view && entry.line == a_where.line() && entry.file == a_where.file_name() && entry.pinFull == a_pinFull)
				if (auto owner = entry.owner.lock(); owner && !Superseded(owner.get()))
					return Util::Resolved<Binding>::Ready({ entry.index, std::move(owner) });
		DCLF_ZONE("CS.DCLF.Texture.ResolveBinding");
		// Shows who resolves, as "Grass/GrassTables.cpp" and the line. Not formatted, since this runs a few dozen times a frame.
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
			if (a_binding.index != kInvalid && a_binding.owner && !a_binding.pending && t_frameCache.size() < 256)
				t_frameCache.push_back({ a_view, a_where.file_name(), a_where.line(), a_pinFull, a_binding.index, a_binding.owner });
			return a_binding;
		};
		// A second import means no pass declared what the index reads.
		if (RenderGraph::UndeclaredAccess::On())
			RenderGraph::UndeclaredAccess::NoteView(a_view, SourceName(a_sourceTag), a_where);
		// ResolveBinding's holders do not follow a new window, so they wait for the full one.
		if (a_pinFull && !TextureStreaming::PinFull(a_view, a_where.file_name()))
			return Util::Resolved<Binding>::Pending(Util::Wake::WindowInstalled, "it is still loading at full size");
		using Result = Util::Resolved<Binding>;
		static constexpr const char* kFailedLoad = "its load failed and is tried again";
		static constexpr const char* kNoRoom = "its import failed for want of room and is tried again";
		static constexpr const char* kGivenUp = "its import failed and is given up";
		// False for a view the registry does not know.
		const auto known = [&](Impl::Found a_found, const Binding& a_binding, Result& a_out) {
			switch (a_found) {
			case Impl::Found::Unknown:
				return false;
			case Impl::Found::Pending:
				a_out = Result::Pending(Util::Wake::ImportAnswered, "it is still being imported");
				return true;
			case Impl::Found::Failed:
				a_out = Result::Failed(Util::Wake::WindowInstalled, kFailedLoad);
				return true;
			case Impl::Found::FailedNoRoom:
				a_out = Result::Failed(Util::Wake::RoomLetGo, kNoRoom);
				return true;
			case Impl::Found::GivenUp:
				a_out = Result::Never(kGivenUp);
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
			if (known(impl->Find(*registry, a_view, binding), binding, answer))
				return answer;
		}
		if (SideTextures::Waiting(a_view))
			return Result::Pending(Util::Wake::CopyMade, "another plugin made it, and its copy is not there yet");
		// Not cached as a failure.
		Impl::ImportContext context;
		if (!Impl::MakeContext(context))
			return Result::Pending(Util::Wake::ContextPublished, "the render graph's host or services are not there yet");
		{
			DCLF_ZONE("CS.DCLF.Texture.Import");
			impl->cleanup.store(context.cleanup, std::memory_order_release);
			if (!registry)
				registry = impl->RegistryOrMake(*context.cleanup);
			std::shared_ptr<Impl::Entry> entry;
			{
				Binding binding;
				std::scoped_lock lock(registry->mutex);
				if (known(impl->Find(*registry, a_view, binding), binding, answer))
					return answer;
				entry = Impl::Begin(registry, context, a_view);
			}
			if (Impl::ImportAndRegister(*impl->importer, *registry, context, *impl->counters, entry, a_sourceTag) != ImportFailure::None) {
				if (FailedImportAnswer(entry->retry, TextureStreaming::TriesAgain(a_view)) == Util::Answer::Never)
					return Result::Never(kGivenUp);
				return entry->retry == ImportRetry::Room ? Result::Failed(Util::Wake::RoomLetGo, kNoRoom) : Result::Failed(Util::Wake::WindowInstalled, kFailedLoad);
			}
			return entry->index == kInvalid ? Result::Never("its import succeeded but gave no descriptor index") : Result::Ready(keep({ entry->index, entry }));
		}
	}

	GpuTextures::Binding GpuTextures::OfKind(Binding a_import, ViewKind a_kind)
	{
		return !a_import.owner || KindOf(a_import.owner.get()) == a_kind ? std::move(a_import) : Binding{ .index = NullIndex(a_kind) };
	}

	Util::Resolved<GpuTextures::Binding> GpuTextures::OrNull(Util::Resolved<Binding> a_resolved, ViewKind a_kind)
	{
		if (a_resolved.State().Waits())
			return a_resolved;
		Binding binding;
		if (a_resolved.Take(binding).Ready())
			return Util::Resolved<Binding>::Ready(OfKind(std::move(binding), a_kind));
		return Util::Resolved<Binding>::Ready({ .index = NullIndex(a_kind) });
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
				if (const auto found = registry->entries.find(a_view); found != registry->entries.end() && found->second.failed && !found->second.why.empty())
					why = found->second.why;
			}
		}
		if (OnItsWay(a_outcome))
			why += " (a later batch takes it)";
		return std::format("'{}' in slot t{} ({}): {}", texture.name, a_slot, texture.shape, why);
	}

	void GpuTextures::Request(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, Replies& a_replies, std::uint64_t a_cookie)
	{
		Impl::Work work;
		work.view.copy_from(a_view);
		work.sourceTag = a_sourceTag;
		work.replies = &a_replies;
		work.cookie = a_cookie;
		auto& importer = *impl->importer;
		importer.requestsPending.fetch_add(1, std::memory_order_relaxed);
		const auto streamed = TextureStreaming::IdOf(a_view);
		const bool gate = streamed && !TextureStreaming::BaseReady(a_view);
		const bool sideGate = !streamed && SideTextures::Waiting(a_view);
		{
			const Impl::Importer::Waiting waiting{ a_view, a_sourceTag, gate || sideGate ? Impl::Importer::Stage::Gated : Impl::Importer::Stage::Queued, std::chrono::steady_clock::now() };
			std::scoped_lock lock(importer.waitingLock);
			work.serial = ++importer.nextSerial;
			importer.waiting.emplace(work.serial, waiting);
		}
		if (!gate && !sideGate)
			return impl->Queue(std::move(work));
		// A streamed texture is answered once its base window exists, another plugin's once its copy does.
		const auto gated = std::make_shared<Impl::Work>(std::move(work));
		const auto queue = [impl = impl.get(), gated] {
			impl->importer->Enter(gated->serial, Impl::Importer::Stage::Queued);
			impl->Queue(std::move(*gated));
		};
		if (gate) {
			TextureStreaming::RequestBase(a_view);
			// The gate's job imports it itself: queueing the lane would put a loaded texture through the workers' queue once more.
			const auto importHere = [importer = impl->importer, gated] {
				importer->Enter(gated->serial, Impl::Importer::Stage::Queued);
				importer->queue.Push(std::move(*gated));
				importer->Run();
			};
			if (!postGate || !postGate(streamed, importHere))
				queue();
		} else if (!SideTextures::WhenSettled(a_view, queue)) {
			queue();
		}
	}

	void GpuTextures::PublishImportContext()
	{
		Impl::ImportContext context;
		if (!Impl::MakeContext(context))
			return;
		// Before any material row is packed: a row is written once and names the feedback buffer.
		if (TextureStreaming::Enabled())
			TextureFeedback::Ensure();
		impl->cleanup.store(context.cleanup, std::memory_order_release);
		const auto registry = impl->RegistryOrMake(*context.cleanup);
		FixedBindings fixed;
		fixed.null = impl->Null(org::runtime::NullViewKind::Texture2D);
		fixed.nullCube = impl->Null(org::runtime::NullViewKind::TextureCube);
		if (const auto samplers = impl->Samplers())
			fixed.samplers = *samplers;
		auto same = [](const Binding& a_a, const Binding& a_b) { return a_a.index == a_b.index && a_a.owner == a_b.owner; };
		auto& importer = *impl->importer;
		const auto current = importer.published.Load();
		const bool sameFixed = current && same(current->fixed->null, fixed.null) && same(current->fixed->nullCube, fixed.nullCube) &&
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
		// Requests may be parked for want of a context.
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
			return {};
		return org::ExecutionResourceLease::Create(published->context.cleanup, std::move(a_owners)).Owner();
	}

	std::uint32_t GpuTextures::NullIndex(org::runtime::NullViewKind a_kind) { return impl->Null(a_kind).index; }

	GpuTextures::Binding GpuTextures::Impl::Null(org::runtime::NullViewKind a_kind)
	{
		const auto binding = nullViews[static_cast<std::size_t>(a_kind)].LoadOrPublish([&]() -> std::shared_ptr<const org::OwnedDescriptorBinding> {
			std::shared_ptr<org::runtime::IDescriptorService> retained;
			auto* service = ServiceNow(retained);
			if (!service)
				return nullptr;
			auto made = service->Null(RenderGraphRuntime::Get().DeviceOwner(), a_kind);
			if (!made)
				RenderGraph::Fatal("textures", "null descriptors are unsupported (VK_EXT_robustness2 nullDescriptor)");
			return std::make_shared<const org::OwnedDescriptorBinding>(std::move(made));
		});
		return binding ? Binding{ binding->Index(), binding->Owner() } : Binding{};
	}

	std::shared_ptr<const GpuTextures::EngineSamplers> GpuTextures::Impl::Samplers()
	{
		namespace Pipeline = RenderGraph::Engine::Pipeline;
		return samplers.LoadOrPublish([]() -> std::shared_ptr<const EngineSamplers> {
			std::shared_ptr<org::runtime::IDescriptorService> retained;
			if (!ServiceNow(retained) || !Pipeline::EngineSamplerState(0, 0))
				return nullptr;
			const auto make = [](std::uint32_t a_addressMode, std::uint32_t a_filterMode, UINT a_maxAnisotropy) {
				auto* state = Pipeline::EngineSamplerState(a_addressMode, a_filterMode);
				if (!state)
					return Binding{};
				D3D11_SAMPLER_DESC desc{};
				state->GetDesc(&desc);
				desc.MaxAnisotropy = (std::min)(desc.MaxAnisotropy, a_maxAnisotropy);
				const auto sampler = ShaderBindings::CreateSamplerFromD3D11(desc);
				return Binding{ sampler.Index(), sampler.Owner() };
			};
			auto made = std::make_shared<EngineSamplers>();
			for (std::uint32_t address = 0; address < kAddressModes; ++address)
				for (std::uint32_t filter = 0; filter < kFilterModes; ++filter)
					(*made)[address * kFilterModes + filter] = make(address, filter, D3D11_MAX_MAXANISOTROPY);
			(*made)[kShadowAlphaSampler] = make(static_cast<std::uint32_t>(RE::BSGraphics::TextureAddressMode::kWrapSWrapT),
				static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic), kShadowAlphaAnisotropy);
			return made;
		});
	}

	GpuTextures::Binding GpuTextures::SamplerBinding(std::uint32_t a_addressMode, std::uint32_t a_filterMode)
	{
		const auto samplers = a_addressMode < kAddressModes && a_filterMode < kFilterModes ? impl->Samplers() : nullptr;
		return samplers ? (*samplers)[a_addressMode * kFilterModes + a_filterMode] : Binding{};
	}

	bool GpuTextures::RelocatedViews(std::uint64_t& a_cursor, std::vector<ID3D11ShaderResourceView*>& a_out) const
	{
		const auto published = impl->importer->published.Load();
		if (!published)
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
		if (!published)
			return;
		auto& registry = *published->registry;
		auto* key = const_cast<ID3D11ShaderResourceView*>(a_view);
		// Maybe the last reference: it ends after the lock.
		std::shared_ptr<Impl::Entry> entry;
		std::vector<Impl::Work> waiters;
		{
			std::scoped_lock lock(registry.mutex);
			const auto found = registry.entries.find(key);
			if (found == registry.entries.end())
				return;
			entry = found->second.live.lock();
			if (found->second.failed)
				waiters = Impl::Reopen(registry, key);
			else if (entry)
				Impl::Supersede(registry, *entry);
		}
		Impl::Requeue(*impl->importer, std::move(waiters));
	}

	bool GpuTextures::Superseded(const void* a_owner)
	{
		return a_owner && static_cast<const Impl::Entry*>(a_owner)->superseded.load(std::memory_order_acquire);
	}

	GpuTextures::ViewKind GpuTextures::KindOf(const void* a_owner) { return static_cast<const Impl::Entry*>(a_owner)->kind; }

	const void* GpuTextures::ImportedWindow(const void* a_owner) { return a_owner ? static_cast<const Impl::Entry*>(a_owner)->window : nullptr; }

	std::uint32_t GpuTextures::ImportedIndex(const void* a_owner) { return a_owner ? static_cast<const Impl::Entry*>(a_owner)->index : kInvalid; }

	std::string GpuTextures::DescribeWaiting(std::size_t a_max) const
	{
		static constexpr const char* kStages[] = { "waiting for its base window", "queued for the import lane", "being imported", "failed, to be tried again," };
		const auto now = std::chrono::steady_clock::now();
		std::string listed;
		std::size_t shown = 0;
		auto& importer = *impl->importer;
		std::scoped_lock lock(importer.waitingLock);
		if (importer.waiting.empty())
			return "none";
		for (const auto& [serial, waiting] : importer.waiting) {
			if (shown++ == a_max)
				break;
			listed += std::format("; {} ({}) {} for {} ms", waiting.view ? Impl::Describe(waiting.view).name : std::string("no view"), SourceName(waiting.sourceTag),
				kStages[static_cast<std::size_t>(waiting.stage)], std::chrono::duration_cast<std::chrono::milliseconds>(now - waiting.since).count());
			if (const auto streamed = waiting.view ? TextureStreaming::DescribeState(waiting.view) : std::string(); !streamed.empty())
				listed += std::format(", {}", streamed);
		}
		return std::format("{}, the oldest first{}", importer.waiting.size(), listed);
	}

	std::string GpuTextures::DescribeFailures() const
	{
		const auto& c = *impl->counters;
		const auto tries = [&](ImportFailure a_failure) { return c.failedImports[static_cast<std::size_t>(a_failure)].load(std::memory_order_relaxed); };
		return std::format(
			"the game's textures that could not be taken over, this session: {} ({} given up at some point), {} of them taken over after all; failed tries: {} without an image, {} at the import, {} at the view",
			c.failedTextures.load(std::memory_order_relaxed), c.givenUpTextures.load(std::memory_order_relaxed), c.takenOverLater.load(std::memory_order_relaxed),
			tries(ImportFailure::NotImage), tries(ImportFailure::Import), tries(ImportFailure::View));
	}

	GpuTextures::Stats GpuTextures::GetStats() const
	{
		Stats result;
		const auto& counters = *impl->counters;
		result.importedAsync = counters.importedAsync.load(std::memory_order_relaxed);
		result.requestsPending = impl->importer->requestsPending.load(std::memory_order_relaxed);
		result.requestsAnswered = impl->importer->requestsAnswered.load(std::memory_order_relaxed);
		if (const auto registry = impl->registry.Load()) {
			result.cached = registry->liveCount.load(std::memory_order_relaxed);
			std::scoped_lock lock(registry->mutex);
			result.registrySlots = static_cast<std::uint32_t>(registry->entries.size());
		}
		if (const auto cleanup = impl->cleanup.load(std::memory_order_acquire).lock())
			result.cleanupPending = cleanup->Pending();
		return result;
	}

	namespace
	{
		[[maybe_unused]] const bool g_gpuTextureHolders = ::Snapshot::Holders::Register({ .name = "GpuTextures.Cached", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = GpuTextures::Get().GetStats().registrySlots }; }, .limit = "a live entry dies with its object, a failed import's slot with its view", .varies = "the views of the textures loaded now", .holds = "a texture view's import (weak), or a failed import's slot keyed by its raw pointer" });
		[[maybe_unused]] const bool g_gpuTextureCleanupHolders = ::Snapshot::Holders::Register({ .name = "GpuTextures.CleanupPending", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = GpuTextures::Get().GetStats().cleanupPending }; }, .holds = "an ORG resource in the cleanup queue, waiting for the GPU" });
	}
}
