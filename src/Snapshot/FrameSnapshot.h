#pragma once

#include "Snapshot/Retire.h"
#include "Snapshot/Ticks.h"

#include <array>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

namespace Simulation::Publication
{
	struct Step;
}

/**
* @brief The frame snapshot contract.
*
* A FrameSnapshot is everything a produced frame reads of the game, copied out of the game on the game thread. It is
* immutable once published and handed around as std::shared_ptr<const FrameSnapshot>. It holds no pointer into live engine
* state the game may change.
*
* Life of a snapshot (Snapshot/Publication.h):
* - Built: the publication hook runs the builder once per game update, at Main::Update's call of Main::DrawFrame (the boundary
*   between the game update and its render half). It fills the core fields from game data and asks every registered feature
*   capture for its block. A render frame no game update stands for (a loading screen's on the serving thread, a Bink movie's,
*   a main-thread frame outside Main::Update) gets a frame-only snapshot from Snapshot::CaptureFrame at its Begin.
* - Published: latest wins. A published snapshot the render side never adopted is replaced by the next one, and its events and
*   counters are merged into that newer one first, so no event is lost.
* - Adopted: at the render frame's start (Renderer::Begin, before the frame driver's OnBegin), on the thread that renders it.
*   Recording code reads only Snapshot::Current(). A render frame that finds nothing new keeps the snapshot it had: a repeat.
*   The render side's frame kind is the adopted snapshot's kind.
*
* - Retired: the render side never lets a snapshot go itself. It hands the one it rendered last to the retire queue
*   (Snapshot/Retire.h), whose engine lane lets it go on the main thread at MainTick, after the frame-job wait. Producers let go only on the main
*   thread too. So engine references a block holds (Snapshot::EngineRef) are always released where the engine allows it.
*
* Game identity (id, gameTime, gameDelta) is the snapshot's. Render identity (render frame index, render delta) is the render
* side's (Snapshot::Render()). Anything that means "a new game frame" keys by the snapshot id, never by a render counter.
*/
namespace Snapshot
{
	/**
	* @brief What kind of frame the game asked for, decided by the snapshot's producer. The render side's frame kind
	* (RenderGraph::Frame::Kind) is the adopted snapshot's.
	*/
	enum class FrameKind : std::uint8_t
	{
		World,          // main thread: no menu freezes the background and the player has 3D (also under a loading menu held open)
		MenuOverWorld,  // main thread: a menu freezes the background (MenuManager's kFreezeFrameBackground test)
		MainMenu,       // main thread: no menu freezes the background and the player has no 3D (the main menu, startup)
		Loading,        // a loading screen's frame, on the serving thread
		Movie,          // a Bink movie frame (BSMoviePlayer::Tick), on any thread
		Count
	};

	/** @brief "world", "menu over world", ... */
	const char* FrameKindName(FrameKind a_kind);

	/** @brief One bit per event that happened since the previous snapshot. */
	enum class Event : std::uint32_t
	{
		None = 0,
		CameraCut = 1u << 0,        // the main camera jumped (position or direction): histories reset
		LoadStarted = 1u << 1,      // a loading screen began
		FirstAfterLoad = 1u << 2,   // the first snapshot captured after a loading screen ended
		Teleport = 1u << 3,         // the player jumped further than a step, or entered another interior or worldspace, without a loading screen
	};

	constexpr Event operator|(Event a, Event b) { return static_cast<Event>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b)); }

	/**
	* @brief The events since the previous snapshot. A snapshot replaced before adoption hands its events on to the next one
	* (MergeOlder): flags OR, counters add. So a render frame sees every event of the game updates it skipped.
	*/
	/**
	* @brief The newest client size the window proc asked the renderer for (WM_SIZE, WM_WINDOWPOSCHANGED). A state, not a delta:
	* every snapshot carries the newest request, and serial moves with each one, so a render frame acts once on a new serial.
	*/
	struct WindowSize
	{
		std::uint64_t serial = 0;  // 0 before the first request
		std::uint32_t width = 0;
		std::uint32_t height = 0;
	};

	struct Events
	{
		std::uint32_t flags = 0;
		std::uint32_t gameUpdates = 1;  // the game updates this snapshot stands for: 1 (0 for a frame-only one), plus every replaced snapshot folded in
		float gameDelta = 0.0f;  // the game time these updates advanced, summed over folded snapshots
		WindowSize windowSize{};  // the newest resize request at the capture; the newer serial wins when folded

		bool Has(Event a_event) const { return (flags & static_cast<std::uint32_t>(a_event)) != 0; }
		void Add(Event a_event) { flags |= static_cast<std::uint32_t>(a_event); }
		void MergeOlder(const Events& a_older)
		{
			flags |= a_older.flags;
			gameUpdates += a_older.gameUpdates;
			gameDelta += a_older.gameDelta;
			if (a_older.windowSize.serial > windowSize.serial)
				windowSize = a_older.windowSize;
		}
	};

	/**
	* @brief The engine values the frame driver observes as frame variables (Interior, VolumetricLightingSize), taken on the
	* game thread: by a game update's capture and a main-thread frame-only one. A loading screen's or a movie's keeps the last.
	*/
	struct EngineValues
	{
		bool taken = false;
		bool interior = false;                                  // TES::interiorCell is set
		bool volumetricLighting = false;                        // the VL descriptor (SE 100297, AE 107014) exists
		std::array<std::uint32_t, 3> volumetricLightingSize{};  // its width, height and depth (+0x30, +0x34, +0x38)
	};

	/** @brief The menu states the frame reads. Captured from RE::UI once per game update. */
	struct MenuStates
	{
		bool main = false;
		bool loading = false;
		bool map = false;
		bool stats = false;
		bool console = false;
		bool freezesBackground = false;  // MenuManager's own test (kFreezeFrameBackground), as Main::DrawFrame asks it
		bool paused = false;             // UI::GameIsPaused
		std::uint32_t open = 0;          // menus on the stack

		bool operator==(const MenuStates&) const = default;
	};

	/** @brief The views a snapshot carries cameras for. The capture fills Main. Cube faces and shadow views get rows when ported. */
	enum class ViewId : std::uint8_t
	{
		Main,
		Count
	};

	/** @brief One view's camera as the game set it: world-to-camera, placement, frustum and viewport. */
	struct CameraView
	{
		bool valid = false;
		float worldToCam[4][4]{};
		RE::NiPoint3 position{};
		RE::NiMatrix3 rotation{};
		RE::NiFrustum frustum{};
		RE::NiRect<float> port{};
		// BSGraphics::State::SetCameraData's matrices from this camera, row-major and unjittered (Snapshot/FrameCamera.h).
		std::array<float, 16> view{}, proj{}, viewProj{};
	};

	/** @brief The cameras by view. */
	struct Cameras
	{
		std::array<CameraView, static_cast<std::size_t>(ViewId::Count)> current{};

		const CameraView& Current(ViewId a_view) const { return current[static_cast<std::size_t>(a_view)]; }
	};

	/** @brief How the main camera is placed, for the presentation blend (Snapshot/FrameCamera.cpp). */
	enum class CameraMode : std::uint8_t
	{
		Locked,       // a state that does not follow look input (furniture, vanity, killcam, free camera, transitions): position and rotation blend
		FirstPerson,  // the eye blends
		ThirdPerson   // third person or mounted: the pivot and the eye's offset from it in camera space blend
	};

	/** @brief The main camera at one capture, with what the presentation blend needs beside it. */
	struct CameraSample
	{
		bool valid = false;
		std::uint64_t id = 0;     // the game update's snapshot id it was captured in
		std::int64_t timeNs = 0;  // steady_clock (QPC) nanoseconds at the capture
		CameraView view{};
		CameraMode mode = CameraMode::Locked;
		bool hasPivot = false;  // third person: the camera's orbit pivot (GameCameraAccess::OrbitPivot) was captured
		RE::NiPoint3 pivot{};
		// First person: the first-person eye, FirstPersonState::firstPersonCameraObj's world position. The engine draws the first-person
		// view from it (PlayerCamera::GetFirstPersonNodePosition, Main::DrawWorld's eye). It is a node of the first-person skeleton, so it
		// moves with the skeleton's last world update while the world camera has the update's movement already: running, the eye trails
		// the camera by about one update's step.
		bool hasFirstPersonEye = false;
		RE::NiPoint3 firstPersonEye{};
	};

	/**
	* @brief The per-feature block ids, one line per block. A block is a struct with `static constexpr BlockId kId` and an
	* operator==, copied from game data by its feature's capture (Snapshot::RegisterCapture). Blocks are values: no engine
	* pointers, nothing the game may change.
	*/
	enum class BlockId : std::uint16_t
	{
		Wind,       // Wind.h, Wind::Block
		CoreFrame,  // Snapshot/CoreFrame.h, the shared frame state's game data
		// Sky, atmosphere and lighting.
		SkySync,               // Features/SkySync.h, SkySync::Block
		PhysicalSky,           // Features/PhysicalSky.h, PhysicalSky::Block
		ProceduralSun,         // Features/ProceduralSun.h, ProceduralSun::Block
		ProceduralAurora,      // Features/ProceduralAurora.h, ProceduralAurora::Block
		AtmosphericOptics,     // Features/AtmosphericOptics.h, AtmosphericOptics::Block
		RealRain,              // Features/RealRain.h, RealRain::Block
		ExtendedHorizon,       // Features/ExtendedHorizon.h, ExtendedHorizon::Block
		CloudShadows,          // Features/CloudShadows.h, CloudShadows::Block
		TerrainShadows,        // Features/TerrainShadows.h, TerrainShadows::Block
		ExtendedMaterials,     // Features/ExtendedMaterials.h, ExtendedMaterials::Block
		InteriorSun,           // Features/InteriorSun.h, InteriorSun::Block
		VolumetricLighting,    // Features/VolumetricLighting.h, VolumetricLighting::Block
		WetnessEffects,        // Features/WetnessEffects.h, WetnessEffects::Block
		PrecipitationOcclusion,  // Snapshot/PrecipitationOcclusion.h, Snapshot::PrecipitationOcclusion::Block
		// The post group: post-processing, upscaling and the other non-DCLF features.
		GrassCollision,      // Features/GrassCollision.h, GrassCollision::Block
		UnifiedWater,        // Features/UnifiedWater.h, UnifiedWater::Block
		PostProcessing,      // Features/PostProcessing.h, PostProcessing::Block
		Effects11,           // Features/Effects11.h, Effects11::Block
		ImageSpace,          // EnginePorts/ImageSpace/ImageSpaceBlock.h, RenderGraph::Engine::ImageSpace::Block
		// The scene.
		ScreenBlood,  // Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h, DCLF::Features::BloodSplatter::Block
		SunQuery,     // Features/DrawcallLimitFix/Features/Sky/Sky.h, DCLF::Features::Sky::SunQueryBlock
		RenderWorld,  // RenderGraph/Native/WorldPass.h, RenderGraph::Engine::Native::WorldPass::Block
		FaceTint,     // Snapshot/FaceTint.h, Snapshot::FaceTint::Block
		WaterPort,    // Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h, DCLF::Features::Water::Port::GameBlock
		// The post.
		VolumetricLightingRender,  // Features/VolumetricLighting/ORGVolumetricLighting.h, ORGVolumetricLighting::Block
		// Characters.
		SkinWetness,  // Features/Skin.h, Skin::WetnessBlock
		// Camera Latency Fix.
		LookCamera,  // Features/CameraLatencyFix/LateLook.h, CameraLatency::LateLook::LookCamera
		// Scene settings.
		SceneSettings,  // CSEditor/SceneManager/SceneSettingsManager.h, SceneSettingsManager::ContextBlock
		Count
	};

	inline constexpr std::size_t kBlocks = static_cast<std::size_t>(BlockId::Count);

	template <class T>
	concept FeatureBlock = std::is_same_v<std::remove_cv_t<decltype(T::kId)>, BlockId> && std::is_copy_constructible_v<T> &&
	                       requires(const T& a, const T& b) {
							   { a == b } -> std::convertible_to<bool>;
						   };

	/** @brief The UI command stream (Snapshot/UiCommandStream.h). Native only. */
	struct UiCommandStream;

	/**
	* @brief One render frame's game data. Immutable once published.
	*
	* Ids: a game update's snapshot takes the next id (1, 2, ...) with sub 0. A frame-only snapshot (Snapshot::CaptureFrame) keeps
	* the last game update's id and takes the next sub (1, 2, ...), so (id, sub) orders every snapshot and "a new game frame" is
	* still a new id. It copies the last snapshot's world data (blocks, cameras, game time) and has its
	* own kind, menus, load epoch, events (gameUpdates 0, game delta 0) and UI stream.
	*/
	struct FrameSnapshot
	{
		std::uint64_t id = 0;         // 1 for the first game update's snapshot, then one more per game update (0 before the first)
		std::uint32_t sub = 0;        // 0 for a game update's snapshot; 1, 2, ... for the frame-only snapshots published since it
		double gameTime = 0.0;        // game seconds since the session started, not advancing while paused
		float gameDelta = 0.0f;       // this update's game seconds (RE::GetSecondsSinceLastFrame); 0 while paused
		// The game ran in this update: it was not paused when the update began, nor at the capture. False in the update that closes a
		// pausing menu, whose camera is still the paused one: in third person it can stand elsewhere than the running game's.
		// A frame-only snapshot keeps the last update's, as it keeps its camera, unless a menu pauses by then.
		bool gameRan = false;
		float gameDaysPassed = 0.0f;  // the calendar's days passed (time of day in the fraction), 0 without a calendar
		FrameKind kind = FrameKind::MainMenu;
		std::uint64_t loadEpoch = 0;  // loading screens begun this session
		MenuStates menus{};
		bool interior = false;                                // the player's cell is an interior
		bool worldLoaded = false;                             // the player has 3D and a parent cell: a frozen menu can draw the world behind it
		bool firstPersonShown = false;                        // the player's first-person root is not hidden at the capture's start (Main::RenderPlayerView's test)
		bool thirdPersonShown = false;                        // the player's third-person root is not hidden at the capture's start (a pov switch hides it)
		bool motionInterp = false;                            // native: presentation interpolation on at this capture (PresentationClock::LatchCapture)
		EngineValues engine{};                                // what the frame driver sets its engine variables from at the adoption
		std::shared_ptr<const UiCommandStream> ui;            // the UI command stream (native; set at the update's DrawInterface end)
		std::shared_ptr<const void> nativeFrame;              // native: a routed update's render payload (Native/RenderThread.h), else null
		std::shared_ptr<const Simulation::Publication::Step> sim;  // the simulation publication's newest step
		std::chrono::steady_clock::time_point published{};    // when Publish posted it (the render thread's latency counts)
		Events events{};
		Retire::LiveCount live;  // counts snapshots alive for the leak check (Snapshot/Retire.h)

		/** @brief a_T's block, or null when its feature captured none. Shared by pointer with the snapshots it did not change in. */
		template <FeatureBlock T>
		const T* Block() const
		{
			return static_cast<const T*>(blocks[static_cast<std::size_t>(T::kId)].get());
		}

	private:
		friend class Builder;
		friend struct GameCameraAccess;
		std::array<std::shared_ptr<const void>, kBlocks> blocks{};
		// The game's camera at this capture: what the game updated with, not what a render frame draws. Render frames draw from
		// FrameCamera::View(), this camera placed by the presentation blend and turned by late look. Private so that render-side code
		// cannot place things by the wrong eye: capture code reads it through Builder::GameCamera(), the presentation through
		// Snapshot/GameCamera.h.
		Cameras cameras{};
		CameraSample camera{};          // the main camera's sample at this capture (its view is cameras.Current(Main))
		CameraSample previousCamera{};  // the previous game update's sample: the camera blend's pair (invalid if the game did not run in it)
	};

	/**
	* @brief Fills one FrameSnapshot on the game thread, inside the capture scope. Features add their blocks with Set; an equal
	* block keeps the previous snapshot's pointer, so an unchanged feature costs one comparison and no allocation.
	*/
	class Builder
	{
	public:
		Builder(FrameSnapshot& a_snapshot, const FrameSnapshot* a_previous) :
			snapshot(a_snapshot), previous(a_previous) {}

		/** @brief The snapshot being built (core fields already filled when feature captures run). */
		const FrameSnapshot& Built() const { return snapshot; }

		/** @brief The previous published snapshot, or null for the first. */
		const FrameSnapshot* Previous() const { return previous; }

		/**
		* @brief The game's main camera at this capture, for capture code that culls, selects or samples around the player. Render
		* frames draw from a different eye (FrameCamera::View(): the presentation blend and late look move it), so a capture's output
		* must stay absolute: world positions, world-space grids keyed by world cells. Anything made relative to this camera here is
		* wrong in every render drawn from elsewhere. The render side makes it relative to FrameCamera::DrawnEye() per render.
		*/
		const CameraView& GameCamera() const { return snapshot.cameras.Current(ViewId::Main); }

		/** @brief Sets a_T's block. Shares the previous snapshot's block when equal. */
		template <FeatureBlock T>
		void Set(const T& a_block)
		{
			constexpr auto index = static_cast<std::size_t>(T::kId);
			if (previous)
				if (const auto* before = previous->Block<T>(); before && *before == a_block) {
					snapshot.blocks[index] = previous->blocks[index];
					++shared;
					return;
				}
			snapshot.blocks[index] = std::make_shared<const T>(a_block);
			++made;
		}

		/** @brief Sets a_T's block, moving it when the previous snapshot's is not equal. For blocks with heap members. */
		template <FeatureBlock T>
		void Set(T&& a_block)
		{
			constexpr auto index = static_cast<std::size_t>(T::kId);
			if (previous)
				if (const auto* before = previous->Block<T>(); before && *before == a_block) {
					snapshot.blocks[index] = previous->blocks[index];
					++shared;
					return;
				}
			snapshot.blocks[index] = std::make_shared<const T>(std::move(a_block));
			++made;
		}

		std::uint32_t shared = 0;  // blocks kept by pointer
		std::uint32_t made = 0;    // blocks allocated

	private:
		FrameSnapshot& snapshot;
		const FrameSnapshot* previous = nullptr;
	};
}
