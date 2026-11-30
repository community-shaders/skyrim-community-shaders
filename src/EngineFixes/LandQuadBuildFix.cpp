#include "LandQuadBuildFix.h"

#include "RenderGraph/Switches.h"

namespace
{
	// The attach this thread is in. Cell loader threads attach land too, so it is per thread.
	struct AttachScope
	{
		RE::TESObjectLAND::LoadedLandData* data = nullptr;
		std::uint8_t built = 0;  // bit q: quadrant q was built in this attach
		bool active = false;
	};
	thread_local AttachScope attachScope;

	struct AttachQuadMeshes
	{
		static void thunk(RE::TESObjectLAND* a_land, bool a_withCollision)
		{
			// Nested attaches keep the outer scope.
			const AttachScope outer = attachScope;
			attachScope = { a_land ? a_land->loadedData : nullptr, 0, true };
			func(a_land, a_withCollision);
			attachScope = outer;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateQuadGeometry
	{
		static RE::BSTriShape* thunk(RE::TESObjectLAND::LoadedLandData* a_data, std::uint32_t a_quad)
		{
			auto& scope = attachScope;
			if (!scope.active || a_quad >= 4 || !a_data || a_data != scope.data)
				return func(a_data, a_quad);
			// The caller stores the result in geom[quad]; an equal pointer is left as it is.
			if ((scope.built >> a_quad) & 1) {
				if (auto* shape = a_data->geom[a_quad].get())
					return shape;
			}
			auto* shape = func(a_data, a_quad);
			if (shape)
				scope.built |= static_cast<std::uint8_t>(1u << a_quad);
			return shape;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void LandQuadBuildFix::Install()
{
	if (Switches::Off("CS_LAND_QUAD_BUILD")) {
		logger::info("[Engine Fixes] {} off (CS_LAND_QUAD_BUILD=0)", GetName());
		return;
	}
	stl::detour_thunk<AttachQuadMeshes>(REL::RelocationID(18334, 18750));
	stl::detour_thunk<CreateQuadGeometry>(REL::RelocationID(18380, 18806));
}
