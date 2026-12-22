# CLAUDE.md

## Build

Windows-only (Visual Studio with its Clang component + Windows SDK). From WSL, run build commands through PowerShell:

```bash
powershell.exe -Command "./BuildRelease.bat [BUILD_PRESET]"
```

One-click wrappers (configure CMake automatically on first run):

```bash
./BuildRelease.bat   # Shipping: ALL preset, /O2, full PDB, AIO package in dist/
./BuildDev.bat       # Optimized DLL + AIO folder in build/ALL/aio
./BuildDevFast.bat   # Fastest iteration: /Od, DLL only
./BuildPR.bat        # CI parity: /O2 no LTO, public-symbols PDB, AIO package
./BuildDebug.bat     # Debug-config DLL + AIO folder (ALL-DEBUG preset)
./BuildReleaseProfile.bat  # Release candidates: as BuildRelease, with DCLF's extra diagnostics, DevBench, NvPerf and SPIR-V debug info off, and Tracy on demand
```

Every preset compiles with clang-cl and links with lld-link from LLVM 22, with Ninja; `cmake/toolchains/clang-cl.cmake` finds it and
says what to install. The vcpkg triplet builds the static dependencies with the same compiler: MSVC objects can't share the standard
library's inline comparisons with Clang's. Two habits from MSVC don't carry over: `__try` catches only faults inside calls, so put a
guarded read in a `__declspec(noinline)` function of its own, and intrinsics past SSE4.1 need their own file or a target attribute. Declare an engine function's arguments as
wide as the engine reads them: a `bool` passed to one that compares 32 bits leaves the rest of the register undefined.

Generic form: `./BuildRelease.bat [BUILD_PRESET] [CONFIGURE_PRESET]` (configure preset defaults to the build preset). Presets are in `CMakePresets.json`; local overrides go in `CMakeUserPresets.json` (copy from `CMakeUserPresets.json.template`).

When asked to check that a C++ change compiles, use `./BuildDevFast.bat`.

Formatting: `pre-commit run --all-files` (clang-format, prettier, gersemi), or `cmake --build ./build/ALL --target FORMAT_CODE` for C++/HLSL only.

## The render engine: read before writing frame code

Community Shaders draws the game through OpenRenderGraph (ORG). The default mode is native Vulkan: no D3D11 device, and a render thread
of its own. **Read [docs/development/engine-rules.md](../docs/development/engine-rules.md) before changing code that runs in a frame.** The rules
that are broken most often:

- **The render thread waits only for the GPU to finish a frame.** No locks, joins, futures or readback waits. If something is not ready, draw with
  the last complete version. Asynchronous work gates when an object joins the scene, never the frame.
- **Cross-thread data is lock-free by construction.** One owner writes; others get an immutable value, published whole (`LatestSlot`,
  `EventQueue`, a snapshot block, a ticket part). No mutex around shared state, no clear and refill, no new threads (use a lane on the shared executor).
- **Engine memory is read only in write hooks and snapshot captures**, on the game thread. The render side reads the snapshot. Engine
  state is written only through `GameThread::Write`; the menu runs on the render thread.
- **No frame counts or time windows as a fix.** Find the hook, event or completion that orders the work.
- **New GPU work is a render graph pass** (`RenderGraph::Port<T>`, `Frame::DeclareClient`, `AnchorPasses`). No new D3D11 resources, dispatches or
  fallback paths. Passes are recorded once: per-frame values go in latches and run gates, never in a client's key.
- **In a graph mode, a setup or shader failure is fatal.** Don't add a fallback, a switch back to an old path, or a check that hides a bad index.

| Task | Read |
| --- | --- |
| Add a feature | `docs/new-feature-template/NewFeatureReadme.md`, a small port to copy |
| Write or schedule a pass, use game data in one | `docs/development/org-passes.md` |
| Write a shader | `docs/development/shader-rules.md`, `shader-workflow.md` ("Dual-target shaders") |
| Draw scene objects from your own cameras | `docs/development/view-sets.md` |
| Touch threads, snapshots or interpolation | `docs/development/render-thread.md` |
| Read or hold engine objects | `docs/development/engine-mirror.md`, `lifetimes.md` |
| Change the scene renderer (DCLF) | `docs/development/dclf-architecture.md`, `dclf-layout.md` |

## Debugging and testing in game

Start with `docs/development/debugging.md`: the workflow, which tool to use for which problem, and how to set up and read automated
game runs (`tools/cs-test`). Prefer a cs-test run to starting the game by hand, and reproduce a problem in the smallest run that
shows it before changing code. Test in a native mode (`native-vulkan+quick`): a run without a mode uses DXVK, which hides races.

## Shader validation

```bash
pip install git+https://github.com/alandtse/hlslkit.git   # once
cmake --build ./build/ALL --target prepare_shaders         # required before validating

# Validate only what you changed (file or directory under build/ALL/aio/Shaders/)
hlslkit-compile --shader-dir build/ALL/aio/Shaders/<path> --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml

# GPU register conflicts across features
hlslkit-buffer-scan --features-dir features/
```

CI validates the full shader suite with `--max-warnings 0 --suppress-warnings X1519`.

Graph shaders must build for FXC, SPIR-V and DXIL: `python tools/check-dual-target-shaders.py <file>`.

D3D11 shaders compiled at runtime (`Util::CompileShader`, `CompileComputeShadersAsync`) are not in the hlslkit config. In D3D11 mode a failure there only disables the feature. Check them with
`python tools/validate-runtime-shaders.py --from-source` (Windows, needs fxc). Variants whose defines C++ builds dynamically go in `.github/configs/runtime-shader-variants.json`.
To validate only what a diff touches: `python tools/validate_changed_shaders.py --base HEAD -- hlslkit-compile ...`.

When refactoring an existing shader (especially decompile-transcription shaders like
`ISTemporalAA.hlsl`), prove the change is behavior-preserving with
`pwsh tools/verify-shader-refactor.ps1 package/Shaders/Foo.hlsl` (bash: `tools/verify-shader-refactor.sh`).
It compares DXBC against the base ref across HDR_OUTPUT permutations; exit 0 = identical, 2 = differs.
If the refactor legitimately reorders ops (bytecode differs, behavior shouldn't), use the runtime A/B
harness instead: capture one frame, swap just that shader, diff against the shipping baseline
(`tools/taa-renderdoc-ab.py`). Details: `docs/development/shader-workflow.md`,
`docs/development/shader-runtime-ab.md`.

## Features

- A feature is a `Feature` subclass (`src/Feature.h`) in `src/Features/<Name>.cpp/h`, with shaders in `features/<Name>/Shaders/` and a versioned `features/<Name>/Shaders/Features/<Name>.ini`. A `CORE` marker file in `features/<Name>/` bundles it with the main mod.
- Features reach each other through `globals::features` (`src/Globals.h`).
- New features: start from `docs/new-feature-template/`, a small working render graph port; `NewFeatureReadme.md` there lists the registration edits. GPU-heavy features need a user toggle.
- Changing a feature's settings structure requires a version bump in its `.ini`.

## SE/AE runtime targeting (CommonLibSSE-NG)

The default `ALL` preset builds one binary for SE and AE. Resolve addresses and offsets per runtime with the SE/AE pair form used throughout `src/`:

```cpp
REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84)
```

For game classes whose layout differs between SE and AE, go through CommonLib's `GetRuntimeData()` accessors instead of direct member access. Branch on `REL::Module::IsAE()` only when the logic itself differs. Reference: [Runtime Targeting](https://github.com/CharmedBaryon/CommonLibSSE-NG/wiki/Runtime-Targeting)

## Feature release stages (Alpha / Beta / Unreleased)

Declared in the feature `.ini` `[Info]` section:

```ini
[Info]
Version = 0-2-0
Beta = True
Unreleased = True
```

- Truthy values: `true`, `1`, `yes`, `on` (case-insensitive). `Alpha` takes precedence over `Beta`.
- `Unreleased` is independent of the stage: it only hides the feature until its `.ini` is installed, and is only ever set or cleared by hand.
- Flag lines must start the line. `Alpha`/`Beta` are parsed by both `CMakeLists.txt` and `tools/feature_version_audit.py`; **keep these two regexes in sync**. `Unreleased` is parsed by CMake only.
- `GetReleaseStage()` is not cached: resolve it once and pass it around.
- `IsDisabledByDefault()` is true only for CORE features at a non-Release stage. Do not add a redundant `IsDisabledByDefault` override on a feature that already carries a stage flag.

Versioning (enforced by `tools/feature_version_audit.py`):

- Pre-release features use `0.x`. Entering pre-release: Beta starts at `0-2-0`, Alpha at `0-1-0`.
- `alpha -> beta` bumps the minor and resets the patch. Within a stage, normal semver inside `0.x`.
- A breaking change (`feat!:` / `BREAKING CHANGE:`) on a pre-release feature promotes it to `1-0-0` and strips the Alpha/Beta flag (`--apply-bumps` does both). `Unreleased` is left alone; clear it by hand when the feature ships.
- Stage transitions are exact-match enforced and may lower the version (e.g. release `1.x` -> beta `0-2-0`).

## Project conventions

- **Resource naming**: name every resource for RenderDoc. New resources are graph resources (`src/RenderGraph/GraphResources.h`), named `"Feature::Name"` when made. For existing D3D11 code: after raw `device->Create*` calls use `Util::SetResourceName(ptr, "Feature::ResourceDescription")`. Wrapper types in `src/Buffer.h` (`Texture2D`, `Buffer`, `ConstantBuffer`, ...) take the name in the constructor and name their views automatically (`"Feature::Name SRV"` / `"Feature::Name UAV"`). The single implementation is `Util::SetResourceName` in `src/Utils/D3D.cpp`; never duplicate the GUID or re-implement it inline. Forward-declare in headers and delegate.
- **Feature Debug sections**: opt in with `HasDebugSection()` / `DrawDebugSection()` and open the body with `Util::DebugSection section; if (!section) return;` (`src/Utils/DebugSection.h`). Do not hand-roll a `TreeNode`/`CollapsingHeader` titled "Debug", gate on `ShowDebugSections()` yourself, or draw a `BUFFER_VIEWER_NODE` outside a Debug section (`python tools/check-debug-sections.py` enforces all three in CI). Diagnostics, statistics, visualisations and buffer viewers belong there. The scene settings catalog generator reads `DrawDebugSection` bodies like `DrawSettings`. Large read-only panels go in their own file (`PostProcessing/ImageSpaceDebug.cpp`, `SkySync/SkySyncDebug.cpp`).
- UI spacing, padding and colors come from `ThemeManager::Constants` (`src/Menu/ThemeManager.h`), not hardcoded values.
- ImGui: always pair `BeginTable()` / `EndTable()`; use RAII for style changes.
- UI components extracted from `Menu` (`src/Menu/*Renderer`) access its private methods via callbacks rather than making them public; UI state lives in `Menu` and is passed to components as parameters.
- Doxygen comments on public methods.
- Comments explain, in plain language, what a reader can't infer from the code itself: mostly the "why" (physics, invariants, engine or driver behaviour, references, "Mirrors X" sync notes), not the "what". If the code already says it, leave the comment out.
- Comments stand alone and describe the code as it is now. Don't record history (what changed, approaches tried, dates, measurements from a past run) or point at plans, decision numbers, phases, leads or test runs. If a plan or decision holds a reason the reader needs, state the reason. History goes in the commit message. When you change code, rewrite its comment so it describes the new behaviour.
- `docs/development/plans/` holds only plans for work in progress. When the work lands, move what stays true into a reference doc or a comment and delete the plan. Don't link to a plan from code, tools or reference docs.
- Document a feature's behaviour in its code comments, and keep `docs/` for guides that stay true as the code evolves.
- Minimize D3D state changes and restore state after modifying it. Respect the split between the game and render threads (engine-rules.md).
- Validate `.ini` files and user settings: malformed configs can crash Skyrim.
- D3D11 mode only: features disable cleanly on shader compilation failure. In a graph mode the failure is fatal, with the port's name.
- No TODO/FIXME placeholders unless explicitly asked for planning.

## Dear ImGui conventions

- Version: 1.92.6 (pinned in `vcpkg.json` `overrides`), docking branch (`docking-experimental` vcpkg feature; `ImGuiConfigFlags_DockingEnable` is set in `Menu.cpp`). Keyboard and gamepad nav are enabled.
- Backend: DX11 + Win32 (`imgui_impl_dx11.h` / `imgui_impl_win32.h`), driven from `src/Menu.cpp`, `src/Menu/OverlayRenderer.cpp` and `src/Menu/ThemeManager.cpp`. Do not modify backend, renderer or font-atlas setup code unless asked.
- ImGui headers come from vcpkg, not the repo. Before using an API, check its signature in the pinned `imgui.h` (in the vcpkg-installed `imgui` package) and use `imgui_demo.cpp` as the reference for correct usage. Recent releases changed several APIs (1.92: dynamic fonts and `PushFont(font, size)`; 1.90: `ImGuiChildFlags` replacing the `BeginChild` border bool), so do not copy snippets written for older versions.
- `imgui.h` is included by `include/PCH.h`. `imgui_internal.h` and `imgui_stdlib.h` are included per file; prefer public API and only reach into internals when nothing public works.
- ImVec2/ImVec4 operators are not enabled (`IMGUI_DEFINE_MATH_OPERATORS` is not defined, and defining it in a `.cpp` is too late because the PCH already included `imgui.h`). Write arithmetic component-wise, as the existing code does: `ImVec2(a.x + b.x, a.y + b.y)`.
- Give repeated or empty-label widgets unique IDs with `PushID`/`PopID` or a `##suffix` (`"##AdvancedSettingsTabs"`). Widgets built in loops (per feature, per row) should push an ID derived from a stable key rather than the loop index when the list can reorder.
- Prefer the RAII guards over raw Push/Pop for state: `Util::DisableGuard` (`src/Utils/UI.h`), `MenuFonts::FontRoleGuard`, `MenuFonts::ImFontGuard`, `MenuFonts::TabBarPaddingGuard` (`src/Menu/Fonts.h`).
- Spacing, padding and colors come from `ThemeManager::Constants`, not literals. Scale sizes by the font/global scale rather than hardcoding pixels.
- Use `Util::Button`, not `ImGui::Button` (eased hover, hand cursor).
- Colours drawn straight to an `ImDrawList` go through `ImGui::GetColorU32`, or they skip the menu fade.
- Icons: use Tabler (`Icons::TI`) for UI. FA and Game-Icons are for game-world icons (places, creatures, lore), e.g. `LocationTypeIcons.h`. Glyphs above U+FFFF can't load.

## Internationalization (i18n)

All user-visible strings go through the translation system (`src/I18n/I18n.h`). Source of truth for English: `package/SKSE/Plugins/CommunityShaders/Translations/en.json`.

```cpp
ImGui::Text("%s", T("menu.faq.q10", "My new FAQ question?"));

#define I18N_KEY_PREFIX "feature.my_feature."
ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.enabled);
#undef I18N_KEY_PREFIX
```

Key naming:

```
menu.<page>.<item>              Menu UI labels
menu.<page>.<item>_tooltip      Tooltip text
feature.<short_name>.<setting>  Feature settings
overlay.<type>                  Overlay messages
common.<term>                   Shared/reused text
ui.<component>                  Utility UI
weather_editor.<item>           Weather editor
```

After adding or changing strings, regenerate locally (pre-commit.ci also runs both on PRs and pushes the fix):

```bash
python tools/extract-i18n.py --write                 # regenerate en.json
python tools/sort-i18n.py --write --prune-extra      # reorder locales, drop keys removed from en.json
```

CI also runs `python tools/check-hardcoded-ui-strings.py --check`, which fails on widget labels and text passed as bare literals (`ImGui::Text("..")`, `Util::Button("..")`, sliders, tooltips, table columns, `std::format` text). Wrap them in `T(...)`: keep printf-style text inside `T` (`ImGui::Text(T(TKEY("dim"), "Dim: %.3f"), v)`) and use `I18n::GetSingleton()->Format(key, {{"name", v}}, "... {name}")` for named placeholders. For deliberate developer-only literals (identifiers, layout column ids) add a trailing `// i18n-ignore: reason` on the call's line.

When editing non-English files: translate values only, never keys; keep placeholders (`{count}`), format specifiers (`%s`, `%.1f`) and anything after `##` unchanged.

## Commits and branches

Conventional commits, `type(scope): description`, title ≤ 50 chars, body wrapped at 72. Types: `feat`, `fix`, `refactor`, `docs`, `style`, `test`, `chore`.

These drive semantic-release: `feat:` → minor bump, `fix:` → patch, `feat!:` / `BREAKING CHANGE:` → major; the other types release nothing on their own, except `chore:` and `refactor:`, which cut a patch on `hotfix/X.Y.x`. Pick the type for its version impact: a refactor mislabeled `feat:` forces a minor bump.

**PRs target `dev`.** `main` is updated only by the release workflows.

Do not, without explicit user direction:

- Force-push or rebase `main` or `dev`, or force-reset `hotfix/X.Y.x` by hand (the release workflow does that).
- Create tags matching `v*` (semantic-release owns them).
- Bump `VERSION` in `CMakeLists.txt` outside the release workflow.
- PR a feature branch into `main`.
- Run `Release: Semantic Version` on `hotfix/X.Y.x` for the current line; it fails as out of range. Use `ff_target` into `main` instead.

Release process: [Developers wiki: Patch Release Process](https://github.com/community-shaders/skyrim-community-shaders/wiki/Developers#patch-release-process-any-line).
