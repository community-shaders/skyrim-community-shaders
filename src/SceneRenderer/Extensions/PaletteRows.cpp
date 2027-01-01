#include "SceneRenderer/Extensions/PaletteRows.h"

namespace SceneRenderer::Extensions
{

	std::uint32_t PaletteRowsOf(Api::FrameValueItemClass a_class, std::uint32_t a_units)
	{
		const auto* entry = PaletteRows(a_class);
		return entry ? entry->rule.Rows(a_units) : 0u;
	}

	bool PaletteGeometryOf(Api::FrameValueItemClass a_class, std::uint32_t a_units, Api::PaletteGeometrySource& a_source)
	{
		const auto* entry = PaletteRows(a_class);
		if (!entry)
			return false;
		a_source.units = entry->rule.Units(a_units);
		return entry->geometrySource(a_source);
	}
}
