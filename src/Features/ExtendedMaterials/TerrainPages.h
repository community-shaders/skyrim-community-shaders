#pragma once

#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedMaterials/LodTerrain.h"
#include "Features/ExtendedMaterials/TerrainVT.h"
#include "Features/ExtendedMaterials/TerrainVTBake.h"
#include "Features/ExtendedMaterials/TerrainVTPasses.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"

#include <ORGModuleServices/Async/LatestSlot.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

/**
 * @brief Decides which terrain virtual texture pages to bake, on a lane of the shared executor.
 *
 * The lane has TerrainVT's residency, TerrainVTBake's record of the loaded land and LodTerrain's window to itself. The render thread tells it what it
 * sees (BeginFrame, SeeLand) and takes one plan at a time. The plan stays until a commit takes it (TakeWork). Once that work is
 * submitted the pages it baked are reported (WorkDone), and the next plan follows the report. Nothing waits: until a page is there,
 * land shows a coarser page or blends its layers itself (Lighting.hlsl).
 *
 * A worldspace change makes every page wrong at once, and so does a new pool after a resize. The render thread then uploads an empty
 * page table made at setup, and takes from a plan of another worldspace only its LOD data and layers, which are keyed.
 */
class TerrainPages
{
public:
	/** @brief At SetupResources. Sets TerrainVTPasses up. */
	TerrainPages();

	/** @brief A page of a plan. Its index in the plan is its scratch tile and land layer. */
	struct PlannedPage
	{
		TerrainVT::Page page;
		TerrainVT::WorldRect rect;  // the ground baked into its tile, border included
		bool land = false;          // loaded land reaches into it
	};
	struct Plan
	{
		std::uint64_t world = 0;
		std::shared_ptr<const TerrainVTPasses::Upload> content;  // LOD data and layers: right in any worldspace
		std::shared_ptr<const TerrainVTPasses::Upload> window;
		std::shared_ptr<const TerrainVTPasses::Upload> table;
		std::vector<PlannedPage> pages;
	};

	/** @brief Render thread, at the frame's start, with the frame's block, null without one. a_loading: behind the main menu or a loading screen. */
	void BeginFrame(const ExtendedMaterials::Block* a_block, std::uint64_t a_contentKey, bool a_loading);

	/** @brief Render thread: the pages whose loaded land this frame should draw, or null. Draw all of them or none (LandDrawn). */
	const Plan* LandToDraw() const;
	void LandDrawn() { landDrawn = true; }
	/** @brief Why LandToDraw's pages were not drawn this frame. */
	enum class NotDrawn : std::uint8_t
	{
		NotCovered,   // the land view has no draws of this scene yet
		StaleInputs,  // its culling inputs are not this frame's
		NoResources,
		Failed,
	};
	void LandNotDrawn(NotDrawn a_why) { ++notDrawn[static_cast<std::size_t>(a_why)]; }

	/** @brief Adds the loaded land quads of one scene, which it holds. The lane calls it at most once, and drops it. */
	using LandQuads = std::function<void(std::vector<TerrainVTBake::GraphQuad>&)>;
	/** @brief Render thread: the last BeginFrame had a worldspace. Without one no page bakes. */
	bool HasWorld() const { return worldSpace != 0; }
	/** @brief Render thread: the land of the scene the land draws use from now on, before they draw. */
	void SeeLand(LandQuads a_land);

	/** @brief TerrainVTPasses' commit at EarlyPrepass, ahead of the depth pass: the LOD terrain's uploads. */
	std::vector<std::shared_ptr<const TerrainVTPasses::Upload>> TakeGround();
	/** @brief TerrainVTPasses' commit at Prepass: the page table's uploads and the bakes. */
	TerrainVTPasses::Work TakeWork();

	/** @brief Any thread. Every page bakes again, as after a shader reload. */
	void Reset() { resets.fetch_add(1, std::memory_order_relaxed); }

	/** @brief Any thread. The LAND is read again as well, as in a new worldspace: its textures can differ with the season. */
	void Reread() { reread.store(true, std::memory_order_relaxed); }

	/** @brief Render thread. Over the last window of kWindow passes with land on screen. */
	const TerrainVT::Counters& Shown();
	/** @brief Shown() as the log's line. Render thread. */
	std::string Describe() { return Describe(Shown()); }

	/** @brief TerrainVT::BiasEase, as of the lane's last pass. Any thread. */
	float BiasEase() const { return biasEase.load(std::memory_order_relaxed); }

private:
	static constexpr std::uint32_t kWindow = 600;
	using NotDrawnCounts = decltype(TerrainVT::Counters::notDrawn);

	struct State
	{
		LodTerrain::View view;
		std::vector<LandCell> landCells;
		std::shared_ptr<const LandscapeSeamsDrawn> seams;
		std::uint64_t contentKey = 0;
		std::uint32_t tileRows = 0;  // changes only with view.world
		bool counts = false;         // land is on screen, and no load holds the picture back
	};
	struct Feedback
	{
		std::uint64_t world = 0;
		std::vector<std::uint32_t> words;
	};
	struct Done
	{
		std::uint32_t baked = 0;                           // bit i is set when page i of the plan baked
		std::shared_ptr<const LandscapeSeamsDrawn> seams;  // the drawn land has these seams or newer ones
		NotDrawnCounts notDrawn{};                         // since the last report
	};
	using Event = std::variant<std::monostate, Done, LandQuads>;

	void WorkDone();
	void Run();
	void ScanLand(const LandQuads& a_land);
	void Finish(const Done& a_done);
	void Report();
	static std::string Describe(const TerrainVT::Counters& a_window);

	org::async::SerializedTaskPump* lane = nullptr;

	// Render thread to lane. A scene is queued ahead of the report of the pages it drew.
	org::async::LatestSlot<State> states;
	org::async::LatestSlot<Feedback> feedbacks;
	RenderGraph::Frame::EventQueue<Event, 64> events;
	std::atomic<std::uint32_t> resets{ 0 };
	std::atomic<bool> reread{ false };
	// Lane to render thread.
	org::async::LatestSlot<Plan> plans;
	org::async::LatestSlot<TerrainVT::Counters> windows;
	std::atomic<float> biasEase{ 0.0f };

	// Render thread.
	std::unique_ptr<Plan> plan;
	std::shared_ptr<const TerrainVTPasses::Upload> emptyTable, emptyWindow;  // no page, and a window without data
	std::uint64_t world = 0;
	RE::FormID worldSpace = 0;
	std::shared_ptr<const LandscapeSeamsDrawn> seams;
	std::uint32_t tileRows = 0;  // the pool's this frame
	bool tableStale = false;     // the GPU's page table is another worldspace's or another pool's
	bool windowStale = false;    // and so are its window's constants
	bool landDrawn = false;
	NotDrawnCounts notDrawn{};
	std::vector<std::shared_ptr<const TerrainVTPasses::Upload>> groundTaken;  // until submitted. A dropped stage's go with the next.
	bool workTaken = false;                                                   // work was taken and is not submitted yet
	std::optional<Done> report;                                               // that work's plan, for the lane
	TerrainVT::Counters shown;

	// The lane's.
	TerrainVTPasses::Writes contentWrites, windowWrites, tableWrites;
	TerrainVT residency{ tableWrites };
	TerrainVTBake bake;
	LodTerrain lod{ contentWrites, windowWrites, [this] { (void)lane->Notify(); } };
	State state;
	bool seen = false;
	bool outstanding = false;  // the last plan's report has not come
	std::vector<PlannedPage> planned;
	std::uint64_t laneWorld = 0;
	std::vector<TerrainVTBake::GraphQuad> quads;
	bool baked = false, bakedLand = false;  // a page ever finished, and one with loaded land
};
