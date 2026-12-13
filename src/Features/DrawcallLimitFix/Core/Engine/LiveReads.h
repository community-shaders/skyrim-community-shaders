#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

/**
* @brief The census of live engine reads on the scene path: reads of engine memory outside the engine's write hooks.
*
* The scene path's rule is that engine memory is read only inside a write hook, on the writer's thread, where the engine keeps the
* objects alive; everything downstream reads CS's records. Each site that still reads live outside a hook counts here by name, so the
* mirror work can take each site to zero. A read inside a HookScope is on the writer's thread and is not counted.
*/
namespace RE
{
	class NiAVObject;
}

namespace DCLF::Engine::LiveReads
{
	/** @brief A site that reads engine memory outside a write hook. */
	enum class Site : std::uint8_t
	{
		KeysOf,            // FrameValues: a mover's or root's move keys (parent chain, user data)
		Ancestors,         // FrameValues: the ordered node and fade node on a parent chain
		Under,             // FrameValues: the hidden third-person body's subtree test (parent chain)
		WrittenOwner,      // FrameValues: a written item's owner (parent chain, user data)
		OwnedByPlayer,     // FrameValues: the player's ownership of a due key (parent chain)
		ListedRootBound,   // FrameValues: a listed root's world bound
		FadeNode,          // FrameValues: a property's fade node row (fade node, parent chain)
		ForwardSort,       // FrameValues: alpha, material alpha, fade and ordinal for the forward sort
		Transform,         // FrameValues: world, drawn previous world, bound and billboard
		Moving,            // FrameValues: the drawn previous world against world, for a row with no record
		SkinPalette,       // FrameValues: a skin's bone palette, read with the engine's update
		Shading,           // FrameValues: a property's shading, without the scene family's records
		PortalChain,       // Portals: a fade root's or geometry's portal gates (parent chain), without the scene family's records
		kCount
	};

	/** @brief Marks a write hook's dispatch on this thread: engine reads inside it are on the writer's thread and are not counted. */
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

	/** @brief One live read at a_site, unless inside a write hook. Any thread. */
	void Note(Site a_site, std::uint32_t a_count = 1) noexcept;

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

	/** @brief The census since the start: every site with its count, the sites at zero left out, then the mirror's misses. */
	std::string Line();
}
