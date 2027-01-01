#include "SceneRenderer/Extensions/DepthPyramid.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Render/Internal.h"

namespace SceneRenderer::Extensions
{
	const std::shared_ptr<const void>& DepthPyramidState(const Api::PassContext& a_context) { return a_context.Main()->hzbState; }
}
