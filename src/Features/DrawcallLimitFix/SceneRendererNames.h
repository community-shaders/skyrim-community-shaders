#pragma once

// The ports live in namespace DCLF and are built on the scene renderer (namespace SceneRenderer): inside DCLF, the renderer's
// names (Api::, Draws::, Extensions::, GpuTextures, ...) resolve without qualification. Code outside DCLF qualifies them.
namespace SceneRenderer
{
}

namespace DCLF
{
	using namespace ::SceneRenderer;
}
