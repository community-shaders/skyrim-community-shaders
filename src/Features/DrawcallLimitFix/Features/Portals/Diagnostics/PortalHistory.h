#pragma once

// The diagnostic capture's portal history: the capture's portals/ folder. While a capture's window records, the portal walk,
// the shadow light selection, native's shadow maps and the frame's programs upload each add a row per frame here. A portal
// problem that depends on the view angle (a missing wall at a pan's leading edge, a light that drops at one angle) then reads
// from the frames it happened in, not from one dump.
// - walks.csv: every main walk: the game camera, the rooms its walk reached, its context's generation.
// - views.csv: every render frame's drawn camera against the game walk of its context, the late look's angle past it, the rooms the
//   drawn camera's walk reached, and how many roots the frame's programs cull while their bound is in the drawn view.
// - roots.txt: each root the programs culled in a frame where its bound was in the drawn view, with the frames and why.
// - graph.txt: the graph at the window's first walk and at every change: rooms, bounds, multibounds, portals, occluders, lights,
//   DCLF's indexes against the graph's lists, rooms whose bound left a child out, and bound changes in the window. Then the
//   session's graph timeline (always kept, a ring): when the graph, its rooms and portals and each shadow light first came.
// - lights.csv: every shadow light candidate of every selection: its verdict and why, its rooms as the engine holds them before
//   and after native placed it again, DCLF's walk, the rooms holding its position, its mask index and slot.
// - strict-lights.txt: every portal-strict light (Light Limit Fix's strict flag) whose engine rooms changed in the window, with
//   the rooms holding its position.
// - shadow-picks.csv: the render side's shadow lights per render frame (NoteShadowPicks): candidates, picks, mask, slices, drawn.
// - local-shadows.csv: Light Limit Fix's local shadow cache per frame (NoteLocalShadows): each light's copy, slices and radii.
// Recording costs one relaxed load per call site when no capture records. Producers copy values on their own thread; nothing
// here dereferences an engine pointer after the call. The packaging worker evaluates the roots against held contexts.

#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Portals
{
	struct DrawnWalk;
}

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace DCLF::Features::Portals::History
{
	namespace Detail
	{
		inline std::atomic<bool> recording{ false };
		inline std::atomic<std::uint32_t> window{ 0 };
	}

	/** @brief True while a capture's window records. Any thread; a relaxed load. */
	inline bool Active() { return Detail::recording.load(std::memory_order_relaxed); }

	/** @brief The recording window's capture id, zero before the first. Any thread. */
	inline std::uint32_t Window() { return Detail::window.load(std::memory_order_relaxed); }

	/** @brief The capture's window started: clears the last recording and starts this one. The capture's render thread. */
	void Begin(std::uint32_t a_capture);

	/** @brief The window ended: producers stop adding rows. The capture's render thread. */
	void End();

	/** @brief What the capture keeps until packaging. */
	struct Recording;

	/** @brief Takes the window's rows, or null when none were recorded. The capture's render thread, at the finish. */
	std::shared_ptr<Recording> Take();

	/** @brief Drops the recording. The capture's render thread. */
	void Cancel();

	/** @brief The portals/ folder's files, (name, text): the roots are evaluated here. The packaging worker. */
	std::vector<std::pair<std::string, std::string>> Files(Recording& a_recording);

	// --- The main walk (PortalViews' Build thread) ---

	/** @brief One main walk. */
	struct WalkRow
	{
		std::uint32_t sceneFrame = 0;
		std::uint64_t generation = 0;  // its context's
		std::uint64_t graphVersion = 0;
		const void* graph = nullptr;  // an address, never read
		std::uint32_t graphRooms = 0, graphPortals = 0, graphOccluders = 0;
		std::array<float, 3> eye{}, forward{};
		std::int32_t cameraRoom = -1;       // its index in the graph's list, -1 unbound
		std::vector<std::int32_t> reached;  // the reached rooms' indices, in the walk's order
		std::uint32_t popped = 0;
		bool unbound = false;
		std::uint32_t sharedReached = 0, sharedNodes = 0;
		bool engineWalk = false;
		std::uint32_t programWords = 0;
	};

	/** @brief Adds a walk, and holds its context for the roots' evaluation. */
	void NoteWalk(WalkRow a_row, ::DCLF::Portals::ContextHold a_context);

	/** @brief Adds the graph's description (graph.txt), written by the walk when the graph is new to the window or changed. */
	void NoteGraph(std::string a_text);

	/** @brief Adds one line to graph.txt's bound changes. */
	void NoteBoundChange(std::string a_line);

	/**
	 * @brief The session's graph timeline, kept whether or not a capture records: a ring of the last events. Each is one line, with
	 * the time since the session's first event and the scene frame. Any thread.
	 */
	void NoteTimeline(std::uint32_t a_sceneFrame, std::string a_line);

	// --- The roots (the judge's thread) ---

	/** @brief A root as the dump's full judge assigned it. */
	struct RootRecord
	{
		std::uintptr_t node = 0;  // an address, never read
		std::string name;
		std::array<float, 4> bound{};  // the scene record's world bound
		std::uint32_t program = 0;
		std::uint32_t flags = 0;  // NiAVObject flags (PortalModel::Visible's node flags)
		std::int64_t room = -1;
		std::string under;  // ", shared node ...", ", always-render", ...
	};

	/** @brief The dump's roots, with the judge's context identity: frames whose context numbers rooms otherwise are not evaluated. */
	void NoteRoots(std::vector<RootRecord> a_roots, const void* a_rooms, const void* a_shared, std::uint64_t a_generation);

	// --- The render side (the render thread) ---

	/** @brief A frame's drawn camera, for the context its programs came from. */
	struct ViewRow
	{
		std::uint64_t renderFrame = 0;
		std::uint64_t generation = 0;  // the context's
		std::uint32_t contextFrame = 0;
		std::array<float, 3> eye{}, forward{};
		RE::NiFrustum frustum{};
		RE::NiMatrix3 rotation{};
		// The walk at the drawn camera whose words the frame uploaded. Null: the frame uploaded its context's (no valid view).
		std::shared_ptr<const ::DCLF::Portals::DrawnWalk> drawn;
	};
	void NoteView(const ViewRow& a_row);

	/**
	 * @brief One render-side shadow light: a candidate, whether the render side picked it and why, and whether its maps drew.
	 * Native's render pick ("render pick") reports every candidate of the game half against the drawn camera, picked or not, with
	 * its reason. A set the game half picked itself (the engine-skeleton frames) reports its lights, all picked ("game half").
	 */
	struct ShadowPick
	{
		const void* light = nullptr;  // a key
		const char* kind = "";        // "spot", "point", "directional"
		bool picked = false;
		bool drawn = false;
		std::uint32_t maskIndex = 0xFF;
		std::string reason;  // why picked or not
		std::array<float, 3> position{};
		float radius = 0.0f, fade = 0.0f;
		std::string slices;  // the maps' "target:slice" list
	};
	/** @brief The render frame's shadow lights. a_source says who picked: "game half", "render pick". */
	void NoteShadowPicks(std::uint64_t a_renderFrame, std::uint32_t a_sceneFrame, std::string_view a_source, std::span<const ShadowPick> a_picks);

	/**
	 * @brief One light Light Limit Fix's local shadow cache looked at in a frame: whether it copied the light's map, from and to
	 * which slice, and the radii a lookup depends on. A paraboloid map stores distance / radius, so the lookup must divide by the
	 * radius the map was drawn with; the tracked radius is the one the cache's caster tracking read with its other inputs.
	 */
	struct LocalShadowRow
	{
		const void* light = nullptr;  // a key
		const char* type = "";        // "spot", "hemisphere", "omni", empty when not read
		const char* outcome = "";     // "copied", or why not
		std::uint32_t claims = 0;     // casters claiming its engine slice this frame
		std::int32_t target = -1;
		std::uint32_t engineSlice = ~0u;
		std::int32_t cacheSlice = -1;
		float mapRadius = 0.0f;      // the draw's
		float lookupRadius = 0.0f;   // what the cache's data holds for the lookup (Params.y), 0 when it holds none
		float trackedRadius = 0.0f;  // the caster tracking's
		float depthBias = 0.0f;      // the lookup's bias (Params.z), in the map's depth units
	};
	/** @brief The cache's lights of one frame. a_inputs is the snapshot id of the caster tracking's inputs, 0 when read live. */
	void NoteLocalShadows(std::uint64_t a_renderFrame, std::uint32_t a_cacheFrame, std::uint64_t a_inputs, std::span<const LocalShadowRow> a_rows);

	// --- The shadow light selection (its game half in native) ---

	/** @brief One candidate of one selection. Room lists are graph room indices; -1 a room not in the graph's list. */
	struct LightRow
	{
		std::uint32_t sceneFrame = 0, selection = 0;
		const void* light = nullptr;  // a key
		std::string name;
		const char* kind = "";
		bool strict = false, thisGraph = false;
		std::array<float, 3> position{};
		float radius = 0.0f, fade = 0.0f;
		const char* verdict = "";  // "kept", "not visible", "no room shared", "past the limit"; native: "kept as a candidate (seen)" and the like
		std::uint32_t walk = 0;    // PortalViews::LightWalk
		bool walkUnbound = false;
		std::vector<std::int32_t> walked, engine, placed, holding;
		std::uint32_t portals = 0;  // the engine's portal list (+0xF0)
		bool placedSet = false;     // native placed it again after the selection
		std::uint32_t slot = 0, maskIndex = 0xFF;
	};
	/** @brief The selection's candidates. */
	void NoteSelection(std::vector<LightRow> a_rows);
	/** @brief Native placed a kept light again: its engine rooms after the placement, for this selection's row. */
	void NotePlaced(const void* a_light, std::vector<std::int32_t> a_rooms);

	/** @brief Whether a_engine differs from the strict light's last noted rooms (or the light is new to the window). */
	bool StrictLightChanged(const void* a_light, const std::vector<std::int32_t>& a_engine);
	/** @brief A strict light's engine rooms against the rooms holding it, when its rooms changed (or first seen in the window). */
	void NoteStrictLight(const void* a_light, std::uint32_t a_sceneFrame, std::vector<std::int32_t> a_engine, std::string a_line);

	// --- Engine reads for the producers, on the caller's thread (Diagnostics/PortalHistoryWalk.cpp) ---

	/** @brief a_light's (a BSLight) engine rooms (+0xD8) as indices in the scene node's graph's room list. */
	std::vector<std::int32_t> EngineRooms(const void* a_light);
	/** @brief The scene node's graph's rooms whose multibound holds a_point (BSMultiBoundRoom::QPointWithin). */
	std::vector<std::int32_t> HoldingRooms(const RE::NiPoint3& a_point);
}
