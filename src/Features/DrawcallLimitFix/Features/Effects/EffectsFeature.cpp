#include "Features/DrawcallLimitFix/Features/Effects/EffectDescriptors.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"

#include <cstring>

namespace DCLF::Features::Effects
{
	namespace
	{
		/**
		 * @brief The scene node's "Weather" child, or null. It holds the precipitation geometries and the 3D of the weathers' visual effects, such as
		 * camera-attached fluff or ash. No engine reference names it, so it is found by name. The engine makes it once a session.
		 */
		RE::NiNode* WeatherNode()
		{
			const auto* state = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
			auto* sceneNode = state ? state->shadowSceneNode[0] : nullptr;
			if (!sceneNode)
				return nullptr;
			for (const auto& child : sceneNode->GetChildren()) {
				auto* node = child ? child->AsNode() : nullptr;
				if (node && node->name.c_str() && std::strcmp(node->name.c_str(), "Weather") == 0)
					return node;
			}
			return nullptr;
		}

		/** @brief Game thread, every update and at each category capture. */
		void GatherRoots(Api::CategoryRootSink& a_sink)
		{
			a_sink.Add(WeatherNode());
		}

		void Install(Api::InstallContext& a_context)
		{
			// The Weather node's precipitation is refused here (an emitter) and drawn by Features/Precipitation.
			a_context.RegisterCategoryRoots({ .gather = &GatherRoots });
			RegisterPort(a_context);
			RegisterPrograms(a_context);
			RegisterFrame(a_context);
			RegisterReport(a_context);
			// After Core's Lighting write hooks.
			InstallWrites();
		}
	}

	Api::Feature Feature()
	{
		return { "effects", &Install };
	}
}
