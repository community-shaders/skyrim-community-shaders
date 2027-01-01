// The ray scene's passes in the depth epoch, but for those that place the grass and the tree LOD.

#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayPass.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayPoses.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"

#include <memory>
#include <vector>

namespace DCLF::Features::RayScene
{
	namespace Passes
	{
		constexpr std::uint32_t kInstanceGroup = 64;

		struct InstanceConstants
		{
			std::uint32_t rows = 0, addresses = 0, placements = 0, instances = 0;
			float anchor[3] = {};
			std::uint32_t frame = 0;
			std::uint32_t objectCount = 0;
			std::uint32_t stampOrSeeds = 0;
			std::uint32_t begin = 0;  // 1: write the frame row, 0: write the instances
			std::uint32_t meshes = 0;
			RenderGraph::BufferRef materialRows;
			std::uint32_t materialFrames = 0, objectsOut = 0;
			std::uint32_t topOrShading = 0, objects = 0;
			std::uint32_t mapHides = 0;
			std::uint32_t fadeRoots = 0, fadeStates = 0, ranges = 0, parts = 0;
			std::uint32_t padding = 0;
			float fadeEye[4] = {};
		};
		static_assert(sizeof(InstanceConstants) == 112 && offsetof(InstanceConstants, fadeEye) == 96);

		const SetupPrograms::Compute kInstanceProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayInstancesCS.hlsl", .constantWords = sizeof(InstanceConstants) / 4 }; }, &Wanted };

		const SetupPrograms::Compute kDeformProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayDeformCS.hlsl", .constantWords = sizeof(DeformJob) / 4 }; }, &Wanted };

		struct State
		{
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const ComputeProgram> instances, deform;
			std::shared_ptr<org::VersionedBuffer> vertexStream;  // null when nothing has a second vertex stream
			std::shared_ptr<org::VersionedBuffer> fadeRoots;     // null when nothing keeps fade rows
		};
		using Frame = RunFrame<State>;

		PoseRun* PosesOf(const Frame& a_frame, const org::PassRecordContext& a_recording)
		{
			const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
			return run ? run->poses.get() : nullptr;
		}

		/** @brief Null until the choice is made. The passes that record the poses wait for it (WhenRecordable). */
		const PoseRun* ChosenPosesOf(const Frame& a_frame, const org::PassRecordContext& a_recording)
		{
			const auto* poses = PosesOf(a_frame, a_recording);
			if (poses && !poses->chosen.IsOpen())
				::RenderGraph::Fatal("DCLF ray scene", "a pass was recorded before the poses of its run were chosen");
			return poses;
		}

		/** @brief The scene's draws in the same epoch wait for the same job's rows. */
		void WhenChosen(const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready)
		{
			if (auto* poses = PosesOf(a_frame, a_recording))
				poses->chosen.Then(std::move(a_ready));
			else
				a_ready();
		}

		struct DeformBindings
		{};

		/** @brief Writes the changed poses. The pages are not declared, but the scratch buffer is, which keeps the pass before the builds that read them. */
		class DeformPass final : public RunPass<DeformPass, State, DeformBindings>
		{
		public:
			using RunPass::RunPass;
			DeformBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.AccelerationStructureBuildOutput(state->resources->scratch);
				if (state->vertexStream)
					(void)a_builder.ShaderResource(*state->vertexStream, std::span<const org::SrvView>{});  // read through a ref
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadPalettes | FrameValues::kReadShading);
				(void)a_builder.UnorderedAccess(state->resources->weights);
				return {};
			}
			static bool SkipsAtExecution(const DeformBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording) { return !PosesOf(a_frame, a_recording); }
			static void WhenRecordable(const DeformBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready) { WhenChosen(a_frame, a_recording, std::move(a_ready)); }

			static void Record(const DeformBindings&, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto* poses = ChosenPosesOf(a_frame, a_recording);
				if (!poses || (poses->deforms.empty() && poses->builds.empty() && poses->weighings.empty()))
					return;
				// Bound once: D3D12 takes about a microsecond for each layout and pipeline set, longer than most of these jobs.
				auto& commands = a_recording.Commands();
				const auto& program = *a_frame.state->deform;
				commands.BindLayout(program.Layout(a_recording));
				commands.BindPipeline(program.Pipeline(a_recording));
				const auto dispatch = [&](const DeformJob& a_job) {
					commands.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, sizeof(a_job) / 4, reinterpret_cast<const std::uint32_t*>(&a_job));
					const auto grid = ::RenderGraph::LinearGroups((a_job.vertexCount + kInstanceGroup - 1) / kInstanceGroup);
					commands.Dispatch(grid.x, grid.y, 1);
				};
				// The last frame's traces read what this one writes.
				Barrier(a_recording.Commands());
				if (!poses->weighings.empty()) {
					dispatch({ .vertexCount = kWeightRows, .flags = kDeformClear, .results = poses->weighings.front().results });
					Barrier(a_recording.Commands());
					for (const auto& job : poses->weighings)
						dispatch(job);
				}
				for (const auto& job : poses->deforms)
					dispatch(job);
				Barrier(a_recording.Commands());
			}
		};

		struct RefitBindings
		{
			org::ResourceBindingToken scratch;
		};

		/** @brief Refits the deformed objects' structures, and builds those that are new. Their addresses are in the table already. */
		class RefitPass final : public RunPass<RefitPass, State, RefitBindings>
		{
		public:
			using RunPass::RunPass;
			RefitBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.AccelerationStructureBuildOutput(state->resources->scratch).Resource() };
			}
			static bool SkipsAtExecution(const RefitBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || !run->poses;
			}
			static void WhenRecordable(const RefitBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready) { WhenChosen(a_frame, a_recording, std::move(a_ready)); }

			static void Record(const RefitBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				const auto* poses = ChosenPosesOf(a_frame, a_recording);
				if (!poses || poses->builds.empty())
					return;
				const auto scratch = a_recording.Resolve(a_bindings.scratch).GetHandle();
				auto& commands = a_recording.Commands();
				std::vector<rhi::AccelerationStructureBuildDesc> builds;
				Barrier(commands);
				for (std::size_t i = 0; i < poses->builds.size();) {
					const std::uint32_t wave = poses->builds[i].wave;
					builds.clear();
					for (; i < poses->builds.size() && poses->builds[i].wave == wave; ++i) {
						const auto& body = poses->builds[i];
						auto& build = builds.emplace_back();
						build.mode = body.update ? rhi::RayTracingAccelerationStructureBuildMode::Update : rhi::RayTracingAccelerationStructureBuildMode::Build;
						build.destination = body.structure;
						if (body.update)
							build.source = body.structure;
						build.inputs = BodyInputs({ poses->geometries.data() + body.firstGeometry, body.geometryCount });
						build.scratch = { scratch, body.scratchOffset, body.scratchBytes };
					}
					commands.BuildAccelerationStructures(builds.data(), static_cast<std::uint32_t>(builds.size()));
					Barrier(commands);
				}
			}
		};

		struct BuildBindings
		{
			org::ResourceBindingToken addresses, ranges, sizes, scratch;
			org::DeclaredViewToken sizesView;
		};

		/**
		 * @brief Compacts and builds the batch's structures and writes their addresses into the table, so an address is there only once the
		 * commands that make its structure ran. The structures' and meshes' pages are not declared: they come and go without a graph build and
		 * have no layout, so the full barriers order every use of them on this queue.
		 */
		class BuildPass final : public RunPass<BuildPass, State, BuildBindings, true>
		{
		public:
			using RunPass::RunPass;
			BuildBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				BuildBindings bindings{};
				bindings.scratch = a_builder.AccelerationStructureBuildOutput(resources.scratch).Resource();
				const auto sizes = a_builder.UnorderedAccess(resources.sizes);
				bindings.sizes = sizes.Resource();
				bindings.sizesView = sizes.View();
				a_builder.CopySource(resources.addressUpload);
				bindings.addresses = a_builder.CopyDestination(resources.addresses);
				bindings.ranges = a_builder.CopyDestination(resources.ranges);
				return bindings;
			}

			static void Record(const BuildBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& resources = *a_frame.state->resources;
				const auto run = resources.runs.Find(a_recording.Run());
				if (!run || run->region == ~0u)
					return;
				auto& commands = a_recording.Commands();
				Barrier(commands);
				for (const auto& compaction : run->compactions) {
					rhi::AccelerationStructureCopyDesc copy{};
					copy.mode = rhi::RayTracingAccelerationStructureCopyMode::Compact;
					copy.destination = compaction.to;
					copy.source = compaction.from;
					commands.CopyAccelerationStructure(copy);
				}
				if (!run->builds.empty()) {
					std::vector<rhi::AccelerationStructureBuildDesc> builds(run->builds.size());
					std::vector<rhi::AccelerationStructureHandle> structures(run->builds.size());
					const auto scratch = a_recording.Resolve(a_bindings.scratch).GetHandle();
					for (std::size_t i = 0; i < builds.size(); ++i) {
						const auto& build = run->builds[i];
						builds[i].destination = build.structure;
						builds[i].inputs = BottomInputs({ run->geometries.data() + build.firstGeometry, build.geometryCount });
						builds[i].scratch = { scratch, build.scratchOffset, build.scratchBytes };
						structures[i] = build.structure;
					}
					commands.BuildAccelerationStructures(builds.data(), static_cast<std::uint32_t>(builds.size()));
					Barrier(commands);
					rhi::AccelerationStructurePropertiesDesc properties{};
					properties.accelerationStructures = { structures.data(), static_cast<std::uint32_t>(structures.size()) };
					properties.property = rhi::RayTracingAccelerationStructureProperty::CompactedSize;
					properties.destinationBuffer = { a_recording.Resolve(a_bindings.sizes).GetHandle(), 0, structures.size() * kSizeBytes };
					commands.WriteAccelerationStructureProperties(properties);
				}
				const auto upload = resources.addressUpload->GetAPIResource().GetHandle();
				const auto addresses = a_recording.Resolve(a_bindings.addresses).GetHandle();
				const std::uint64_t first = std::uint64_t(run->region) * kUploadRegionBytes;
				for (std::size_t i = 0; i < run->addressIndices.size(); ++i)
					commands.CopyBufferRegion(addresses, std::uint64_t(run->addressIndices[i]) * kAddressBytes, upload, first + i * kAddressBytes, kAddressBytes);
				const auto ranges = a_recording.Resolve(a_bindings.ranges).GetHandle();
				for (const auto& range : run->ranges)
					commands.CopyBufferRegion(ranges, std::uint64_t(range.to) * 4, upload, first + kUploadRangesAt + std::uint64_t(range.from) * 4, std::uint64_t(range.count) * 4);
				Barrier(commands);
			}
		};

		struct InstanceBindings
		{
			org::DeclaredViewToken rows, addresses, meshes, ranges, parts, instances, objects, frame;
		};

		class InstancePass final : public RunPass<InstancePass, State, InstanceBindings>
		{
		public:
			using RunPass::RunPass;
			InstanceBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				InstanceBindings bindings{};
				bindings.rows = a_builder.ShaderResource(*resources.rows).View();
				bindings.addresses = a_builder.ShaderResource(resources.addresses).View();
				bindings.meshes = a_builder.ShaderResource(resources.meshes).View();
				bindings.ranges = a_builder.ShaderResource(resources.ranges).View();
				bindings.parts = a_builder.ShaderResource(resources.parts).View();
				if (state->fadeRoots)
					(void)a_builder.ShaderResource(*state->fadeRoots);
				bindings.objects = a_builder.UnorderedAccess(*resources.objects).View();
				bindings.instances = a_builder.UnorderedAccess(*resources.instances).View();
				bindings.frame = a_builder.UnorderedAccess(resources.frame).View();
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadShading | FrameValues::kReadRowSets);
				return bindings;
			}

			static void Record(const InstanceBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				InstanceConstants constants{ .rows = a_recording.Index(a_bindings.rows), .addresses = a_recording.Index(a_bindings.addresses), .placements = run->placementsIndex, .instances = a_recording.Index(a_bindings.instances), .frame = a_recording.Index(a_bindings.frame), .objectCount = run->objectCount, .stampOrSeeds = run->stamp, .begin = 1 };
				constants.meshes = a_recording.Index(a_bindings.meshes);
				constants.objectsOut = a_recording.Index(a_bindings.objects);
				constants.materialRows = run->materialRows;
				constants.materialFrames = run->materialFramesIndex;
				constants.topOrShading = run->topIndex;
				constants.objects = run->objectsIndex;
				constants.mapHides = run->mapHides ? 1u : 0u;
				constants.fadeRoots = run->fadeRootsIndex;
				constants.fadeStates = run->fadeStatesIndex;
				constants.ranges = a_recording.Index(a_bindings.ranges);
				constants.parts = a_recording.Index(a_bindings.parts);
				std::copy_n(run->fadeEye.data(), 4, constants.fadeEye);
				std::copy_n(run->anchor.data(), 3, constants.anchor);
				// Consumers of the last run declare only the frame buffer, so this also orders their traces before the writes below.
				Barrier(a_recording.Commands());
				Draws::RecordDispatch(a_recording, *a_frame.state->instances, constants, 1);
				Barrier(a_recording.Commands());
				constants.begin = 0;
				constants.topOrShading = run->shadingIndex;
				constants.stampOrSeeds = run->fadeSeedsIndex;
				Draws::RecordDispatch(a_recording, *a_frame.state->instances, constants, (run->objectCount + kInstanceGroup - 1) / kInstanceGroup);
			}
		};

		struct TopBindings
		{
			org::ResourceBindingToken instances, scratch;
		};

		/** @brief Builds the top level structure anew each frame. A consumer declares only the frame buffer, so this declares it as written too. */
		class TopPass final : public RunPass<TopPass, State, TopBindings>
		{
		public:
			using RunPass::RunPass;
			TopBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				TopBindings bindings{};
				bindings.instances = a_builder.AccelerationStructureBuildInput(*resources.instances).Resource();
				bindings.scratch = a_builder.AccelerationStructureBuildOutput(*resources.topScratch).Resource();
				a_builder.AccelerationStructureBuild(*resources.top);
				(void)a_builder.UnorderedAccess(resources.frame);
				return bindings;
			}

			static void Record(const TopBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				rhi::RayTracingGeometryDesc geometry{};
				rhi::AccelerationStructureBuildDesc build{};
				build.destination = run->top;
				build.inputs = TopInputs(geometry, a_recording.Resolve(a_bindings.instances).GetHandle(), std::max(run->objectCount + run->grass.most + run->treeLod.most, 1u));
				build.scratch = { a_recording.Resolve(a_bindings.scratch).GetHandle(), 0, run->topScratchBytes };
				a_recording.Commands().BuildAccelerationStructures(&build, 1);
				Barrier(a_recording.Commands());
				run->recorded.store(true, std::memory_order_release);
			}
		};

		struct ReadbackBindings
		{
			org::ResourceBindingToken frame, sizes;
		};

		class ReadbackPass final : public RunPass<ReadbackPass, State, ReadbackBindings, true>
		{
		public:
			using RunPass::RunPass;
			ReadbackBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource(state->resources->frame), a_builder.CopySource(state->resources->sizes) };
			}

			static void Record(const ReadbackBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& resources = *a_frame.state->resources;
				const auto run = resources.runs.Find(a_recording.Run());
				if (!run || run->region == ~0u)
					return;
				resources.readback->RecordCopy(a_recording.Commands(), run->region, 0, a_recording.Resolve(a_bindings.frame).GetHandle(), 0, sizeof(FrameRow));
				if (!run->builds.empty())
					resources.readback->RecordCopy(a_recording.Commands(), run->region, sizeof(FrameRow), a_recording.Resolve(a_bindings.sizes).GetHandle(), 0,
						run->builds.size() * kSizeBytes);
			}
		};

		struct ResultsBindings
		{
			org::ResourceBindingToken results;
		};
		/** @brief Copies what the deform pass weighed into the run's region of the readback. */
		class WeightsPass final : public RunPass<WeightsPass, State, ResultsBindings>
		{
		public:
			using RunPass::RunPass;
			ResultsBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource(state->resources->weights) };
			}
			static bool SkipsAtExecution(const ResultsBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto* poses = PosesOf(a_frame, a_recording);
				return !poses || poses->weightsRegion == ~0u;
			}
			static void Record(const ResultsBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (const auto* poses = PosesOf(a_frame, a_recording); poses && poses->weightsRegion != ~0u)
					a_frame.state->resources->weightsReadback->RecordCopy(a_recording.Commands(), poses->weightsRegion, 0, a_recording.Resolve(a_bindings.results).GetHandle(), 0, std::uint64_t(kWeightRows) * 4);
			}
		};

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			if (!resources)
				return nullptr;
			auto state = std::make_shared<State>();
			state->resources = std::move(resources);
			state->instances = kInstanceProgram.Get();
			state->deform = kDeformProgram.Get();
			state->vertexStream = a_setup.scene.vertexStream;
			state->fadeRoots = Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, a_setup.scene);
			return state;
		}

		template <class Pass>
		void Register(Api::InstallContext& a_context, std::string_view a_key, std::string_view a_name, Api::PassKind a_kind, bool (*a_present)() = &Wanted)
		{
			RegisterRunPass<Pass, State>(a_context, a_key, a_name, a_kind, &Setup, a_present);
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		Passes::Register<Passes::DeformPass>(a_context, "ray-scene.deform", "cs.dclf.ray-scene.deform", Api::PassKind::Compute);
		Passes::Register<Passes::RefitPass>(a_context, "ray-scene.refit", "cs.dclf.ray-scene.refit", Api::PassKind::Compute);
		Passes::Register<Passes::BuildPass>(a_context, "ray-scene.build", "cs.dclf.ray-scene.build", Api::PassKind::Compute);
		Passes::Register<Passes::InstancePass>(a_context, "ray-scene.instances", "cs.dclf.ray-scene.instances", Api::PassKind::Compute);
		Passes::Register<Passes::TopPass>(a_context, "ray-scene.top", "cs.dclf.ray-scene.top", Api::PassKind::Compute);
		Passes::Register<Passes::ReadbackPass>(a_context, "ray-scene.readback", "cs.dclf.ray-scene.readback", Api::PassKind::Copy);
		Passes::Register<Passes::WeightsPass>(a_context, "ray-scene.weights-readback", "cs.dclf.ray-scene.weights-readback", Api::PassKind::Copy);
	}
}
