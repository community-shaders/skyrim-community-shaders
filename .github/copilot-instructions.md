# GitHub Copilot Instructions

**ALWAYS follow these instructions first and only fallback to additional search and context gathering if the information is incomplete or found to be in error.**

## Primary Documentation

**For comprehensive development guidance, architecture details, and complete build instructions, see:**

- **`.claude/CLAUDE.md`** - Concise guide to build tooling, project conventions, and release rules
- **`docs/development/engine-rules.md`** - The rules for code that runs in a frame: threads, waiting, lock-free hand-offs, which helper to use
- **`AGENTS.md`** - Quick reference that also points to `.claude/CLAUDE.md`

This file provides Copilot-specific guidance while avoiding duplication of the comprehensive documentation above.

## Project Overview

SKSE64 plugin providing modular graphics enhancements for Skyrim SE/AE. It draws the game through OpenRenderGraph (ORG); native Vulkan is the default mode, without a D3D11 device. Features runtime shader compilation, 25+ graphics features, and cross-platform Skyrim variant support.

## Environment and Build Essentials

### Windows-Only Requirements

- Visual Studio Community 2026 with "Desktop development with C++" workload and its "C++ Clang tools for Windows" component (VS 2022 via the `ALL-VS2022` preset, with LLVM 22 installed separately)
- CMake 4.2+, Git, vcpkg with VCPKG_ROOT environment variable, Windows SDK
- **NEVER CANCEL BUILDS**: 45-60 minutes build time, 15-30 minutes shader validation

### Linux/WSL Limitations

- **Cannot build or validate shaders** - requires Windows fxc.exe compiler
- **Limited to**: Code review, documentation, Python tooling only

### Primary Build Command (Windows)

```powershell
./BuildRelease.bat        # Shipping build, ALL preset (universal SE/AE binary)
./BuildDevFast.bat        # Fastest iteration: DLL only
```

### Essential Repository Setup

```bash
git clone https://github.com/community-shaders/skyrim-community-shaders.git --recursive
cd skyrim-community-shaders
git submodule update --init --recursive  # If not cloned with --recursive
```

## GitHub Copilot Role Guidelines

### Act as Expert

**Graphics programming and Skyrim modding expert** with deep knowledge of:

- Render graphs, Vulkan and Direct3D 12, and performance optimization
- SKSE plugin development and CommonLibSSE-NG runtime targeting
- HLSL shader development and GPU compute programming
- ImGui interface design and Skyrim engine integration

### Proactive Issue Identification

**Flag potential problems before they occur:**

- **Performance Impact**: Graphics features affect rendering performance - suggest user toggles
- **Runtime Compatibility**: Warn about SE/AE compatibility issues, suggest `REL::RelocateMember()` patterns
- **Buffer Conflicts**: Highlight GPU register conflicts, recommend hlslkit buffer scanning
- **Security Risks**: Validate user input, prevent crashes from malformed configurations

### Code Quality Standards

- **Complete Solutions**: No TODO/FIXME placeholders - provide fully functional code
- **Performance Conscious**: Always consider GPU workload and user experience
- **Cross-Platform**: Ensure changes work across SE/AE variants using runtime detection
- **Error Handling**: In a graph mode, a setup or shader failure is fatal with the port's name. Don't add fallback paths

## Architecture Quick Reference

### Core Systems Access (`src/Globals.h`)

```cpp
// Feature registry - all graphics features globally accessible
globals::features::lightLimitFix
globals::features::screenSpaceGI
globals::features::volumetricLighting
// ... 25+ more features

// Core systems
globals::state         // Feature lifecycle management
globals::shaderCache   // Runtime shader compilation
globals::d3d::*       // The D3D11 device and context. Not for new code: native mode has no D3D11 device
```

### Feature Development Pattern

1. Inherit from `Feature` class (`src/Feature.h`)
2. Implement `DrawSettings()`, `LoadSettings()`, `SaveSettings()`
3. Do the GPU work in a render graph port (`RenderGraph::Port<T>`), never in D3D11 calls
4. Add shaders to `features/YourFeature/Shaders/`
5. Register in `globals::features` and name the client in `src/RenderGraph/Frame/RecipeTable.h`
6. Start from the working example in `docs/new-feature-template/`; its readme lists every step

### Common Development Commands

```bash
# Fast shader deployment (dev iteration - no DLL build)
# See docs/development/shader-workflow.md and docs/development/vscode-setup.md
cmake --build ./build/ALL --target COPY_SHADERS

# Shader validation (targeted testing recommended during development)
cmake --build ./build/ALL --target prepare_shaders
hlslkit-compile --shader-dir build/ALL/aio/Shaders/[specific-feature] --output-dir build/ShaderCache --config .github/configs/shader-validation.yaml

# Pre-commit validation
pre-commit run --all-files
```

## Key Differences from .claude/CLAUDE.md

This file focuses on Copilot-specific guidance while `.claude/CLAUDE.md` provides:

- Build wrappers and shader refactor verification (`tools/verify-shader-refactor.ps1`)
- Feature release stages (Alpha / Beta / Unreleased) and versioning rules
- Resource naming, UI constant, and i18n conventions
- Commit types and release branch rules

Refer to `.claude/CLAUDE.md` for project rules not covered in this Copilot-specific summary.
