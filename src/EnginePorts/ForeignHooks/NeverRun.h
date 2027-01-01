#pragma once

#include <cstdint>
#include <span>
#include <string_view>

/**
 * @brief The engine functions and virtual functions the native renderer never enters. A plugin's hook in one of them never runs.
 *
 * The table comes from the call graph of each game version. CS replaces the functions without callers in the table, so nothing enters them.
 * Every other one is here because each of its callers is, calls through vtable slots and function tables included. One with a live caller
 * (a menu, a load, the game update) is left out, and so is one CS calls itself. Before a row goes in, count its entries in the game too:
 * a wrong row blames a mod that works.
 */
namespace RenderGraph::Engine::NeverRun
{
	/** @brief What a player sees of a function's work. */
	enum class Area : std::uint8_t
	{
		Frame,
		Culling,
		Draws,
		State,
		LightingShader,
		EffectShader,
		DepthShader,
		Water,
		Grass,
		Sky,
		Particles,
		DistantTrees,
		Blood,
		Decals,
		Precipitation,
		Shadows,
		VolumetricLighting,
		ImageEffects,
		Reflections,
		Menus,
		LocalMap,
		Count
	};

	/**
	 * @brief What becomes of a hook over the function's entry. Whatever this says, a hook that CS's own covers and one inside the engine's body never run.
	 */
	enum class Entry : std::uint8_t
	{
		NeverRuns,  // nothing of the game or CS calls the function. Another plugin may (Renderer::SubmitAccumulator), for a scene of its own
		Runs,       // CS's detour draws in its place, so callers still come: a hook over the detour runs
		PutBack,    // the same, but CS puts its detour back over other hooks once a world is loaded
	};

	struct Function
	{
		std::uint32_t se, ae, ae17;  // Address Library ids, 0 where the game version has no such function or it is not proven there
		Area area;
		const char* name;
		const char* callers;  // the functions that would call it, none of which is entered, or empty when CS replaces it
		Entry entry = Entry::NeverRuns;

		std::uint32_t Id() const;
	};

	struct Slot
	{
		REL::VariantID table;
		std::uint32_t slot;
		Area area;
		const char* name;
	};

	std::span<const Function> Functions();
	std::span<const Slot> Slots();

	/** @brief Translates a key with its English text: ::T for the menu, English for the log. */
	using Translate = const char* (*)(std::string_view a_key, const char* a_english);
	inline const char* English(std::string_view, const char* a_english) { return a_english; }

	/** @brief An area as the object of "changes", such as "how water looks". */
	const char* AreaText(Area a_area, Translate T);
}
