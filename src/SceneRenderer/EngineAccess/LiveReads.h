#pragma once

#include <cstdint>
#include <string>
#include <string_view>

/**
 * @brief The scene path reads engine memory only inside a write hook, on the writer's thread, where the engine keeps the objects alive.
 * Everything downstream reads CS's records. A value they should hold and don't is a miss, and only its message (Describe) reads the engine.
 */
namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer::Engine::LiveReads
{
	/** @brief A value the mirror should hold for a downstream reader but does not: a gap in the write hooks' coverage. */
	enum class Miss : std::uint8_t
	{
		ChainFacts,   // an object's owner and move keys (ScenePublish::ChainFactsOf)
		OnChain,      // whether a node is on a geometry's chain (ScenePublish::OnChainOf)
		Placement,    // a listed geometry's transform half with no actor, object or placement record (ScenePublish::SceneTable::PlacementOf)
		OtherHalf,    // a row's other half (sun entry, fade node, forward sort) that the scene table lacks a value for (ScenePublish::SceneTable::Compose)
		Palette,      // a skin's palette with no actor record and no placement palette of its size (ScenePublish::Placement::palette)
		Shading,      // a property's shading inputs with no scene record (ScenePublish::SceneTable::ShadingOf)
		Bound,        // a fade root's world bound with no node record (ScenePublish::SceneTable::BoundOf)
		Unmirrored,   // a category node or a classified object with no mirror record (Coordinator)
		Unpinned,     // a tracked geometry the coordinator found with no pin to take its reference from (Coordinator::AddGeometry)
		FadeNode,     // a fade node on the geometry's mirror chain with no pin (Coordinator::AcquireFadeNode)
		Material,     // a joined material with no capture from its hooks after the snapshot window (Coordinator::BindJoinMaterial)
		PortalChain,  // a fade root's or geometry's portal gates for the portal judge or a strict light (ScenePublish::GateFactsOf)
		kCount
	};

	/** @brief Any thread. a_key is never followed. The first few are logged. With CS_DCLF_MIRROR_STRICT the game stops here. */
	void NoteMiss(Miss a_site, const void* a_key);

	/** @brief Whether the next miss is logged or fatal: a caller then names its object (a diagnostic read) for NoteMissNamed. */
	bool DescribesMiss(Miss a_site) noexcept;

	/**
	 * @brief Names a held object at a miss. It follows live parents and the reference outside a hook, so only for a logged or fatal miss, and
	 * never on the scene lane, which names an object from the mirror (Coordinator::DescribeChain).
	 */
	std::string Describe(const RE::NiAVObject* a_object, std::string_view a_where);

	void NoteMissNamed(Miss a_site, const void* a_key, std::string_view a_what);

	/** @brief NoteMiss, naming the object with a_describe() only when the miss is logged or fatal. */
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
