// The level ends of a LOD mesh (LodEnds.h) whose file counts them wrong.
#include "Check.h"
#include "SceneRenderer/Scene/Model/LodEnds.h"

using Ends = std::array<std::uint32_t, 2>;

int main()
{
	using SceneRenderer::ClampLodEnds;
	Require(ClampLodEnds({ 30, 60 }, 90) == Ends{ 30, 60 }, "right counts stay");
	Require(ClampLodEnds({ 30, 90 }, 90) == Ends{ 30, 90 }, "a last level without triangles of its own stays");
	Require(ClampLodEnds({ 30, 120 }, 90) == Ends{ 30, 90 }, "a second end past the mesh");
	Require(ClampLodEnds({ 120, 150 }, 90) == Ends{ 90, 90 }, "both ends past the mesh");
	Require(ClampLodEnds({ 60, 30 }, 90) == Ends{ 60, 60 }, "ends that fall");
	Require(ClampLodEnds({ 30, 60 }, 0) == Ends{ 0, 0 }, "no index at all");
}
