
#include "SceneRenderer/Render/Payload/MainRows.h"
#include "SceneRenderer/Shading/LightingConstants.h"

namespace SceneRenderer::Draws
{
	RowBlock MaterialBlockOf(std::uint8_t a_kind, std::uint32_t a_pass, bool a_pixel)
	{
		const auto& space = Extensions::MaterialSpaceOf(a_kind);
		const auto& stage = a_pixel ? space.ps : space.vs;
		return { stage.layout, MaterialPlaces(a_kind, a_pass, a_pixel), stage.groups[kPerMaterial], stage.first[kPerMaterial] };
	}
}
