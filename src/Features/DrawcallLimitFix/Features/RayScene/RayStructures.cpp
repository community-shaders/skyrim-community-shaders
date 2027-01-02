// The ray scene's structures on the render thread. A mesh's address reaches the instances in the same commands that build its structure, and
// its state moves on only once the run's stamp came back.

#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayArena.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayBodies.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayBudget.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/DrawnChanges.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/Switches.h"

#include "Buffer.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Holders.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/Runtime/ResourceCleanupQueue.h>
#include <Resources/RangePool.h>
#include <rhi_feature_info.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <span>

namespace DCLF::Features::RayScene
{
	// The ray scene's files name their inner namespaces, because a unity build puts their anonymous ones side by side.
	namespace StructureSet
	{
		constexpr std::string_view kOwner = "DCLF ray scene";
		constexpr std::uint32_t kInitialSlots = 65'536;
		constexpr std::uint64_t kPageBytes = 64ull << 20;
		constexpr float kAnchorCell = 4096.0f;
		constexpr float kMeasureStep = 1024.0f;
		constexpr auto kBottomFlags = static_cast<rhi::RayTracingAccelerationStructureBuildFlags>(rhi::RTASBuild_AllowCompaction | rhi::RTASBuild_PreferFastTrace);

		Api::SceneResourcesId resourcesId;  // install

		/** @brief A page that structures are built in. A larger structure is refused. */
		std::uint64_t BuildPageBytes() { return std::clamp<std::uint64_t>(BudgetBytes() / 4, 8ull << 20, 32ull << 20); }

		enum class State : std::uint8_t
		{
			Pending,     // waits for a batch
			Building,    // in a batch that is out
			Built,       // traced at its full size. The compacted one is known.
			Compacting,  // in a batch that is out
			Ready,       // traced from the arena
			Refused,     // the driver gives no size for it, or it fits no page
			Deformed     // a deformed object's: World::bodies has it
		};

		struct Entry
		{
			std::shared_ptr<const Geometry> geometry;      // null for a free index
			std::shared_ptr<const GeometryInputs> inputs;  // until it is built. One whose structure was taken away gets them again in Pick.
			State state = State::Pending;
			Structure current, next;                           // next: the compacted one, while Compacting
			std::uint64_t builtBytes = 0, compactedBytes = 0;  // as last built, also once it was taken away
			float distance = FLT_MAX;                          // from the eye to the nearest object with it, as last measured
			std::uint32_t slot = 0;                            // that object's
			bool replacing = false;                            // an object has a stand-in until this is built
			bool standIn = false;                              // an object's stand-in
		};

		struct Batch
		{
			std::shared_ptr<const Run> run;
			struct Item
			{
				std::uint32_t index = 0;
				std::shared_ptr<const Geometry> geometry;  // the entry's, to tell a geometry that took the index since
				std::shared_ptr<const GeometryInputs> inputs;
			};
			std::vector<Item> builds;
			std::vector<Item> compactions;
		};

		/** @brief How near a scene's geometries were to the eye. The job that makes the frame's placements fills it. */
		struct Measurement
		{
			std::shared_ptr<const Scene> scene;
			RE::NiPoint3 eye;
			struct Nearest
			{
				float distance = FLT_MAX;
				std::uint32_t slot = 0;
			};
			std::vector<Nearest> nearest;     // by geometry index
			std::atomic<bool> done{ false };  // nothing changes after this
		};

		/** @brief One world's structures. Runs keep it, so it goes once the GPU is done with the last of them. */
		struct World
		{
			explicit World(std::uint64_t a_limit) :
				limit(a_limit), fullSize(BuildPageBytes(), 0, PagesOf("RayScene::FullSizeArena", true), 1), arena(kPageBytes, a_limit, PagesOf("RayScene::BlasArena", true)), bodies(a_limit / 2)
			{}

			/** @brief The pages that structures are built in, but for the first. */
			std::uint64_t MoreBuildPages() const { return fullSize.Bytes() - std::min(fullSize.Bytes(), BuildPageBytes()); }
			Arena::Range BuildPlace(std::uint64_t a_bytes)
			{
				// A compacted structure is never larger than its source, so while the budget has this much left, all of them find a place.
				const std::uint64_t half = (limit - std::min(limit, arena.Bytes())) / 2;
				// Only whole pages: what a tight budget has left is for compacted structures. The first page is always allowed.
				fullSize.SetLimit(BuildPageBytes() + (half >= MoreBuildPages() + BuildPageBytes() ? half : 0));
				return fullSize.Allocate(a_bytes);
			}
			Arena::Range CompactedPlace(std::uint64_t a_bytes)
			{
				arena.SetLimit(limit - std::min(limit, MoreBuildPages()));
				return arena.Allocate(a_bytes);
			}

			std::uint64_t limit = 0;  // for all pages but the first of fullSize
			// Structures are built in fullSize and compacted into arena. A place in fullSize comes back only two trips to the GPU later, so a single
			// page would tie the meshes a second to the frame time. Compacted ones never share these pages, so they empty and go. One stays,
			// because making it takes too long for each mesh that comes.
			Arena fullSize, arena;
			std::vector<Entry> entries = std::vector<Entry>(kFirstGeometry);  // by geometry index
			Bodies bodies;                                                    // the deformed objects among them
			std::map<std::uint32_t, std::uint64_t> addressWrites;             // of this commit, by geometry index
			std::shared_ptr<const Scene> scene;                               // the one entries follow
			std::vector<std::uint32_t> pending;                               // nearest first, once measured
			std::vector<std::uint32_t> uncompacted;                           // the Built ones
			std::vector<std::uint32_t> unlisted;                              // Pending ones no object of the tables had when their turn came. The next scene lists them again
			std::array<std::optional<Batch>, kRegions> batches;
			struct Release
			{
				std::uint32_t stamp = 0;  // the first run without them
				Leaving what;
			};
			std::deque<Release> releases;
			Leaving leaving;                               // what this commit takes away
			bool measureWanted = false;                    // something came or moved since the last question
			std::shared_ptr<const Measurement> measuring;  // on its way
			RE::NiPoint3 measuredFrom;                     // the eye, at the last answer
			/** @brief The distances are those of the scene. */
			bool Measured() const { return !measureWanted && !measuring; }
			Cut cut;                     // which meshes have room
			std::uint64_t cutLimit = 0;  // the limit it was made for
			bool cutStale = false;       // meshes, their distances or their sizes changed since
			bool overBudget = false;     // the cut leaves meshes out
			bool noPlace = false;        // the last commit found no place for one that has room
		};

		struct Top
		{
			std::shared_ptr<org::Buffer> storage;
			rhi::AccelerationStructurePtr structure;
			org::OwnedDescriptorBinding view;
			std::uint64_t scratchBytes = 0;
			std::uint64_t serial = 0;  // the storage version's
			std::uint32_t instances = 0;
		};

		struct Execution;

		// Render thread, except completed.
		struct RenderState
		{
			std::shared_ptr<const Scene> adopted;
			std::shared_ptr<World> world;
			std::weak_ptr<World> ended;  // the last world, while a run still uses it
			std::shared_ptr<Top> top;
			std::uint32_t stamp = 0;
			std::shared_ptr<std::atomic<std::uint32_t>> completed = std::make_shared<std::atomic<std::uint32_t>>(0u);
			std::uint32_t addressesUsed = 0;  // indices whose address may not be 0
			org::services::FilledVersion rowsFilled;
			std::shared_ptr<const Scene> rowsScene;                   // the scene the rows and the meshes buffer hold
			std::shared_ptr<const std::vector<SlotRow>> rowsSent;     // the rows it holds: the scene's, or a copy with stand-ins
			std::uint32_t rowsStandIns = 0;                           // the stand-ins in them
			std::shared_ptr<Execution> last;                          // the newest run's. The next commit lets go of it (KeepForFrame)
			std::uint32_t runStep = ~0u;                              // the scene step of the newest run
			std::unique_ptr<GraphResources::StructuredBuffer> frame;  // RayScene::Frame. Made once.
			bool published = false;
		};
		// Never destroyed: the device is gone before static objects are.
		RenderState& g = *new RenderState;

		/** @brief Lives as long as a run's execution, and keeps what the run uses. */
		struct Execution
		{
			std::shared_ptr<const Run> run;
			std::shared_ptr<const World> world;
			std::shared_ptr<const Top> top;
			std::shared_ptr<const void> objects;      // the ObjectRows' version
			std::shared_ptr<const Scene> scene;       // the ranges its deformed objects read
			std::shared_ptr<const void> descriptors;  // the textures and samplers the rows name
			std::vector<std::shared_ptr<const GeometryInputs>> inputs;
			std::shared_ptr<std::atomic<std::uint32_t>> completed;
			~Execution()
			{
				if (!run)
					return;
				if (!run->recorded.load(std::memory_order_acquire)) {
					run->dropped.store(true, std::memory_order_release);
					return;
				}
				std::uint32_t seen = completed->load(std::memory_order_relaxed);
				while (seen < run->stamp && !completed->compare_exchange_weak(seen, run->stamp, std::memory_order_acq_rel)) {
				}
			}
		};

		/** @brief Lets go of the newest run once the GPU is done with the current frame. Until this commit, passes could trace what that run built. */
		void KeepForFrame()
		{
			if (g.last)
				RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::exchange(g.last, nullptr));
		}

		/** @brief Outlives any scene, so a pass outside DCLF can declare it at its setup. */
		GraphResources::StructuredBuffer& FrameTwin()
		{
			if (!g.frame) {
				g.frame = std::make_unique<GraphResources::StructuredBuffer>(StructuredBufferDesc<std::uint32_t>(sizeof(FrameRow) / 4), static_cast<UINT>(sizeof(FrameRow) / 4),
					std::string(Api::RaySceneAccess::kFrameId), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
				if (!*g.frame)
					::RenderGraph::Fatal(kOwner, "the frame buffer could not be made");
			}
			return *g.frame;
		}

		bool Completed(std::uint32_t a_stamp) { return g.completed->load(std::memory_order_acquire) >= a_stamp; }

		/** @brief The budget's, without a page to build in. */
		std::uint64_t ArenaLimit() { return BudgetBytes() > BuildPageBytes() ? BudgetBytes() - BuildPageBytes() : 0; }
		/** @brief The deformed objects may take more where the others leave room, up to half. */
		std::uint64_t BodyReserve() { return ArenaLimit() / 4; }

		rhi::AccelerationStructurePrebuildInfo TopSizes(rhi::Device a_device, rhi::ResourceHandle a_instances, std::uint32_t a_count)
		{
			rhi::RayTracingGeometryDesc geometry{};
			rhi::AccelerationStructurePrebuildInfo sizes{};
			const auto inputs = TopInputs(geometry, a_instances, a_count);
			// A size query reads no instance, so it names only the first.
			geometry.instances.instanceBuffer.size = geometry.instances.stride;
			if (!rhi::IsOk(a_device.GetAccelerationStructurePrebuildInfo(inputs, sizes)) || !sizes.resultDataMaxSizeInBytes)
				::RenderGraph::Fatal(kOwner, fmt::format("the device gave no sizes for a top level structure of {} instances", a_count));
			return sizes;
		}

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			auto device = a_setup.device;
			if (!Available(device))
				return nullptr;
			auto made = std::make_shared<Resources>();
			made->device = device;
			::RayTracingFeatureInfo info{};
			if (rhi::IsOk(device.QueryFeatureInfo(&info.header)))
				made->scratchAlignment = std::max<std::uint64_t>(info.scratchAlignment, 256);
			const std::uint32_t slots = kInitialSlots;
			made->rows = Draws::MakeVersioned(a_setup.StructuredBuffer(slots, sizeof(SlotRow), "RayScene::Rows"), { .extent = { 0, sizeof(SlotRow), sizeof(SlotRow) } });
			made->objects = Draws::MakeVersioned(a_setup.StructuredBuffer(slots, sizeof(ObjectRow), "RayScene::Objects", true), { .extent = { 0, sizeof(ObjectRow), sizeof(ObjectRow) } });
			const auto instances = a_setup.StructuredBuffer(slots, sizeof(rhi::PackedRayTracingInstanceDesc), "RayScene::Instances", true);
			made->instances = Draws::MakeVersioned(instances, { .extent = { 0, sizeof(rhi::PackedRayTracingInstanceDesc), sizeof(rhi::PackedRayTracingInstanceDesc) } });
			// The driver's sizes grow with the count, not in proportion: a fixed part and the steepest share seen cover every count.
			const auto handle = instances->GetAPIResource().GetHandle();
			const auto bufferFor = [&](const char* a_name, std::uint64_t rhi::AccelerationStructurePrebuildInfo::* a_size, bool a_structures) {
				const std::uint64_t fixed = (TopSizes(device, handle, 1).*a_size + 0xFFFF) & ~0xFFFFull;
				std::uint64_t share = 1;
				for (std::uint32_t count = 1024; count <= (1u << 20); count *= 2)
					share = std::max(share, (TopSizes(device, handle, count).*a_size + count - 1) / count);
				share = (share + 255) & ~255ull;
				return Draws::MakeVersioned(MakeBuffer(a_name, fixed + share * slots, rhi::HeapType::DeviceLocal, true, a_structures), { .extent = { fixed, share, 0 } });
			};
			made->top = bufferFor("RayScene::Tlas", &rhi::AccelerationStructurePrebuildInfo::resultDataMaxSizeInBytes, true);
			made->topScratch = bufferFor("RayScene::TlasScratch", &rhi::AccelerationStructurePrebuildInfo::scratchDataSizeInBytes, false);
			made->addresses = a_setup.StructuredBuffer(kMaxGeometries, kAddressBytes, "RayScene::Addresses");
			made->meshes = a_setup.StructuredBuffer(kMaxGeometries, sizeof(MeshRow), "RayScene::Meshes");
			made->ranges = a_setup.StructuredBuffer(kMaxRanges, 4, "RayScene::Ranges");
			made->parts = a_setup.StructuredBuffer(kMaxParts, sizeof(PartRow), "RayScene::Parts");
			made->scratch = MakeBuffer("RayScene::Scratch", kScratchBytes, rhi::HeapType::DeviceLocal, true);
			made->sizes = a_setup.StructuredBuffer(kMaxBuilds, kSizeBytes, "RayScene::Sizes", true);
			if (MostGrass())
				made->grassRings = a_setup.StructuredBuffer(kGrassRings, 4, "RayScene::GrassRings", true);
			made->frame = FrameTwin().Graph();
			made->addressUpload = MakeBuffer("RayScene::AddressUpload", std::uint64_t(kRegions) * kUploadRegionBytes, rhi::HeapType::Upload, false);
			made->readback = org::RunReadback::CreateRegions("RayScene::Readback", kReadbackBytes, kRegions, ::RenderGraph::FatalHandler(kOwner));
			made->weights = a_setup.StructuredBuffer(kWeightRows, 4, "RayScene::Weights", true);
			made->weightsReadback = org::RunReadback::CreateRegions("RayScene::WeightsReadback", kWeightRows * 4, kWeightRegions, ::RenderGraph::FatalHandler(kOwner));
			logger::info("[RayScene] made for {} object slots: {:.1f} MB of top level structure and {:.1f} MB of its scratch memory, and up to {} MB of pages of others", slots,
				made->top->Current()->buffer->GetSize() / 1048576.0, made->topScratch->Current()->buffer->GetSize() / 1048576.0, BudgetBytes() >> 20);
			for (const auto& buffer : { made->addresses, made->meshes, made->ranges, made->parts, made->scratch, made->sizes, made->addressUpload, made->grassRings, made->weights })
				a_setup.Plain(buffer);
			a_setup.Plain(made->frame);
			return made;
		}

		// What Require reads of the render thread's state, which posts it.
		enum Input : std::uint32_t
		{
			kTreeLodRoomInput,
			kInputWords
		};

		void Require(const Api::SceneResourcesRequirements& a_requirements)
		{
			const auto& made = a_requirements.State<Resources>();
			Draws::UnitGroup{}.Add(made.rows).Add(made.objects).Add(made.instances).Add(made.top).Add(made.topScratch).Require(a_requirements.build, a_requirements.objectRows + MostGrass() + a_requirements.inputs[kTreeLodRoomInput]);
		}

		void PostInputs(std::span<std::uint32_t> a_words)
		{
			// A change of the word makes a new revision, so it goes up in steps.
			constexpr std::uint32_t kStep = 1024;
			a_words[kTreeLodRoomInput] = (TreeLodRoom() + kStep - 1) / kStep * kStep;
		}

		std::uint32_t SlotsOf(const Resources& a_resources, const Draws::NamedVersions& a_adopted)
		{
			return static_cast<std::uint32_t>(std::min({ Draws::NamedUnits(a_adopted, a_resources.rows), Draws::NamedUnits(a_adopted, a_resources.objects),
				Draws::NamedUnits(a_adopted, a_resources.instances), Draws::NamedUnits(a_adopted, a_resources.top), Draws::NamedUnits(a_adopted, a_resources.topScratch) }));
		}

		void Refuse(Entry& a_entry, std::string_view a_why)
		{
			a_entry.state = State::Refused;
			a_entry.inputs.reset();
			a_entry.geometry->available.store(true, std::memory_order_release);
			const auto& key = a_entry.geometry->key;
			logger::error("[RayScene] refused build: {} ({} indices, {} vertices of {} bytes)", a_why, key.indexCount, key.vertexCount, key.vertexStride);
		}

		/** @brief Sends each address once, because the order of two copies is open. */
		void SendAddresses(const Api::CommitContext& a_commit, const Resources& a_resources, World& a_world)
		{
			auto writes = std::exchange(a_world.addressWrites, {});
			std::vector<std::uint64_t> addresses;
			for (auto at = writes.begin(); at != writes.end();) {
				const std::uint32_t first = at->first;
				addresses.clear();
				// Exact runs: an address between two of them is a live structure's.
				for (; at != writes.end() && at->first == first + addresses.size(); ++at)
					addresses.push_back(at->second);
				g.addressesUsed = std::max(g.addressesUsed, first + static_cast<std::uint32_t>(addresses.size()));
				a_commit.uploads(a_resources.addresses, addresses.data(), addresses.size() * kAddressBytes, std::uint64_t(first) * kAddressBytes);
			}
		}

		void SortByDistance(const World& a_world, std::vector<std::uint32_t>& a_indices)
		{
			std::sort(a_indices.begin(), a_indices.end(), [&](std::uint32_t a_left, std::uint32_t a_right) {
				const float left = a_world.entries[a_left].distance, right = a_world.entries[a_right].distance;
				return left != right ? left < right : a_left < a_right;
			});
		}

		/** @brief Those an object has a stand-in for come first, then the nearest. */
		void SortPending(World& a_world)
		{
			SortByDistance(a_world, a_world.pending);
			std::stable_partition(a_world.pending.begin(), a_world.pending.end(), [&](std::uint32_t a_index) { return a_world.entries[a_index].replacing; });
		}

		/** @brief Takes the mesh of an entry away. DropLeft must follow. */
		void LetGo(World& a_world, std::uint32_t a_index)
		{
			auto& entry = a_world.entries[a_index];
			if (entry.geometry) {
				for (auto* structure : { &entry.current, &entry.next })
					if (structure->place)
						a_world.leaving.structures.push_back(std::move(*structure));
				a_world.addressWrites[a_index] = 0;
				if (entry.state == State::Deformed)
					a_world.bodies.Remove(a_index, a_world.leaving);
			}
			entry = {};
		}

		/** @brief Takes the entries that left or moved on out of the lists. */
		void DropLeft(World& a_world)
		{
			std::erase_if(a_world.pending, [&](std::uint32_t a_index) { return !a_world.entries[a_index].geometry || a_world.entries[a_index].state != State::Pending; });
			std::sort(a_world.pending.begin(), a_world.pending.end());
			a_world.pending.erase(std::unique(a_world.pending.begin(), a_world.pending.end()), a_world.pending.end());
			std::erase_if(a_world.uncompacted, [&](std::uint32_t a_index) { return a_world.entries[a_index].state != State::Built; });
		}

		/** @brief New geometries wait for a build, and those that left are released once this run replaced them. */
		void TakeScene(World& a_world)
		{
			if (a_world.scene == g.adopted)
				return;
			a_world.scene = g.adopted;
			a_world.cutStale = true;
			const auto& geometries = a_world.scene->geometries;
			bool left = !a_world.unlisted.empty(), came = false;
			a_world.pending.insert(a_world.pending.end(), a_world.unlisted.begin(), a_world.unlisted.end());
			a_world.unlisted.clear();
			if (a_world.entries.size() < geometries.size())
				a_world.entries.resize(geometries.size());
			for (std::uint32_t i = kFirstGeometry; i < a_world.entries.size(); ++i) {
				auto& entry = a_world.entries[i];
				const auto& wanted = i < geometries.size() ? geometries[i] : nullptr;
				if (entry.geometry == wanted)
					continue;
				left |= entry.geometry != nullptr;
				LetGo(a_world, i);
				if (!wanted)
					continue;
				entry.geometry = wanted;
				came = true;
				if (wanted->deformed) {
					entry.state = State::Deformed;
					wanted->available.store(true, std::memory_order_release);
					a_world.bodies.Add(i, wanted);
					continue;
				}
				entry.inputs = wanted->inputs.exchange(nullptr, std::memory_order_acq_rel);
				if (!entry.inputs) {
					Refuse(entry, "its inputs are gone");
					continue;
				}
				a_world.pending.push_back(i);
			}
			if (left)
				DropLeft(a_world);
			for (auto& entry : a_world.entries)
				entry.replacing = entry.standIn = false;
			for (const auto& standIn : a_world.scene->standIns) {
				a_world.entries[standIn.geometry].standIn = true;
				a_world.entries[(a_world.scene->rows[standIn.slot].geometry & kRowGeometryMask) - 1].replacing = true;
			}
			SortPending(a_world);
			// Objects that came or went change how near a mesh is, even one that was there before.
			if (came || !a_world.pending.empty() || a_world.overBudget)
				a_world.measureWanted = true;
		}

		void FreeStructure(Structure& a_structure)
		{
			if (!a_structure.place)
				return;
			a_structure.structure.Reset();
			a_structure.place.arena->Free(a_structure.place);
			a_structure = {};
		}

		/** @brief Takes the results of the batches whose run is done or was let go. */
		void Harvest(const Resources& a_resources, World& a_world)
		{
			for (std::uint32_t region = 0; region < kRegions; ++region) {
				auto& batch = a_world.batches[region];
				if (!batch)
					continue;
				const auto& run = *batch->run;
				const bool dropped = run.dropped.load(std::memory_order_acquire);
				if (!dropped && !(run.recorded.load(std::memory_order_acquire) && Completed(run.stamp)))
					continue;
				FrameRow row{};
				std::array<std::uint64_t, kMaxBuilds> sizes{};
				if (!dropped)
					a_resources.readback->ReadRegion(region, [&](const std::byte* a_bytes) {
						std::memcpy(&row, a_bytes, sizeof(row));
						std::memcpy(sizes.data(), a_bytes + sizeof(row), batch->builds.size() * kSizeBytes);
					});
				const bool ran = !dropped && row.stamp == run.stamp;
				const auto entryOf = [&](const Batch::Item& a_item, State a_state) -> Entry* {
					auto& entry = a_world.entries[a_item.index];
					return entry.geometry == a_item.geometry && entry.state == a_state ? &entry : nullptr;
				};
				bool again = false;
				for (std::size_t i = 0; i < batch->builds.size(); ++i) {
					auto* entry = entryOf(batch->builds[i], State::Building);
					if (!entry)
						continue;
					if (!ran) {
						FreeStructure(entry->current);
						entry->state = State::Pending;
						entry->geometry->available.store(false, std::memory_order_release);
						a_world.pending.push_back(batch->builds[i].index);
						again = true;
						continue;
					}
					entry->inputs.reset();
					entry->compactedBytes = sizes[i];
					if (!sizes[i] || sizes[i] > entry->builtBytes)
						::RenderGraph::Fatal(kOwner, fmt::format("a structure of {} bytes reported a compacted size of {}", entry->builtBytes, sizes[i]));
					entry->state = State::Built;
					a_world.uncompacted.push_back(batch->builds[i].index);
				}
				for (const auto& item : batch->compactions) {
					auto* entry = entryOf(item, State::Compacting);
					if (!entry)
						continue;
					if (!ran) {
						FreeStructure(entry->next);
						entry->state = State::Built;
						a_world.uncompacted.push_back(item.index);
						continue;
					}
					// This run's top level structure names the compacted one, and the GPU is done with every earlier run.
					FreeStructure(entry->current);
					entry->current = std::exchange(entry->next, {});
					entry->state = State::Ready;
				}
				if (again)
					a_world.measureWanted = true;
				a_world.cutStale = true;
				batch.reset();
			}
			while (!a_world.releases.empty() && Completed(a_world.releases.front().stamp)) {
				auto& [structures, positions] = a_world.releases.front().what;
				for (auto& structure : structures)
					FreeStructure(structure);
				for (const auto& place : positions)
					place.arena->Free(place);
				a_world.releases.pop_front();
			}
		}

		/** @brief Finds the nearest object with each geometry. On the job that makes the placements. */
		void FindNearest(const DrawnChanges& a_changes, Measurement& a_out)
		{
			DCLF_ZONE("CS.DCLF.RayScene.FindNearest");
			// Without placements there is no answer, and Measure asks again.
			if (!a_changes.Placement(0))
				return;
			a_out.nearest.resize(a_out.scene->geometries.size());
			const auto& rows = a_out.scene->rows;
			for (std::uint32_t slot = 0; slot < rows.size(); ++slot) {
				const std::uint32_t held = rows[slot].geometry & kRowGeometryMask;
				if (!held)
					continue;
				float distance = FLT_MAX;
				if (const auto* placement = a_changes.Placement(slot)) {
					const auto& sphere = placement->bound;
					distance = std::max(0.0f, a_out.eye.GetDistance({ sphere[0], sphere[1], sphere[2] }) - std::fabs(sphere[3]));
				}
				if (rows[slot].swaying)
					a_out.nearest[rows[slot].swaying - 1].distance = distance;
				if (auto& nearest = a_out.nearest[held - 1]; distance <= nearest.distance)
					nearest = { distance, slot };
			}
			a_out.done.store(true, std::memory_order_release);
		}

		/** @brief Takes the distances that came, and asks for new ones when they are wanted. One question is out at a time. */
		void Measure(World& a_world, const RE::NiPoint3& a_eye)
		{
			if (const auto answer = a_world.measuring; answer && answer->done.load(std::memory_order_acquire)) {
				a_world.measuring.reset();
				a_world.measuredFrom = answer->eye;
				a_world.cutStale = true;
				for (std::size_t i = kFirstGeometry; i < a_world.entries.size(); ++i) {
					auto& entry = a_world.entries[i];
					// The scene may have moved on since. What came with it has no distance until the next answer.
					const bool known = entry.geometry && i < answer->nearest.size() && answer->scene->geometries[i] == entry.geometry;
					const auto nearest = known ? answer->nearest[i] : Measurement::Nearest{};
					entry.distance = nearest.distance;
					entry.slot = nearest.slot;
				}
				SortPending(a_world);
				a_world.bodies.SetDistances([&](std::uint32_t a_index) { return a_world.entries[a_index].distance; });
			} else if (answer && answer.use_count() == 2) {
				// The job let go of the question without an answer.
				a_world.measuring.reset();
				a_world.measureWanted = true;
			}
			if (a_world.measuring)
				return;
			if ((a_world.overBudget || a_world.bodies.FollowDistances()) && a_eye.GetDistance(a_world.measuredFrom) > kMeasureStep)
				a_world.measureWanted = true;
			if (!std::exchange(a_world.measureWanted, false))
				return;
			auto question = std::make_shared<Measurement>();
			question->scene = a_world.scene;
			question->eye = a_eye;
			a_world.measuring = question;
			FrameValues::Get().AfterValues([question = std::move(question)](const DrawnChanges& a_changes) { FindNearest(a_changes, *question); });
		}

		/** @brief Its size is the compacted one, which stays. One that an object waits for or has instead counts as the nearest. */
		Share ShareOf(std::uint32_t a_index, const Entry& a_entry)
		{
			return { a_entry.replacing || a_entry.standIn ? 0.0f : a_entry.distance, a_entry.geometry->key.indexCount / 3, a_entry.compactedBytes, a_entry.state != State::Pending, a_index };
		}

		/** @brief Takes the structures of the meshes away that nearer ones leave no room for. */
		void KeepNearest(World& a_world)
		{
			if (!std::exchange(a_world.cutStale, false) && a_world.cutLimit == a_world.limit)
				return;
			a_world.cutLimit = a_world.limit;
			const auto isMesh = [](const Entry& a_entry) { return a_entry.geometry && a_entry.state != State::Refused && a_entry.state != State::Deformed; };
			std::vector<Share> shares;
			for (std::uint32_t index = 0; index < a_world.entries.size(); ++index)
				if (const auto& entry = a_world.entries[index]; isMesh(entry))
					shares.push_back(ShareOf(index, entry));
			// The holes between structures of many sizes take some of the pages.
			a_world.cut = CutOf(std::move(shares), a_world.limit - a_world.limit / 8);
			a_world.overBudget = false;
			bool left = false;
			for (std::uint32_t index = 0; index < a_world.entries.size(); ++index) {
				auto& entry = a_world.entries[index];
				if (!isMesh(entry) || a_world.cut.Keeps(ShareOf(index, entry)))
					continue;
				a_world.overBudget = true;
				// One in a batch goes once the batch is back.
				if (entry.state != State::Built && entry.state != State::Ready)
					continue;
				a_world.leaving.structures.push_back(std::exchange(entry.current, {}));
				a_world.addressWrites[index] = 0;
				entry.state = State::Pending;
				entry.geometry->available.store(false, std::memory_order_release);
				a_world.pending.push_back(index);
				left = true;
			}
			if (!left)
				return;
			DropLeft(a_world);
			SortPending(a_world);
		}

		/** @brief The ranges of a geometry whose structure was taken away. The scene is older than the tables, so no object may have it: then null. */
		std::shared_ptr<const GeometryInputs> InputsOf(const SceneTables& a_tables, const Scene& a_scene, std::uint32_t a_index, const Entry& a_entry)
		{
			std::vector<IndexRange> ranges;
			// An object can keep a geometry whose index ranges it no longer draws, so the buffers decide.
			const auto has = [&](std::size_t a_slot) {
				return a_slot < a_scene.rows.size() && a_slot < a_tables.objects.size() && (a_scene.rows[a_slot].geometry & kRowGeometryMask) == a_index + 1 &&
				       IsLive(a_tables, static_cast<std::uint32_t>(a_slot)) && KeyOf(a_tables, static_cast<std::uint32_t>(a_slot), ranges).SameBuffers(a_entry.geometry->key);
			};
			std::size_t slot = a_entry.slot;
			if (!has(slot))
				for (slot = 0; slot < a_scene.rows.size() && !has(slot);)
					++slot;
			if (slot >= a_scene.rows.size())
				return nullptr;
			const auto& import = a_tables.geometryImports[a_tables.objects[slot].geometryIndex];
			return std::make_shared<const GeometryInputs>(GpuResources::RangeOf(import.vertexOwner), GpuResources::RangeOf(import.indexOwner));
		}

		void Pick(const Api::CommitContext& a_commit, const Resources& a_resources, World& a_world, Run& a_run, std::vector<std::shared_ptr<const GeometryInputs>>& a_inputs, std::optional<Batch>& a_batch)
		{
			const auto free = std::find_if(a_world.batches.begin(), a_world.batches.end(), [](const auto& a_out) { return !a_out; });
			// The last world's batches have the regions until the GPU is done with them.
			if (free == a_world.batches.end() || !g.ended.expired())
				return;
			a_world.noPlace = false;
			auto device = a_resources.device;
			Batch batch;
			std::vector<std::uint64_t> addresses;
			std::vector<std::uint32_t> rangeStarts;
			const auto write = [&](std::uint32_t a_index, std::uint64_t a_address) {
				a_run.addressIndices.push_back(a_index);
				addresses.push_back(a_address);
			};
			SortByDistance(a_world, a_world.uncompacted);
			std::erase_if(a_world.uncompacted, [&](std::uint32_t a_index) {
				auto& entry = a_world.entries[a_index];
				if (batch.compactions.size() >= kMaxCompactions)
					return false;
				entry.next.place = a_world.CompactedPlace(entry.compactedBytes);
				if (!entry.next.place) {
					// It is traced where it was built. The others may still fit the holes there are.
					a_world.noPlace = true;
					return false;
				}
				if (!MakeStructure(device, entry.next, entry.compactedBytes, kBottomFlags, "RayScene::Blas"))
					::RenderGraph::Fatal(kOwner, "a compacted structure could not be made");
				a_run.compactions.push_back({ entry.current.structure->GetHandle(), entry.next.structure->GetHandle() });
				write(a_index, entry.next.address);
				batch.compactions.push_back({ a_index, entry.geometry, nullptr });
				entry.state = State::Compacting;
				return true;
			});
			std::uint64_t scratch = 0;
			std::uint32_t triangles = 0;
			std::size_t taken = 0;
			std::vector<std::uint32_t> beyond;  // the cut
			// Those without a distance wait for the newest answer, unless they replace a stand-in.
			const bool measured = a_world.Measured();
			for (; taken < a_world.pending.size() && batch.builds.size() < kMaxBuilds; ++taken) {
				const std::uint32_t index = a_world.pending[taken];
				auto& entry = a_world.entries[index];
				const auto& key = entry.geometry->key;
				const auto& ranges = entry.geometry->ranges;
				if (!a_world.cut.Keeps(ShareOf(index, entry))) {
					beyond.push_back(index);
					continue;
				}
				if (!measured && entry.distance == FLT_MAX && !entry.replacing)
					break;
				if (triangles && triangles + key.indexCount / 3 > kBatchTriangles)
					break;
				if (ranges.size() > 1 && rangeStarts.size() + ranges.size() > kMaxBatchRanges)
					break;
				if (!entry.inputs && !(entry.inputs = InputsOf(a_commit.tables, *a_world.scene, index, entry))) {
					a_world.unlisted.push_back(index);
					continue;
				}
				if (key.vertexStride < 12 || key.vertexStride % 4) {
					Refuse(entry, "its stride cannot hold positions");
					continue;
				}
				const auto firstGeometry = static_cast<std::uint32_t>(a_run.geometries.size());
				AppendTriangles(a_run.geometries, key, ranges, *entry.inputs);
				const auto geometryCount = static_cast<std::uint32_t>(a_run.geometries.size()) - firstGeometry;
				rhi::AccelerationStructurePrebuildInfo sizes{};
				const bool sized = rhi::IsOk(device.GetAccelerationStructurePrebuildInfo(BottomInputs({ a_run.geometries.data() + firstGeometry, geometryCount }), sizes)) && sizes.resultDataMaxSizeInBytes;
				const bool fits = sized && sizes.resultDataMaxSizeInBytes <= BuildPageBytes() && sizes.scratchDataSizeInBytes <= kScratchBytes;
				const std::uint64_t scratchBytes = (sizes.scratchDataSizeInBytes + a_resources.scratchAlignment - 1) & ~(a_resources.scratchAlignment - 1);
				const bool room = fits && scratch + scratchBytes <= kScratchBytes;
				if (room)
					entry.current.place = a_world.BuildPlace(sizes.resultDataMaxSizeInBytes);
				if (!entry.current.place) {
					a_run.geometries.resize(firstGeometry);
					if (fits) {
						a_world.noPlace = true;
						break;
					}
					Refuse(entry, sized ? "it is larger than a build page or the scratch memory" : "the driver gives no size for it");
					continue;
				}
				entry.builtBytes = sizes.resultDataMaxSizeInBytes;
				if (!MakeStructure(device, entry.current, sizes.resultDataMaxSizeInBytes, kBottomFlags, "RayScene::Blas (built)"))
					::RenderGraph::Fatal(kOwner, "a structure could not be made");
				a_run.builds.push_back({ entry.current.structure->GetHandle(), firstGeometry, geometryCount, scratch, scratchBytes });
				if (ranges.size() > 1) {
					a_run.ranges.push_back({ static_cast<std::uint32_t>(rangeStarts.size()), entry.geometry->rangeTable - 1, geometryCount });
					for (const auto& range : ranges)
						rangeStarts.push_back(range.first);
				}
				write(index, entry.current.address);
				batch.builds.push_back({ index, entry.geometry, entry.inputs });
				a_inputs.push_back(entry.inputs);
				entry.state = State::Building;
				entry.geometry->available.store(true, std::memory_order_release);
				scratch += scratchBytes;
				triangles += key.indexCount / 3;
			}
			a_world.pending.erase(a_world.pending.begin(), a_world.pending.begin() + static_cast<std::ptrdiff_t>(taken));
			a_world.pending.insert(a_world.pending.begin(), beyond.begin(), beyond.end());
			if (a_run.addressIndices.empty())
				return;
			a_run.region = static_cast<std::uint32_t>(free - a_world.batches.begin());
			g.addressesUsed = std::max(g.addressesUsed, *std::max_element(a_run.addressIndices.begin(), a_run.addressIndices.end()) + 1);
			auto upload = a_resources.addressUpload->GetAPIResource();
			void* mapped = nullptr;
			upload.Map(&mapped);
			if (!mapped)
				::RenderGraph::Fatal(kOwner, "the address upload buffer could not be mapped");
			const std::uint64_t offset = std::uint64_t(a_run.region) * kUploadRegionBytes;
			std::memcpy(static_cast<std::byte*>(mapped) + offset, addresses.data(), addresses.size() * kAddressBytes);
			if (!rangeStarts.empty())
				std::memcpy(static_cast<std::byte*>(mapped) + offset + kUploadRangesAt, rangeStarts.data(), rangeStarts.size() * 4);
			upload.Unmap(offset, kUploadRegionBytes);
			a_batch = std::move(batch);
		}

		/** @brief a_before is what a_buffer holds, null for nothing. */
		template <class Row, class Target>
		void SendRows(const Api::CommitContext& a_commit, const Target& a_buffer, const std::vector<Row>& a_now, const std::vector<Row>* a_before, std::uint32_t a_count, std::uint32_t a_first = 0)
		{
			if (!a_before) {
				a_commit.uploads(a_buffer, a_now.data() + a_first, std::size_t(a_count - a_first) * sizeof(Row), std::uint64_t(a_first) * sizeof(Row));
				return;
			}
			std::vector<std::uint32_t> changed;
			for (std::uint32_t i = a_first; i < a_count; ++i)
				if (i >= a_before->size() || !((*a_before)[i] == a_now[i]))
					changed.push_back(i);
			Draws::SendWordRuns(changed, [&](std::uint32_t a_from, std::uint32_t a_rows) {
				a_commit.uploads(a_buffer, a_now.data() + a_from, std::size_t(a_rows) * sizeof(Row), std::uint64_t(a_from) * sizeof(Row));
			});
		}

		/** @brief An object whose new geometry has no structure in this run yet keeps its stand-in's row, so it is never without one. */
		void UploadRows(const Api::CommitContext& a_commit, const Resources& a_resources, const World& a_world, std::uint32_t a_slots)
		{
			const auto& scene = a_world.scene;
			std::vector<StandIn> standIns;
			for (const auto& standIn : scene->standIns) {
				const auto& successor = a_world.entries[(scene->rows[standIn.slot].geometry & kRowGeometryMask) - 1];
				const auto state = a_world.entries[standIn.geometry].state;
				if (successor.state != State::Pending)
					continue;
				if (state != State::Pending && state != State::Refused)
					standIns.push_back(standIn);
			}
			const auto& version = a_commit.adopted.Of(a_resources.rows);
			const bool whole = !g.rowsFilled.Holds(version) || !g.rowsScene;
			if (!whole && g.rowsScene == scene && standIns.empty() && !g.rowsStandIns)
				return;
			std::shared_ptr<const std::vector<SlotRow>> rows(scene, &scene->rows);
			if (!standIns.empty()) {
				auto replaced = std::make_shared<std::vector<SlotRow>>(scene->rows);
				for (const auto& standIn : standIns) {
					auto& row = (*replaced)[standIn.slot];
					row.geometry = (row.geometry & ~kRowGeometryMask) | (standIn.geometry + 1);
				}
				rows = std::move(replaced);
			}
			SendRows(a_commit, a_resources.rows, *rows, whole ? nullptr : g.rowsSent.get(), std::min<std::uint32_t>(a_slots, static_cast<std::uint32_t>(rows->size())));
			if (g.rowsScene != scene)
				SendRows(a_commit, a_resources.meshes, scene->meshes, g.rowsScene ? &g.rowsScene->meshes : nullptr, static_cast<std::uint32_t>(scene->meshes.size()), kFirstGeometry);
			g.rowsFilled.Filled(version);
			g.rowsScene = scene;
			g.rowsSent = std::move(rows);
			g.rowsStandIns = static_cast<std::uint32_t>(standIns.size());
		}

		/** @brief A new version of the storage, made as the scene grows, gets a new structure. */
		void TakeTop(const Api::CommitContext& a_commit, const Resources& a_resources, std::uint32_t a_slots)
		{
			const auto& version = a_commit.adopted.Of(a_resources.top);
			if (g.top && g.top->serial == version.serial && g.top->instances == a_slots)
				return;
			auto device = a_resources.device;
			const auto sizes = TopSizes(device, a_commit.adopted.Of(a_resources.instances).version->buffer->GetAPIResource().GetHandle(), a_slots);
			if (sizes.resultDataMaxSizeInBytes > version.bytes || sizes.scratchDataSizeInBytes > a_commit.adopted.Of(a_resources.topScratch).bytes)
				::RenderGraph::Fatal(kOwner, fmt::format("a top level structure of {} instances takes {} bytes and {} of scratch, more than was made for it", a_slots,
												 sizes.resultDataMaxSizeInBytes, sizes.scratchDataSizeInBytes));
			auto top = std::make_shared<Top>();
			top->storage = version.version->buffer;
			top->serial = version.serial;
			top->instances = a_slots;
			top->scratchBytes = sizes.scratchDataSizeInBytes;
			rhi::AccelerationStructureDesc desc{};
			desc.type = rhi::RayTracingAccelerationStructureType::TopLevel;
			desc.storage = top->storage->GetAPIResource().GetHandle();
			desc.sizeBytes = sizes.resultDataMaxSizeInBytes;
			desc.flags = rhi::RTASBuild_PreferFastBuild;
			desc.debugName = "RayScene::Tlas";
			if (!rhi::IsOk(device.CreateAccelerationStructure(desc, top->structure)))
				::RenderGraph::Fatal(kOwner, "the top level structure could not be made");
			rhi::SrvDesc view{};
			view.dimension = rhi::SrvDim::AccelerationStruct;
			// The union's other fields are not zeroed by its initialiser.
			view.accel = {};
			view.accel.accelerationStructure = top->structure->GetHandle();
			top->view = ShaderBindings::CreateShaderResourceView(rhi::Resource{}, top->storage, view);
			if (!top->view)
				::RenderGraph::Fatal(kOwner, "the top level structure has no descriptor");
			g.top = std::move(top);
		}

		/** @brief Holds the meshes that no object slot has like the scene's, but always as the nearest. a_sourceOf: by mesh slot. */
		void TakeMeshes(const Api::CommitContext& a_commit, const Resources& a_resources, World& a_world, std::uint32_t a_first, std::uint32_t a_count, MeshSource (*a_sourceOf)(std::uint32_t))
		{
			bool changed = false;
			for (std::uint32_t index = a_first; index < a_first + a_count; ++index) {
				const auto source = a_sourceOf(index - a_first);
				auto& entry = a_world.entries[index];
				if (source.vertices ? entry.geometry && entry.geometry->key.SameBuffers(source.key) && entry.geometry->key.indexCount == source.key.indexCount : !entry.geometry)
					continue;
				changed = true;
				LetGo(a_world, index);
				if (!source.vertices)
					continue;
				auto inputs = std::make_shared<const GeometryInputs>(GpuResources::RangeOf(*source.vertices), GpuResources::RangeOf(*source.indices));
				auto geometry = std::make_shared<Geometry>();
				geometry->key = source.key;
				if (inputs->vertices && inputs->indices && source.key.vertexStride)
					geometry->key.vertexCount = static_cast<std::uint32_t>(inputs->vertices->Size() / source.key.vertexStride);
				geometry->ranges = { { 0, source.key.indexCount } };
				entry.geometry = std::move(geometry);
				entry.distance = 0.0f;
				// The passes that place them have the buffers from the tables the draws read.
				const MeshRow row{ .layout = VertexLayoutOf(source.vertexDesc, source.key.vertexStride) };
				a_commit.uploads(a_resources.meshes, &row, sizeof(row), std::uint64_t(index) * sizeof(row));
				if (!entry.geometry->key.vertexCount || source.key.indexCount < 3) {
					Refuse(entry, "it has no triangles, or its buffers are not in the pool");
					continue;
				}
				entry.inputs = std::move(inputs);
				a_world.pending.push_back(index);
			}
			if (!changed)
				return;
			a_world.cutStale = true;
			DropLeft(a_world);
			SortPending(a_world);
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Depth || !g.adopted)
				return;
			const auto* resources = Extensions::SceneResourcesOf<Resources>(a_commit.scene, resourcesId);
			auto* host = RenderGraphRuntime::Get().Host();
			if (!resources || !host)
				return;
			const std::uint32_t slots = SlotsOf(*resources, a_commit.adopted);
			if (!slots || g.adopted->rows.size() > slots)
				return;
			DCLF_ZONE("CS.DCLF.RayScene.Commit");
			++g.stamp;
			if (!g.world) {
				const auto cleanup = org::host::ResourceCleanup(*host);
				if (!cleanup)
					::RenderGraph::Fatal(kOwner, "the render graph's host has no cleanup queue");
				g.world = cleanup->Make<World>(ArenaLimit());
				for (std::uint32_t index = std::exchange(g.addressesUsed, 0u); index--;)
					g.world->addressWrites[index] = 0;
			}
			auto& world = *g.world;
			Harvest(*resources, world);
			TakeScene(world);
			const auto eye = ::Snapshot::FrameCamera::DrawnEye();
			Measure(world, eye);
			TakeTop(a_commit, *resources, slots);
			KeepForFrame();

			auto run = std::make_shared<Run>();
			auto execution = std::make_shared<Execution>();
			run->stamp = g.stamp;
			run->objectCount = static_cast<std::uint32_t>(world.scene->rows.size());
			run->placementsIndex = FrameValues::Get().PlacementsIndex();
			run->anchor = { std::floor(eye.x / kAnchorCell) * kAnchorCell, std::floor(eye.y / kAnchorCell) * kAnchorCell, std::floor(eye.z / kAnchorCell) * kAnchorCell };
			run->top = g.top->structure->GetHandle();
			run->topIndex = g.top->view.Index();
			run->topScratchBytes = g.top->scratchBytes;
			const auto& objects = a_commit.adopted.Of(resources->objects).version;
			run->objectsIndex = objects->buffer->GetSRVInfo(0).slot.index;
			run->shadingIndex = FrameValues::Get().ShadingIndex();
			run->materialRows = a_commit.materialRows;
			run->materialFramesIndex = TextureTransforms::RowsIndex();
			run->mapHides = SceneRenderer::Scene::FrameView::Get().MapHidesWorld();
			// As the depth pass culls: by what the last frame decided for the roots it had in view (RayInstancesCS.hlsl).
			if (Draws::RootRowsCurrent(a_commit.scene)) {
				run->fadeRootsIndex = Draws::CullBindingIndex(Api::CullBindingSlot::RootRows, a_commit.scene, a_commit.frame, a_commit.adopted);
				run->fadeStatesIndex = Draws::CullBindingIndex(Api::CullBindingSlot::RootStates, a_commit.scene, a_commit.frame, a_commit.adopted);
				run->fadeSeedsIndex = Draws::CullBindingIndex(Api::CullBindingSlot::RootSeeds, a_commit.scene, a_commit.frame, a_commit.adopted);
			}
			float fadeEye[4], treeHeight[2];
			Api::LatchRootGlobals(fadeEye, treeHeight);
			std::copy_n(fadeEye, 4, run->fadeEye.begin());
			const std::uint64_t others = world.arena.Bytes() + world.MoreBuildPages();
			world.bodies.SetLimit(std::min(ArenaLimit() / 2, ArenaLimit() - std::min(ArenaLimit(), others)));
			const auto wind = TreeWind::WindOf(a_commit);
			// The distances are to the objects' bounds, and as old as the last measurement.
			world.bodies.LetRest(*world.scene, wind.rows ? wind.reach + kMeasureStep : 0.0f, world.leaving, world.addressWrites);
			world.bodies.Plan({ .device = resources->device, .resources = *resources, .commit = a_commit, .scene = *world.scene, .completed = g.completed->load(std::memory_order_acquire), .eye = { eye.x, eye.y, eye.z }, .wind = wind, .lowered = FrameGlobals::Current().technique.highDetailRange }, run, world.leaving, world.addressWrites);
			if (run->poses)
				FrameValues::Get().AfterValues([run](const DrawnChanges& a_changes) { ChoosePoses(a_changes, run, *run->poses); });
			std::uint32_t room = slots - std::min(slots, run->objectCount);
			if (MostGrass()) {
				TakeMeshes(a_commit, *resources, world, 0, kMaxGrassMeshes, &GrassMesh);
				run->grass = PlanGrass(room);
				room -= std::max(run->grass.most, run->grass.buckets);
			}
			TakeMeshes(a_commit, *resources, world, kFirstTreeLodMesh, kMaxTreeLodMeshes, &TreeLodMesh);
			run->treeLod = PlanTreeLod(room);
			world.limit = ArenaLimit() - std::max(world.bodies.PageBytes(), BodyReserve());
			KeepNearest(world);
			std::optional<Batch> batch;
			Pick(a_commit, *resources, world, *run, execution->inputs, batch);
			if (!world.leaving.structures.empty() || !world.leaving.positions.empty())
				world.releases.push_back({ g.stamp, std::exchange(world.leaving, {}) });
			SendAddresses(a_commit, *resources, world);
			UploadRows(a_commit, *resources, world, slots);
			if (batch) {
				batch->run = run;
				world.batches[run->region] = std::move(batch);
			}
			execution->run = run;
			execution->world = g.world;
			execution->top = g.top;
			execution->objects = objects;
			execution->scene = world.scene;
			execution->descriptors = a_commit.descriptors;
			execution->completed = g.completed;
			g.last = execution;
			g.runStep = a_commit.frame;
			a_commit.executionOwners.push_back(std::move(execution));
			resources->runs.Store(org::host::CurrentRun(*host), std::shared_ptr<const Run>(run));
		}

		void InstallScene(std::shared_ptr<const void> a_scene)
		{
			g.adopted = std::static_pointer_cast<const Scene>(std::move(a_scene));
		}

		/** @brief What a run still uses goes with that run. */
		void EndWorld()
		{
			g.adopted.reset();
			g.rowsScene.reset();
			g.rowsSent.reset();
			g.rowsStandIns = 0;
			g.rowsFilled = {};
			g.runStep = ~0u;
			KeepForFrame();
			if (g.world)
				g.ended = g.world;
			g.world.reset();
		}

		namespace H = ::Snapshot::Holders;
		[[maybe_unused]] const bool g_structureHolders = H::Register({ .name = "DCLF.RayScene.Structures", .bound = H::Bound::World, .side = H::Side::Render, .count = [] {
																		  H::Count count{};
																		  if (!g.world)
																			  return count;
																		  const auto& world = *g.world;
																		  count.items = std::ranges::count_if(world.entries, [](const auto& a_entry) { return a_entry.state == State::Building || a_entry.state == State::Built || a_entry.state == State::Compacting || a_entry.state == State::Ready; });
																		  count.bytes = world.arena.Used() + world.fullSize.Used() + world.bodies.UsedBytes();
																		  return count;
																	  },
			.holds = "a bottom level acceleration structure of the ray scene",
			.end = &EndWorld,
			.endSide = H::Side::Render,
			.order = H::EndOrder::IndirectDraws });
		[[maybe_unused]] const bool g_geometryHolders = H::Register({ .name = "DCLF.RayScene.Geometries", .bound = H::Bound::World, .side = H::Side::Any, .count = [] { return H::Count{ .items = H::Live<Geometry>::Alive() }; }, .holds = "a distinct geometry of the ray scene, with its vertex and index ranges until it is built", .end = &EndWorld, .endSide = H::Side::Render, .order = H::EndOrder::IndirectDraws });
		[[maybe_unused]] const bool g_pageHolders = H::Register({ .name = "DCLF.RayScene.Pages", .bound = H::Bound::World, .side = H::Side::Render, .count = [] {
																	 const std::uint64_t bytes = g.world ? g.world->arena.Bytes() + g.world->fullSize.Bytes() + g.world->bodies.PageBytes() : 0;
																	 return H::Count{ .items = (bytes + kPageBytes - 1) / kPageBytes, .bytes = bytes };
																 },
			.holds = "a page of acceleration structures",
			.end = &EndWorld,
			.endSide = H::Side::Render,
			.order = H::EndOrder::IndirectDraws });
	}

	void AppendTriangles(std::vector<rhi::RayTracingGeometryDesc>& a_out, const GeometryKey& a_key, const std::vector<IndexRange>& a_ranges, const GeometryInputs& a_inputs)
	{
		for (const auto& range : a_ranges) {
			auto& geometry = a_out.emplace_back();
			geometry.type = rhi::RayTracingGeometryType::Triangles;
			geometry.flags = rhi::RTGeometry_Opaque;
			auto& triangles = geometry.triangles;
			triangles.vertexBuffer = { a_inputs.vertices->Resource()->GetAPIResource().GetHandle(), a_inputs.vertices->Offset(), std::uint64_t(a_key.vertexCount) * a_key.vertexStride };
			triangles.vertexStride = a_key.vertexStride;
			triangles.vertexFormat = rhi::Format::R32G32B32_Float;
			triangles.vertexCount = a_key.vertexCount;
			triangles.indexBuffer = { a_inputs.indices->Resource()->GetAPIResource().GetHandle(), a_inputs.indices->Offset() + std::uint64_t(range.first) * 2, std::uint64_t(range.count) * 2 };
			triangles.indexFormat = rhi::Format::R16_UInt;
			triangles.indexCount = range.count;
		}
	}

	rhi::AccelerationStructureBuildInputs BottomInputs(rhi::Span<rhi::RayTracingGeometryDesc> a_geometries)
	{
		rhi::AccelerationStructureBuildInputs inputs{};
		inputs.type = rhi::RayTracingAccelerationStructureType::BottomLevel;
		inputs.flags = StructureSet::kBottomFlags;
		inputs.geometries = a_geometries;
		return inputs;
	}

	bool MakeStructure(rhi::Device a_device, Structure& a_out, std::uint64_t a_bytes, rhi::RayTracingAccelerationStructureBuildFlags a_flags, const char* a_name)
	{
		rhi::AccelerationStructureDesc desc{};
		desc.type = rhi::RayTracingAccelerationStructureType::BottomLevel;
		desc.storage = a_out.place.page->buffer->GetAPIResource().GetHandle();
		desc.storageOffset = a_out.place.offset;
		desc.sizeBytes = a_bytes;
		desc.flags = a_flags;
		desc.debugName = a_name;
		if (!rhi::IsOk(a_device.CreateAccelerationStructure(desc, a_out.structure)))
			return false;
		a_out.address = a_device.GetAccelerationStructureDeviceAddress(a_out.structure->GetHandle());
		return a_out.address != 0;
	}

	std::shared_ptr<org::Buffer> MakeBuffer(const char* a_name, std::uint64_t a_bytes, rhi::HeapType a_heap, bool a_written, bool a_structures)
	{
		auto buffer = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Persistent, a_heap, a_bytes, a_written);
		buffer->SetAllowAlias(false);
		buffer->SetAccelerationStructureStorage(a_structures);
		buffer->SetName(a_name);
		buffer->Materialize();
		return buffer;
	}

	std::function<std::shared_ptr<org::Buffer>(std::uint64_t)> PagesOf(const char* a_name, bool a_structures)
	{
		return [a_name, a_structures](std::uint64_t a_bytes) { return MakeBuffer(a_name, a_bytes, rhi::HeapType::DeviceLocal, true, a_structures); };
	}

	rhi::AccelerationStructureBuildInputs TopInputs(rhi::RayTracingGeometryDesc& a_geometry, rhi::ResourceHandle a_instances, std::uint32_t a_count)
	{
		a_geometry.type = rhi::RayTracingGeometryType::Instances;
		a_geometry.instances.instanceBuffer = { a_instances, 0, std::uint64_t(a_count) * sizeof(rhi::PackedRayTracingInstanceDesc) };
		a_geometry.instances.stride = sizeof(rhi::PackedRayTracingInstanceDesc);
		a_geometry.instances.count = a_count;
		rhi::AccelerationStructureBuildInputs inputs{};
		inputs.type = rhi::RayTracingAccelerationStructureType::TopLevel;
		inputs.flags = rhi::RTASBuild_PreferFastBuild;
		inputs.geometries = { &a_geometry, 1 };
		return inputs;
	}

	std::shared_ptr<const Resources> ResourcesOf(const Draws::SceneBuffers& a_scene)
	{
		using namespace StructureSet;
		return Extensions::SharedSceneResourcesOf<Resources>(a_scene, resourcesId);
	}

	LastRun NewestRun(std::uint32_t a_frame)
	{
		using namespace StructureSet;
		return g.last && g.runStep == a_frame ? LastRun{ g.last->run, g.last } : LastRun{};
	}

	Api::RaySceneAccess Access()
	{
		using namespace StructureSet;
		Api::RaySceneAccess access{};
		auto* host = RenderGraphRuntime::Get().Host();
		if (!Wanted() || !host || !Available(org::host::Device(*host)))
			return access;
		if (!std::exchange(g.published, true))
			PublishedResources::Publish(FrameTwin());
		access.available = true;
		access.built = g.last && g.runStep == SceneRenderer::Scene::FrameView::Get().SceneStep();
		return access;
	}

	void RegisterStructures(Api::InstallContext& a_context)
	{
		RegisterRegistry(a_context, &StructureSet::InstallScene);
		if (!Wanted())
			return;
		StructureSet::resourcesId = a_context.RegisterSceneResources({ .name = "ray scene", .setup = &StructureSet::Setup, .require = &StructureSet::Require, .postInputs = &StructureSet::PostInputs, .inputWords = StructureSet::kInputWords });
		a_context.RegisterCommitHook({ .name = "ray scene", .commit = &StructureSet::Commit });
	}
}
