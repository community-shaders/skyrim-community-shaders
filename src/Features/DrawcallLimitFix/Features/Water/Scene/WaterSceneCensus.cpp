// The water census: the water shapes DCLF tracks. The derive notes each shape it classifies, the census component files it at the end of the
// walk, and Core reports each entry that leaves. While a capture records, each walk also samples every tracked shape
// (Diagnostics/WaterShapes.h).

#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterShapes.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"

#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace DCLF::Features::Water::WaterScene
{
	namespace
	{
		using Placement = Shapes::Placement;
		constexpr std::array<const char*, static_cast<std::size_t>(Refusal::Count)> kRefusalNames{ "plain", "wading", "no Light Limit Fix", "skinned" };

		// The derive notes shapes from the scene lane's pool, the component files them on the scene lane, and the snapshot capture reads them.
		struct CensusState
		{
			std::mutex mutex;
			std::unordered_set<const void*> noted;  // since the last walk's end
			std::unordered_set<const void*> tracked;
			std::uint64_t version = 1;  // bumped when a shape joins or leaves tracked
		};

		CensusState& Census()
		{
			static CensusState state;
			return state;
		}

		/** @brief A shape's sample for the capture. */
		Shapes::Sample SampleOf(const Api::CoordinatorComponentContext& a_context, const SceneMirror& a_mirror, const Roots& a_roots, const void* a_geometry)
		{
			constexpr std::uint32_t kMaxDepth = 64;
			constexpr std::uint32_t kAppCulled = 1u;  // NiAVObject +0xF4 bit 0, as the node record keeps it
			Shapes::Sample out;
			out.geometry = a_geometry;
			const auto leaf = a_mirror.Leaf(a_geometry);
			const auto* property = SceneCapture::LeafView::Port(leaf.property);
			if (property && property->port != kMaterialKindWater)
				property = nullptr;
			out.refusal = kRefusalNames[static_cast<std::size_t>(property ? RefusalOf(*property, leaf) : Refusal::None)];
			const auto state = a_context.TrackedStateOf(a_geometry);
			out.slot = state.slot;
			out.layerSlot = state.layerSlot;
			out.reason = state.reason;
			out.veto = state.veto;
			out.waiting = state.waiting;
			out.waitWhy = state.waitWhy;
			out.classified = state.classified;
			out.leafWaiting = state.leafWaiting;
			out.resident = state.resident;
			const void* at = a_geometry;
			for (std::uint32_t depth = 0; at && depth < kMaxDepth; ++depth) {
				if (at == a_roots.waterLod) {
					out.placement = property && (property->feature & kWaterFlagLod) ? Placement::Lod : Placement::Tile;
					break;
				}
				if (at == a_roots.waterSystem) {
					out.placement = Placement::Procedural;
					break;
				}
				const auto* node = a_mirror.Node(at);
				if (!node)
					break;
				const char* name = node->name.empty() ? "?" : node->name.c_str();
				if (depth == 0)
					out.name = name;
				else {
					if (depth == 1)
						out.parent = name;
					out.chain += out.chain.empty() ? "" : " < ";
					out.chain += name;
				}
				if (node->userData && !out.reference)
					out.reference = name;
				if ((node->flags & kAppCulled) && !out.hidden) {
					out.hidden = name;
					out.hiddenDepth = depth;
				}
				if (const auto mark = a_context.MarkOf(at); !out.gate && mark && mark.component.index == Lod::Gates::component.index) {
					out.gate = mark.token;
					out.gateIncoming = mark.side == Lod::Gates::kGateIncoming;
					out.gateWait = Lod::Gates::WaitOf(a_context, mark.token);
				}
				at = node->parent;  // lifetime-ok: the mirror's record, a key
			}
			return out;
		}

		// The component's state is in the pool, so this only has to be not null.
		std::shared_ptr<void> MakeCensusComponent() { return std::make_shared<int>(0); }

		void WalkEnded(const Api::CoordinatorComponentContext& a_context)
		{
			auto& census = Census();
			std::lock_guard lock(census.mutex);
			for (const auto* geometry : census.noted)
				if (a_context.TrackedStateOf(geometry).tracked)
					census.version += census.tracked.insert(geometry).second ? 1u : 0u;
			census.noted.clear();
			if (Shapes::Active()) {
				const Roots roots = ListedRoots();
				const auto& mirror = a_context.Mirror();
				std::vector<Shapes::Sample> samples;
				samples.reserve(census.tracked.size());
				for (const auto* geometry : census.tracked)
					samples.push_back(SampleOf(a_context, mirror, roots, geometry));
				Shapes::NoteWalk(samples);
			}
		}

		void Forgot(const Api::CoordinatorComponentContext&, const void* a_entry)
		{
			auto& census = Census();
			std::lock_guard lock(census.mutex);
			census.version += census.tracked.erase(a_entry);
		}
	}

	void TrackedShapes(std::vector<const void*>& a_out, std::uint64_t& a_version)
	{
		auto& census = Census();
		std::lock_guard lock(census.mutex);
		if (a_version == census.version)
			return;
		a_version = census.version;
		a_out.assign(census.tracked.begin(), census.tracked.end());
	}

	void NoteWater(const void* a_geometry)
	{
		auto& census = Census();
		std::lock_guard lock(census.mutex);
		census.noted.insert(a_geometry);
	}

	void RegisterCensus(Api::InstallContext& a_context)
	{
		a_context.RegisterCoordinatorComponent({ .name = "water-census", .make = &MakeCensusComponent, .walk = { .ended = &WalkEnded }, .retirement = { .forgot = &Forgot } });
	}
}
