// Tree LOD's engine side: the refill, RemoveGroup and block update hooks, on any thread, push events for the mirror.

#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLod.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <bit>
#include <utility>

namespace DCLF::Features::TreeLod
{
	namespace
	{
		namespace Layout = ::DCLF::TreeInstances;

		// The refill AE 31665 and the shape's RemoveGroup (vfunc 0x1E8) are SceneWriterFramework's tree LOD calls.
		constexpr Engine::Offset kBlockUpdate{ { 31659 }, { 30838 } };                    // AE 31659(block): refills the groups not up to date
		constexpr Engine::Offset kBlockUpdateSite{ { 31838, 0x1cf }, { 31051, 0x1df } };  // its one call, in the node update (AE 31838)
		// The tree types: 0x28-byte entries (width +4, height +8, base shape +0x20) and their count. A type past the count takes the first entry.
		constexpr Engine::Offset kTreeTypes{ { 402201 }, { 516088 } }, kTreeTypeCount{ { 402203 }, { 516090 } };
		constexpr std::size_t kTreeTypeBytes = 0x28;

		/** @brief Sends a group's records and what its row needs. The engine's thread, while the block holds the group. */
		void PushGroup(const RE::BGSDistantTreeBlock& a_block, const RE::BGSDistantTreeBlock::TreeGroup& a_group)
		{
			auto* shape = a_group.geometry.get();
			Event event{ .shape = shape };
			PackGroup(a_block.allVisible, a_group, event.instances);
			const auto& translate = shape->local.translate;
			event.translate = { translate.x, translate.y, translate.z };
			const auto type = static_cast<std::uint8_t>(a_group.treeType);
			if (const auto* types = Engine::Global<const std::byte*>(kTreeTypes)) {
				const auto* entry = types + (type < Engine::Global<std::uint32_t>(kTreeTypeCount) ? type * kTreeTypeBytes : 0);
				event.extent = std::max(*reinterpret_cast<const float*>(entry + 4), *reinterpret_cast<const float*>(entry + 8));
			}
			// The mesh's buffers are held until the render thread leases them.
			if (const auto* renderer = shape->GetGeometryRuntimeData().rendererData) {
				event.mesh.key = renderer;
				event.mesh.vertexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(renderer->vertexBuffer));
				event.mesh.indexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(renderer->indexBuffer));
				event.mesh.vertexDesc = std::bit_cast<std::uint64_t>(renderer->vertexDesc);
				event.mesh.indexCount = static_cast<std::uint32_t>(static_cast<RE::BSTriShape*>(shape)->GetTrishapeRuntimeData().triangleCount) * 3;
			}
			events.Push(std::move(event));
		}

		// The refill packs the group's records and always gives them to its shape's AddGroup.
		void OnRefill(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* block = SceneWriter::Arg<const RE::BGSDistantTreeBlock*>(a_event, 0);
			const auto* group = SceneWriter::Arg<const RE::BGSDistantTreeBlock::TreeGroup*>(a_event, 1);
			// AddGroup has set the shape's world bound to a radius of 1.
			ScenePublish::PublishBounds(group->geometry.get());
			PushGroup(*block, *group);
		}

		void OnRemoveGroup(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* shape = SceneWriter::Arg<RE::BSMultiStreamInstanceTriShape*>(a_event, 0);
			if (Layout::IsEngineShape(shape))
				events.Push(Event{ shape, {}, Event::Kind::Remove });
		}

		/*
		 * The block update's one call.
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
					PushGroup(*a_block, *group);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		auto at = [](std::uintptr_t a_offset) { return REL::Offset(a_offset).address(); };
		// Chained onto whatever the call holds. PreflightHooks required a CALL.
		if (!Util::VersionedRelocation::IsCallTo(at(kBlockUpdateSite), at(kBlockUpdate)))
			logger::info("[DCLF] tree LOD: the block update's call is hooked by {}; DCLF's thunk chains onto it", HookSites::BranchTargetModule(at(kBlockUpdateSite)));
		SceneWriter::FollowCall(SWF_HOOK_TREE_LOD_REFILL, &OnRefill, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_INSTANCE_REMOVE_GROUP, &OnRemoveGroup, SWF_PHASE_POST);
		stl::write_thunk_call<BlockUpdate>(at(kBlockUpdateSite));
	}

	void PreflightHooks()
	{
		HookSites::RequireCall("tree LOD's block update call", REL::Offset(kBlockUpdateSite).address());
	}
}
