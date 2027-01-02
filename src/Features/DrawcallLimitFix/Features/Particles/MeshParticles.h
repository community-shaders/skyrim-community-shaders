#pragma once

// Mesh particle systems (NiMeshParticleSystem): each particle is a mesh, a child of one parentless node that the system's data holds. DCLF draws
// the meshes as the objects they are, under that node (Api::GeometryRootOf).

namespace DCLF::Features::Particles::MeshParticles
{
	void InstallHooks();
}
