// The frame's schedule: the engine points DCLF's epochs are submitted at, every epoch DCLF adds passes to, and its passes in order.
//
// A trigger is the engine point an epoch is submitted at. Its owner's hook marks it active while its DCLF work runs.
// An epoch is a RenderGraphRuntime::Segment plus the shape its passes are made from. ORG orders epochs, and passes run in list order.
// A hosted epoch has a shape and passes but no epoch of its own. Its keys sit in the host's list as "<id>/<key>" and the host commits it.
// A pass key's prefix names its owner, such as core.*, view.*, or a feature's prefix. A pass's own conditions decide whether it is added.
// The diag.* anchors only exist for diagnostics. A key nobody registered fails the install.

#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Api/Views.h"
#include "Features/DrawcallLimitFix/Schedule/Schedule.h"

#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Schedule
{
	namespace
	{
		using Segment = RenderGraphRuntime::Segment;

		constexpr std::uint32_t SegmentOf(Segment a_segment) { return static_cast<std::uint32_t>(a_segment); }
		constexpr std::uint32_t MainOf(Api::MainShape a_shape) { return static_cast<std::uint32_t>(a_shape); }

		// The engine points the epochs are submitted at, in the order a frame reaches them.
		constexpr Api::TriggerDef kTriggers[] = {
			{ .id = "shadow-maps.after", .owner = "Features/Shadows/Engine", .where = "Main::RenderShadowMaps returned, the shadow views drawn and the occlusion maps set up before it (Deferred's Main_RenderShadowMaps hook)" },
			{ .id = "depth.committed", .owner = "Core", .where = "the depth pass's world point (Main_RenderDepth, DepthPassDrawn), the views' work there with it" },
			{ .id = "opaque.after", .owner = "Features/MainView", .where = "the main pass's opaque batches done (Deferred::WorldOpaqueEnd)" },
			{ .id = "water.mask-batch", .owner = "Features/Water", .where = "the main pass's water mask batch (Water's NativeMaskBatch)" },
			{ .id = "water.surface-batch", .owner = "Features/Water", .where = "the main pass's water batch (Water's NativeSurfaceBatch)" },
			{ .id = "blended.draw", .owner = "Features/Forward", .where = "the main pass's blended draw (Forward's NativeBlendedDraw)" },
			{ .id = "fp.colour-render", .owner = "Features/FirstPerson", .where = "the first-person view (FirstPerson's ColourDrawPoint)" },
		};

		// The depth epoch. Ordering constraints that are not obvious from the list:
		// - Portal queries run on the graphics queue, because phase 1's build reads their results at once.
		// - The next frame's state runs on the compute queue beside phase 1's depth draw, since nothing of this frame reads it.
		// - The reflection faces' draws sit between first person's cull and its depth draw, which they keep apart. With two passes the
		//   faces' pyramid and retest follow their first draws, and their second draws go last before first person's depth, so the
		//   focus marks and the object picture run between the retest and the second draws.
		// - The focus marks (GPU-driven graph) set the focus targets' stencil after both depth phases and before first person's depth,
		//   as Main::RenderDepth does. The CPU-driven graph's depth site draws them in the same place.
		// - First person's depth goes into the main depth after the HZB, so the HZB leaves the arms out.
		//   The epoch is submitted before the engine copies kPOST_ZPREPASS_COPY, which the first-person colour epoch tests against.
		// - The ray scene builds after the frame's rows and geometry are written and before the first draw, so every later pass may trace it.
		// - The visibility events and the fade write-back go last, because ORG starts a graphics batch at the first pass that needs the compute queue.
		// - A capture's object picture tests EQUAL against the world's finished depth, before first person's goes in.
		constexpr std::string_view kMainDepth[] = {
			"core.z.frame-values-scatter",
			"core.z.latched-copies",
			"texture-transforms.apply",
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
			"ray-scene.smoke-inputs",
			"ray-scene.smoke-bottom",
			"ray-scene.smoke-top",
			"ray-scene.smoke-trace",
			"ray-scene.smoke-readback",
			"ray-scene.deform",
			"ray-scene.refit",
			"ray-scene.build",
			"ray-scene.instances",
			"ray-scene.grass",
			"ray-scene.tree-lod",
			"ray-scene.top",
			"ray-scene.readback",
			"ray-scene.weights-readback",
			"ray-scene.pose-check-readback",
			"main-view.z.depth",
			"reflection/view.build-draws",
			"reflection/tree-lod.faces-cull",
			"gpu-occlusion.hzb",
			"core.build-draws-phase2",
			"tree-lod.cull-phase2",
			"grass.cull-phase2",
			"grass.args-phase2",
			"main-view.depth-phase2",
			"grass.args-colour",
			"fp.depth/view.build-draws",
			"fp.depth/tree-lod.faces-cull",
			"reflection/view.faces",
			"reflection/view.hzb",
			"reflection/view.retest",
			"core.z.focus-marks",
			"diag.object-picture",
			"reflection/view.faces-phase2",
			"fp.depth/view.depth",
			"tree-lod.counts",
			"grass.counts",
			"core.z.visibility-events",
			"core.z.visibility-readback",
			"fades.events",
			"diag.after-depth",
			"core.z.direct",
		};
		// The colour epoch: the build, the sort by pipeline, the decal buckets' sort, the colour draws, then the copy of the texture
		// feedback they wrote. The ray scene's check reads the depth they leave: a terrain group's blocks are in no depth pass.
		constexpr std::string_view kMainColour[] = {
			"core.latched-copies",
			"core.build-draws",
			"core.sort-scan",
			"core.sort-scatter",
			"core.forward-sort",
			"diag.before-colour",
			"grass.resolve",
			"main-view.colour",
			"diag.after-colour",
			"core.direct",
			"texture-streaming.feedback-readback",
			"ray-scene.agreement",
			"ray-scene.agreement-readback",
		};
		// The water epochs: the deferred ranges the colour segment culled. Range 0 is the water mask, range 1 the water surface.
		constexpr std::string_view kWaterMask[] = {
			"core.deferred-range0",
		};
		constexpr std::string_view kWaterSurface[] = {
			"core.deferred-range1",
		};
		// The forward epoch: the CPU pipeline's forward site sorts and draws the blended draws and the refraction normals, in either pipeline.
		constexpr std::string_view kForward[] = {
			"core.forward-direct",
		};
		// The shadow epoch: every shadow view's and occlusion map's latched copies, culling and draws in one dispatch.
		// The maps are drawn here, not at the engine's occlusion point after RenderDepth, because Skylighting sets them up before the shadow maps
		// and nothing reads a map before the Prepass. That saves an epoch per exterior frame.
		constexpr std::string_view kShadow[] = {
			"shadows.frame-values-scatter",
			"shadows.latched-copies",
			"shadows.index-pool",
			"shadows.caster-rows",
			"shadows.build-draws",
			// Interior Sun's opening detection, its window entry maps, then the sun cascades' depth from them, before any caster draws.
			"interior-sun.opening-shell",
			"interior-sun.opening-detect",
			"interior-sun.window-entries",
			"interior-sun.window-depth",
			"shadows.view",
			"shadows.cull-counters",
			"core.shadow-direct",
		};
		// First person's colour epoch, in the game's order: the opaque draws (the CPU pipeline's in its site), the membranes on them, then the
		// blended part back to front. Its depth work lives in the depth epoch.
		constexpr std::string_view kFirstPersonColour[] = {
			"view.colour",
			"view.direct-colour",
			"first-person.membranes",
			"view.direct",
		};

		// Extended Materials' terrain bake: the frame's virtual texture pages, a face each, drawn with the loaded land.
		constexpr std::string_view kTerrainBake[] = {
			"view.latched-copies",
			"view.build-draws",
			"view.faces",
		};

		// In revision slot order, where an epoch's index is its row. The frame runs them in kFrameOrder.
		// The main epochs decide the frame's claims, and the forward epoch too while its class is on, because only it draws its members.
		constexpr Api::EpochDef kEpochs[] = {
			{ .id = "main.depth", .label = "Z-prepass", .trigger = "depth.committed", .segment = SegmentOf(Segment::ZPrepass), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Depth), .claims = true, .passes = kMainDepth },
			{ .id = "main.colour", .label = "colour", .trigger = "opaque.after", .segment = SegmentOf(Segment::MainOpaque), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Colour), .claims = true, .passes = kMainColour },
			{ .id = "shadow", .label = "shadow", .trigger = "shadow-maps.after", .segment = SegmentOf(Segment::ShadowView), .shape = Api::EpochShape::Shadow, .shapeIndex = 0, .passes = kShadow },
			// The reflection's faces, hosted by the depth epoch. That saves an epoch per frame with its barriers and latched copies.
			{ .id = "reflection", .label = "reflection", .trigger = "depth.committed", .segment = SegmentOf(Segment::ZPrepass), .shape = Api::EpochShape::View, .viewSet = "reflection", .hostedBy = "main.depth" },
			{ .id = "forward", .label = "forward", .trigger = "blended.draw", .segment = SegmentOf(Segment::Forward), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Colour), .sharesWith = "main.colour", .claims = true, .passes = kForward },
			// First person's depth, hosted by the depth epoch and committed there. The first-person camera is set in Main::Draw before RenderDepth.
			// That saves an epoch per first-person frame. Its colour epoch keeps sharing its shape.
			{ .id = "fp.depth", .label = "first-person depth", .trigger = "depth.committed", .segment = SegmentOf(Segment::ZPrepass), .shape = Api::EpochShape::View, .viewSet = "first-person", .hostedBy = "main.depth" },
			{ .id = "fp.colour", .label = "first-person colour", .trigger = "fp.colour-render", .segment = SegmentOf(Segment::FirstPerson), .shape = Api::EpochShape::View, .viewSet = "first-person", .sharesWith = "fp.depth", .passes = kFirstPersonColour },
			// The terrain virtual texture's land. An epoch of its own: hosted by the depth epoch, it would double that epoch's recordings,
			// and most frames bake no page. It reads the frame values the depth epoch uploads, and the Prepass anchor encodes what it draws.
			{ .id = "terrain-vt", .label = "terrain bake", .trigger = "depth.committed", .segment = SegmentOf(Segment::TerrainBake), .shape = Api::EpochShape::View, .viewSet = "terrain-vt", .passes = kTerrainBake },
			// The water's mask and surface. They draw what the colour commit culled, and only they draw their members, so they decide
			// the frame's claims too. Without water their passes do nothing.
			{ .id = "water.mask", .label = "water mask", .trigger = "water.mask-batch", .segment = SegmentOf(Segment::WaterMask), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Colour), .sharesWith = "main.colour", .claims = true, .passes = kWaterMask },
			{ .id = "water.surface", .label = "water surface", .trigger = "water.surface-batch", .segment = SegmentOf(Segment::WaterSurface), .shape = Api::EpochShape::Main, .shapeIndex = MainOf(Api::MainShape::Colour), .sharesWith = "main.colour", .claims = true, .passes = kWaterSurface },
		};

		// The same epochs without the water's two, which are the table's last rows, for a frame whose deferred+water stage draws the water
		// ranges itself (RenderGraph::Frame::Recipes::WaterInDeferredStage).
		constexpr std::size_t kWaterEpochRows = 2;
		static_assert(std::string_view(kEpochs[std::size(kEpochs) - 2].id) == "water.mask" && std::string_view(kEpochs[std::size(kEpochs) - 1].id) == "water.surface",
			"the water epochs are the last rows");
		// Its triggers: a trigger no epoch names fails the install.
		constexpr Api::TriggerDef kTriggersWithoutWater[] = { kTriggers[0], kTriggers[1], kTriggers[2], kTriggers[5], kTriggers[6] };
		static_assert(std::string_view(kTriggers[3].id) == "water.mask-batch" && std::string_view(kTriggers[4].id) == "water.surface-batch", "the water triggers' rows");

		// The order a frame runs them, and the host's async ticket loop's: shadows at AfterShadowMaps, the Z-prepass at the depth pass,
		// the terrain bake right after it,
		// colour where the opaque batches end, the water mask and surface at their batches, forward at the blended draw after the
		// composite, then first person's colour. Under water the blended draw comes before the water surface; the order stays this one.
		// Hosted epochs are not in it.
		constexpr std::string_view kFrameOrder[] = {
			"shadow",
			"main.depth",
			"terrain-vt",
			"main.colour",
			"water.mask",
			"water.surface",
			"forward",
			"fp.colour",
		};
		constexpr std::string_view kFrameOrderWithoutWater[] = {
			"shadow",
			"main.depth",
			"terrain-vt",
			"main.colour",
			"forward",
			"fp.colour",
		};
	}

	const Api::FrameSchedule& Frame()
	{
		static constexpr Api::FrameSchedule kFrame{ kTriggers, kEpochs, kFrameOrder };
		static constexpr Api::FrameSchedule kFrameWithoutWater{ kTriggersWithoutWater, std::span(kEpochs).first(std::size(kEpochs) - kWaterEpochRows), kFrameOrderWithoutWater };
		return ::RenderGraph::Frame::Recipes::WaterInDeferredStage() ? kFrameWithoutWater : kFrame;
	}
}
