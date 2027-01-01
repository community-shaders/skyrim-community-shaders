// The frame's schedule. Passes run in list order, and a pass's own conditions decide whether it is added.
// A hosted epoch has a shape and passes but is no epoch of the render graph. Its keys sit in the host's list as "<id>/<key>" and the host
// commits it. The diag.* anchors only exist for diagnostics.

#include "Features/DrawcallLimitFix/Schedule/Schedule.h"
#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Api/Views.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <span>
#include <string_view>

namespace DCLF::Schedule
{
	namespace
	{
		using Segment = RenderGraphRuntime::Segment;

		constexpr std::uint32_t SegmentOf(Segment a_segment) { return static_cast<std::uint32_t>(a_segment); }
		constexpr std::uint32_t MainOf(Api::MainShape a_shape) { return static_cast<std::uint32_t>(a_shape); }

		// Ordering constraints that are not obvious from the list:
		// - Portal queries run on the graphics queue, because phase 1's build reads their results at once.
		// - The next frame's state runs on the compute queue beside phase 1's depth draw, since nothing of this frame reads it.
		// - The reflection faces' draws sit between first person's cull and its depth draw, which they keep apart.
		// - The focus marks set the focus targets' stencil after both depth phases and before first person's depth, as Main::RenderDepth does.
		//   The CPU-driven graph's depth site draws them in the same place.
		// - First person's depth goes into the main depth after the HZB, so the HZB leaves the arms out.
		//   The epoch is submitted before the engine copies kPOST_ZPREPASS_COPY, which the first-person colour epoch tests against.
		// - The ray scene builds after the frame's rows and geometry are written and before the first draw, so every later pass may trace it.
		// - The visibility events and the fade write-back go last, because ORG starts a graphics batch at the first pass that needs the compute queue.
		// - A capture's object picture tests EQUAL against the world's finished depth, before first person's goes in.
		constexpr std::string_view kMainDepth[] = {
			"core.z.frame-values-scatter",
			"core.z.latched-copies",
			"fades.pixel-rows",
			"core.z.portal-queries",
			"portals.member-evaluate",
			"core.z.build-draws",
			"core.z.index-pool",
			"tree-lod.cull",
			"grass.indices",
			"grass.cull",
			"grass.args",
			"tree-wind.next-frame",
			"fades.portal-queries",
			"fades.portal-evaluate",
			"fades.state",
			"ray-scene.deform",
			"ray-scene.refit",
			"ray-scene.build",
			"ray-scene.instances",
			"ray-scene.grass",
			"ray-scene.tree-lod",
			"ray-scene.top",
			"ray-scene.readback",
			"ray-scene.weights-readback",
			"main-view.z.depth",
			"reflection/view.build-draws",
			"reflection/tree-lod.faces-cull",
			"gpu-occlusion.hzb",
			"core.build-draws-phase2",
			"tree-lod.cull-phase2",
			"grass.cull-phase2",
			"grass.args-phase2",
			"main-view.depth-phase2",
			"fp.depth/view.build-draws",
			"fp.depth/tree-lod.faces-cull",
			"reflection/view.faces",
			"core.z.focus-marks",
			"diag.object-picture",
			"fp.depth/view.depth",
			"core.z.visibility-events",
			"core.z.visibility-readback",
			"fades.events",
			"core.z.direct",
		};
		constexpr std::string_view kMainColour[] = {
			"core.latched-copies",
			"core.build-draws",
			"core.forward-sort",
			"grass.lighting",
			"grass.resolve",
			"foliage.lists",
			"foliage.pose",
			"foliage.light",
			"main-view.colour",
			"diag.after-colour",
			"core.direct",
			"core.count-readback",
			"texture-streaming.feedback-readback",
		};
		// The CPU pipeline's forward site draws the blended draws and the refraction normals with either pipeline.
		constexpr std::string_view kForward[] = {
			"core.forward-direct",
		};
		// The occlusion maps are drawn here too, not at the engine's occlusion point after RenderDepth, because Skylighting sets them up before
		// the shadow maps and nothing reads a map before the Prepass. That saves an epoch per exterior frame.
		constexpr std::string_view kShadow[] = {
			"shadows.frame-values-scatter",
			"shadows.latched-copies",
			"shadows.index-pool",
			"shadows.caster-rows",
			"shadows.build-draws",
			// The sun cascades' depth from the window entry maps goes in before any caster draws.
			"interior-sun.opening-shell",
			"interior-sun.opening-detect",
			"interior-sun.window-entries",
			"interior-sun.window-depth",
			"shadows.view",
			"core.shadow-direct",
			// Closes the detected openings behind which no caster drew.
			"interior-sun.window-close",
		};
		// In the game's order: the opaque draws, the membranes on them, then the blended part back to front.
		constexpr std::string_view kFirstPersonColour[] = {
			"view.colour",
			"view.direct-colour",
			"first-person.membranes",
			"view.direct",
		};

		// The frame's virtual texture pages, a face each, drawn with the loaded land.
		constexpr std::string_view kTerrainBake[] = {
			"view.latched-copies",
			"view.build-draws",
			"view.faces",
		};

		// In revision slot order, where an epoch's index is its row. The frame runs them in the recipe table's order (RecipeTable.h).
		// The main epochs decide the frame's claims, and the forward epoch too while its class is on, because only it draws its members.
		constexpr Api::EpochDef kEpochs[] = {
			{ .id = "main.depth", .label = "Z-prepass", .segment = SegmentOf(Segment::ZPrepass), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Depth), .claims = true, .passes = kMainDepth },
			{ .id = "main.colour", .label = "colour", .segment = SegmentOf(Segment::MainOpaque), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Colour), .claims = true, .passes = kMainColour },
			{ .id = "shadow", .label = "shadow", .segment = SegmentOf(Segment::ShadowView), .shape = Api::EpochShape::Shadow, .shapeIndex = 0, .passes = kShadow },
			// Hosted by the depth epoch, which saves an epoch per frame with its barriers and latched copies.
			{ .id = "reflection", .label = "reflection", .segment = SegmentOf(Segment::ZPrepass), .shape = Api::EpochShape::View, .viewSet = "reflection", .hostedBy = "main.depth" },
			{ .id = "forward", .label = "forward", .segment = SegmentOf(Segment::Forward), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Colour), .sharesWith = "main.colour", .claims = true, .passes = kForward },
			// Hosted likewise, since the first-person camera is set in Main::Draw before RenderDepth.
			{ .id = "fp.depth", .label = "first-person depth", .segment = SegmentOf(Segment::ZPrepass), .shape = Api::EpochShape::View, .viewSet = "first-person", .hostedBy = "main.depth" },
			{ .id = "fp.colour", .label = "first-person colour", .segment = SegmentOf(Segment::FirstPerson), .shape = Api::EpochShape::View, .viewSet = "first-person", .sharesWith = "fp.depth", .passes = kFirstPersonColour },
			// An epoch of its own: hosted by the depth epoch, it would double that epoch's recordings, and most frames bake no page.
			// It reads the frame values the depth epoch uploads, and the Prepass anchor encodes what it draws.
			{ .id = "terrain-vt", .label = "terrain bake", .segment = SegmentOf(Segment::TerrainBake), .shape = Api::EpochShape::View, .viewSet = "terrain-vt", .passes = kTerrainBake },
		};

		constexpr std::size_t RowOf(std::string_view a_id)
		{
			std::size_t row = 0;
			while (row < std::size(kEpochs) && kEpochs[row].id != a_id)
				++row;
			return row;
		}

		constexpr bool SameShape(const Api::EpochDef& a_one, const Api::EpochDef& a_other)
		{
			return a_one.shape == a_other.shape && a_one.shapeIndex == a_other.shapeIndex && a_one.viewSet == a_other.viewSet;
		}

		/** @brief Whether an epoch records a_shape itself. */
		constexpr bool Records(Api::EpochShape a_shape, std::uint32_t a_index)
		{
			return std::ranges::any_of(kEpochs, [&](const auto& a_epoch) { return a_epoch.shape == a_shape && a_epoch.shapeIndex == a_index && a_epoch.sharesWith.empty(); });
		}

		/** @brief What the epochs promise each other. The install checks the names of passes and view sets, which only features know. */
		constexpr bool Valid()
		{
			std::uint32_t submitted = 0;
			for (std::size_t row = 0; row < std::size(kEpochs); ++row) {
				const auto& epoch = kEpochs[row];
				const bool view = epoch.shape == Api::EpochShape::View, hosted = !epoch.hostedBy.empty(), shares = !epoch.sharesWith.empty();
				if (epoch.id.empty() || RowOf(epoch.id) != row || epoch.segment >= SegmentOf(Segment::Declared) || view == epoch.viewSet.empty() ||
					epoch.shapeIndex > (epoch.shape == Api::EpochShape::Main ? MainOf(Api::MainShape::Colour) : 0))
					return false;
				submitted += hosted ? 0 : 1;
				// A host is an earlier main epoch that records its own shape, and lists the hosted epoch's passes.
				if (hosted) {
					const auto host = RowOf(epoch.hostedBy);
					if (host >= row || kEpochs[host].shape != Api::EpochShape::Main || !kEpochs[host].sharesWith.empty() || kEpochs[host].segment != epoch.segment ||
						!view || shares || !epoch.passes.empty())
						return false;
				}
				// A shape is recorded by an earlier epoch than those that share it.
				if (shares) {
					const auto source = RowOf(epoch.sharesWith);
					if (source >= row || !SameShape(kEpochs[source], epoch) || !kEpochs[source].sharesWith.empty())
						return false;
				}
				for (const auto& earlier : std::span(kEpochs).first(row)) {
					if (!hosted && earlier.hostedBy.empty() && earlier.segment == epoch.segment)
						return false;
					// One epoch records a shape, and at most one shares a view's.
					if (SameShape(earlier, epoch) && !earlier.sharesWith.empty() == shares && (view || !shares))
						return false;
				}
				// An epoch that builds a view set's draws copies the set's latched values first, or its draws read empty lists.
				if (view && !hosted && !shares && (epoch.passes.empty() || epoch.passes.front() != "view.latched-copies"))
					return false;
				for (const auto key : epoch.passes)
					if (const auto at = key.find(Api::kHostedKey); at != std::string_view::npos)
						if (const auto guest = RowOf(key.substr(0, at)); guest == std::size(kEpochs) || kEpochs[guest].hostedBy != epoch.id)
							return false;
			}
			// With no segment used twice, this means every segment of the scene renderer has its epoch.
			return submitted == SegmentOf(Segment::Declared) && Records(Api::EpochShape::Main, MainOf(Api::MainShape::Depth)) &&
			       Records(Api::EpochShape::Main, MainOf(Api::MainShape::Colour)) && Records(Api::EpochShape::Shadow, 0);
		}
		static_assert(Valid(), "the epochs are inconsistent (Valid)");
	}

	std::span<const Api::EpochDef> Frame()
	{
		return kEpochs;
	}
}
