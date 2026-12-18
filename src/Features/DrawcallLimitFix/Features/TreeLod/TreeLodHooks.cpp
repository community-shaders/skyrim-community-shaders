// Tree LOD's engine side: the refill, AddGroup, RemoveGroup and block update hooks, on any thread, push events for the mirror.

#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLod.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "RenderGraph/Fatal.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

namespace DCLF::Features::TreeLod
{
	namespace
	{
		// The family's records (its layout: TreeInstancesLayout.h) and engine shapes.
		namespace Layout = ::DCLF::TreeInstances;

		// The refill FUN_140504a40 and the shape's AddGroup and RemoveGroup (vfuncs 0x1E0, 0x1E8) are SceneWriterFramework's tree LOD calls.
		constexpr Engine::Offset kBlockUpdate{ { 31659 }, { 30838 } };      // FUN_140503f70(block): refills the groups not up to date
		constexpr Engine::Offset kBlockUpdateSite{ { 31838, 0x1cf }, { 31051, 0x1df } };  // its one call, in the node update (FUN_140510730)
		// The tree types: 0x28-byte entries (width +4, height +8, base shape +0x20) and their count. A type past the count takes the first entry.
		constexpr Engine::Offset kTreeTypes{ { 402201 }, { 516088 } }, kTreeTypeCount{ { 402203 }, { 516090 } };
		constexpr std::size_t kTreeTypeBytes = 0x28;

		// The block and group the refill on this thread is packing, for AddGroup.
		struct Refilling
		{
			const void* block = nullptr;
			const void* group = nullptr;
		};
		thread_local Refilling refilling;

		// Refills nest, so PRE saves the outer refill's block and group in scratch and POST restores them.
		void OnRefill(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			if (SceneWriter::IsPre(a_event)) {
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(refilling.block);
				a_scratch[1] = reinterpret_cast<std::uintptr_t>(refilling.group);
				refilling = { SceneWriter::Arg<const void*>(a_event, 0), SceneWriter::Arg<const void*>(a_event, 1) };
				return;
			}
			refilling = { reinterpret_cast<const void*>(a_scratch[0]), reinterpret_cast<const void*>(a_scratch[1]) };
		}

		// After the call, while its data is the caller's and still alive.
		void OnAddGroup(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* shape = SceneWriter::Arg<RE::BSMultiStreamInstanceTriShape*>(a_event, 0);
			const auto count = SceneWriter::Arg<std::uint32_t>(a_event, 1);
			const auto* data = SceneWriter::Arg<const std::uint16_t*>(a_event, 2);
			const auto shorts = SceneWriter::Arg<std::uint32_t>(a_event, 3);
			// The engine has set the shape's world bound to a radius of 1.
			ScenePublish::PublishBounds(shape);
			if (refilling.group && shorts == Layout::kInstanceShorts) {
				Event event{ shape, refilling.block, refilling.group, std::vector<Layout::Instance>(count), Event::Kind::Add };
				if (count)
					std::memcpy(event.instances.data(), data, count * sizeof(Layout::Instance));
				// The mesh's buffers are held until the render thread leases them.
				const auto& translate = shape->local.translate;
				event.translate = { translate.x, translate.y, translate.z };
				const auto* types = Engine::Global<const std::byte*>(kTreeTypes);
				const auto type = static_cast<std::uint8_t>(static_cast<const RE::BGSDistantTreeBlock::TreeGroup*>(refilling.group)->treeType);
				if (types) {
					const auto* entry = types + (type < Engine::Global<std::uint32_t>(kTreeTypeCount) ? type * kTreeTypeBytes : 0);
					event.extent = std::max(*reinterpret_cast<const float*>(entry + 4), *reinterpret_cast<const float*>(entry + 8));
				}
				if (const auto* renderer = shape->GetGeometryRuntimeData().rendererData) {
					event.mesh.key = renderer;
					event.mesh.vertexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(renderer->vertexBuffer));
					event.mesh.indexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(renderer->indexBuffer));
					event.mesh.vertexDesc = std::bit_cast<std::uint64_t>(renderer->vertexDesc);
					event.mesh.indexCount = static_cast<std::uint32_t>(static_cast<RE::BSTriShape*>(shape)->GetTrishapeRuntimeData().triangleCount) * 3;
				}
				Push(std::move(event));
			}
		}

		void OnRemoveGroup(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* shape = SceneWriter::Arg<RE::BSMultiStreamInstanceTriShape*>(a_event, 0);
			if (Layout::IsEngineShape(shape))
				Push(Event{ shape, nullptr, nullptr, {}, Event::Kind::Remove });
		}

		/*
		 * The block update's one call (dclf-open-defects.md, "Tree LOD instances the engine leaves hidden after allVisible").
		 * The engine refills only groups whose shaderPropertyUpToDate is clear, so hidden instances stay at scale 0 after allVisible.
		 * DCLF repacks every group with the block's allVisible on this thread, and the drain applies only what differs.
		 */
		struct BlockUpdate
		{
			static void thunk(RE::BGSDistantTreeBlock* a_block)
			{
				func(a_block);
				// Only a group with a hidden instance packs differently with allVisible set and clear.
				for (auto* group : a_block->treeGroups) {
					if (!group || !group->geometry)
						continue;
					const auto count = std::min<std::uint32_t>(group->instances.size(), Layout::kMaxGroupInstances);
					bool hidden = false;
					for (std::uint32_t i = 0; i < count && !hidden; ++i)
						hidden = (reinterpret_cast<const std::uint8_t&>(group->instances[i].hidden) & 1) != 0;
					if (!hidden)
						continue;
					Event event{ group->geometry.get(), a_block, group, {}, Event::Kind::Add, true };
					PackGroup(a_block->allVisible, *group, event.instances);
					Push(std::move(event));
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		auto at = [](std::uintptr_t a_offset) { return REL::Offset(a_offset).address(); };
		// Chained onto whatever the call holds. PreflightHooks required a CALL.
		if (!Engine::CallsTo(at(kBlockUpdateSite), at(kBlockUpdate)))
			logger::info("[DCLF] tree LOD: the block update's call is hooked by {}; DCLF's thunk chains onto it", HookSites::BranchTargetModule(at(kBlockUpdateSite)));
		SceneWriter::FollowCall(SWF_HOOK_TREE_LOD_REFILL, &OnRefill);
		SceneWriter::FollowCall(SWF_HOOK_INSTANCE_ADD_GROUP, &OnAddGroup, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_INSTANCE_REMOVE_GROUP, &OnRemoveGroup, SWF_PHASE_POST);
		stl::write_thunk_call<BlockUpdate>(at(kBlockUpdateSite));
		installed = true;
	}

	void PreflightHooks()
	{
		HookSites::RequireCall("tree LOD's block update call", REL::Offset(kBlockUpdateSite).address());
	}
}
