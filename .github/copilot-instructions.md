# GitHub Copilot Instructions

**ALWAYS follow these instructions first and only fallback to additional search and context gathering if the information is incomplete or found to be in error.**

## Primary Documentation

**For comprehensive development guidance, architecture details, and complete build instructions, see:**

- **`.claude/CLAUDE.md`** - Concise guide to build tooling, project conventions, and release rules
- **`docs/development/engine-rules.md`** - The rules for code that runs in a frame
- **`AGENTS.md`** - Quick reference that also points to `.claude/CLAUDE.md`

This file provides Copilot-specific guidance while avoiding duplication of the comprehensive documentation above.

## Project Overview

SKSE64 plugin providing modular graphics enhancements for Skyrim SE/AE. It draws the game through OpenRenderGraph (ORG), on Vulkan or D3D12. Features runtime shader compilation, 25+ graphics features, and cross-platform Skyrim variant support.

## Environment and Build Essentials

### Windows-Only Requirements

- Visual Studio Community 2026 with "Desktop development with C++" workload and its "C++ Clang tools for Windows" component (VS 2022 via the `ALL-VS2022` preset, with LLVM 22 installed separately)
- CMake 4.2+, Git, vcpkg with VCPKG_ROOT environment variable, Windows SDK
- **NEVER CANCEL BUILDS**: 45-60 minutes build time, 15-30 minutes shader validation

### Linux/WSL Limitations

- **Cannot build the DLL**; shaders can be validated where DXC is installed (`tools/validate-shaders.py --dxc`)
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
- **Error Handling**: A setup or shader failure in the render graph is fatal. Don't add fallback paths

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
globals::d3d::*       // Handles of ours, not a D3D11 device. Not for new code
```

### Feature Development Pattern

1. Inherit from `Feature` class (`src/Feature.h`)
2. Implement `DrawSettings()`, `LoadSettings()`, `SaveSettings()`
3. Add shaders to `features/YourFeature/Shaders/`
4. Do the GPU work in a render graph port (`RenderGraph::Port<T>`), never in D3D11 calls
5. Register in `globals::features`
6. Use the template in `docs/new-feature-template/` as starting point; its readme lists every step

## Key Differences from .claude/CLAUDE.md

This file focuses on Copilot-specific guidance while `.claude/CLAUDE.md` provides:

- Build wrappers, shader validation and shader refactor verification
- Feature release stages (Alpha / Beta / Unreleased) and versioning rules
- Resource naming, UI constant, and i18n conventions
- Commit types and release branch rules

Refer to `.claude/CLAUDE.md` for project rules not covered in this Copilot-specific summary.
