#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayTreeLod.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayPass.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodTables.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"

#include <algorithm>
#include <utility>

namespace DCLF::Features::RayScene
{
	namespace TreeLodSet
	{
		constexpr std::uint32_t kGroup = 64;

		struct Constants
		{
			RenderGraph::BufferRef draw;
			std::uint32_t meshes = 0, instances = 0;
			std::uint32_t objects = 0, frame = 0, mode = 0, most = 0;
			std::uint32_t firstInstance = 0, firstRow = 0, rows = 0;
			std::uint32_t addresses = 0;
			float anchor[3] = {};
			std::uint32_t pad = 0;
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
		struct Bindings
		{
			org::DeclaredViewToken meshes, addresses, instances, objects, frame;
		};

		class TreeLodPass final : public RunPass<TreeLodPass, State, Bindings>
		{
		public:
			using RunPass::RunPass;
			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				const auto& tables = *state->tables;
				(void)a_builder.ShaderResource(tables.draw);
				(void)a_builder.ShaderResource(*tables.instances);
				(void)a_builder.ShaderResource(*tables.shapes);
				(void)a_builder.ShaderResource(*tables.meshes);
				Bindings bindings{};
				bindings.meshes = a_builder.ShaderResource(resources.meshes).View();
				bindings.addresses = a_builder.ShaderResource(resources.addresses).View();
				bindings.instances = a_builder.UnorderedAccess(*resources.instances).View();
				bindings.objects = a_builder.UnorderedAccess(*resources.objects).View();
				bindings.frame = a_builder.UnorderedAccess(resources.frame).View();
				return bindings;
			}
			static bool SkipsAtExecution(const Bindings&, const RunFrame<State>& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || !run->treeLod.most;
			}

			static void Record(const Bindings& a_bindings, const RunFrame<State>& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run || !run->treeLod.most)
					return;
				const auto& trees = run->treeLod;
				Constants constants{ .draw = a_frame.state->tables->drawRef };
				constants.meshes = a_recording.Index(a_bindings.meshes);
				constants.addresses = a_recording.Index(a_bindings.addresses);
				constants.instances = a_recording.Index(a_bindings.instances);
				constants.objects = a_recording.Index(a_bindings.objects);
				constants.frame = a_recording.Index(a_bindings.frame);
				constants.most = trees.most;
				constants.firstInstance = run->objectCount + run->grass.most;
				constants.firstRow = run->objectCount + run->grass.buckets;
				constants.rows = trees.meshes;
				std::copy_n(run->anchor.data(), 3, constants.anchor);
				const auto dispatch = [&](Mode a_mode, std::uint32_t a_threads) {
					Barrier(a_recording.Commands());
					constants.mode = a_mode;
					Draws::RecordDispatch(a_recording, *a_frame.state->program, constants, (a_threads + kGroup - 1) / kGroup);
				};
				dispatch(kClear, std::max(trees.most, trees.meshes));
				dispatch(kPlace, trees.recordSlots);
			}
		};

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			auto tables = TreeLod::SharedTablesOf(a_setup.scene);
			if (!resources || !tables || !tables->drawRef)
				return nullptr;
			return std::make_shared<State>(State{ std::move(resources), std::move(tables), kProgram.Get() });
		}
	}

	std::uint32_t TreeLodRoom()
	{
		const auto& mirror = TreeLod::RenderMirror();
		return std::max(static_cast<std::uint32_t>(mirror.InstanceCount()), mirror.MeshSlots());
	}

	TreeLodRun PlanTreeLod(std::uint32_t a_room)
	{
		const auto& mirror = TreeLod::RenderMirror();
		return { .most = std::min(static_cast<std::uint32_t>(mirror.InstanceCount()), a_room), .meshes = std::min({ mirror.MeshSlots(), kMaxTreeLodMeshes, a_room }), .recordSlots = mirror.ShapeSlots() * TreeInstances::kMaxGroupInstances };
	}

	MeshSource TreeLodMesh(std::uint32_t a_slot) { return MeshSourceOf(TreeLod::RenderMirror().MeshIn(a_slot)); }

	void RegisterTreeLod(Api::InstallContext& a_context)
	{
		RegisterRunPass<TreeLodSet::TreeLodPass, TreeLodSet::State>(a_context, "ray-scene.tree-lod", "cs.dclf.ray-scene.tree-lod", Api::PassKind::Compute, &TreeLodSet::Setup, &Wanted);
	}
}
