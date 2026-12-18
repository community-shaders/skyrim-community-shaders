#include "Features/DrawcallLimitFix/Core/Scene/FrameView/CoverageCheck.h"

#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Core/Render/Dropped.h"
#include "Features/DrawcallLimitFix/Core/Scene/Channels.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"

#include <cstdint>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace DCLF::Scene
{
	namespace
	{
		constexpr std::uint32_t kCallsPerWalk = 120;
		// Deeper chains are not walked. Scene graphs stay far shallower.
		constexpr std::uint32_t kMaxDepth = 64;

		struct Uncovered
		{
			const void* geometry = nullptr;
			std::string name;
		};

		struct Walk
		{
			const CategoryCapture& capture;
			const char* rootName = "";
			std::vector<Uncovered> found;
			std::uint32_t geometries = 0;

			void Visit(RE::NiAVObject* a_object, std::uint32_t a_depth)
			{
				if (!a_object || a_depth > kMaxDepth || a_object->GetFlags().all(RE::NiAVObject::Flag::kHidden))
					return;
				if (capture.roots.contains(a_object))
					return;
				if (auto* node = a_object->AsNode()) {
					if (capture.nodes.contains(node))
						return;
					for (const auto& child : node->GetChildren())
						Visit(child.get(), a_depth + 1);
					return;
				}
				auto* geometry = a_object->AsGeometry();
				auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
				if (!property)
					return;
				++geometries;
				const Api::GeometryClaimFacts facts{ .propertyRtti = property->GetRTTI(), .geometryType = static_cast<std::uint8_t>(geometry->GetType().get()),
					.rootName = rootName };
				if (!Extensions::ClaimedBy(facts).empty())
					return;
				const char* name = geometry->name.c_str() ? geometry->name.c_str() : "";
				const char* parent = geometry->parent && geometry->parent->name.c_str() ? geometry->parent->name.c_str() : "";
				found.push_back({ geometry, fmt::format("{}' ({}) under '{}' in '{}", name, property->GetRTTI() ? property->GetRTTI()->name : "?", parent, rootName) });
			}
		};

		std::uint32_t calls = 0;
		std::uint32_t walks = 0;
		std::uint64_t lastGeneration = 0;
		ankerl::unordered_dense::set<const void*> lastUncovered;
	}

	void CheckSceneCoverage(const CategoryCapture& a_capture)
	{
		if (!CoverageStrict() || ++calls % kCallsPerWalk != 0)
			return;
		DCLF_ZONE("CS.DCLF.Ingest.CoverageCheck");
		const auto* state = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState);
		auto* sceneNode = state ? state->shadowSceneNode[0] : nullptr;
		if (!sceneNode)
			return;
		Walk walk{ .capture = a_capture };
		for (const auto& child : sceneNode->GetChildren()) {
			if (!child)
				continue;
			walk.rootName = child->name.c_str() ? child->name.c_str() : "";
			walk.Visit(child.get(), 1);
		}
		ankerl::unordered_dense::set<const void*> uncovered;
		for (const auto& entry : walk.found) {
			uncovered.insert(entry.geometry);
			if (a_capture.generation == lastGeneration && lastUncovered.contains(entry.geometry))
				NoteDropped("scene", "outside every category and family claim", entry.name);
		}
		// A summary at the first walk and every 50th, so a run shows the check ran even when it finds nothing.
		if (walks++ % 50 == 0)
			logger::info("[DCLF] coverage check, walk {}: {} geometries outside the categories, {} of them claimed by no family", walks,
				walk.geometries, walk.found.size());
		lastGeneration = a_capture.generation;
		lastUncovered = std::move(uncovered);
	}
}
