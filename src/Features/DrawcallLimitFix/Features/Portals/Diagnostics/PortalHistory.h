#pragma once

// The diagnostic capture's portals/ folder: while a capture's window records, every render frame's drawn camera with its portal walk, and
// once the fade roots with their programs. kReadme in PortalHistory.cpp describes the files.
// Without a recording a call site costs one relaxed load. Producers copy values on their own thread. The packaging worker reads only
// those copies and the portal graph's copy that the contexts hold.

#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace DCLF::Features::Portals::History
{
	namespace Detail
	{
		inline std::atomic<bool> recording{ false }, rootsWanted{ false };
		inline std::atomic<std::uint32_t> window{ 0 };
	}

	/** @brief True while a capture's window records. Any thread. */
	inline bool Active() { return Detail::recording.load(std::memory_order_relaxed); }

	/** @brief The capture id of the newest window, zero before the first. Any thread. */
	inline std::uint32_t Window() { return Detail::window.load(std::memory_order_relaxed); }

	/** @brief True until the window has its roots. Any thread. */
	inline bool RootsWanted() { return Detail::rootsWanted.load(std::memory_order_relaxed); }

	/** @brief The capture's section. Install only. */
	void RegisterCapture();

	/** @brief The graph's room names, once per a_version (Context::roomsGeneration). Game thread, in Build, while Active. */
	void NoteRooms(std::uint64_t a_version, std::span<const void* const> a_rooms);

	/** @brief The frame's drawn camera, and the walk whose words it uploads. Null: it culls by the frustum alone. Render thread, while Active. */
	void NoteView(std::shared_ptr<const ::DCLF::Portals::DrawnWalk> a_drawn);

	/** @brief Every fade root and its program in FrameContext's numbering. Render thread, while RootsWanted. */
	void NoteRoots(std::span<const void* const> a_roots, std::span<const std::uint32_t> a_programs);

	/** @brief What a_program culls: "room 3 'name'", "shared node ...", "unbound", "always-render" or "none". */
	std::string ProgramName(const ::DCLF::Portals::Context& a_context, std::span<const std::string> a_roomNames, std::uint32_t a_program);
}
