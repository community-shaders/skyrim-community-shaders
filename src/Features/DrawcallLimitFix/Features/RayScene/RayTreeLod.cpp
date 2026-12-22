// Tree LOD in the ray scene: a structure per mesh, and the pass that makes an instance of each tree.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayTreeLod.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodTables.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <optional>
#include <utility>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace TreeLodSet
	{
		constexpr std::uint32_t kGroup = 64;

		/** @brief RayTreeLodCS.hlsl's constants. */
		struct Constants
		{
			RenderGraph::BufferRef draw;
			std::uint32_t meshes = 0, instances = 0;
			std::uint32_t objects = 0, frame = 0, mode = 0, most = 0;
			std::uint32_t firstInstance = 0, firstRow = 0, rows = 0;
			std::uint32_t pad = 0;
			float anchor[3] = {};
			std::uint32_t pad2 = 0;
		};
		static_assert(sizeof(Constants) == 64);
		enum Mode : std::uint32_t
		{
			kClear,  // the instances, and the meshes' rows
			kPlace
		};

		const SetupPrograms::Compute kProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayTreeLodCS.hlsl", .constantWords = sizeof(Constants) / 4 }; }, &Wanted };

		struct State
		{
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const TreeLod::TreeLodTables> tables;
			std::shared_ptr<const ComputeProgram> program;
		};
		struct Frame
		{
			std::shared_ptr<const State> state;
		};
		struct Bindings
		{
			org::DeclaredViewToken meshes, instances, objects, frame;
		};

		class TreeLodPass final : public org::TypedRenderGraphPass<TreeLodPass, Frame, Bindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			explicit TreeLodPass(std::shared_ptr<const State> a_state) :
				state(std::move(a_state)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				const auto& tables = *state->tables;
				// Read through the draw row's refs.
				(void)a_builder.ShaderResource(tables.draw);
				(void)a_builder.ShaderResource(*tables.instances);
				(void)a_builder.ShaderResource(*tables.shapes);
				(void)a_builder.ShaderResource(*tables.meshes);
				Bindings bindings{};
				bindings.meshes = a_builder.ShaderResource(resources.treeLodMeshes).View();
				bindings.instances = a_builder.UnorderedAccess(*resources.instances).View();
				bindings.objects = a_builder.UnorderedAccess(*resources.objects).View();
				bindings.frame = a_builder.UnorderedAccess(resources.frame).View();
				return bindings;
			}
			void Revision(std::vector<std::uint64_t>&) const {}
			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { state }; }
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || !run->treeLod.most;
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run || !run->treeLod.most)
					return;
				const auto& trees = run->treeLod;
				Constants constants{ .draw = a_frame.state->tables->drawRef };
				constants.meshes = a_recording.Index(a_bindings.meshes);
				constants.instances = a_recording.Index(a_bindings.instances);
				constants.objects = a_recording.Index(a_bindings.objects);
				constants.frame = a_recording.Index(a_bindings.frame);
				constants.most = trees.most;
				constants.firstInstance = run->objectCount + run->grass.most;
				constants.firstRow = run->objectCount + run->grass.buckets;
				constants.rows = trees.meshes;
				std::copy_n(run->instanceAnchor.data(), 3, constants.anchor);
				const auto dispatch = [&](Mode a_mode, std::uint32_t a_threads) {
					const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
					a_recording.Commands().Barriers({ {}, {}, { &barrier, 1 } });
					constants.mode = a_mode;
					Draws::RecordDispatch(a_recording, *a_frame.state->program, constants, (a_threads + kGroup - 1) / kGroup);
				};
				dispatch(kClear, std::max(trees.most, trees.meshes));
				dispatch(kPlace, trees.recordSlots);
			}

		private:
			std::shared_ptr<const State> state;
		};

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			auto tables = TreeLod::SharedTablesOf(a_setup.scene);
			if (!resources || !tables || !tables->drawRef)
				return nullptr;
			auto state = std::make_shared<State>();
			state->resources = std::move(resources);
			state->tables = std::move(tables);
			state->program = kProgram.Get();
			return state;
		}

		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			auto state = a_context.State<State>();
			return state ? std::make_shared<TreeLodPass>(std::move(state)) : nullptr;
		}
	}

	std::uint32_t TreeLodRoom()
	{
		const auto& mirror = TreeLod::RenderMirror();
		return std::max(static_cast<std::uint32_t>(mirror.InstanceCount()), mirror.MeshSlots());
	}

	void PlanTreeLod(MeshSet& a_meshes, const MeshSet::Planning& a_planning, std::uint32_t a_room)
	{
		const auto& mirror = TreeLod::RenderMirror();
		std::vector<std::optional<MeshSet::Source>> sources(std::min(mirror.MeshSlots(), a_meshes.MostMeshes()));
		for (std::uint32_t slot = 0; slot < sources.size(); ++slot)
			if (const auto* mesh = mirror.MeshIn(slot); mesh && mesh->resolved && !mesh->failed && mesh->vertexOwner && mesh->indexOwner)
				sources[slot] = { &mesh->vertexOwner, &mesh->indexOwner, mesh->source.vertexDesc, mesh->row.vertexStride, mesh->row.indexCount };
		a_meshes.Plan(a_planning, sources, a_planning.resources.treeLodMeshes);
		a_planning.run->treeLod = { .most = std::min(static_cast<std::uint32_t>(mirror.InstanceCount()), a_room),
			.meshes = std::min(static_cast<std::uint32_t>(sources.size()), a_room),
			.recordSlots = mirror.ShapeSlots() * TreeInstances::kMaxGroupInstances };
	}

	void RegisterTreeLod(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "ray-scene.tree-lod", .passName = "cs.dclf.ray-scene.tree-lod", .kind = Api::PassKind::Compute, .make = &TreeLodSet::Make, .setup = Wanted() ? &TreeLodSet::Setup : nullptr, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &Wanted });
	}
}
