// The ray scene's structures on the render thread: what the adopted scene needs, what the next run builds and compacts within its
// limits, and what the GPU is done with. A run's results are its own evidence: a structure's address reaches the instances in the
// same commands that build the structure, and its state moves on only once the run's stamp came back.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayArena.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayBodies.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/DrawnChanges.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include "Buffer.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/Native/WorldPass.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/Runtime/ResourceCleanupQueue.h>
#include <Resources/RangePool.h>
#include <rhi_feature_info.h>

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace StructureSet
	{
		constexpr std::string_view kOwner = "DCLF ray scene";
		constexpr std::uint32_t kInitialSlots = 65'536;
		constexpr std::uint64_t kPageBytes = 64ull << 20;
		constexpr float kAnchorCell = 4096.0f;
		// How far the eye goes before the meshes are measured again, while there is no room for all of them, or trees that rest far away.
		constexpr float kMeasureStep = 1024.0f;
		constexpr auto kBottomFlags = static_cast<rhi::RayTracingAccelerationStructureBuildFlags>(rhi::RTASBuild_AllowCompaction | rhi::RTASBuild_PreferFastTrace);

		Api::SceneResourcesId resourcesId;                                                                                 // install
		Api::SwitchId dropSwitch, shiftAnchorSwitch, skipAlphaSwitch, lateMoversSwitch, skipFadesSwitch, lateSkinsSwitch, otherWindSwitch, highLandSwitch, solidSurfacesSwitch, keepPosesSwitch, poseAllSwitch;  // install
		constexpr std::uint32_t kTestSkipAlpha = 1u << 0, kTestLateMovers = 1u << 1, kTestSkipFades = 1u << 2, kTestSolidSurfaces = 1u << 3;                                    // as RayInstancesCS.hlsl has them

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
			Structure current, next;  // next: the compacted one, while Compacting
			std::uint64_t builtBytes = 0, compactedBytes = 0;
			float distance = FLT_MAX;  // from the eye to the nearest object with it, as last measured
			std::uint32_t slot = 0;    // that object's
			bool replacing = false;    // an object has a stand-in until this is built
			bool standIn = false;      // an object's stand-in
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

		/** @brief What one world's structures are. Runs keep it, so it goes once the GPU is done with the last of them. */
		struct World
		{
			explicit World(const Resources& a_resources, std::uint64_t a_arenaLimit) :
				limit(a_arenaLimit), buildArena(a_resources.buildPage), fullSize(kPageBytes, 0, PagesOf("RayScene::FullSizeArena", true)), arena(kPageBytes, a_arenaLimit, PagesOf("RayScene::BlasArena", true)), bodies(a_arenaLimit / 2)
			{}

			/** @brief A place for a structure as it is built. a_grow: beside the build page there may be pages for more. */
			Arena::Range BuildPlace(std::uint64_t a_bytes, bool a_grow)
			{
				auto place = buildArena.Allocate(a_bytes);
				if (place || !a_grow)
					return place;
				// A compacted structure is never larger than what it is made from. So with as much left as these pages take, all in them finds a place.
				const std::uint64_t left = limit - std::min(limit, arena.Bytes());
				// Only whole pages: what a tight budget has left is for compacted structures.
				fullSize.SetLimit(left / 2 >= fullSize.Bytes() + kPageBytes ? left / 2 : 0);
				return fullSize.Allocate(a_bytes);
			}
			Arena::Range CompactedPlace(std::uint64_t a_bytes)
			{
				arena.SetLimit(limit - std::min(limit, fullSize.Bytes()));
				return arena.Allocate(a_bytes);
			}

			/** @brief The video memory of the pages. */
			std::uint64_t PageBytes() const { return arena.Bytes() + fullSize.Bytes() + buildArena.Bytes() + bodies.PageBytes() + grass.PageBytes() + treeLod.PageBytes(); }

			std::uint64_t limit = 0;  // for the pages beside the build page
			// Structures are built in the build page, and in pages of their own while the budget has room: a place comes back only two trips to
			// the GPU later, so one page would tie the meshes a second to the frame time. Compacted ones never share a page with them, so these
			// pages empty and go.
			Arena buildArena, fullSize, arena;
			std::vector<Entry> entries;                            // by geometry index
			Bodies bodies;                                         // the deformed objects among them
			MeshSet grass{ "RayScene::Grass", kMaxGrassMeshes };
			MeshSet treeLod{ "RayScene::TreeLod", kMaxTreeLodMeshes };
			std::map<std::uint32_t, std::uint64_t> addressWrites;  // of this commit, by geometry index
			std::shared_ptr<const Scene> scene;                    // the one entries follow
			std::vector<std::uint32_t> pending;                    // nearest first, once measured
			std::vector<std::uint32_t> uncompacted;                // the Built ones
			std::vector<std::uint32_t> unlisted;                   // Pending ones no object of the tables had when their turn came. The next scene lists them again
			std::array<std::optional<Batch>, kRegions> batches;
			struct Release
			{
				std::uint32_t stamp = 0;  // the first run without them
				std::vector<Structure> structures;
				std::vector<Arena::Range> positions;
			};
			std::deque<Release> releases;
			std::uint64_t measureAsked = 0, measured = 0;  // questions for the objects' bounds
			RE::NiPoint3 measuredFrom;                     // the eye, at the last answer
			std::shared_ptr<const Scene> measuredScene;    // the scene, then
			std::uint32_t evicted = 0;                     // the last run that took structures away to make room
			std::uint32_t bodiesEvicted = 0;               // likewise, of deformed objects
			bool overBudget = false;
			bool started = false;  // the last commit started a batch
			// For the log: how long meshes have waited to be built, and what held the runs back.
			struct Backlog
			{
				std::chrono::steady_clock::time_point since;
				std::uint32_t firstRun = 0, most = 0, built = 0;
				std::uint32_t noRegion = 0, noRoom = 0, runLimit = 0;  // runs that stopped for it
				std::uint64_t peakBytes = 0;
			};
			std::optional<Backlog> backlog;
		};

		/** @brief The top level structure over one version of its storage. */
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
		struct Agreement
		{
			std::uint32_t asked = 0;                     // frames that still get one
			Surface surface = Surface::Solid;            // Check::surface of those
			std::shared_ptr<const Execution> execution;  // the depth epoch's, from its commit to the colour epoch's
			std::shared_ptr<Check> check;                // likewise
			std::deque<std::shared_ptr<Check>> out;      // those whose results are waited for, oldest first
		};

		// Render thread, except completed.
		struct RenderState
		{
			std::shared_ptr<const Scene> adopted;
			std::shared_ptr<World> world;
			std::weak_ptr<World> ended;  // the last world, while a run still uses it
			std::shared_ptr<Top> top;
			std::uint32_t stamp = 0;
			// The newest run that was submitted whole and that the GPU is done with.
			std::shared_ptr<std::atomic<std::uint32_t>> completed = std::make_shared<std::atomic<std::uint32_t>>(0u);
			std::uint32_t addressesUsed = 0;  // indices whose address may not be 0
			org::services::FilledVersion rowsFilled;
			std::shared_ptr<const Scene> rowsScene;                   // the scene the rows and the meshes buffer hold
			std::shared_ptr<const std::vector<SlotRow>> rowsSent;     // the rows it holds: the scene's, or a copy with stand-ins
			std::uint32_t rowsStandIns = 0;                           // the stand-ins in them
			std::uint64_t standInFrames = 0;                          // of this world: stand-ins by the runs they were in
			std::uint64_t uncoveredFrames = 0;                        // likewise, objects whose ranges changed and that had no structure at all
			std::shared_ptr<Execution> last;                          // the newest run's. The next commit lets go of it (KeepForFrame)
			std::uint32_t runStep = ~0u;                              // the scene step of the newest run
			std::unique_ptr<GraphResources::StructuredBuffer> frame;  // RayScene::Frame. Made once.
			bool published = false;
			Agreement agreement;
		};
		// Never destroyed: the device is gone before static objects are.
		RenderState& g = *new RenderState;

		/** @brief Lives as long as a run's execution, and keeps what the run uses. */
		struct Execution
		{
			std::shared_ptr<const Run> run;
			std::shared_ptr<const World> world;
			std::shared_ptr<const Top> top;
			std::shared_ptr<const void> objects;  // the ObjectRows' version
			std::shared_ptr<const Scene> scene;   // the ranges its deformed objects read
			std::shared_ptr<const void> payload;  // the textures and samplers the rows name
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

		/** @brief Lives as long as the execution of a checked colour epoch. The depth epoch's execution lives as long, so nothing it traces is freed. */
		struct CheckExecution
		{
			std::shared_ptr<const Check> check;
			std::shared_ptr<const Execution> depth;
			~CheckExecution() { check->ended.store(true, std::memory_order_release); }
		};

		/**
		 * @brief Lets go of the newest run once the GPU is done with the current frame. Until this commit, passes of any epoch could
		 * trace what that run built: those later in its frame, and those of this frame before its depth epoch.
		 */
		void KeepForFrame()
		{
			if (g.last)
				::Snapshot::Retire::AfterThisFrame(::Snapshot::Retire::Lane::Render, std::exchange(g.last, nullptr));
		}

		/** @brief RayScene::Frame, which outlives any scene, so a pass outside DCLF can declare it at its setup. */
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

		std::uint32_t DropEvery()
		{
			const auto& value = SwitchValue(dropSwitch);
			std::uint32_t every = 0;
			std::from_chars(value.data(), value.data() + value.size(), every);
			return every;
		}

		/** @brief Where structures are built: a share of the budget, and room for the largest meshes. */
		std::uint64_t BuildPageBytes() { return std::clamp<std::uint64_t>(BudgetBytes() / 4, 8ull << 20, 32ull << 20); }
		std::uint64_t ArenaLimit() { return BudgetBytes() > BuildPageBytes() ? BudgetBytes() - BuildPageBytes() : 0; }
		/** @brief What is kept for the deformed objects' pages. They may take more where the others leave room, up to half. */
		std::uint64_t BodyReserve() { return ArenaLimit() / 4; }

		rhi::AccelerationStructurePrebuildInfo TopSizes(rhi::Device a_device, rhi::ResourceHandle a_instances, std::uint32_t a_count)
		{
			rhi::RayTracingGeometryDesc geometry{};
			rhi::AccelerationStructurePrebuildInfo sizes{};
			const auto inputs = TopInputs(geometry, a_instances, a_count);
			// Sizes are asked for counts past the buffer's end too. A size query reads no instance, so it names only the first.
			geometry.instances.instanceBuffer.size = geometry.instances.stride;
			if (!rhi::IsOk(a_device.GetAccelerationStructurePrebuildInfo(inputs, sizes)) || !sizes.resultDataMaxSizeInBytes)
				::RenderGraph::Fatal(kOwner, fmt::format("the device gave no sizes for a top level structure of {} instances", a_count));
			return sizes;
		}

		std::shared_ptr<void> Setup(const Api::SceneResourcesSetup& a_setup)
		{
			auto device = a_setup.device;
			if (!Available(device))
				return nullptr;
			auto made = std::make_shared<Resources>();
			made->device = device;
			::RayTracingFeatureInfo info{};
			if (rhi::IsOk(device.QueryFeatureInfo(&info.header)))
				made->scratchAlignment = std::max<std::uint64_t>(info.scratchAlignment, 256);
			const std::uint32_t slots = a_setup.smallStart ? 1024u : kInitialSlots;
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
			made->buildPage = MakeBuffer("RayScene::BuildPage", BuildPageBytes(), rhi::HeapType::DeviceLocal, true, true);
			made->sizes = a_setup.StructuredBuffer(kMaxBuilds, kSizeBytes, "RayScene::Sizes", true);
			made->treeLodMeshes = a_setup.StructuredBuffer(kMaxTreeLodMeshes, sizeof(MeshSetRow), "RayScene::TreeLodMeshes");
			if (MostGrass()) {
				made->grassMeshes = a_setup.StructuredBuffer(kMaxGrassMeshes, sizeof(MeshSetRow), "RayScene::GrassMeshes");
				made->grassRings = a_setup.StructuredBuffer(kGrassRings, 4, "RayScene::GrassRings", true);
			}
			made->frame = FrameTwin().Graph();
			made->addressUpload = MakeBuffer("RayScene::AddressUpload", std::uint64_t(kRegions) * kUploadRegionBytes, rhi::HeapType::Upload, false);
			made->readback = org::RunReadback::CreateRegions("RayScene::Readback", kReadbackBytes, kRegions, ::RenderGraph::FatalHandler(kOwner));
			made->weights = a_setup.StructuredBuffer(kWeightRows, 4, "RayScene::Weights", true);
			made->weightsReadback = org::RunReadback::CreateRegions("RayScene::WeightsReadback", kWeightRows * 4, kWeightRegions, ::RenderGraph::FatalHandler(kOwner));
			if (Verifying()) {
				made->agreement = a_setup.StructuredBuffer(kAgreementWords, 4, "RayScene::Agreement", true);
				made->agreementReadback = org::RunReadback::CreateRegions("RayScene::AgreementReadback", kAgreementWords * 4, kAgreementRegions, ::RenderGraph::FatalHandler(kOwner));
				made->poseCheck = a_setup.StructuredBuffer(kPoseCheckRows, 4, "RayScene::PoseCheck", true);
				made->poseCheckReadback = org::RunReadback::CreateRegions("RayScene::PoseCheckReadback", kPoseCheckRows * 4, kPoseCheckRegions, ::RenderGraph::FatalHandler(kOwner));
			}
			logger::info("[RayScene] made for {} object slots: {:.1f} MB of top level structure and {:.1f} MB of its scratch memory, a {} MB build page and up to {} MB of other pages", slots,
				made->top->Current()->buffer->GetSize() / 1048576.0, made->topScratch->Current()->buffer->GetSize() / 1048576.0, BuildPageBytes() >> 20, ArenaLimit() >> 20);
			return made;
		}

		void RegisterGraph(const Api::SceneResourcesGraph& a_graph)
		{
			const auto& made = a_graph.State<Resources>();
			for (const auto& buffer : { made.addresses, made.meshes, made.ranges, made.parts, made.scratch, made.buildPage, made.sizes, made.addressUpload, made.treeLodMeshes, made.grassMeshes, made.grassRings, made.agreement, made.weights, made.poseCheck })
				if (buffer)
					Draws::Register(a_graph.graph, org::ResourceIdentifier(buffer->GetName()), buffer);
			Draws::Register(a_graph.graph, org::ResourceIdentifier(made.frame->GetName()), made.frame);
		}

		void Require(const Api::SceneResourcesRequirements& a_requirements)
		{
			const auto& made = a_requirements.State<Resources>();
			Draws::UnitGroup{}.Add(made.rows).Add(made.objects).Add(made.instances).Add(made.top).Add(made.topScratch).Require(a_requirements.build, a_requirements.objectRows + MostGrass() + TreeLodRoom());
		}

		/** @brief The object slots every buffer of the adopted set holds. */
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

		/** @brief Asks for the objects' bounds, which Measure sorts the waiting geometries by. */
		void AskMeasure(World& a_world)
		{
			++a_world.measureAsked;
			(void)FrameValues::Get().TakeRaySceneSpheres();  // an answer to an older question
			FrameValues::Get().RequestRaySceneSpheres();
		}

		/** @brief Sends the addresses this commit cleared, and those of the deformed objects. Each once: the order of two copies is open. */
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

		/** @brief The order the waiting geometries are built in: those an object has a stand-in for, then the nearest. */
		void SortPending(World& a_world)
		{
			SortByDistance(a_world, a_world.pending);
			std::stable_partition(a_world.pending.begin(), a_world.pending.end(), [&](std::uint32_t a_index) { return a_world.entries[a_index].replacing; });
		}

		/** @brief Follows the adopted scene: new geometries wait for a build, and those that left are released once this run replaced them. */
		void TakeScene(World& a_world)
		{
			if (a_world.scene == g.adopted)
				return;
			a_world.scene = g.adopted;
			const auto& geometries = a_world.scene->geometries;
			World::Release release{ .stamp = g.stamp };
			// Those whose geometry left with their object go below.
			bool left = !a_world.unlisted.empty(), came = false;
			a_world.pending.insert(a_world.pending.end(), a_world.unlisted.begin(), a_world.unlisted.end());
			a_world.unlisted.clear();
			if (a_world.entries.size() < geometries.size())
				a_world.entries.resize(geometries.size());
			for (std::uint32_t i = 0; i < a_world.entries.size(); ++i) {
				auto& entry = a_world.entries[i];
				const auto& wanted = i < geometries.size() ? geometries[i] : nullptr;
				if (entry.geometry == wanted)
					continue;
				if (entry.geometry) {
					left = true;
					for (auto* structure : { &entry.current, &entry.next })
						if (structure->place)
							release.structures.push_back(std::move(*structure));
					a_world.addressWrites[i] = 0;
					if (entry.state == State::Deformed)
						a_world.bodies.Remove(i, release.structures, release.positions);
				}
				entry = {};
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
			if (left) {
				std::erase_if(a_world.pending, [&](std::uint32_t a_index) { return !a_world.entries[a_index].geometry || a_world.entries[a_index].state != State::Pending; });
				std::sort(a_world.pending.begin(), a_world.pending.end());
				a_world.pending.erase(std::unique(a_world.pending.begin(), a_world.pending.end()), a_world.pending.end());
				std::erase_if(a_world.uncompacted, [&](std::uint32_t a_index) { return a_world.entries[a_index].state != State::Built; });
			}
			if (!release.structures.empty() || !release.positions.empty())
				a_world.releases.push_back(std::move(release));
			for (auto& entry : a_world.entries)
				entry.replacing = entry.standIn = false;
			for (const auto& standIn : a_world.scene->standIns) {
				a_world.entries[standIn.geometry].standIn = true;
				a_world.entries[(a_world.scene->rows[standIn.slot].geometry & kRowGeometryMask) - 1].replacing = true;
			}
			SortPending(a_world);
			// Objects that came or went change how near a mesh is, even one that was there before.
			if (came || !a_world.pending.empty())
				AskMeasure(a_world);
		}

		void FreeStructure(Structure& a_structure)
		{
			if (!a_structure.place)
				return;
			a_structure.structure.Reset();
			a_structure.place.arena->Free(a_structure.place);
			a_structure = {};
		}

		/** @brief Puts the batches whose run is done, or was let go, into the entries' states. */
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
					// This run's top level structure names the compacted one, and the GPU is done with every run before it.
					FreeStructure(entry->current);
					entry->current = std::exchange(entry->next, {});
					entry->state = State::Ready;
				}
				if (again)
					AskMeasure(a_world);
				batch.reset();
			}
			while (!a_world.releases.empty() && Completed(a_world.releases.front().stamp)) {
				for (auto& structure : a_world.releases.front().structures)
					FreeStructure(structure);
				for (const auto& place : a_world.releases.front().positions)
					place.arena->Free(place);
				a_world.releases.pop_front();
			}
		}

		/** @brief Finds how near the eye every geometry's nearest object is, once the bounds asked for are here, and sorts the waiting ones by it. */
		void Measure(World& a_world, const RE::NiPoint3& a_eye)
		{
			if (a_world.measured == a_world.measureAsked) {
				if ((a_world.overBudget || a_world.bodies.FollowDistances()) && a_eye.GetDistance(a_world.measuredFrom) > kMeasureStep)
					AskMeasure(a_world);
				return;
			}
			const auto spheres = FrameValues::Get().TakeRaySceneSpheres();
			if (!spheres)
				return;
			a_world.measured = a_world.measureAsked;
			a_world.measuredFrom = a_eye;
			a_world.measuredScene = a_world.scene;
			for (auto& entry : a_world.entries)
				entry.distance = FLT_MAX;
			const auto& rows = a_world.scene->rows;
			for (std::size_t slot = 0; slot < rows.size(); ++slot) {
				const std::uint32_t held = rows[slot].geometry & kRowGeometryMask;
				if (!held)
					continue;
				float distance = FLT_MAX;
				if (slot < spheres->sphere.size()) {
					const auto& sphere = spheres->sphere[slot];
					const float dx = sphere[0] - a_eye.x, dy = sphere[1] - a_eye.y, dz = sphere[2] - a_eye.z;
					distance = std::max(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - std::fabs(sphere[3]));
				}
				if (rows[slot].swaying)
					a_world.entries[rows[slot].swaying - 1].distance = distance;
				auto& entry = a_world.entries[held - 1];
				if (distance <= entry.distance) {
					entry.distance = distance;
					entry.slot = static_cast<std::uint32_t>(slot);
				}
			}
			SortPending(a_world);
			a_world.bodies.SetDistances([&](std::uint32_t a_index) { return a_world.entries[a_index].distance; });
		}

		/**
		 * @brief Takes structures away for nearer geometries, when the budget has no room left. a_unfit are the built ones without a place in
		 * the arena, nearest first. Each may have the room of compacted ones farther than itself. The ones that get none stay where they were
		 * built, where they make room for nearer geometries that wait. Only a nearer geometry replaces one, so this comes to an end.
		 */
		void MakeRoom(World& a_world, const std::vector<std::uint32_t>& a_unfit, bool a_buildPageFull)
		{
			// The room of the last ones is there once the GPU is done with them.
			if (a_unfit.empty() || a_world.measured != a_world.measureAsked || !Completed(a_world.evicted))
				return;
			if (a_world.measuredScene != a_world.scene) {
				AskMeasure(a_world);
				return;
			}
			std::vector<std::uint32_t> evicted;
			std::vector<std::uint32_t> compacted;  // nearest first, like the others
			for (std::uint32_t i = 0; i < a_world.entries.size(); ++i)
				if (const auto& entry = a_world.entries[i]; entry.state == State::Ready && !entry.standIn && entry.distance > a_world.entries[a_unfit.front()].distance)
					compacted.push_back(i);
			SortByDistance(a_world, compacted);
			std::size_t served = 0;
			for (; served < a_unfit.size(); ++served) {
				const auto& entry = a_world.entries[a_unfit[served]];
				std::uint64_t room = 0;
				while (room < entry.compactedBytes && !compacted.empty() && a_world.entries[compacted.back()].distance > entry.distance) {
					room += a_world.entries[compacted.back()].current.place.bytes;
					evicted.push_back(compacted.back());
					compacted.pop_back();
				}
				if (room < entry.compactedBytes)
					break;
			}
			std::size_t last = a_unfit.size();
			for (const std::uint32_t index : a_world.pending) {
				if (a_world.entries[index].replacing)
					continue;
				// A stand-in goes with its object's new geometry, not to make room.
				while (last > served && a_world.entries[a_unfit[last - 1]].standIn)
					--last;
				if (!a_buildPageFull || last == served || a_world.entries[a_unfit[last - 1]].distance <= a_world.entries[index].distance)
					break;
				evicted.push_back(a_unfit[--last]);
			}
			if (evicted.empty())
				return;
			std::sort(evicted.begin(), evicted.end());
			World::Release release{ .stamp = g.stamp };
			for (const std::uint32_t index : evicted) {
				auto& entry = a_world.entries[index];
				release.structures.push_back(std::exchange(entry.current, {}));
				entry.state = State::Pending;
				entry.geometry->available.store(false, std::memory_order_release);
				a_world.pending.push_back(index);
			}
			std::erase_if(a_world.uncompacted, [&](std::uint32_t a_index) { return a_world.entries[a_index].state != State::Built; });
			SortPending(a_world);
			for (const std::uint32_t index : evicted)
				a_world.addressWrites[index] = 0;
			a_world.releases.push_back(std::move(release));
			a_world.evicted = g.stamp;
		}

		/**
		 * @brief The ranges of a geometry whose structure was taken away, from an object that has it: the one that was nearest, or any
		 * other of the scene's. The scene is older than the tables, so none may have it any more: null, and the next scene tells.
		 */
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

		/** @brief Gives a_run the compactions and builds that fit its limits. */
		void Pick(const Api::CommitContext& a_commit, const Resources& a_resources, World& a_world, Run& a_run, std::vector<std::shared_ptr<const GeometryInputs>>& a_inputs, std::optional<Batch>& a_batch)
		{
			a_world.started = false;
			const auto free = std::find_if(a_world.batches.begin(), a_world.batches.end(), [](const auto& a_out) { return !a_out; });
			auto* const backlog = a_world.backlog ? &*a_world.backlog : nullptr;
			if (backlog && free == a_world.batches.end())
				++backlog->noRegion;
			// The last world's structures are in the build page until the GPU is done with them.
			if (free == a_world.batches.end() || !g.ended.expired())
				return;
			a_world.overBudget = false;
			auto device = a_resources.device;
			Batch batch;
			std::vector<std::uint64_t> addresses;
			std::vector<std::uint32_t> rangeStarts;
			const std::uint32_t dropEvery = DropEvery();
			const auto write = [&](std::uint32_t a_index, std::uint64_t a_address) {
				a_run.addressIndices.push_back(a_index);
				addresses.push_back(dropEvery && a_index % dropEvery == 0 ? 0 : a_address);
			};
			// Nearest first, and none passes one that has no room: it would take what is being freed for the nearer one.
			SortByDistance(a_world, a_world.uncompacted);
			std::vector<std::uint32_t> unfit;
			std::erase_if(a_world.uncompacted, [&](std::uint32_t a_index) {
				auto& entry = a_world.entries[a_index];
				if (batch.compactions.size() >= kMaxCompactions)
					return false;
				if (unfit.empty())
					entry.next.place = a_world.CompactedPlace(entry.compactedBytes);
				if (!entry.next.place) {
					a_world.overBudget = true;
					unfit.push_back(a_index);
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
			bool demoted = false, limited = false;
			// Without the distances only those that replace a stand-in go. They are first, and their object is there already.
			const bool measured = a_world.measured == a_world.measureAsked;
			for (; taken < a_world.pending.size() && batch.builds.size() < kMaxBuilds; ++taken) {
				const std::uint32_t index = a_world.pending[taken];
				auto& entry = a_world.entries[index];
				const auto& key = entry.geometry->key;
				const auto& ranges = entry.geometry->ranges;
				if (!measured && !entry.replacing)
					break;
				if (triangles && triangles + key.indexCount / 3 > kBatchTriangles) {
					limited = true;
					break;
				}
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
				const bool fits = sized && sizes.resultDataMaxSizeInBytes <= a_resources.buildPage->GetSize() && sizes.scratchDataSizeInBytes <= kScratchBytes;
				const std::uint64_t scratchBytes = (sizes.scratchDataSizeInBytes + a_resources.scratchAlignment - 1) & ~(a_resources.scratchAlignment - 1);
				const bool room = fits && scratch + scratchBytes <= kScratchBytes;
				if (room)
					entry.current.place = a_world.BuildPlace(sizes.resultDataMaxSizeInBytes, unfit.empty());
				if (!entry.current.place) {
					a_run.geometries.resize(firstGeometry);
					if (fits) {
						limited = !room;
						if (backlog && room)
							++backlog->noRoom;
						// The build page empties by itself while what is built finds a place in the arena, so the mesh is the next one to go. Without
						// one it would hold up nearer ones that have nothing, which may be given room. Its object has the stand-in.
						if (!unfit.empty())
							demoted = std::exchange(entry.replacing, false);
						break;
					}
					Refuse(entry, sized ? "it is larger than the build page or the scratch memory" : "the driver gives no size for it");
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
			if (demoted)
				SortPending(a_world);
			if (backlog) {
				backlog->built += static_cast<std::uint32_t>(batch.builds.size());
				backlog->runLimit += limited || batch.builds.size() >= kMaxBuilds ? 1 : 0;
			}
			MakeRoom(a_world, unfit, batch.builds.empty());
			if (a_run.addressIndices.empty())
				return;
			a_world.started = true;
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

		/** @brief Logs how long a wait for structures took, once nothing waits any more. For the checks. */
		void NoteBacklog(World& a_world)
		{
			if (!Verifying())
				return;
			auto& backlog = a_world.backlog;
			if (a_world.pending.empty()) {
				if (!backlog)
					return;
				const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - backlog->since).count();
				if (seconds >= 1.0)
					logger::info("[RayScene] caught up: at most {} meshes waited, and {} were built in {} runs and {:.1f} s; {} runs had no free batch, {} no room, {} reached a run's limits; at most {:.1f} MB of pages",
						backlog->most, backlog->built, g.stamp - backlog->firstRun, seconds, backlog->noRegion, backlog->noRoom, backlog->runLimit, backlog->peakBytes / 1048576.0);
				backlog.reset();
				return;
			}
			if (!backlog)
				backlog = World::Backlog{ .since = std::chrono::steady_clock::now(), .firstRun = g.stamp };
			backlog->most = std::max(backlog->most, static_cast<std::uint32_t>(a_world.pending.size()));
			backlog->peakBytes = std::max(backlog->peakBytes, a_world.PageBytes());
		}

		/** @brief Sends the rows of a_now that a_buffer does not hold. a_before is what it holds, null for nothing. */
		template <class Row, class Target>
		void SendRows(const Api::CommitContext& a_commit, const Target& a_buffer, const std::vector<Row>& a_now, const std::vector<Row>* a_before, std::uint32_t a_count)
		{
			if (!a_before) {
				a_commit.uploads(a_buffer, a_now.data(), std::size_t(a_count) * sizeof(Row), 0);
				return;
			}
			std::vector<std::uint32_t> changed;
			for (std::uint32_t i = 0; i < a_count; ++i)
				if (i >= a_before->size() || !((*a_before)[i] == a_now[i]))
					changed.push_back(i);
			Draws::SendWordRuns(changed, [&](std::uint32_t a_first, std::uint32_t a_rows) {
				a_commit.uploads(a_buffer, a_now.data() + a_first, std::size_t(a_rows) * sizeof(Row), std::uint64_t(a_first) * sizeof(Row));
			});
		}

		/**
		 * @brief Brings the rows and the meshes buffer to the adopted scene. An object whose new geometry has no structure in this run
		 * yet keeps the row of its stand-in, so it is never without one while its ranges change.
		 */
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
				else
					++g.uncoveredFrames;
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
			if (!scene->meshes.empty() && g.rowsScene != scene)
				SendRows(a_commit, a_resources.meshes, scene->meshes, g.rowsScene ? &g.rowsScene->meshes : nullptr, static_cast<std::uint32_t>(scene->meshes.size()));
			g.rowsFilled.Filled(version);
			g.rowsScene = scene;
			g.rowsSent = std::move(rows);
			g.rowsStandIns = static_cast<std::uint32_t>(standIns.size());
			g.standInFrames += standIns.size();
		}

		/** @brief The top level structure over the adopted storage. A new version of the storage, made as the scene grows, gets a new one. */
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

		/** @brief The first-person camera, which the frame's first-person depth was drawn with. The objects must be in view, or nothing is asked of the check. */
		void SetFirstPersonCamera(Check& a_check, const Run& a_run)
		{
			std::array<float, 16> clip{};
			RE::NiPoint3 eye;
			if (!FirstPerson::DrawnCamera(clip, eye, a_check.depthRange))
				return;
			a_check.clipToEye = ::Snapshot::FrameCamera::Inverse(clip);
			a_check.eye = { eye.x - a_run.anchor[0], eye.y - a_run.anchor[1], eye.z - a_run.anchor[2] };
		}

		void SetCamera(Check& a_check, const Run& a_run)
		{
			a_check.placementsIndex = a_run.placementsIndex;
			const auto& block = ::Snapshot::FrameCamera::Main();
			std::array<float, 16> clip{};
			std::memcpy(clip.data(), &block.GetCameraViewProj(), sizeof(clip));
			a_check.clipToEye = ::Snapshot::FrameCamera::Inverse(clip);
			const auto eye = ::Snapshot::FrameCamera::DrawnEye();
			a_check.eye = { eye.x - a_run.anchor[0], eye.y - a_run.anchor[1], eye.z - a_run.anchor[2] };
			const auto& ratio = block.GetDynamicResolutionParams1();
			a_check.ratio = { ratio.x, ratio.y };
			// As the main draws take it.
			a_check.depthRange = ::RenderGraph::Engine::Native::WorldPass::DepthRange(true)[1];
		}

		/** @brief The colour epoch's commit gives the asked check its epoch. */
		void CommitCheck(const Api::CommitContext& a_commit)
		{
			auto depth = std::exchange(g.agreement.execution, nullptr);
			const auto* resources = Extensions::SceneResourcesOf<Resources>(a_commit.scene, resourcesId);
			auto* host = RenderGraphRuntime::Get().Host();
			if (!depth || !resources || !host)
				return;
			auto execution = std::make_shared<CheckExecution>();
			auto check = std::exchange(g.agreement.check, nullptr);
			if (check->surface == Surface::FirstPerson)
				SetFirstPersonCamera(*check, *depth->run);
			g.agreement.out.push_back(check);
			execution->check = check;
			execution->depth = std::move(depth);
			a_commit.executionOwners.push_back(std::move(execution));
			resources->checks.Store(org::host::CurrentRun(*host), std::shared_ptr<const Check>(std::move(check)));
		}

		/** @brief Grass and tree LOD: their structures, and their instances in what a_slots leaves after the object slots. */
		void PlanMeshSets(const Api::CommitContext& a_commit, const Resources& a_resources, World& a_world, const std::shared_ptr<Run>& a_run, std::uint32_t a_slots, std::vector<std::shared_ptr<const GeometryInputs>>& a_inputs)
		{
			World::Release release{ .stamp = g.stamp };
			const MeshSet::Planning planning{ a_commit, a_resources, a_run, g.completed->load(std::memory_order_acquire), release.structures, a_inputs };
			std::uint32_t room = a_slots - std::min(a_slots, a_run->objectCount);
			if (MostGrass()) {
				PlanGrass(a_world.grass, planning, room);
				room -= std::max(a_run->grass.most, a_run->grass.buckets);
			}
			PlanTreeLod(a_world.treeLod, planning, room);
			if (!release.structures.empty())
				a_world.releases.push_back(std::move(release));
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind == Api::CommitKind::Colour)
				CommitCheck(a_commit);
			if (a_commit.kind != Api::CommitKind::Depth || !g.adopted)
				return;
			const auto* resources = Extensions::SceneResourcesOf<Resources>(a_commit.scene, resourcesId);
			auto* host = RenderGraphRuntime::Get().Host();
			if (!resources || !host)
				return;
			const std::uint32_t slots = SlotsOf(*resources, a_commit.adopted);
			// The set was sealed for this scene's slots. A scene of another set waits for its own.
			if (!slots || g.adopted->rows.size() > slots)
				return;
			DCLF_ZONE("CS.DCLF.RayScene.Commit");
			++g.stamp;
			if (!g.world) {
				const auto cleanup = org::host::ResourceCleanup(*host);
				if (!cleanup)
					::RenderGraph::Fatal(kOwner, "the render graph's host has no cleanup queue");
				g.world = cleanup->Make<World>(*resources, ArenaLimit());
				// The ended world's addresses.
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
			run->instanceAnchor = run->anchor;
			if (SwitchEnabled(shiftAnchorSwitch))
				run->instanceAnchor[0] += kAnchorCell;
			run->top = g.top->structure->GetHandle();
			run->topIndex = g.top->view.Index();
			run->topScratchBytes = g.top->scratchBytes;
			const auto& objects = a_commit.adopted.Of(resources->objects).version;
			run->objectsIndex = objects->buffer->GetSRVInfo(0).slot.index;
			run->shadingIndex = FrameValues::Get().ShadingIndex();
			run->materialRows = a_commit.materialRows;
			const auto animated = Draws::PassAnimatedRows();
			run->animatedRows = animated.ref;
			run->animatedCount = animated.ref ? animated.count : 0;
			run->testFlags = (SwitchEnabled(skipAlphaSwitch) ? kTestSkipAlpha : 0) | (SwitchEnabled(lateMoversSwitch) ? kTestLateMovers : 0) | (SwitchEnabled(skipFadesSwitch) ? kTestSkipFades : 0) |
			                 (SwitchEnabled(solidSurfacesSwitch) ? kTestSolidSurfaces : 0);
			// As the depth pass culls: by what the last frame decided for the roots it had in view (RayInstancesCS.hlsl).
			if (Draws::RootRowsCurrent(a_commit.scene)) {
				run->fadeRootsIndex = Draws::CullBindingIndex(Api::CullBindingSlot::RootRows, a_commit.scene, a_commit.frame, a_commit.adopted);
				run->fadeStatesIndex = Draws::CullBindingIndex(Api::CullBindingSlot::RootStates, a_commit.scene, a_commit.frame, a_commit.adopted);
				run->fadeSeedsIndex = Draws::CullBindingIndex(Api::CullBindingSlot::RootSeeds, a_commit.scene, a_commit.frame, a_commit.adopted);
			}
			float fadeEye[4], treeHeight[2];
			Extensions::RootStatesLatchGlobals(fadeEye, treeHeight);
			std::copy_n(fadeEye, 4, run->fadeEye.begin());
			// Neither side takes what the other has.
			const std::uint64_t others = world.arena.Bytes() + world.fullSize.Bytes();
			world.bodies.SetLimit(std::min(ArenaLimit() / 2, ArenaLimit() - std::min(ArenaLimit(), others)));
			const auto wind = TreeWind::WindOf(a_commit);
			// The distances are to the objects' bounds, and may be as old as the way to the next measurement.
			if (World::Release release{ .stamp = g.stamp }; world.bodies.LetRest(*world.scene, wind.rows ? wind.reach + kMeasureStep : 0.0f, release.structures, release.positions, world.addressWrites))
				world.releases.push_back(std::move(release));
			world.bodies.Plan({ .device = resources->device, .resources = *resources, .commit = a_commit, .scene = *world.scene, .completed = g.completed->load(std::memory_order_acquire), .latePalettes = SwitchEnabled(lateSkinsSwitch), .dropEvery = DropEvery(), .eye = { eye.x, eye.y, eye.z }, .wind = wind, .otherWind = SwitchEnabled(otherWindSwitch), .poseAll = SwitchEnabled(poseAllSwitch), .keepPoses = SwitchEnabled(keepPosesSwitch), .lowered = SwitchEnabled(highLandSwitch) ? std::array<float, 4>{} : FrameGlobals::Current().technique.highDetailRange }, run, world.addressWrites);
			FollowPoseCheck(*resources, g.completed->load(std::memory_order_acquire));
			PreparePoseCheck(*resources, run);
			if (run->poses)
				FrameValues::Get().AfterValues([run](const DrawnChanges& a_changes) { ChoosePoses(a_changes, run, *run->poses); });
			// The room of the last ones is there once the GPU is done with them.
			if (Completed(world.bodiesEvicted)) {
				World::Release release{ .stamp = g.stamp };
				if (world.bodies.MakeRoom(release.structures, release.positions, world.addressWrites)) {
					world.releases.push_back(std::move(release));
					world.bodiesEvicted = g.stamp;
				}
			}
			PlanMeshSets(a_commit, *resources, world, run, slots, execution->inputs);
			world.limit = ArenaLimit() - std::max(world.bodies.PageBytes(), BodyReserve());
			std::optional<Batch> batch;
			Pick(a_commit, *resources, world, *run, execution->inputs, batch);
			SendAddresses(a_commit, *resources, world);
			NoteBacklog(world);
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
			execution->payload = a_commit.payload;
			execution->completed = g.completed;
			// The last frame's colour epoch never came.
			if (std::exchange(g.agreement.execution, nullptr)) {
				g.agreement.check->ended.store(true, std::memory_order_release);
				g.agreement.out.push_back(std::exchange(g.agreement.check, nullptr));
			}
			const auto regionFree = [&](std::uint32_t a_region) { return std::ranges::none_of(g.agreement.out, [&](const auto& a_check) { return a_check->region == a_region; }); };
			std::uint32_t region = 0;
			while (region < kAgreementRegions && !regionFree(region))
				++region;
			if (g.agreement.asked && region < kAgreementRegions) {
				--g.agreement.asked;
				g.agreement.check = std::make_shared<Check>();
				g.agreement.check->stamp = run->stamp;
				g.agreement.check->region = region;
				g.agreement.check->surface = g.agreement.surface;
				g.agreement.check->run = run;
				g.agreement.check->bodies = world.bodies.TakeCensus();
				SetCamera(*g.agreement.check, *run);
				g.agreement.execution = execution;
			}
			g.last = execution;
			g.runStep = a_commit.frame;
			a_commit.executionOwners.push_back(std::move(execution));
			resources->runs.Store(org::host::CurrentRun(*host), std::shared_ptr<const Run>(run));
		}

		void InstallScene(std::shared_ptr<const void> a_scene)
		{
			g.adopted = std::static_pointer_cast<const Scene>(std::move(a_scene));
		}

		/** @brief The world's end. What a run still uses goes with that run. */
		void EndWorld()
		{
			g.adopted.reset();
			g.rowsScene.reset();
			g.rowsSent.reset();
			g.rowsStandIns = 0;
			g.standInFrames = g.uncoveredFrames = 0;
			g.rowsFilled = {};
			g.agreement = {};
			DropPoseCheck();
			g.runStep = ~0u;
			KeepForFrame();
			if (g.world)
				g.ended = g.world;
			g.world.reset();
		}

		namespace H = ::Snapshot::Holders;
		[[maybe_unused]] const bool g_structureHolders = H::Register({ .name = "DCLF.RayScene.Structures", .bound = H::Bound::World, .side = H::Side::Render, .count = [] {
																		  const auto census = TakeCensus();
																		  return H::Count{ .items = census.building + census.built + census.compacting + census.ready, .bytes = census.arenaUsed + census.buildUsed };
																	  },
			.holds = "a bottom level acceleration structure of the ray scene",
			.end = &EndWorld,
			.endSide = H::Side::Render,
			.order = H::EndOrder::IndirectDraws });
		[[maybe_unused]] const bool g_geometryHolders = H::Register({ .name = "DCLF.RayScene.Geometries", .bound = H::Bound::World, .side = H::Side::Any, .count = [] { return H::Count{ .items = H::Live<Geometry>::Alive() }; }, .holds = "a distinct geometry of the ray scene, with its vertex and index ranges until it is built", .end = &EndWorld, .endSide = H::Side::Render, .order = H::EndOrder::IndirectDraws });
		[[maybe_unused]] const bool g_pageHolders = H::Register({ .name = "DCLF.RayScene.Pages", .bound = H::Bound::World, .side = H::Side::Render, .count = [] {
																	 const auto census = TakeCensus();
																	 return H::Count{ .items = census.arenaBytes ? (census.arenaBytes + kPageBytes - 1) / kPageBytes : 0, .bytes = census.arenaBytes };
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

	Census TakeCensus()
	{
		using namespace StructureSet;
		Census census{};
		if (!g.world)
			return census;
		const auto& world = *g.world;
		for (const auto& entry : world.entries) {
			if (!entry.geometry || entry.state == State::Deformed)
				continue;
			++census.geometries;
			census.objectLods += entry.geometry->objectLod ? 1 : 0;
			census.severalRanges += entry.geometry->ranges.size() > 1 ? 1 : 0;
			switch (entry.state) {
			case State::Deformed:
				break;
			case State::Pending:
				++census.pending;
				break;
			case State::Building:
				++census.building;
				break;
			case State::Built:
				++census.built;
				break;
			case State::Compacting:
				++census.compacting;
				break;
			case State::Refused:
				++census.refused;
				break;
			case State::Ready:
				++census.ready;
				census.builtBytes += entry.builtBytes;
				census.compactedBytes += entry.compactedBytes;
				census.objectLodBytes += entry.geometry->objectLod ? entry.compactedBytes : 0;
				break;
			}
		}
		if (world.scene) {
			census.verdicts = world.scene->verdicts;
			census.rangeChanges = world.scene->rangeChanges;
		}
		census.bodies = world.bodies.TakeCensus();
		census.grass = world.grass.TakeCensus();
		census.treeLod = world.treeLod.TakeCensus();
		census.standIns = g.rowsStandIns;
		census.standInFrames = g.standInFrames;
		census.uncoveredFrames = g.uncoveredFrames;
		census.overBudget = world.overBudget;
		census.arenaUsed = world.arena.Used() + world.fullSize.Used() + census.bodies.structureBytes + census.bodies.positionBytes + census.grass.bytes + census.treeLod.bytes;
		census.arenaBytes = world.arena.Bytes() + world.fullSize.Bytes() + census.bodies.pageBytes + census.grass.pageBytes + census.treeLod.pageBytes;
		census.buildUsed = world.buildArena.Used();
		for (const auto& release : world.releases)
			census.releasing += static_cast<std::uint32_t>(release.structures.size() + release.positions.size());
		const bool out = std::any_of(world.batches.begin(), world.batches.end(), [](const auto& a_batch) { return a_batch.has_value(); });
		census.settled = world.scene == g.adopted && world.scene && !out && !world.started && world.measured == world.measureAsked && !census.releasing &&
		                 g.ended.expired() && census.bodies.proven + census.bodies.noRoom == census.bodies.objects &&
		                 census.grass.proven + census.grass.refused == census.grass.meshes && census.treeLod.proven + census.treeLod.refused == census.treeLod.meshes && (census.overBudget || (!census.pending && !census.built));
		return census;
	}

	bool AskAgreement(std::uint32_t a_frames, Surface a_surface)
	{
		using namespace StructureSet;
		if (g.agreement.asked || g.agreement.check || !g.agreement.out.empty())
			return false;
		g.agreement.asked = a_frames;
		g.agreement.surface = a_surface;
		return true;
	}

	std::vector<AgreementResult> TakeAgreements(const Resources& a_resources, bool& a_done)
	{
		using namespace StructureSet;
		std::vector<AgreementResult> results;
		auto& out = g.agreement.out;
		while (!out.empty() && out.front()->ended.load(std::memory_order_acquire)) {
			const auto check = std::move(out.front());
			out.pop_front();
			AgreementResult result{ check->stamp, WithPoses(check->bodies, *check->run), {} };
			const bool recorded = check->recorded.load(std::memory_order_acquire);
			if (recorded) {
				result.words.resize(kAgreementWords);
				a_resources.agreementReadback->ReadRegion(check->region, [&](const std::byte* a_bytes) { std::memcpy(result.words.data(), a_bytes, result.words.size() * 4); });
			}
			const bool answered = recorded && result.words[0] == check->stamp;
			if (!answered) {
				logger::info("[RayScene] agreement: no answer for run {}: {}", check->stamp, recorded ? fmt::format("the GPU never wrote it, the last was run {}", result.words[0]) : "its colour epoch was let go");
				result.words.clear();
			}
			results.push_back(std::move(result));
		}
		a_done = out.empty() && !g.agreement.asked && !g.agreement.check;
		return results;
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
		const auto tiles = LastTileHits();
		access.verifiedRays = tiles.rays;
		access.verifiedHits = tiles.hits;
		return access;
	}

	void RegisterStructures(Api::InstallContext& a_context)
	{
		StructureSet::dropSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_DROP_EVERY", .kind = Api::SwitchKind::Test, .description = "N: the ray scene leaves out every Nth geometry's structure, so its agreement check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_SMOKE_FLIP" });
		StructureSet::shiftAnchorSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_SHIFT_ANCHOR", .kind = Api::SwitchKind::Test, .description = "1: the ray scene's instances are placed one anchor cell off, so its agreement check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_DROP_EVERY" });
		StructureSet::skipAlphaSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_SKIP_ALPHA", .kind = Api::SwitchKind::Test, .description = "1: rays take the ray scene's cutouts as solid, so its agreement check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_SHIFT_ANCHOR" });
		StructureSet::lateMoversSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_LATE_MOVERS", .kind = Api::SwitchKind::Test, .description = "1: the ray scene has moving objects where they were a frame ago, so its movers check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_SKIP_ALPHA" });
		StructureSet::skipFadesSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_SKIP_FADES", .kind = Api::SwitchKind::Test, .description = "1: objects that faded out stay in the ray scene, so its agreement check must fail where there are some", .after = "CS_DCLF_RAY_SCENE_TEST_LATE_MOVERS" });
		StructureSet::lateSkinsSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_LATE_SKINS", .kind = Api::SwitchKind::Test, .description = "1: the ray scene has skinned objects in the pose they had a frame ago, so its skins check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_SKIP_FADES" });
		StructureSet::otherWindSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_OTHER_WIND", .kind = Api::SwitchKind::Test, .description = "1: the ray scene has trees where the wind has them at another moment, so its sway check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_LATE_SKINS" });
		StructureSet::highLandSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_HIGH_LAND", .kind = Api::SwitchKind::Test, .description = "1: the ray scene does not lower LOD land around the loaded cells, so its land check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_OTHER_WIND" });
		StructureSet::solidSurfacesSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_SOLID_SURFACES", .kind = Api::SwitchKind::Test, .description = "1: every ray finds blended surfaces, effects, water and the like, so the ray scene's checks must fail", .after = "CS_DCLF_RAY_SCENE_TEST_HIGH_LAND" });
		StructureSet::keepPosesSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_KEEP_POSES", .kind = Api::SwitchKind::Test, .description = "1: the ray scene never poses a deformed object again once it has a pose, so its poses check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_SOLID_SURFACES" });
		StructureSet::poseAllSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_POSE_ALL", .kind = Api::SwitchKind::Test, .description = "1: the ray scene poses every deformed object in every run, moved or not, so its poses check must fail", .after = "CS_DCLF_RAY_SCENE_TEST_KEEP_POSES" });
		RegisterRegistry(a_context, &StructureSet::InstallScene);
		if (!Wanted())
			return;
		StructureSet::resourcesId = a_context.RegisterSceneResources({ .name = "ray scene", .setup = &StructureSet::Setup, .registerGraph = &StructureSet::RegisterGraph, .require = &StructureSet::Require });
		a_context.RegisterCommitHook({ .name = "ray scene", .commit = &StructureSet::Commit });
	}
}
