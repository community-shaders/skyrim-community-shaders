#include "Features/DrawcallLimitFix/Features/Particles/MeshParticles.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Extensions/EngineEvents.h"

namespace DCLF::Features::Particles::MeshParticles
{
	namespace
	{
		constexpr std::size_t kSystemData = 0x158;                 // NiParticles::particleData
		constexpr std::size_t kDataNode = 0xA8;                    // NiMeshPSysData: the node whose children are the particles' meshes
		constexpr std::size_t kNewCount = 0xA0, kNewFirst = 0xA2;  // NiPSysData: this update's new particles (ushort)
		constexpr std::size_t kUpdateDownwardSlot = 0x2C, kUpdateSelectedSlot = 0x2D, kUpdateRigidSlot = 0x2E;
		// NiPSysData's end of a birth. The mesh data's shows the new meshes there: they are made hidden, and no setter writes the bit.
		constexpr std::size_t kNewParticlesSlot = 0x2A;  // NiPSysData::ResolveAddedParticles, the last of the class

		RE::NiNode* NodeOfData(const void* a_data)
		{
			return a_data ? Engine::At<RE::NiNode*>(a_data, kDataNode) : nullptr;
		}
		RE::NiNode* NodeOf(const RE::BSGeometry& a_system)
		{
			return NodeOfData(Engine::At<const void*>(&a_system, kSystemData));
		}

		/** @brief The update writes the meshes' placements, below a node whose move no writer reports. */
		template <std::size_t kSlot>
		struct UpdateHook
		{
			static void thunk(RE::NiParticleSystem* a_system, RE::NiUpdateData* a_data, std::uint32_t a_arg)
			{
				func(a_system, a_data, a_arg);
				if (const auto* node = a_system ? NodeOf(*a_system) : nullptr; GeometryRoots::Listed(node))
					Extensions::PushReservedMove(node, Api::MoveReach::WithPlacements);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct NewParticlesHook
		{
			static void thunk(void* a_data)
			{
				// The call clears the counts.
				const std::uint32_t first = Engine::At<std::uint16_t>(a_data, kNewFirst), count = Engine::At<std::uint16_t>(a_data, kNewCount);
				func(a_data);
				const auto* node = NodeOfData(a_data);
				if (!GeometryRoots::Listed(node))
					return;
				const auto meshes = Engine::Children(*node);
				for (std::uint32_t i = first; i < first + count && i < meshes.size(); ++i)
					if (const auto* mesh = meshes[i].get())
						Extensions::PushReservedHidden(mesh);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		// Each thunk calls what the slot held, so another plugin's hook there is chained.
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook<kUpdateDownwardSlot>>(RE::VTABLE_NiMeshParticleSystem[0]);
		stl::write_vfunc<kUpdateSelectedSlot, UpdateHook<kUpdateSelectedSlot>>(RE::VTABLE_NiMeshParticleSystem[0]);
		stl::write_vfunc<kUpdateRigidSlot, UpdateHook<kUpdateRigidSlot>>(RE::VTABLE_NiMeshParticleSystem[0]);
		stl::write_vfunc<kNewParticlesSlot, NewParticlesHook>(RE::VTABLE_NiMeshPSysData[0]);
		logger::info("[DCLF] mesh particle systems: their meshes are drawn as objects under the systems' nodes");
	}
}

const void* SceneRenderer::Api::GeometryRootClass()
{
	static const REL::Relocation<const RE::NiRTTI*> rtti{ RE::NiRTTI_NiMeshParticleSystem };
	return rtti.get();
}

RE::NiNode* SceneRenderer::Api::GeometryRootOf(const RE::BSGeometry& a_geometry)
{
	return DCLF::Features::Particles::MeshParticles::NodeOf(a_geometry);
}
