#pragma once

#include <cstdint>
#include <string>

/**
* @brief The census of live engine reads on the scene path: reads of engine memory outside the engine's write hooks.
*
* The scene path's rule is that engine memory is read only inside a write hook, on the writer's thread, where the engine keeps the
* objects alive; everything downstream reads CS's records. Each site that still reads live outside a hook counts here by name, so the
* mirror work can take each site to zero. A read inside a HookScope is on the writer's thread and is not counted.
*/
namespace DCLF::Engine::LiveReads
{
	/** @brief A site that reads engine memory outside a write hook. */
	enum class Site : std::uint8_t
	{
		KeysOf,            // FrameValues: a mover's or root's move keys (parent chain, user data)
		Ancestors,         // FrameValues: the ordered node and fade node on a parent chain
		Under,             // FrameValues: the hidden third-person body's subtree test (parent chain)
		WrittenOwner,      // FrameValues: a written item's owner (parent chain, user data)
		IndexOwner,        // WriterPublish::Index: a target's owner (parent chain, user data)
		OwnedByPlayer,     // FrameValues: the player's ownership of a due key (parent chain)
		OwedNodeOwner,     // FrameValues: the reference above a node Havok wrote (parent chain)
		ListedRootBound,   // FrameValues: a listed root's world bound
		FadeNode,          // FrameValues: a property's fade node row (fade node, parent chain)
		ForwardSort,       // FrameValues: alpha, material alpha, fade and ordinal for the forward sort
		Transform,         // FrameValues: world, drawn previous world, bound and billboard
		Moving,            // FrameValues: the drawn previous world against world, for a row with no record
		SkinPartition,     // FrameValues: the skin instance's partition
		SkinPalette,       // FrameValues: a skin's bone palette, read with the engine's update
		Shading,           // FrameValues: a property's shading constants
		RootViews,         // FrameValues: the first-person root views (main thread)
		GamePools,         // FrameValues: the game-side registered pools' samples
		FrameStartJob,     // FrameRequests: category subtrees, pins and fade node requests
		MirrorRequests,    // FrameRequests: captures of objects the mirror lacks
		CatchUpSwitches,   // FrameRequests: switch catch-ups from the world root
		MaterialRequests,  // FrameRequests: material captures the joins asked for
		CutPlans,          // PrimaryCull: the cut roots' subtree walks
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

	/** @brief One live read at a_site, unless inside a write hook. Any thread. */
	void Note(Site a_site, std::uint32_t a_count = 1) noexcept;

	/** @brief The census since the start: every site with its count, the sites at zero left out. */
	std::string Line();
}
