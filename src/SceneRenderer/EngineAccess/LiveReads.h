#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

/**
* @brief The scene path's rule on engine reads, and the gaps in it.
*
* Engine memory is read only inside a write hook, on the writer's thread, where the engine keeps the objects alive; everything
* downstream reads CS's records. A value the records should hold and don't is a miss, counted here by kind.
*/
namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer::Engine::LiveReads
{
	/** @brief Marks a write hook's dispatch on this thread: the engine reads inside it are on the writer's thread. */
	class HookScope
	{
	public:
		HookScope() noexcept;
		~HookScope();
		HookScope(const HookScope&) = delete;
		HookScope& operator=(const HookScope&) = delete;
	};

	/** @brief Whether this thread is inside a write hook's dispatch. */
	bool InHook() noexcept;

	/** @brief For state that no write hook may wait for: with CS_DCLF_MIRROR_STRICT a hook that takes it ends the process. */
	class OutsideHooks
	{
	public:
		void lock();
		bool try_lock();
		void unlock() { mutex.unlock(); }

	private:
		std::mutex mutex;
	};

	/** @brief A value the mirror should hold for a downstream reader but does not: a gap in the write hooks' coverage. */
	enum class Miss : std::uint8_t
	{
		ChainFacts,  // an object's owner and move keys (ScenePublish::ChainFactsOf)
		OnChain,     // whether a node is on a geometry's chain (ScenePublish::OnChainOf)
		Placement,   // a listed geometry's transform half with no actor, object or placement record (ScenePublish::SceneTable::PlacementOf)
		OtherHalf,   // a row's other half (sun entry, fade node, forward sort) that the scene table lacks a value for (ScenePublish::SceneTable::Compose)
		Palette,     // a skin's palette with no actor record and no placement palette of its size (ScenePublish::Placement::palette)
		Shading,     // a property's shading inputs with no scene record (ScenePublish::SceneTable::ShadingOf)
		Bound,       // a fade root's world bound with no node record (ScenePublish::SceneTable::BoundOf)
		Unmirrored,  // a category node or a classified object with no mirror record (Coordinator)
		Unpinned,    // a tracked geometry the coordinator found with no pin to take its reference from (Coordinator::AddGeometry)
		FadeNode,    // a fade node on the geometry's mirror chain with no pin (Coordinator::AcquireFadeNode)
		Material,    // a joined material with no capture from its hooks after the snapshot window (Coordinator::BindJoinMaterial)
		PortalChain, // a fade root's or geometry's portal gates for the portal judge or a strict light (ScenePublish::GateFactsOf)
		kCount
	};

	/**
	* @brief A miss at a_site for a_key (an address, never followed): counted, the first few logged. Under CS_DCLF_MIRROR_STRICT=1
	* the game stops here, so a coverage gap fails the run. Any thread.
	*/
	void NoteMiss(Miss a_site, const void* a_key);

	/** @brief Whether the next miss is logged or fatal: a caller then names its object (a diagnostic read) for NoteMissNamed. */
	bool DescribesMiss(Miss a_site) noexcept;

	/**
	* @brief A diagnostic name for a held object at a miss: a_where, its name and class, its nearest reference, and its chain up to the
	* root (whether that is the world root). Reads engine memory outside a hook: only for a logged or fatal miss.
	*/
	std::string Describe(const RE::NiAVObject* a_object, std::string_view a_where);

	/** @brief NoteMiss, with a_what naming the object and where the miss was (from the caller, when DescribesMiss). */
	void NoteMissNamed(Miss a_site, const void* a_key, std::string_view a_what);

	/**
	* @brief NoteMiss, naming the object with a_describe() only when the miss is logged or fatal. The description reads engine memory, so
	* it is a diagnostic: only the first few misses, and the strict run's one, pay it.
	*/
	template <class F>
	void NoteMiss(Miss a_site, const void* a_key, F&& a_describe)
	{
		if (DescribesMiss(a_site))
			NoteMissNamed(a_site, a_key, a_describe());
		else
			NoteMiss(a_site, a_key);
	}

	/** @brief The misses since the start, by kind. */
	std::string Line();
}
