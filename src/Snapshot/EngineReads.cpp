#include "Snapshot/EngineReads.h"

#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Render/Runtime/LateRecordingThread.h"
#include "Utils/Switches.h"
#include "Testing/Testing.h"

#include <algorithm>
#include <array>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Snapshot::EngineReads
{
	static_assert(kKinds == static_cast<std::uint32_t>(RenderGraph::Frame::Kind::Count), "the counters split by RenderGraph::Frame::Kind");

	namespace
	{
		constexpr std::uint32_t kWorld = static_cast<std::uint32_t>(RenderGraph::Frame::Kind::World);

		thread_local std::uint32_t t_captureDepth = 0;
		thread_local std::uint32_t t_uiDepth = 0;
		constexpr std::uint8_t kNoHalf = 0xFF;
		thread_local std::uint8_t t_half = kNoHalf;
		thread_local std::uint32_t t_frameStartDepth = 0;
		std::atomic<Site*> g_sites{ nullptr };
		std::atomic<std::uint32_t> g_renderThread{ 0 };
		// Before the first Begin the driver describes a main-menu frame.
		std::atomic<std::uint8_t> g_kind{ static_cast<std::uint8_t>(RenderGraph::Frame::Kind::MainMenu) };
		std::array<std::atomic<std::uint64_t>, kKinds> g_frames{};

		constexpr std::array<const char*, static_cast<std::size_t>(Object::Count)> kObjectNames{ "Sky", "TES", "Player", "Camera", "ShadowState", "GraphicsState",
			"Renderer", "ShaderManagerState", "Accumulator", "Shaders", "Timer", "Calendar", "Ini", "UI", "ImageSpace", "Water", "Data", "BoundState", "FrameGlobals",
			"ShadowLights", "Scene" };
		constexpr std::array<const char*, static_cast<std::size_t>(Category::Count)> kCategoryNames{ "capture-point", "record-time", "bound-state", "other" };

		void List(Site& a_site) noexcept
		{
			if (a_site.listed.exchange(true, std::memory_order_relaxed))
				return;
			Site* head = g_sites.load(std::memory_order_relaxed);
			do
				a_site.next = head;
			while (!g_sites.compare_exchange_weak(head, &a_site, std::memory_order_release, std::memory_order_relaxed));
		}

		/** @brief The path below src/, with forward slashes. */
		std::string SourcePath(const char* a_file)
		{
			std::string path(a_file);
			std::replace(path.begin(), path.end(), '\\', '/');
			const auto at = path.rfind("/src/");
			return at == std::string::npos ? path : path.substr(at + 5);
		}

		/** @brief The feature a source path belongs to: Features/<Name>, the first directory, or the file's stem at src/'s top. */
		std::string FeatureOf(const std::string& a_path)
		{
			std::string_view rest(a_path);
			if (rest.starts_with("Features/"))
				rest.remove_prefix(9);
			const auto slash = rest.find('/');
			if (slash != std::string_view::npos)
				return std::string(rest.substr(0, slash));
			const auto dot = rest.rfind('.');
			return std::string(rest.substr(0, dot));
		}

		/**
		* @brief Engine memory only render code writes in native: the target tables,
		* BSGraphics::State, the shadow state, the shader state, the bound state and the current accumulator. Reading it is not a read
		* of game state once the game thread runs no engine render code. Every other object is game-mutated.
		*/
		constexpr bool RenderOwned(Object a_object)
		{
			switch (a_object) {
			case Object::Renderer:
			case Object::GraphicsState:
			case Object::ShadowState:
			case Object::Shaders:
			case Object::BoundState:
			case Object::Accumulator:
				return true;
			default:
				return false;
			}
		}

		/**
		* @brief A live read of the game's camera while native records a world frame. The frame draws from FrameCamera::View(), which
		* the presentation blend and late look move off the game camera, so placing, culling or fading by the game's camera there is
		* wrong in every render drawn from elsewhere. Logged once per site; the test report lists the sites (camera_record_reads).
		*/
		void WarnCameraRead(const Site& a_site)
		{
			logger::warn("[Snapshot] {}:{} reads the game's camera while native records a world frame; the frame draws from Snapshot::FrameCamera::View()",
				SourcePath(a_site.where.file_name()), a_site.where.line());
		}

#ifndef CS_RELEASE_PROFILE
		/** @brief A site's first misplaced read. */
		void WarnMisplaced(const Site& a_site)
		{
			const bool game = ::FrameAnchors::IsMainThread();
			logger::warn("[Snapshot] misplaced engine read: {}:{} reads {} on the {} while the render thread runs, tagged {}; {}", SourcePath(a_site.where.file_name()),
				a_site.where.line(), kObjectNames[static_cast<std::size_t>(a_site.object)], game ? "game thread" : "render side",
				kCategoryNames[static_cast<std::size_t>(a_site.category)],
				game ? "a recording read belongs to the render side" : "the game update writes it, so the value belongs in the snapshot or a ticket part");
		}
#endif

		struct Totals
		{
			std::uint64_t live = 0, liveRender = 0, world = 0, captured = 0, ui = 0, frameStart = 0;
			std::array<std::uint64_t, static_cast<std::size_t>(Category::Count)> worldBy{};
			std::array<std::array<std::uint64_t, static_cast<std::size_t>(Category::Count)>, kHalves> halfBy{};
			std::array<std::array<std::uint64_t, static_cast<std::size_t>(Category::Count)>, kHalves> halfGameBy{};  // reads of game-mutated objects
		};
	}

	void Site::Count() noexcept
	{
		if (t_captureDepth)
			captured.fetch_add(1, std::memory_order_relaxed);
		else {
			const auto kind = g_kind.load(std::memory_order_relaxed);
			live[ThreadIndex()][kind].fetch_add(1, std::memory_order_relaxed);
			if (t_uiDepth)
				ui.fetch_add(1, std::memory_order_relaxed);
			else if (t_half != kNoHalf && kind == kWorld) {
				half[t_half].fetch_add(1, std::memory_order_relaxed);
				if (object == Object::Camera && t_half == static_cast<std::uint8_t>(Half::Record) && !warned.exchange(true, std::memory_order_relaxed))
					WarnCameraRead(*this);
			}
			if (t_frameStartDepth)
				frameStart.fetch_add(1, std::memory_order_relaxed);
#ifndef CS_RELEASE_PROFILE
			if (!t_uiDepth && Misplaced() && !misplaced.fetch_add(1, std::memory_order_relaxed)) [[unlikely]]
				WarnMisplaced(*this);
#endif
		}
		if (!listed.load(std::memory_order_relaxed))
			List(*this);
	}

	bool Site::Misplaced() const noexcept
	{
		namespace RenderThread = RenderGraph::Engine::Native::RenderThread;
		if (!RenderThread::Running())
			return false;
		if (RenderThread::OnRenderThread() || org::runtime::OnLateRecordingWorker())
			return !RenderOwned(object);
		// A frame the game thread draws itself, such as a menu's 3D scene, makes that thread the render owner: it records there rightly.
		return ::FrameAnchors::IsMainThread() && !::FrameAnchors::IsRenderOwner() && (category == Category::RecordTime || category == Category::BoundState);
	}

	std::uint64_t Site::Live() const noexcept
	{
		std::uint64_t total = 0;
		for (const auto& thread : live)
			for (const auto& count : thread)
				total += count.load(std::memory_order_relaxed);
		return total;
	}

	CaptureScope::CaptureScope() noexcept
	{
		++t_captureDepth;
	}

	CaptureScope::~CaptureScope()
	{
		--t_captureDepth;
	}

	RenderHalfScope::RenderHalfScope(Half a_half) noexcept :
		outer(t_half)
	{
		t_half = static_cast<std::uint8_t>(a_half);
	}

	RenderHalfScope::~RenderHalfScope()
	{
		t_half = outer;
	}

	bool InCapture() noexcept
	{
		return t_captureDepth != 0;
	}

	FrameStartScope::FrameStartScope() noexcept
	{
		++t_frameStartDepth;
	}

	FrameStartScope::~FrameStartScope()
	{
		--t_frameStartDepth;
	}

	void EnterUiFrame() noexcept
	{
		++t_uiDepth;
	}

	void LeaveUiFrame() noexcept
	{
		--t_uiDepth;
	}

	bool InUiFrame() noexcept
	{
		return t_uiDepth != 0;
	}

	std::uint8_t BeginFrame(std::uint8_t a_kind) noexcept
	{
		g_renderThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);
		const auto previous = g_kind.exchange(a_kind, std::memory_order_relaxed);
		g_frames[a_kind].fetch_add(1, std::memory_order_relaxed);
		return previous;
	}

	const std::atomic<std::uint8_t>* CurrentKindAddress() noexcept
	{
		return &g_kind;
	}

	std::uint32_t ThreadIndex() noexcept
	{
		return ::GetCurrentThreadId() == g_renderThread.load(std::memory_order_relaxed) ? 0u : 1u;
	}

	bool Logging()
	{
		static const bool on = Switches::On("CS_SNAPSHOT_DETECT");
		return on;
	}

	void Report(const char* a_when)
	{
		std::array<std::uint64_t, kKinds> frames{};
		for (std::uint32_t k = 0; k < kKinds; ++k)
			frames[k] = g_frames[k].load(std::memory_order_relaxed);
		const double worldFrames = static_cast<double>(std::max<std::uint64_t>(frames[kWorld], 1));

		struct Row
		{
			const Site* site;
			std::string path;
			std::uint64_t live, world;
		};
		std::vector<Row> rows;
		Totals all;
		std::map<std::string, Totals> byFeature;
		std::array<Totals, static_cast<std::size_t>(Object::Count)> byObject{};
		for (const Site* site = g_sites.load(std::memory_order_acquire); site; site = site->next) {
			Row row{ site, SourcePath(site->where.file_name()), site->Live(), 0 };
			for (const auto& thread : site->live)
				row.world += thread[kWorld].load(std::memory_order_relaxed);
			std::uint64_t render = 0;
			for (const auto& count : site->live[0])
				render += count.load(std::memory_order_relaxed);
			const auto captured = site->captured.load(std::memory_order_relaxed);
			const auto ui = site->ui.load(std::memory_order_relaxed);
			const auto frameStart = site->frameStart.load(std::memory_order_relaxed);
			for (Totals* t : { &all, &byFeature[FeatureOf(row.path)], &byObject[static_cast<std::size_t>(site->object)] }) {
				t->live += row.live;
				t->ui += ui;
				t->frameStart += frameStart;
				t->liveRender += render;
				t->world += row.world;
				t->captured += captured;
				t->worldBy[static_cast<std::size_t>(site->category)] += row.world;
				for (std::uint32_t h = 0; h < kHalves; ++h) {
					t->halfBy[h][static_cast<std::size_t>(site->category)] += site->half[h].load(std::memory_order_relaxed);
					if (!RenderOwned(site->object))
						t->halfGameBy[h][static_cast<std::size_t>(site->category)] += site->half[h].load(std::memory_order_relaxed);
				}
			}
			rows.push_back(std::move(row));
		}
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.world != b.world ? a.world > b.world : a.live > b.live; });

		const auto byCategories = [&](const std::array<std::uint64_t, static_cast<std::size_t>(Category::Count)>& a_counts) {
			std::string text;
			for (std::size_t c = 0; c < a_counts.size(); ++c)
				if (a_counts[c])
					text += fmt::format("{}{} {:.2f}", text.empty() ? "" : ", ", kCategoryNames[c], a_counts[c] / worldFrames);
			return text.empty() ? std::string("none") : text;
		};
		const auto categories = [&](const Totals& a_t) { return byCategories(a_t.worldBy); };

		nlohmann::json features = nlohmann::json::object();
		for (const auto& [name, t] : byFeature)
			if (t.live)
				features[name] = { { "live", t.live }, { "world_per_frame", t.world / worldFrames } };
		nlohmann::json byCategory = nlohmann::json::object();
		for (std::size_t c = 0; c < all.worldBy.size(); ++c)
			byCategory[kCategoryNames[c]] = all.worldBy[c] / worldFrames;
		// The render halves count only native world frames (RecordFrame and the Present hook run in world frames there).
		nlohmann::json halves = nlohmann::json::object();
		constexpr std::array<const char*, kHalves> kHalfKeys{ "record", "frame_end" };
		for (std::uint32_t h = 0; h < kHalves; ++h) {
			nlohmann::json half = nlohmann::json::object();
			nlohmann::json game = nlohmann::json::object();
			for (std::size_t c = 0; c < all.halfBy[h].size(); ++c) {
				half[kCategoryNames[c]] = all.halfBy[h][c] / worldFrames;
				game[kCategoryNames[c]] = all.halfGameBy[h][c] / worldFrames;
			}
			half["game_mutated"] = game;
			halves[kHalfKeys[h]] = half;
		}
		// Live reads of the game's camera in native's record half: each one is a render-side reader of the wrong camera.
		nlohmann::json cameraReads = nlohmann::json::array();
		for (const auto& row : rows)
			if (row.site->object == Object::Camera)
				if (const auto n = row.site->half[static_cast<std::size_t>(Half::Record)].load(std::memory_order_relaxed))
					cameraReads.push_back({ { "site", fmt::format("{}:{}", row.path, row.site->where.line()) }, { "per_world_frame", n / worldFrames } });
		nlohmann::json misplacedReads = nlohmann::json::array();
		for (const auto& row : rows)
			if (const auto n = row.site->misplaced.load(std::memory_order_relaxed))
				misplacedReads.push_back({ { "site", fmt::format("{}:{}", row.path, row.site->where.line()) },
					{ "object", kObjectNames[static_cast<std::size_t>(row.site->object)] }, { "tag", kCategoryNames[static_cast<std::size_t>(row.site->category)] },
					{ "reads", n } });
		nlohmann::json kinds = nlohmann::json::object();
		for (std::uint32_t k = 0; k < kKinds; ++k)
			kinds[kKindKeys[k]] = frames[k];
		::Testing::SetReport("engine_reads", { { "mode", RenderGraph::Frame::Driver::ModeName() }, { "frames", kinds }, { "sites", rows.size() }, { "live", all.live },
												 { "captured", all.captured }, { "ui_frame", all.ui }, { "frame_start", all.frameStart }, { "world_per_frame", all.world / worldFrames }, { "world_per_frame_by_category", byCategory },
												 { "render_half_per_world_frame", halves }, { "camera_record_reads", cameraReads }, { "misplaced_reads", misplacedReads }, { "features", features } });

		if (!Logging())
			return;
		logger::info(
			"[Snapshot] live engine reads {} ({}; frames: world {}, frozen world {}, main menu {}, loading {}, bink {}): {} live reads at {} sites, {} on the render "
			"thread; {} captured; per world frame {:.1f} ({})",
			a_when, RenderGraph::Frame::Driver::ModeName(), frames[0], frames[1], frames[2], frames[3], frames[4], all.live, rows.size(), all.liveRender, all.captured,
			all.world / worldFrames, categories(all));
		logger::info("[Snapshot] UI-frame engine reads {}: {} live reads inside the ImGui frame", a_when, all.ui);
		constexpr std::array<const char*, kHalves> kHalfNames{ "record", "frame end" };
		for (std::uint32_t h = 0; h < kHalves; ++h) {
			logger::info("[Snapshot] render-half reads ({}) {}: per world frame {}; of game-mutated objects {}", kHalfNames[h], a_when, byCategories(all.halfBy[h]),
				byCategories(all.halfGameBy[h]));
			for (const auto& row : rows)
				if (const auto n = row.site->half[h].load(std::memory_order_relaxed))
					logger::info("[Snapshot] render-half read site ({}): {}:{} {} {}{}: per world frame {:.2f}", kHalfNames[h], row.path, row.site->where.line(),
						kObjectNames[static_cast<std::size_t>(row.site->object)], kCategoryNames[static_cast<std::size_t>(row.site->category)],
						RenderOwned(row.site->object) ? " (render-owned)" : "", n / worldFrames);
		}
		for (const auto& row : rows)
			if (const auto n = row.site->ui.load(std::memory_order_relaxed))
				logger::info("[Snapshot] UI-frame read site: {}:{} {}: {}", row.path, row.site->where.line(), kObjectNames[static_cast<std::size_t>(row.site->object)], n);
		logger::info("[Snapshot] frame-start engine reads {}: {} live reads inside the render side's frame start (DCLF's render half), per world frame {:.2f}", a_when,
			all.frameStart, all.frameStart / worldFrames);
		for (const auto& row : rows)
			if (const auto n = row.site->frameStart.load(std::memory_order_relaxed))
				logger::info("[Snapshot] frame-start read site: {}:{} {}: {}, per world frame {:.2f}", row.path, row.site->where.line(),
					kObjectNames[static_cast<std::size_t>(row.site->object)], n, n / worldFrames);
		for (const auto& [name, t] : byFeature)
			if (t.live)
				logger::info("[Snapshot] live reads by feature: {}: {} live ({} on the render thread), per world frame {:.1f} ({}); {} captured", name, t.live, t.liveRender,
					t.world / worldFrames, categories(t), t.captured);
		for (std::size_t o = 0; o < byObject.size(); ++o)
			if (byObject[o].live)
				logger::info("[Snapshot] live reads by object: {}: {} live, per world frame {:.1f} ({})", kObjectNames[o], byObject[o].live, byObject[o].world / worldFrames,
					categories(byObject[o]));
		for (const auto& row : rows) {
			if (!row.live)
				continue;
			std::string split;
			for (std::uint32_t th = 0; th < kThreads; ++th)
				for (std::uint32_t k = 0; k < kKinds; ++k)
					if (const auto n = row.site->live[th][k].load(std::memory_order_relaxed))
						split += fmt::format(" {}.{}={}", th ? "other" : "render", kKindKeys[k], n);
			logger::info("[Snapshot] live read site: {}:{} {} {}: per world frame {:.2f};{}", row.path, row.site->where.line(), kObjectNames[static_cast<std::size_t>(row.site->object)],
				kCategoryNames[static_cast<std::size_t>(row.site->category)], row.world / worldFrames, split);
		}
	}
}
