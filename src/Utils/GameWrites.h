#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

/**
* @brief The catalogue of CS's game-state writes: every write CS makes to engine or game state goes through
* GameThread::Write with one of these, and its row says when it lands. A new write needs a new row, so its timing is
* chosen once, here, where it is reviewed. tools/check-game-writes.py finds writes that go around it.
*/
namespace GameThread
{
	/** @brief When a write lands. */
	enum class Lands : std::uint8_t
	{
		/**
		* Always queued: it runs on the main thread at the next main tick (after Main::Update's frame-job wait, before the next
		* update's game logic and sky update). For writes made from the ImGui frame, the render side and the test runner.
		*/
		kMainTick,
		/**
		* At once where GameThread::CanWriteNow holds (a game hook, an engine event on the main thread, plugin load, a posted task),
		* else as kMainTick. For writes whose callers run on both sides.
		*/
		kNowOrMainTick,
	};

	/** @brief One catalogued write: its name in the logs and when it lands. */
	struct WriteSpec
	{
		std::string_view what;
		Lands lands;
	};
}

/** @brief CS's game-state writes. Keep kWriteSpecs in the same order. */
enum class GameWrite : std::uint8_t
{
	// CS Editor: weather and time.
	kEditorLockWeather,
	kEditorUnlockWeather,
	kEditorOverlayWeatherLock,
	kEditorChangeWeather,
	kEditorResetWeather,
	kEditorPauseTime,
	kEditorResumeTime,
	kEditorResetTimeScale,
	kEditorSetGameHour,
	kEditorSetTimeScale,
	kEditorApplyWidget,
	kEditorReinitWeather,
	kEditorReinitCurrentWeather,
	kSceneSetGameHour,
	// CS Editor: menus and the free camera.
	kEditorHideMenus,
	kEditorShowMenus,
	kEditorEnterFreeCamera,
	kEditorLeaveFreeCamera,
	kEditorFreeCameraSpeed,
	// Light editor.
	kLightConsoleScript,
	kLightShadowBias,
	kLightMoveReference,
	kLightMoveLight,
	kLightBaseFlags,
	kLightPutReferenceBack,
	kLightPutLightBack,
	kLightRestoreBaseFlags,
	kLightRestoreShadowBias,
	kLightEnableReference,
	kLightDisableReference,
	// Features.
	kExtendedHorizonSettings,
	kThunder,
	kThunderStop,
	kLightningGroundPick,
	kLensFlareIni,
	kInteriorShadowDistance,
	kScreenshotIni,
	kAuroraWorldspaces,
	kSkySyncWorldspaces,
	// The render graph.
	kScreenSizeAfterResize,
	// The menu's and the test runner's commands.
	kTestConditions,
	kDevelopmentConditions,
	kTestCommand,

	kCount
};

namespace GameThread
{
	using enum Lands;

	inline constexpr std::array<WriteSpec, static_cast<std::size_t>(GameWrite::kCount)> kWriteSpecs{ {
		{ "CS Editor: lock the weather", kNowOrMainTick },
		{ "CS Editor: unlock the weather", kNowOrMainTick },
		{ "CS Editor: the overlay's weather lock", kMainTick },
		{ "CS Editor: change the weather", kMainTick },
		{ "CS Editor: reset the weather", kMainTick },
		{ "CS Editor: pause time", kNowOrMainTick },
		{ "CS Editor: resume time", kNowOrMainTick },
		{ "CS Editor: reset the timescale", kNowOrMainTick },
		{ "CS Editor: set the game hour", kNowOrMainTick },
		{ "CS Editor: set the timescale", kNowOrMainTick },
		{ "CS Editor: apply a widget to its form", kNowOrMainTick },
		{ "CS Editor: reinitialise a weather", kNowOrMainTick },
		{ "CS Editor: reinitialise the current weather", kNowOrMainTick },
		{ "Scene settings: set the game hour", kNowOrMainTick },
		{ "CS Editor: hide the game's menus", kMainTick },
		{ "CS Editor: show the game's menus", kMainTick },
		{ "CS Editor: enter the free camera", kMainTick },
		{ "CS Editor: leave the free camera", kMainTick },
		{ "CS Editor: the free camera's speed", kMainTick },
		{ "Light editor: console script", kMainTick },
		{ "Light editor: shadow bias", kMainTick },
		{ "Light editor: move the reference", kMainTick },
		{ "Light editor: move the light", kMainTick },
		{ "Light editor: the base light's flags", kMainTick },
		{ "Light editor: put the reference back", kMainTick },
		{ "Light editor: put the light back", kMainTick },
		{ "Light editor: restore the base light's flags", kMainTick },
		{ "Light editor: restore the shadow bias", kMainTick },
		{ "Light editor: enable a rebuilt reference", kMainTick },
		{ "Light editor: disable the reference to rebuild it", kMainTick },
		{ "Extended Horizon's settings", kMainTick },
		{ "Physical Sky's thunder", kMainTick },
		{ "Physical Sky's thunder stop", kMainTick },
		{ "Physical Sky's lightning ground pick", kMainTick },
		{ "Post Processing: bLensFlare", kMainTick },
		{ "Interior Sun's shadow distance", kMainTick },
		{ "Screenshot: bAllowScreenShot", kNowOrMainTick },
		{ "Procedural Aurora's disabled worldspaces", kMainTick },
		{ "Sky Sync's disabled worldspaces", kMainTick },
		{ "the engine's screen size after a resize", kMainTick },
		{ "Run test conditions", kMainTick },
		{ "Run development conditions", kMainTick },
		{ "test: a command's game work", kMainTick },
	} };
	static_assert(
		[] {
			for (const auto& spec : kWriteSpecs)
				if (spec.what.empty())
					return false;
			return true;
		}(),
		"every GameWrite needs its row in kWriteSpecs");

	/** @brief The catalogue row of a_write. */
	constexpr const WriteSpec& Spec(GameWrite a_write)
	{
		return kWriteSpecs[static_cast<std::size_t>(a_write)];
	}
}
