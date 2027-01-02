#include "Features/ExtendedMaterials/TerrainPages.h"

#include "Features/DrawcallLimitFix.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/Holders.h"
#include "Utils/Game.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <utility>

namespace
{
	// A pass's largest upload: kCellUploadsPerFrame cells and kPaletteUploadsPerFrame palette slices, the window's constants, or every
	// mip of the page table. A plan is staged each frame, and its regions come back once the GPU has finished with it.
	constexpr std::uint64_t kContentStagingBytes = 1ull << 20, kWindowStagingBytes = 4ull << 10, kTableStagingBytes = 256ull << 10;
	constexpr std::uint32_t kContentStagingRegions = 10, kTableStagingRegions = 16;  // too few, and pages come late

	std::atomic<std::uint32_t> g_scenes{ 0 };  // captures queued for the lane or read by it

	[[maybe_unused]] const bool g_sceneHolders = Snapshot::Holders::Register({ .name = "ExtendedMaterials.TerrainPages.Scenes",
		.bound = Snapshot::Holders::Bound::Frame,
		.side = Snapshot::Holders::Side::Any,
		.count = [] { return Snapshot::Holders::Count{ .items = g_scenes.load(std::memory_order_relaxed) }; },
		.holds = "a scene whose land draws the terrain pages' lane has yet to list. Its end is the snapshot builder's" });
}

TerrainPages::TerrainPages()
{
	auto& port = TerrainVTPasses::Get();
	port.Setup(*this);
	{
		TerrainVTPasses::Writes writes;
		writes.Reserve(kTableStagingBytes, 1);
		const std::vector<std::uint32_t> zeros(TerrainVT::kTableSize * TerrainVT::kTableSize, 0u);
		for (std::uint32_t mip = 0; mip < TerrainVT::kMips; ++mip)
			writes.WriteTexture(TerrainVTPasses::Target::PageTable, 0, mip, nullptr, zeros.data(), TerrainVT::kTableSize * 4);
		emptyTable = writes.Stage();
		const LodTerrain::WindowCB window{};
		writes.WriteLodConstants(std::as_bytes(std::span(&window, 1)));
		emptyWindow = writes.Stage();
	}
	contentWrites.Reserve(kContentStagingBytes, kContentStagingRegions);
	windowWrites.Reserve(kWindowStagingBytes, kTableStagingRegions);
	tableWrites.Reserve(kTableStagingBytes, kTableStagingRegions);
	lane = &RenderGraph::Frame::MakeLane({ .name = "ExtendedMaterials.TerrainPages" }, [this] { Run(); });
	tileRows = port.TileRows();
}

void TerrainPages::BeginFrame(const ExtendedMaterials::Block* a_block, std::uint64_t a_contentKey, bool a_loading)
{
	seams = a_block ? a_block->seams : nullptr;
	auto& port = TerrainVTPasses::Get();
	landDrawn = false;
	const auto eye = Util::GetEyePosition();
	LodTerrain::View view{ a_block ? a_block->landWorldSpace : 0, world, float3(eye.x, eye.y, eye.z), globals::features::extendedMaterials.settings.EnableHeightBlending != 0 };
	// No land to page in an interior or outside the world, nor behind a loading screen, where no land is drawn.
	const bool land = view.worldSpace && !a_loading;
	// A resize can bring a pool with more or fewer rows, whose tiles hold nothing yet: every page is wrong, as in a new worldspace.
	const auto rows = port.TileRows();
	// A stage that was dropped after it took the table and the tiles leaves them unknown, so they start over, as in a new worldspace.
	const bool dropped = std::exchange(workTaken, false);
	if (auto lost = std::exchange(report, std::nullopt)) {
		lost->baked = 0;
		events.Push(std::move(*lost));
	}
	const bool again = reread.exchange(false, std::memory_order_relaxed) || dropped;
	const bool changed = view.worldSpace != worldSpace || rows != tileRows || again;
	if (changed) {
		tileRows = rows;
		worldSpace = view.worldSpace;
		view.world = ++world;
		tableStale = windowStale = true;
		// Feedback still in flight names the previous world's pages.
		port.DropFeedback();
	}
	if (!plan)
		plan = plans.Take();
	port.SetFeedback(land);
	if (auto words = port.TakeFeedback(); !words.empty())
		feedbacks.Post(std::make_unique<Feedback>(world, std::move(words)));
	// Without land there is nothing to page, and the lane has cleared its state once it saw the change.
	if (!worldSpace && !changed)
		return;
	// The world's frames under a kept loading screen wait for shaders and textures, for as long as those take.
	const bool counts = land && !globals::features::drawcallLimitFix.LoadHeld();
	states.Post(std::make_unique<State>(view, a_block ? a_block->landCells : std::vector<LandCell>{}, seams, a_contentKey * 31 + resets.load(std::memory_order_relaxed), tileRows, counts));
	(void)lane->Notify();
}

const TerrainPages::Plan* TerrainPages::LandToDraw() const
{
	return plan && plan->world == world && std::ranges::any_of(plan->pages, &PlannedPage::land) ? plan.get() : nullptr;
}

void TerrainPages::SeeLand(LandQuads a_land)
{
	g_scenes.fetch_add(1, std::memory_order_relaxed);
	events.Push(std::move(a_land));
	// The event holds a scene until the lane reads it, and no other work may be coming.
	(void)lane->Notify();
}

const TerrainVT::Counters& TerrainPages::Shown()
{
	windows.TakeInto(shown);
	return shown;
}

std::vector<std::shared_ptr<const TerrainVTPasses::Upload>> TerrainPages::TakeGround()
{
	auto& uploads = groundTaken;
	const bool current = plan && plan->world == world;
	if (std::exchange(windowStale, false) && !current)
		uploads.push_back(emptyWindow);
	if (plan) {
		// Taken out: the plan may stay for a later frame whose bakes run.
		if (auto content = std::exchange(plan->content, nullptr))
			uploads.push_back(std::move(content));
		if (auto window = std::exchange(plan->window, nullptr); window && current)
			uploads.push_back(std::move(window));
	}
	if (!uploads.empty())
		FrameAnchors::AfterSubmit([this] { groundTaken.clear(); });
	return uploads;
}

TerrainVTPasses::Work TerrainPages::TakeWork()
{
	TerrainVTPasses::Work work;
	const bool current = plan && plan->world == world;
	if (tableStale && !current)
		work.uploads.push_back(emptyTable);
	workTaken = !work.uploads.empty();
	// The first plan of a world sends the whole table.
	tableStale = false;
	if (workTaken || plan)
		FrameAnchors::AfterSubmit([this] { WorkDone(); });
	if (!plan)
		return work;
	workTaken = true;
	Done done{ .seams = seams, .notDrawn = std::exchange(notDrawn, {}) };
	if (current) {
		for (std::uint32_t i = 0; i < plan->pages.size(); ++i) {
			const auto& [page, rect, land] = plan->pages[i];
			if (land && !landDrawn)
				continue;
			auto* entry = plan->table ? plan->table->TableEntry(page.mip, TerrainVT::EntryX(page), TerrainVT::EntryY(page)) : nullptr;
			if (!entry)
				RenderGraph::Fatal(TerrainVTPasses::kName, "a planned page's table slice is not staged");
			*entry = TerrainVT::Entry(page);
			work.bakes.push_back({ static_cast<float>(rect.minX), static_cast<float>(rect.minY), static_cast<float>(rect.maxX - rect.minX), page.tileX, page.tileY, i, land });
			done.baked |= 1u << i;
		}
		if (plan->table)
			work.uploads.push_back(plan->table);
	}
	plan.reset();
	report = std::move(done);
	return work;
}

void TerrainPages::WorkDone()
{
	workTaken = false;
	if (auto done = std::exchange(report, std::nullopt)) {
		events.Push(std::move(*done));
		(void)lane->Notify();
	}
}

void TerrainPages::ScanLand(const LandQuads& a_land)
{
	quads.clear();
	a_land(quads);
	bake.SetGraphQuads(residency, quads);
}

void TerrainPages::Finish(const Done& a_done)
{
	outstanding = false;
	for (std::size_t i = 0; i < a_done.notDrawn.size(); ++i)
		residency.counters.notDrawn[i] += a_done.notDrawn[i];
	// Seams that came since the frame drew the land mark its pages stale after this.
	bake.SetSeams(residency, a_done.seams);
	for (std::uint32_t i = 0; i < planned.size(); ++i) {
		const auto& [page, rect, land] = planned[i];
		if (!((a_done.baked >> i) & 1))
			continue;
		baked = true;
		bakedLand |= land;
		residency.counters.landPages += land;
		// The quads are now those of the scene that drew the land, so land that left it meanwhile makes the page incomplete.
		residency.FinishPage(page, bake.GraphBakeOf(residency, page) == TerrainVTBake::GraphBake::Complete && land == bake.GraphQuadsUnder(page));
	}
	planned.clear();
}

void TerrainPages::Run()
{
	DCLF_ZONE("CS.TerrainVT.Lane");
	if (states.TakeInto(state))
		seen = true;
	// Only the newest scene ahead of a report matters to it.
	LandQuads newest;
	const auto scan = [&] {
		if (newest)
			ScanLand(newest);
		newest = nullptr;
	};
	events.Drain([&](Event&& a_event) {
		if (auto* land = std::get_if<LandQuads>(&a_event)) {
			newest = std::move(*land);
			g_scenes.fetch_sub(1, std::memory_order_relaxed);
		} else if (const auto* done = std::get_if<Done>(&a_event)) {
			scan();
			Finish(*done);
		}
	});
	scan();
	bake.SetSeams(residency, state.seams);
	lod.Pump();
	if (!seen)
		return;
	if (state.view.world != laneWorld) {
		laneWorld = state.view.world;
		// The render thread has put the empty table and window in their place.
		residency.ResetTable(state.tileRows);
		windowWrites.ForgetConstants();
	}
	Feedback feedback;
	if (feedbacks.TakeInto(feedback) && feedback.world == laneWorld)
		residency.DecodeRequests(feedback.words.data());
	biasEase.store(residency.BiasEase(), std::memory_order_relaxed);
	Report();
	if (outstanding)
		return;
	// The next frame's pass plans instead.
	if (!contentWrites.CanStage() || !windowWrites.CanStage() || !tableWrites.CanStage()) {
		++residency.counters.stagingWaits;
		return;
	}

	lod.Update(state.view, state.landCells);
	// A LOD cell that finished loading changes the LOD background of the pages over it.
	for (const auto& [x, y] : lod.TakeUploadedCells()) {
		constexpr float kCell = 4096.0f;
		// The bake blends neighbouring quads into each other this far past the border (EM_LOD_TERRAIN_SEAM_VERTICES).
		constexpr float kSeam = 3.0f * 128.0f;
		++residency.counters.lodUploads;
		residency.InvalidateWorldRect(x * kCell - kSeam, y * kCell - kSeam, (x + 1) * kCell + kSeam, (y + 1) * kCell + kSeam);
	}
	auto next = std::make_unique<Plan>();
	next->world = laneWorld;
	if (state.view.worldSpace)
		for (const auto& page : bake.TakeGraphPages(residency, state.landCells, state.contentKey))
			next->pages.push_back({ page, page.RectWithBorder(), bake.GraphQuadsUnder(page) });
	residency.UploadPageTable();
	next->content = contentWrites.Stage();
	next->window = windowWrites.Stage();
	next->table = tableWrites.Stage();
	if (!next->content && !next->window && !next->table)
		return;
	planned = next->pages;
	outstanding = true;
	plans.Post(std::move(next));
}

void TerrainPages::Report()
{
	if (!state.counts || ++residency.counters.frames < kWindow)
		return;
	const auto k = residency.CloseWindow();
	windows.Post(std::make_unique<TerrainVT::Counters>(k));
	logger::info("{}", Describe(k));
	// A still view bakes nothing, so only a page ever baked counts.
	const char* missing = !k.readbacks ? "no feedback readback arrived" :
	                      !k.marked    ? "no page marked" :
	                      !baked       ? "no page baked" :
	                      !bakedLand   ? "no page baked with loaded land" :
	                                     nullptr;
	if (missing)
		logger::error("[Extended Materials] terrain pages: {} over {} frames with land", missing, k.frames);
}

std::string TerrainPages::Describe(const TerrainVT::Counters& a_window)
{
	const auto& k = a_window;
	return std::format(
		"[Extended Materials] terrain pages: over {} frames with land {} readbacks, {} pages baked, {} with loaded land, {} without all of it; {} asked for now, {} waiting; "
		"{} of {} tiles, {} taken from other pages, {} not found; land not drawn in {} frames without its draws, {} with stale inputs, {} without resources, {} failed; {} passes had no free staging",
		k.frames, k.readbacks, k.finished + k.incomplete, k.landPages, k.incomplete, k.requested, k.pending, k.tilesUsed, k.tileCount, k.lruEvicted, k.allocFailed, k.notDrawn[0], k.notDrawn[1],
		k.notDrawn[2], k.notDrawn[3], k.stagingWaits);
}
