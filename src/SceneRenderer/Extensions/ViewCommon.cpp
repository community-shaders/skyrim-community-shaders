#include "SceneRenderer/Extensions/ViewCommon.h"
#include "SceneRenderer/Extensions/Refuse.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/Internal.h"

#include <bit>

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Each feature's view needs single bits that neither Core nor an earlier view has.
		void TakeViewBits(std::size_t a_index, std::uint8_t a_phase, std::uint32_t a_viewBit, std::uint32_t& a_phases, std::uint32_t& a_viewBits)
		{
			if (!std::has_single_bit(static_cast<std::uint32_t>(a_phase)) || (a_phase & a_phases) || !std::has_single_bit(a_viewBit) || (a_viewBit & a_viewBits))
				Refuse("view {} has a set phase ({:#x}) or view bit ({:#x}) that is none, more than one, or Core's or another view's", a_index, a_phase, a_viewBit);
			a_phases |= a_phase;
			a_viewBits |= a_viewBit;
		}

		void CheckViewBits(const ViewSet& a_views)
		{
			std::uint32_t phases = kCoreSetPhases | kOccluderSetPhases;
			std::uint32_t viewBits = Draws::kCoreViewBits;
			for (std::size_t v = 0; v < a_views.views.size(); ++v)
				if (const auto& entry = a_views.views[v]; entry.registered && entry.phase)
					TakeViewBits(v, entry.phase, entry.viewBit, phases, viewBits);
		}

		void AddPhaseBits(ViewBitTable& a_table, std::uint8_t a_phase, std::uint32_t a_viewBits)
		{
			for (std::uint32_t b = 0; b < a_table.viewBitsOfPhaseBit.size(); ++b)
				if (a_phase & (1u << b))
					a_table.viewBitsOfPhaseBit[b] |= a_viewBits;
		}

		void DeriveViewBits(const ViewSet& a_views, const ShadowViewSet& a_shadow, ViewBitTable& a_table)
		{
			AddPhaseBits(a_table, kSetMain, Draws::kViewMain);
			AddPhaseBits(a_table, kSetCaster, Draws::kViewSunCaster | Draws::kViewSpotCaster);
			AddPhaseBits(a_table, kSetCasterPoint, Draws::kViewPointCaster);
			for (const auto& map : a_shadow.maps) {
				a_table.phases |= map.phase;
				a_table.viewBits |= map.viewBit;
				AddPhaseBits(a_table, map.phase, map.viewBit);
			}
			for (const auto& entry : a_views.views) {
				a_table.phases |= entry.phase;
				a_table.viewBits |= entry.viewBit;
				AddPhaseBits(a_table, entry.phase, entry.viewBit);
			}
			for (std::uint32_t mask = 0; mask < a_table.viewBitsOfPhases.size(); ++mask)
				for (std::uint32_t b = 0; b < a_table.viewBitsOfPhaseBit.size(); ++b)
					if (mask & (1u << b))
						a_table.viewBitsOfPhases[mask] |= a_table.viewBitsOfPhaseBit[b];
		}
	}

	void ResolveViewBits()
	{
		CheckViewBits(Views());
		ViewBitTable table;
		DeriveViewBits(Views(), ShadowViewsSet(), table);
		Detail::resolvedViewBits = table;
	}
}
