#pragma once

#include "EnginePorts/ForeignHooks/NeverRun.h"

#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief Finds other plugins' hooks on engine code the native renderer never runs (NeverRun.h): changed vtable slots, patched function entries and
 * rewritten calls inside such functions, also where a hook of CS hides them. Each one is a part of a mod that has no effect.
 *
 * A hook through code made at run time, which lies in no module, is only counted: nothing tells whose it is.
 */
namespace RenderGraph::Engine::ForeignHooks
{
	struct Hook
	{
		NeverRun::Area area{};
		std::string function;
		std::string where;    // the Address Library id, with the call's offset or the vtable slot
		std::string callers;  // NeverRun::Function::callers
		std::string target;   // the module and offset the hook leads to
	};

	struct Plugin
	{
		std::string module;
		std::vector<Hook> hooks;            // sorted by area
		std::vector<NeverRun::Area> areas;  // each once, in order

		friend bool operator==(const Plugin& a_left, const Plugin& a_right) { return a_left.module == a_right.module && a_left.hooks.size() == a_right.hooks.size(); }
	};

	/** @brief Never changed once published, and kept until the game exits. */
	struct Report
	{
		std::vector<Plugin> plugins;       // sorted by name
		std::vector<std::string> unowned;  // hooks through code in no module
		bool worldLoaded = false;          // looked again once a world was loaded
	};

	/** @brief At startup, on the main thread. */
	void Install();

	/**
	 * @brief Main thread, at startup. Remembers the hooks that are there now, since a later plugin's hook on the same function hides them: only the
	 * last one can be seen.
	 */
	void KeepHooks();

	/** @brief kDataLoaded, on the main thread. The next snapshot capture looks for hooks, when every plugin has had the message. */
	void OnDataLoaded();

	/** @brief Main thread, in a capture. Looks once more, for the hooks plugins install at a load. Does nothing the second time. */
	void CheckLoadedWorld();

	/** @brief At startup. CS's hook at a_site, a call in a function that runs, never calls on to a_function. */
	void NoteReplacedCall(std::uintptr_t a_site, REL::RelocationID a_function);

	/** @brief What a source outside the tables hands over. */
	class Scan
	{
	public:
		virtual ~Scan() = default;
		/** @brief A vtable slot that is never called. */
		virtual void Slot(const std::uintptr_t* a_slot, NeverRun::Area a_area, std::string a_function, std::string a_where) = 0;
	};
	using Source = void (*)(Scan& a_scan);

	/** @brief At startup. a_source runs on the main thread with each check, for vtables only a live object leads to. */
	void AddSource(Source a_source);

	/** @brief Whether run-time code belongs to CS or its libraries, as SceneWriterFramework's stubs for the engine's stores do. Set at kDataLoaded. */
	using KnownStub = bool (*)(std::uintptr_t a_target);
	void SetKnownStub(KnownStub a_knownStub);

	/** @brief Any thread. Null until the first check. */
	const Report* Latest();
}
