#include "Features/ExtendedMaterials/TerrainPages.h"

#include "RenderGraph/Fatal.h"
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <cstddef>

namespace
{
	// TestMode::Broken: how far off the ground of every fourth page is, in world units.
	constexpr float kBrokenShift = 1024.0f;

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

	TerrainPages* g_pages = nullptr;
}

void TerrainPages::Setup()
{
	auto& port = ORGTerrainVT::Get();
	g_pages = this;
	{
		ORGTerrainVT::Writes writes;
		const std::vector<std::uint32_t> zeros(TerrainVT::kTableSize * TerrainVT::kTableSize, 0u);
		for (std::uint32_t mip = 0; mip < TerrainVT::kMips; ++mip)
			writes.WriteTexture(ORGTerrainVT::Target::PageTable, 0, mip, nullptr, zeros.data(), TerrainVT::kTableSize * 4);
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
	residency.SetupGraph(tableWrites, tileRows);
	lod.SetupGraph(contentWrites, windowWrites, [this] { (void)lane->Notify(); });
	port.SetSources([] { return g_pages->TakeGround(); }, [] { return g_pages->TakeWork(); });
}

void TerrainPages::BeginFrame(const std::vector<std::pair<std::int32_t, std::int32_t>>& a_landCells, std::uint64_t a_contentKey, bool a_land)
{
	auto& port = ORGTerrainVT::Get();
	landDrawn = false;
	auto view = LodTerrain::CurrentView(world);
	const auto wanted = testMode.load(std::memory_order_relaxed);
	// A resize can bring a pool with more or fewer rows, whose tiles hold nothing yet: every page is wrong, as in a new worldspace.
	const auto rows = port.TileRows();
	const bool changed = view.worldSpace != worldSpace || wanted != mode || rows != tileRows;
	if (rows != tileRows)
		port.PoolChanged();
	if (changed) {
		tileRows = rows;
		worldSpace = view.worldSpace;
		mode = wanted;
		view.world = ++world;
		tableStale = windowStale = true;
		// Feedback still in flight names the previous world's pages.
		port.DropFeedback();
	}
	if (!plan)
		plan = plans.Take();
	port.SetFeedback(a_land);
	if (auto words = port.TakeFeedback(); !words.empty())
		feedbacks.Post(std::make_unique<Feedback>(world, std::move(words)));
	// Without land there is nothing to page, and the lane has cleared its state once it saw the change.
	if (!worldSpace && !changed)
		return;
	states.Post(std::make_unique<State>(view, a_landCells, a_contentKey * 31 + resets.load(std::memory_order_relaxed), tileRows, mode != TestMode::Direct, mode == TestMode::Broken));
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

std::vector<std::shared_ptr<const ORGTerrainVT::Upload>> TerrainPages::TakeGround()
{
	std::vector<std::shared_ptr<const ORGTerrainVT::Upload>> uploads;
	const bool current = plan && plan->world == world;
	if (std::exchange(windowStale, false) && !current)
		uploads.push_back(emptyWindow);
	if (!plan)
		return uploads;
	// Taken out: the plan may stay for a later frame whose bakes run.
	if (auto content = std::exchange(plan->content, nullptr))
		uploads.push_back(std::move(content));
	if (auto window = std::exchange(plan->window, nullptr); window && current)
		uploads.push_back(std::move(window));
	return uploads;
}

ORGTerrainVT::Work TerrainPages::TakeWork()
{
	ORGTerrainVT::Work work;
	const bool current = plan && plan->world == world;
	if (tableStale && !current)
		work.uploads.push_back(emptyTable);
	// The first plan of a world sends the whole table.
	tableStale = false;
	if (!plan)
		return work;
	Done done;
	if (current) {
		for (std::uint32_t i = 0; i < plan->pages.size(); ++i) {
			const auto& [page, rect, land] = plan->pages[i];
			if (land && !landDrawn)
				continue;
			auto* entry = plan->table ? plan->table->TableEntry(page.mip, TerrainVT::EntryX(page), TerrainVT::EntryY(page)) : nullptr;
			if (!entry)
				RenderGraph::Fatal(ORGTerrainVT::kName, "a planned page's table slice is not staged");
			*entry = TerrainVT::Entry(page);
			work.bakes.push_back({ static_cast<float>(rect.minX), static_cast<float>(rect.minY), static_cast<float>(rect.maxX - rect.minX), page.tileX, page.tileY, i, land });
			done.baked |= 1u << i;
		}
		if (plan->table)
			work.uploads.push_back(plan->table);
	}
	plan.reset();
	events.Push(done);
	(void)lane->Notify();
	return work;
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
	for (std::uint32_t i = 0; i < planned.size(); ++i) {
		const auto& [page, rect, land] = planned[i];
		if (!((a_done.baked >> i) & 1))
			continue;
		// The quads are now those of the scene that drew the land, so land that left it meanwhile makes the page incomplete.
		residency.FinishPage(page, bake.GraphBakeOf(residency, page, true) == TerrainVTBake::GraphBake::Complete && land == bake.GraphQuadsUnder(page));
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
	Report();
	if (outstanding)
		return;
	// The next frame's pass plans instead.
	if (!contentWrites.CanStage() || !windowWrites.CanStage() || !tableWrites.CanStage()) {
		++residency.counters.stagingWaits;
		return;
	}

	lod.Update(state.view);
	// A LOD cell that finished loading changes the LOD background of the pages over it.
	for (const auto& [x, y] : lod.TakeUploadedCells()) {
		constexpr float kCell = 4096.0f;
		++residency.counters.lodUploads;
		residency.InvalidateWorldRect(x * kCell, y * kCell, (x + 1) * kCell, (y + 1) * kCell);
	}
	auto next = std::make_unique<Plan>();
	next->world = laneWorld;
	if (state.pages && state.view.worldSpace)
		for (const auto& page : bake.TakeGraphPages(residency, float2(state.view.eye.x, state.view.eye.y), state.landCells, state.contentKey)) {
			auto rect = page.RectWithBorder();
			if (state.broken && ((page.x + page.y) & 3) == 0) {
				rect.minX += kBrokenShift;
				rect.maxX += kBrokenShift;
			}
			next->pages.push_back({ page, rect, bake.GraphQuadsUnder(page) });
		}
	residency.FlushPageTable();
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
	++residency.counters.frames;
	const auto now = std::chrono::steady_clock::now();
	if (now - windowStart < std::chrono::seconds(2))
		return;
	windowStart = now;
	residency.CloseWindow();
	const auto& k = residency.shown;
	windows.Post(std::make_unique<TerrainVT::Counters>(k));
	if (k.finished + k.incomplete)
		logger::info("[Extended Materials] terrain pages: {} asked for now, {} waiting; {} baked, {} of them again, {} without all their land, over {} passes; first shown after {:.0f} ms (median), {:.0f} ms (95%), {:.0f} ms (longest); {} of {} tiles, {} not found; {:.2f}% of the view blends its layers itself, {:.1f}% shows a coarser page; {} passes had no free staging",
			k.requested, k.pending, k.finished + k.incomplete, k.finished + k.incomplete - k.firstShown, k.incomplete, k.frames, k.delayMedian, k.delayP95, k.delayMax, k.tilesUsed, k.tileCount, k.allocFailed,
			k.blocks ? 100.0 * k.directBlocks / k.blocks : 0.0, k.blocks ? 100.0 * k.coarseBlocks / k.blocks : 0.0, k.stagingWaits);
}
