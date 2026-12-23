#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <source_location>

/**
* @brief The live-read detector. CS reads engine singletons (sky, TES, player, camera, shadow state, renderer data, timers, INI)
* through CS_ENGINE_READ, which counts each read at its call site. A read inside a CaptureScope is a capture. Any other read is
* a live read, which native's frame should not make. The counters are always on: one relaxed atomic
* add per read, on a site object each call site owns. CS_SNAPSHOT_DETECT=1 logs the table at exit and at each load.
*
* Development builds also check a live read against the thread that makes it while native's render thread runs (Site::Misplaced), log
* each site once ("[Snapshot] misplaced engine read") and list the sites in the test report (misplaced_reads).
*/
namespace Snapshot::EngineReads
{
	/** @brief The engine object a site reads. */
	enum class Object : std::uint8_t
	{
		Sky,                 // RE::Sky, its weather and climate
		TES,                 // RE::TES, cells and the land
		Player,              // RE::PlayerCharacter
		Camera,              // RE::PlayerCamera, the world root camera, NiCamera state
		ShadowState,         // BSGraphics::RendererShadowState
		GraphicsState,       // BSGraphics::State
		Renderer,            // BSGraphics::Renderer and its render targets
		ShaderManagerState,  // BSShaderManager::State
		Accumulator,         // the current BSShaderAccumulator
		Shaders,             // the engine's current shaders, state flags and BSUtilityShader
		Timer,               // BSTimer and the game time globals
		Calendar,            // RE::Calendar
		Ini,                 // INI and game setting collections, GetINISetting
		UI,                  // RE::UI, MenuControls, MenuTopicManager
		ImageSpace,          // ImageSpaceManager
		Water,               // TESWaterSystem
		Data,                // TESDataHandler, ProcessLists, the grass manager and other game data
		BoundState,          // GPU state the engine bound to the D3D11 context
		FrameGlobals,        // DCLF's FrameGlobals read off the render thread with no capture bound
		ShadowLights,        // ShadowSceneNode's shadow lights: their NiLights, descriptors, cameras and the selection's results
		Scene,               // a walk of the scene graph: nodes, geometry, properties and materials (counted once per walk)
		Count
	};

	/** @brief The read categories, so the table groups the sites by kind of read. */
	enum class Category : std::uint8_t
	{
		CapturePoint,  // in a hook that captures game state, scattered across the engine's render sequence
		RecordTime,    // while CS records its frame (commits, passes, feature draw code)
		BoundState,    // reads what the engine bound to the D3D11 context
		Other,         // setup, settings UI, load-time work, game-thread work outside the frame's recording, writes to engine state
		Count
	};

	/** @brief The frame kinds the counters split by, RenderGraph::Frame::Kind's values. */
	inline constexpr std::uint32_t kKinds = 5;
	/** @brief Each frame kind's key in the detectors' tables and test reports, by RenderGraph::Frame::Kind value. */
	inline constexpr std::array<const char*, kKinds> kKindKeys{ "world", "frozen_world", "main_menu", "loading", "bink" };
	/** @brief 0 for the thread that began the current frame, 1 for any other. */
	inline constexpr std::uint32_t kThreads = 2;

	/**
	* @brief The parts of a native world frame the render thread runs, for the render-half counts: Record is the skeleton driver's
	* render half (RecordFrame and every stage it records), FrameEnd the Present hook's body.
	*/
	enum class Half : std::uint8_t
	{
		Record,
		FrameEnd,
		Count
	};
	inline constexpr std::uint32_t kHalves = static_cast<std::uint32_t>(Half::Count);

	/** @brief One call site's counters. Each CS_ENGINE_READ owns one, constant-initialised, listed at its first read. */
	struct Site
	{
		constexpr Site(Object a_object, Category a_category, std::source_location a_where) noexcept :
			where(a_where), object(a_object), category(a_category) {}
		Site(const Site&) = delete;
		Site& operator=(const Site&) = delete;

		/** @brief Counts one read: as a capture inside a CaptureScope, else as a live read by thread and frame kind. */
		void Count() noexcept;
		/** @brief Live reads at this site so far, every thread and kind. */
		std::uint64_t Live() const noexcept;
		/**
		* @brief Whether a live read here, outside the ImGui frame, is on the wrong side of native's split frame: the render side reads an
		* object the game update writes, whatever the tag says, or the game side makes a read tagged as part of CS's recording. False
		* while one thread runs both sides, which includes a frame the game thread draws itself while the render thread waits. Memory only render code writes (RenderOwned) may be read anywhere on the render side.
		*/
		bool Misplaced() const noexcept;

		std::source_location where;
		Object object;
		Category category;
		std::atomic<bool> listed{ false };
		Site* next = nullptr;
		std::atomic<std::uint64_t> captured{ 0 };
		std::atomic<std::uint64_t> ui{ 0 };  // live reads made inside the ImGui frame (also counted in live)
		std::atomic<std::uint64_t> half[kHalves]{};  // live reads outside the ImGui frame inside a RenderHalfScope in world frames (also counted in live)
		std::atomic<std::uint64_t> frameStart{ 0 };  // live reads made inside a FrameStartScope (also counted in live)
		std::atomic<bool> warned{ false };           // a live camera read in native's record half was logged
		std::atomic<std::uint64_t> misplaced{ 0 };   // live reads that were Misplaced (development builds)
		std::atomic<std::uint64_t> live[kThreads][kKinds]{};
	};

	/** @brief Reads on this thread are captures while one is alive. Nests. The snapshot builder and DCLF's frame capture open one. */
	class CaptureScope
	{
	public:
		CaptureScope() noexcept;
		~CaptureScope();
		CaptureScope(const CaptureScope&) = delete;
		CaptureScope& operator=(const CaptureScope&) = delete;
	};

	/** @brief Live reads on this thread count as a_half's while one is alive (the innermost wins). A diagnostic only. */
	class RenderHalfScope
	{
	public:
		explicit RenderHalfScope(Half a_half) noexcept;
		~RenderHalfScope();
		RenderHalfScope(const RenderHalfScope&) = delete;
		RenderHalfScope& operator=(const RenderHalfScope&) = delete;

	private:
		std::uint8_t outer;
	};

	/** @brief Whether this thread is inside a CaptureScope. */
	bool InCapture() noexcept;

	/**
	* @brief Marks the render side's frame start (DCLF's render half). Live reads inside it are also counted as frame-start reads, so the
	* table shows what the render half still reads of the engine. Nests.
	*/
	class FrameStartScope
	{
	public:
		FrameStartScope() noexcept;
		~FrameStartScope();
		FrameStartScope(const FrameStartScope&) = delete;
		FrameStartScope& operator=(const FrameStartScope&) = delete;
	};

	/** @brief The ImGui frame starts and ends on this thread (GameThread::UiFrameScope). Live reads in it also count as UI-frame reads. Nests. */
	void EnterUiFrame() noexcept;
	void LeaveUiFrame() noexcept;

	/** @brief Whether this thread is inside the ImGui frame. */
	bool InUiFrame() noexcept;

	/**
	* @brief Renderer::Begin, before the frame's work: a_kind is the frame's RenderGraph::Frame::Kind. Its thread is the render thread.
	* Returns the last frame's kind. EngineZones::BeginFrame calls it, so both detectors begin the frame together.
	*/
	std::uint8_t BeginFrame(std::uint8_t a_kind) noexcept;

	/** @brief The current frame's kind as BeginFrame stores it, for machine-code stubs that read it by address. */
	const std::atomic<std::uint8_t>* CurrentKindAddress() noexcept;

	/** @brief 0 on the thread that began the current frame, 1 elsewhere. */
	std::uint32_t ThreadIndex() noexcept;

	/** @brief Whether CS_SNAPSHOT_DETECT=1 asked for the detectors' tables. */
	bool Logging();

	/** @brief Logs the live-read table (under CS_SNAPSHOT_DETECT=1) and writes its summary to the test status. a_when names the moment. */
	void Report(const char* a_when);
}

/**
* @brief Reads an engine object through the detector. a_object and a_category name Snapshot::EngineReads::Object and Category
* values. Evaluates and returns the expression exactly as written.
* @code auto* sky = CS_ENGINE_READ(Sky, RecordTime, globals::game::sky);
*/
#define CS_ENGINE_READ(a_object, a_category, ...)                                                                                                                  \
	([&]() -> decltype(auto) {                                                                                                                                     \
		static constinit ::Snapshot::EngineReads::Site csEngineReadSite{ ::Snapshot::EngineReads::Object::a_object, ::Snapshot::EngineReads::Category::a_category, \
			std::source_location::current() };                                                                                                                     \
		csEngineReadSite.Count();                                                                                                                                  \
		return (__VA_ARGS__);                                                                                                                                      \
	}())

/** @brief Counts a read that has no single expression to wrap, such as a run of bound-state queries. A statement. */
#define CS_ENGINE_READ_MARK(a_object, a_category)                                                                                                                  \
	do {                                                                                                                                                           \
		static constinit ::Snapshot::EngineReads::Site csEngineReadSite{ ::Snapshot::EngineReads::Object::a_object, ::Snapshot::EngineReads::Category::a_category, \
			std::source_location::current() };                                                                                                                     \
		csEngineReadSite.Count();                                                                                                                                  \
	} while (false)
