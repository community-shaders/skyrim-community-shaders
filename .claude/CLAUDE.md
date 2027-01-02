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
./BuildReleaseProfile.bat   # What players get: as BuildRelease, with the diagnostics off
```

Every preset compiles with clang-cl from LLVM 22 and Ninja (`cmake/toolchains/clang-cl.cmake`). Differences from MSVC:

- `__try` catches only faults inside calls. Put a guarded read in a `__declspec(noinline)` function of its own.
- Intrinsics past SSE4.1 need a file of their own or a target attribute.
- An engine function that compares 32 bits must be declared with a 32-bit argument, not `bool`: Clang leaves the rest of the register undefined.

Generic form: `./BuildRelease.bat [BUILD_PRESET] [CONFIGURE_PRESET]` (configure preset defaults to the build preset). Presets are in `CMakePresets.json`; local overrides go in `CMakeUserPresets.json` (copy from `CMakeUserPresets.json.template`).

When asked to check that a C++ change compiles, use `./BuildDevFast.bat`.

Formatting: `pre-commit run --all-files` (clang-format, prettier, gersemi), or `cmake --build ./build/ALL --target FORMAT_CODE` for C++/HLSL only.

To keep builds fast and CI green:

- Don't add project headers to the precompiled headers, and don't include often edited headers (`RenderGraph/Frame/FrameDescription.h`) from widely included ones.
- `Dev-Fast` compiles several files as one (unity build), and CI doesn't. File-local names must be unique in `src/SceneRenderer/`, `src/RenderGraph/`, `src/EnginePorts/` and DCLF, and a missing include stays hidden: check changed files with `-DSC_UNITY_BUILD=OFF`.
- A file includes only its own layer and the ones below it (`tools/layer-rules.txt`, checked by `python tools/layer-check.py`). Don't add exceptions.

## Render engine

Community Shaders draws the game through OpenRenderGraph (ORG), on Vulkan or D3D12 and on a render thread of its own. There is no D3D11 device. **Read `docs/development/engine-rules.md` before you change code that runs in a frame.** In short:

- The render thread waits for nothing but the GPU. What isn't ready joins the scene later.
- Threads hand each other immutable values. No mutex around shared state, no new threads.
- Engine memory is read only in write hooks and snapshot captures, on the game thread, and written only through `GameThread::Write`. The menu runs on the render thread.
- No frame counts or time windows as a fix: find the hook or event that orders the work.
- GPU work is a render graph pass, never a D3D11 call. Passes are recorded once, so per-frame values go in latches.
- A setup or shader failure is fatal. Don't add a fallback.

| Task                                          | Read                                                     |
| --------------------------------------------- | -------------------------------------------------------- |
| Add or port a feature                         | `docs/new-feature-template/NewFeatureReadme.md`          |
| Write a pass, draw the scene from own cameras | `docs/development/org-passes.md`                         |
| Write a shader                                | `docs/development/shader-rules.md`, `shader-workflow.md` |
| Touch threads, snapshots or engine objects    | `docs/development/render-thread.md`                      |
| Change the scene renderer (DCLF)              | `docs/development/dclf-architecture.md`                  |
| Find a bug, crash or slow pass                | `docs/development/debugging.md`                          |

## Shader validation

DXC (from the Vulkan SDK) builds every shader to SPIR-V and DXIL. CI validates all of them.

```bash
# Every variant whose shader path or name matches
python tools/validate-shaders.py --from-source --filter <regex>

# Only what your branch touches, committed or not
python tools/validate_changed_shaders.py --base origin/dev -- python tools/validate-shaders.py --from-source

# Prove that a refactor changes nothing: exit 0 = identical, 2 = differs
python tools/verify-shader-refactor.py package/Shaders/Foo.hlsl

# GPU register conflicts across features (pip install git+https://github.com/alandtse/hlslkit.git)
hlslkit-buffer-scan --features-dir features/
```

Details: `docs/development/shader-workflow.md`.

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
- An auto-uploaded feature never reuses a version that any stable release, hotfix lines included, shipped with different files: Nexus skips versions it already has. The audit moves on to the next free patch, also from the fixed baselines above.
- Stage transitions are exact-match enforced and may lower the version (e.g. release `1.x` -> beta `0-2-0`).

## Project conventions

- **Resource naming**: name every resource for RenderDoc. Graph resources (`src/RenderGraph/GraphResources.h`) take the name, `"Feature::Name"`, when made. For a raw D3D11 handle use `Util::SetResourceName`; never re-implement it.
- **Feature Debug sections**: opt in with `HasDebugSection()` / `DrawDebugSection()` and open the body with `Util::DebugSection section; if (!section) return;` (`src/Utils/DebugSection.h`). Do not hand-roll a `TreeNode`/`CollapsingHeader` titled "Debug" or gate on `ShowDebugSections()` yourself (`python tools/check-debug-sections.py` enforces both in CI). Diagnostics, statistics, visualisations and buffer viewers belong there. The scene settings catalog generator reads `DrawDebugSection` bodies like `DrawSettings`. Large read-only panels go in their own file (`PostProcessing/ImageSpaceDebug.cpp`, `SkySync/SkySyncDebug.cpp`).
- UI spacing, padding and colors come from `ThemeManager::Constants` (`src/Menu/ThemeManager.h`), not hardcoded values.
- ImGui: always pair `BeginTable()` / `EndTable()`; use RAII for style changes.
- UI components extracted from `Menu` (`src/Menu/*Renderer`) access its private methods via callbacks rather than making them public; UI state lives in `Menu` and is passed to components as parameters.
- Doxygen comments on public methods.
- Comments say, in plain language, what a reader can't infer from the code: mostly why (physics, invariants, engine or driver behaviour, references, "Mirrors X" sync notes). They describe the code as it is now. Record history (what changed, approaches tried, dates) in the commit message, and don't point at plans or test runs. When you change code, rewrite its comment so it describes the new behaviour.
- Document a feature's behaviour in its code comments, and keep `docs/` for guides that stay true as the code evolves.
- Validate `.ini` files and user settings: malformed configs can crash Skyrim.
- No TODO/FIXME placeholders unless explicitly asked for planning.

## Dear ImGui conventions

- Version: 1.92.6 (pinned in `vcpkg.json` `overrides`), docking branch (`docking-experimental` vcpkg feature; `ImGuiConfigFlags_DockingEnable` is set in `Menu.cpp`). Keyboard and gamepad nav are enabled.
- Backend: Win32 for input (`imgui_impl_win32.h`), and a render graph pass that draws it. Driven from `src/Menu.cpp`, `src/Menu/OverlayRenderer.cpp` and `src/Menu/ThemeManager.cpp`. Do not modify backend, renderer or font-atlas setup code unless asked.
- ImGui headers come from vcpkg, not the repo. Before using an API, check its signature in the pinned `imgui.h` (in the vcpkg-installed `imgui` package) and use `imgui_demo.cpp` as the reference for correct usage. Recent releases changed several APIs (1.92: dynamic fonts and `PushFont(font, size)`; 1.90: `ImGuiChildFlags` replacing the `BeginChild` border bool), so do not copy snippets written for older versions.
- `imgui.h` is included by `include/PCH.h`. `imgui_internal.h` and `imgui_stdlib.h` are included per file; prefer public API and only reach into internals when nothing public works.
- ImVec2/ImVec4 operators are not enabled (`IMGUI_DEFINE_MATH_OPERATORS` is not defined, and defining it in a `.cpp` is too late because the PCH already included `imgui.h`). Write arithmetic component-wise, as the existing code does: `ImVec2(a.x + b.x, a.y + b.y)`.
- Give repeated or empty-label widgets unique IDs with `PushID`/`PopID` or a `##suffix` (`"##AdvancedSettingsTabs"`). Widgets built in loops (per feature, per row) should push an ID derived from a stable key rather than the loop index when the list can reorder.
- Prefer the RAII guards over raw Push/Pop for state: `Util::DisableGuard` (`src/Utils/UI.h`), `MenuFonts::FontRoleGuard`, `MenuFonts::ImFontGuard` (`src/Menu/Fonts.h`).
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

These drive semantic-release: `feat:` → minor bump, `fix:` → patch, `feat!:` / `BREAKING CHANGE:` → major; the other types release nothing on their own, except `chore:`, `refactor:` and `revert:`, which cut a patch on `hotfix/X.Y.x`. Pick the type for its version impact: a refactor mislabeled `feat:` forces a minor bump.

**PRs target `dev`.** `main` is updated only by the release workflows.

Do not, without explicit user direction:

- Force-push or rebase `main` or `dev`, or force-reset `hotfix/X.Y.x` by hand (the release workflow does that).
- Create tags matching `v*` (semantic-release owns them).
- Bump `VERSION` in `CMakeLists.txt` outside the release workflow.
- PR a feature branch into `main`.
- Run `Release: Semantic Version` on `hotfix/X.Y.x` for the current line; it fails as out of range. Use `ff_target` into `main` instead.

Release process: [Developers wiki: Patch Release Process](https://github.com/community-shaders/skyrim-community-shaders/wiki/Developers#patch-release-process-any-line).
