#include "Features/DrawcallLimitFix/Features/Particles/MasterParticles.h"
#include "Features/DrawcallLimitFix/Features/Particles/MeshParticles.h"
#include "Features/DrawcallLimitFix/Features/Particles/Particles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Settings/Switches.h"

namespace DCLF::Features::Particles
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			// The bound and quads change with each update, invisibly to the walk, so it is a mover placed every frame.
			a_context.RegisterGeometryType({ .geometryType = static_cast<std::uint8_t>(RE::BSGeometry::Type::kParticles), .itemClass = Api::FrameValueItemClass::ParticleSystem, .moves = true });
			a_context.RegisterGeometryType({ .geometryType = static_cast<std::uint8_t>(RE::BSGeometry::Type::kStripParticles), .itemClass = Api::FrameValueItemClass::ParticleStrips, .moves = true });
			ParticleSnapshots::Install();
			RegisterRows(a_context);
			RegisterStripRows(a_context);
			MasterParticles::Install(a_context);
			MeshParticles::InstallHooks();
		}
	}

	Api::Feature Feature()
	{
		return { .name = "particles", .install = &Install, .preflight = &MasterParticles::Preflight };
	}
}
