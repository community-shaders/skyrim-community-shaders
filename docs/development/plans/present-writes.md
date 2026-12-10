# present-writes: one sanctioned path for CS's game-state writes

Lead `presentwrites`, 2026-12-10, branch `fix/present-writes` (feat/render-camera 59fe722bef), worktree
`org-port-worktrees/wt-a`.

## Problem

Decision 506 fixed a guest crash: the test runner's `weather` step ran the weather lock's `Sky::ForceWeather` inline at
Present, on the main thread, while the Sky job's `Sky::Update` ran on a job thread and read the weather ForceWeather had
cleared. The cause was `GameThread::CanWriteNow`, which counted "the main thread, outside the ImGui frame" as a safe write
point, so `GameThread::Run` wrote inline there. 506 opened `GameThread::BesideJobsScope` only around the test runner's steps.
Every other `Run` caller reached from the render half still wrote inline, and nothing stopped new code from writing engine
state directly from a render callback.

Where the render half runs, per mode:

| Mode | Render half (Main::DrawFrame or CS's game frame) and Present | Frame jobs beside it |
|---|---|---|
| d3d11, guest | main thread, inside Main::Update's call of Main::DrawFrame | lists 4-7, among them the post-render list's Sky, Shared particles and Update grass jobs, cell animations, Havok |
| native-vulkan, native-d3d12, routed | CS's game frame on the main thread; the render and Present on the render thread | lists 4-7 beside the game frame; the post-render list runs on the main thread at the main tick (`SideEffects::AtFrameJobsJoined`) |
| native, unrouted (interface drawn inline, menus) | main thread, inside the DrawFrame hook | lists 4-7 beside it |

Main::Update joins the jobs at its frame-job wait, which is where CS's main tick runs (`RenderGraph::Engine::MainTick`). The
engine itself writes no game state in its render half: its render-unsafe rule (stage events 1:5-1:9 and the render-unsafe thread
mask, `engine-threading/main-loop.md`) keeps game writers out of it.

## Audit

Every `GameThread::Run`/`Post` caller and every `CanWriteNow`-gated write in `src/` at 59fe722bef. "Inline at" lists the
places where the old `Run` wrote at once while jobs could run beside it; those were the hazards.

| Write (GameWrite now) | Where it runs | Engine state | Old behaviour | Lands now |
|---|---|---|---|---|
| Weather lock and unlock (`kEditorLockWeather`, `kEditorUnlockWeather`) | ImGui frame (CS Editor, CSEditor feature's weather list); test runner (`weather` step via the UI task, Present or main tick) | `Sky::ForceWeather`: current, last and override weather, region, aurora root and model; `ReleaseWeatherOverride` | UI: queued. Test step at a guest/d3d11 Present: **inline beside the Sky job** until 506 | NowOrMainTick: main tick from the UI, the render half and Present |
| Overlay weather lock (`kEditorOverlayWeatherLock`) | ImGui frame | as above | queued | MainTick |
| Change and reset weather (`kEditorChangeWeather`, `kEditorResetWeather`) | ImGui frame (CSEditor feature) | `SetWeather`, `ForceWeather`, `ResetWeather` | queued | MainTick |
| Pause, resume, reset timescale (`kEditorPauseTime`, `kEditorResumeTime`, `kEditorResetTimeScale`) | ImGui frame; menu tasks (AdvancedSettings); the time-sensitive menu guard (MenuOpenCloseEvent, an engine event) | calendar `TimeScale` | hand-rolled `CanWriteNow` + `Post` | NowOrMainTick |
| Game hour, timescale (`kEditorSetGameHour`, `kEditorSetTimeScale`, `kSceneSetGameHour`) | ImGui frame; test runner through the UI task | calendar `GameHour`, `TimeScale`, `Sky::lastWeatherUpdate` | queued | NowOrMainTick |
| Widget apply, weather reinit (`kEditorApplyWidget`, `kEditorReinitWeather`, `kEditorReinitCurrentWeather`) | ImGui frame | TESWeather/TESImageSpace/... form fields, `ForceWeather` | queued | NowOrMainTick |
| Menus and free camera (`kEditorHideMenus`, `kEditorShowMenus`, `kEditorEnterFreeCamera`, `kEditorLeaveFreeCamera`, `kEditorFreeCameraSpeed`) | ImGui frame | `UI::ShowMenus`, console `tfc`, `sucsm` | queued | MainTick |
| Light editor (11 writes, `kLight*`) | ImGui frame | BSLight depth bias, reference position, light node local, TESObjectLIGH flags, Disable/Enable | queued | MainTick |
| Horizon Fix settings (`kHorizonFixSettings`) | plugin load (PostPostLoad, main thread); ImGui frame; **Prepass** (render half) | the plugin rebuilds its band and water skirt in the world | load: inline. Prepass in d3d11/guest and unrouted native: **inline beside the jobs**. Routed native: queued | NowOrMainTick: inline at load, main tick from Prepass and the UI |
| Thunder play and stop (`kThunder`, `kThunderStop`) | `PhysicalSky::Reset` at Present (RenderFrameEnd) | BSAudioManager sound handles | d3d11/guest, unrouted native: **inline beside the jobs**. Routed: queued | MainTick |
| Lightning ground pick (`kLightningGroundPick`) | `PhysicalSky::Reset` at Present | `TES::Pick` (Havok ray through the world) | d3d11/guest, unrouted native: **inline beside Havok's jobs**. Routed: queued | MainTick |
| bLensFlare (`kLensFlareIni`) | Post Processing's Prepass and `State::GetTonemapOwner` (render half) | INI `bLensFlare:ImageSpace` | d3d11/guest: **inline beside the jobs** on a change | MainTick |
| bAllowScreenShot (`kScreenshotIni`) | PostPostLoad, LoadSettings, ImGui frame | INI `bAllowScreenShot:Display` | load: inline; UI: queued | NowOrMainTick |
| Aurora's and Sky Sync's disabled worldspaces (`kAuroraWorldspaces`, `kSkySyncWorldspaces`) | settings load, restore defaults, ImGui frame | CS state the Sky::Update hooks read | queued | MainTick |
| Screen size after a resize (`kScreenSizeAfterResize`) | `OnVersionsAdopted` at Renderer::Begin (render half), native only | MenuCursor bounds, the engine's screen size | routed: queued. Unrouted native: **inline beside the jobs** | MainTick |
| Test and development conditions (`kTestConditions`, `kDevelopmentConditions`) | ImGui frame (Advanced settings) | console commands, timescale | queued | MainTick |
| Test commands' game work (`kTestCommand`) | test runner | anything a command does (coc, setpos, ...) | queued | MainTick |

Engine writes that are not game state and stay outside the API (render-owned, needed in the same frame, written where the
render owns them):

- `State::WriteCsEngineState` at Present in d3d11/guest (native: `SideEffects::AfterCapture` on the game side): the LOD blend
  ring, the sun's shadow mask bits, ApplyReflections, bEnableImprovedSnow, Subsurface Scattering's character light, and
  Landscape Seams Fix's release of dropped land geometry.
- `WriteEngineSize` after a resize in d3d11/guest: the engine's render size, read by the same frame's draws.
- Native's render side effects (`Snapshot/SideEffects.h`): stage events, frame counter, render-unsafe bit, fade counts, actor
  pre-cull, decal answers. Designed to run beside the jobs (decisions 9-14).

**Open:** Landscape Seams Fix's geometry release runs at a d3d11/guest Present beside the frame's jobs. A last release runs
engine destructors, the class of write decision 139 moved off the capture for native. It was not seen to fail; it is listed
as a follow-up rather than moved here, since it is render-owned state with its own lock.

## Design

One sanctioned path, three parts.

### 1. A catalogue of writes, each with its timing (`src/Utils/GameWrites.h`)

```cpp
enum class GameWrite : std::uint8_t { kEditorLockWeather, ..., kThunder, ..., kCount };

namespace GameThread {
    enum class Lands : std::uint8_t {
        kMainTick,        // always queued; runs at the next main tick
        kNowOrMainTick,   // at once where CanWriteNow holds, else as kMainTick
    };
    struct WriteSpec { std::string_view what; Lands lands; };
    inline constexpr std::array<WriteSpec, size_t(GameWrite::kCount)> kWriteSpecs{ ... };  // static_assert: every row filled
}
```

A new write needs a new enum value and row, so its timing is chosen once, in one reviewed file, and the logs and test report
name it. Free-form names are gone: `GameThread::Write` takes only a `GameWrite`.

### 2. One entry point and a correct safety rule (`src/Utils/GameThread.h`)

```cpp
void GameThread::Write(GameWrite a_write, std::function<void()> a_task);   // any thread
bool GameThread::CanWriteNow();      // in a queued task, or main thread outside the ImGui frame and outside a BesideJobsScope
void GameThread::ExpectWritable(std::string_view a_what);  // first line of an engine-state setter
```

`Post` and `Run` are no longer public. The rule moved from the callers to the hooks: the snapshot's `MainUpdate_DrawFrame`
hook (all modes, Main::Update's call of Main::DrawFrame, up to the frame-job wait) and the `IDXGISwapChain::Present` hook open
a `BesideJobsScope`. So every write reached from the render half, a feature's Prepass or Reset, the Present point or the test
runner queues, whoever the caller is. The test runner's own scope (506) stays for its steps at the main tick, where the
simulation lane's tail can still run.

Timing, per kind:

| Lands | From the main thread at a game hook, engine event, plugin load, a queued task | From the render half or Present (main thread) | From the ImGui frame | From the render thread (routed native) | From a job thread |
|---|---|---|---|---|---|
| kNowOrMainTick | at once | end of the same Main::Update (main tick) | the next main tick (same Main::Update in guest; the game thread's next tick in routed native) | the game thread's next main tick | the next main tick |
| kMainTick | the next main tick | end of the same Main::Update | as above | as above | as above |

What the queue delays: a write from the render half lands after the frame-job wait of the same Main::Update, so before the next
update's game logic and the next Sky job. Nothing that wrote inline there needed the write before it went on: the thunder plays
a few milliseconds later, the ground pick's result was already read through an atomic (`GroundPickReady`, as routed native
always had it), Horizon Fix's band and bLensFlare change on the next update, and the screen size is read by Scaleform and the
cursor in the next update's UI job.

### 3. Enforcement

- **Compile time:** `Write` takes a `GameWrite`; there is no other public entry.
- **Run time:** setters of engine state call `ExpectWritable` first (`Util::ForceWeather`, the weather lock's repair and
  reapply, `PlayThunder`, `StopThunder`, `PickGround`, `WriteGameScreenSize`). A call from the ImGui frame, the render half or
  Present on the main thread, or the render thread, outside a queued task, is logged once per setter, counted in the test report
  (`unsafe_engine_writes`), and fatal in test runs. Job threads are not checked: the engine's own calls reach the weather lock's
  hooks there. The test report also counts `beside_jobs_writes`, and the log names each write the scope queued, once.
- **CI:** `tools/check-game-writes.py` (workflow `pr-game-writes.yaml`) fails on a call to a listed engine mutator (Sky weather
  calls, `Util::ForceWeather`, console commands, calendar globals, sound handles, `UI::ShowMenus`) outside a `GameThread::Write`
  task, outside a block that calls `ExpectWritable`, and without a `// game-write: <reason>` marker (the weather lock's hooks
  passing the engine's own calls through, the menu guard's engine event).

Options weighed:

| Option | Taken | Why / cost |
|---|---|---|
| Typed write catalogue | yes | Cheap (one header), makes timing a reviewed declaration, and names every write in logs. Cost: a catalogue edit for each new write, and a rebuild of its includers. |
| Rule in the hooks, not the callers | yes | Two scopes cover every present and future caller in the render half. Cost: a write from the render half can no longer land inline; none needed to. |
| Engine-state wrappers (`GameState::SetWeather`, ...) in place of `RE::Sky` calls | partly | The setters that exist (`Util::ForceWeather`, `PlayThunder`, ...) assert. A full wrapper layer over `RE::Sky`/`RE::TES`/`RE::Calendar` would duplicate CommonLib for ~30 call sites; the CI check gives most of its value for less. |
| Thread and phase asserts | yes | `ExpectWritable`, fatal in tests, silent cost outside tests (a thread-local check). Only as good as the setters that call it. |
| CI check | yes | Catches a direct mutator call in review. Pattern-based: it knows only the listed mutators; extend `MUTATORS` when CS writes a new kind of engine state. |

## Migration

Done in this branch: every `GameThread::Run`/`Post` caller (43 call sites, 42 catalogued writes, 14 files) moved to `GameThread::Write(GameWrite::...)`;
the CS Editor's pause, resume and timescale reset no longer hand-roll `CanWriteNow` + `Post`; `NoteEngineWrite` became
`ExpectWritable` (now also covering the render half and the render thread); the test command `cs-ui-expect ui-writes=0` checks
`UnsafeWrites`.

Follow-ups:

- Landscape Seams Fix's geometry release at a d3d11/guest Present (above).
- Extend `ExpectWritable` to more setters as they are found (Light editor's reference moves, Horizon Fix's setters).
- Native's `SideEffects` writes and `State::WriteCsEngineState` are render-owned by design; if a render-owned class of write is
  wanted in the catalogue, add a `Lands::kRenderHalf` with a render-owner assert.

## Evidence

Stage `presentwrites` (0542319e1f; the runs before the last commit used 510b839c77, which differs only in which thread the
`beside_jobs_writes` count and its log lines include). Every run below reported `unsafe_engine_writes` 0.

| Run | What it shows |
|---|---|
| `1210-183441-presentwrites-guest-quick-pw-guest-quick2`, `...-native-vulkan-quick-pw-nvk-quick2`, `1210-182821-...-d3d11-quick-pw-d3d11-quick` | quick passes in guest, native Vulkan and d3d11. Guest and native Vulkan (a main-thread frame before routing) log `Post Processing: bLensFlare` as queued from beside the frame's jobs; all three log the test commands |
| `1210-182856-presentwrites-guest-clouds-lightning-pw-guest-clouds-lightning` | Physical Sky's lightning in a storm, guest: `Physical Sky's thunder`, `thunder stop` and `lightning ground pick` were queued from beside the frame's jobs (they wrote inline before). The ground strike was picked and drawn: shots storm, flash, a 30-frame flash burst and flash-back passed |
| `1210-183238-presentwrites-guest-menu-ui-pw-guest-menu-ui`, `1210-183201-...-native-vulkan-menu-ui-...` | the CS Editor's writes from the ImGui frame (Sky Sync setting, pause, game hour, weather lock 81A, unlock, timescale) land: every `cs-ui-expect` holds, `ui-writes=0` holds |
| `1210-183257-presentwrites-native-vulkan-window-resize-pw-native-vulkan-window-resize` | two resizes (1280x720, 1920x1080) adopted; the screen-size write ran in a queued task (its setter's `ExpectWritable` stayed quiet) |
| `1210-182952-presentwrites-probe-guest-pwprobe-pw-probe-guest`, `1210-183147-...-probe-native-vulkan-...` | the probe (below): 600 weather-lock flips from the Present hook, outside the test runner's scope, in guest (twice; one run kept) and native Vulkan. All ran (`[PROBE] present-writes: done`), each flip queued (`beside_jobs_writes` 603 and 604), no crash, the run passed |

The probe was a temporary build (not committed): a `probe-weather <n>` test command armed `n` frames in which the Present hook,
after `RenderFrameEnd` and before `Testing::OnGamePresent`, called `EditorWindow::LockWeatherForUser` alternating 0010A241 and
81A, with AI off. That is the oneoffs lead's `wxrace` probe (which crashed the pre-506 build in `Sky::Update` twice, 298 and 33
frames after world-ready) moved to a non-test call site, so only the new Present scope covers it. The base build was not run with
it: the write path is the one 506's base runs crashed on.

A first native-Vulkan quick run (`pw-native-vulkan-quick`, deleted) failed its reference shot on brightness (mean luma 117.3,
other leads' runs that hour 108-116); the repeat passed. Nothing this change queues touches the image.
