// A feature's place in the list sets the order its registrations run in. Where its passes run is the schedule's (Schedule/Frame.cpp).

#include "Features/DrawcallLimitFix/Features/FeatureList.h"
#include "Features/DrawcallLimitFix/Features/Actors/Actors.h"
#include "Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h"
#include "Features/DrawcallLimitFix/Features/Decals/Decals.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "Features/DrawcallLimitFix/Features/Faces/Faces.h"
#include "Features/DrawcallLimitFix/Features/Fades/Fades.h"
#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/Foliage/Foliage.h"
#include "Features/DrawcallLimitFix/Features/Grass/Grass.h"
#include "Features/DrawcallLimitFix/Features/Landscape/Landscape.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LocalLights.h"
#include "Features/DrawcallLimitFix/Features/Lod/Lod.h"
#include "Features/DrawcallLimitFix/Features/MainView/MainView.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "Features/DrawcallLimitFix/Features/OcclusionMaps/OcclusionMaps.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/Particles/Particles.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/Reflection/Reflection.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Shadows.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/TextureStreaming/TextureStreaming.h"
#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLod.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include "RenderGraph/Fatal.h"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>

namespace DCLF::Features
{
	namespace
	{
		struct Order
		{
			std::string_view before, after, why;
		};

		constexpr Order kOrders[]{
			{ "reflection", "lod", "its early hooks run right after the portals'" },
			{ "actors", "tree-wind", "actors reserves its move writers before any other feature, which gives them slots 2-4" },
			{ "actors", "particles", "actors reserves its move writers before any other feature, which gives them slots 2-4" },
			{ "tree-wind", "texture-transforms", "tree wind's seed pool runs before the texture transforms' pool" },
			{ "effects", "particles", "the particles' registrations follow the effects'" },
			{ "actors", "first person", "the first person's registrations follow the actors'" },
			{ "tree-wind", "tree-lod", "tree LOD's table uploads run after tree wind's" },
			{ "tree-lod", "grass", "grass's scene resources and commit hook run after tree LOD's" },
			{ "tree-wind", "faces", "the faces' coordinator component runs after this one's" },
			{ "lod", "faces", "the faces' coordinator component runs after this one's" },
			{ "decals", "faces", "the faces' coordinator component runs after this one's" },
		};

		/** @brief Fatal when the list breaks an order above, or names a feature that is not in it. */
		void CheckOrders(std::span<const Api::Feature> a_features)
		{
			const auto place = [&](std::string_view a_name) {
				const auto found = std::ranges::find(a_features, a_name, &Api::Feature::name);
				if (found == a_features.end())
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("FeatureList.cpp orders \"{}\", which is not in the list", a_name));
				return found - a_features.begin();
			};
			for (const auto& order : kOrders)
				if (place(order.before) >= place(order.after))
					::RenderGraph::Fatal("Drawcall Limit Fix",
						fmt::format("the feature \"{}\" must be listed before \"{}\": {}", order.before, order.after, order.why));
			if (place("portals") != 0)
				::RenderGraph::Fatal("Drawcall Limit Fix", "the feature \"portals\" must be listed first: its early hooks and owned-roots observer run before the others'");
			if (place("fades") + 1 != std::ssize(a_features))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the feature \"fades\" must be listed last: what it registers runs after every other feature's");
		}
	}

	std::span<const Api::Feature> List()
	{
		// CheckOrders holds the orders that matter. Moving a feature also moves its menu entries and report lines.
		// Requests made by name, such as Actors needing the Fades amounts channel, are bound after every install, so they set no order here.
		static const std::array kFeatures{
			Portals::Feature(),
			Shadows::Feature(),
			OcclusionMaps::Feature(),
			LocalLights::Feature(),
			Reflection::Feature(),
			Actors::Feature(),
			TreeWind::Feature(),
			TextureTransforms::Feature(),
			MainView::Feature(),
			Effects::Feature(),
			Particles::Feature(),
			Lod::Feature(),
			TreeLod::Feature(),
			Grass::Feature(),
			Foliage::Feature(),
			GpuOcclusion::Feature(),
			Decals::Feature(),
			Landscape::Feature(),
			Streaming::Feature(),
			Faces::Feature(),
			FirstPerson::Feature(),
			Sky::Feature(),
			MenuViews::Feature(),
			Water::Feature(),
			ParticleShader::Feature(),
			BloodSplatter::Feature(),
			Precipitation::Feature(),
			ShadowMask::Feature(),
			RayScene::Feature(),
			Fades::Feature(),
		};
		static const bool checked = (CheckOrders(kFeatures), true);
		(void)checked;
		return kFeatures;
	}
}
