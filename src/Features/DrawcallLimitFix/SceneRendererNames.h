#pragma once

// SceneRenderer is the renderer's core. DCLF is what is built on it: the kinds of objects, the views, and the feature in the menu, which
// keeps its old name because settings, switches and the log use it. Inside namespace DCLF the core's names resolve without qualification.
namespace SceneRenderer
{
}

namespace DCLF
{
	using namespace ::SceneRenderer;
}
