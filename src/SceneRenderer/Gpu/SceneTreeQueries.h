#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace RE
{
	class NiAVObject;
}

/** @brief Questions to the newest version of the scene tree (SceneTreeLane.h): whose an object is, what is above it, and which portal gates. */
namespace SceneRenderer::ScenePublish
{
	/** @brief Whether the main thread writes a_reference's objects: the player's parts and the projectiles. */
	bool MainOwner(const void* a_reference, RE::FormType a_type);

	enum class ChainState : std::uint8_t
	{
		Known,
		OutOfWorld,  // left the world, or came into it after the asker's table
		Unknown,     // never seen: a hook coverage gap
		Pending      // its attach isn't in the tree yet, or the engine's world update has not placed it
	};

	/** @brief An object's chain as its last in-world attach or edit left it. */
	struct ChainFacts
	{
		const void* owner = nullptr;  // the nearest reference on the chain, itself included (a key)
		RE::FormType ownerType = RE::FormType::None;
		RE::FormID ownerID = 0;
		std::vector<const void*> keys;  // the move keys its writers publish under
	};

	/** @brief Any thread. An object out of the world answers with itself and the owner it left with. */
	ChainState ChainFactsOf(const void* a_object, ChainFacts& a_out);

	/** @brief Any thread, for a log: the names of a_object and up to a_most nodes above it. */
	std::string NamesOf(const void* a_object, std::size_t a_most);

	/** @brief Any thread. Whether a_node is a_geometry or above it. */
	ChainState OnChainOf(const void* a_geometry, const void* a_node, bool& a_under);

	/**
	 * @brief Any thread. Moves with every edit of a gate and every link with a gate at an end, but not when a subtree moves between
	 * plain nodes under different gates. Read it before GateFactsOf, so an answer kept under it is never older than it.
	 */
	std::uint64_t GatesVersion();

	/** @brief A node the portal culls act on. */
	struct GateNode
	{
		enum class Kind : std::uint8_t
		{
			Room,       // BSMultiBoundRoom
			Shared,     // BSPortalSharedNode
			MultiBound  // BSMultiBoundNode (the exact class)
		};
		const void* node = nullptr;  // a key, never followed
		Kind kind = Kind::Room;
		std::uint8_t cullingMode = 0;  // a room's or multibound node's BSCPCullingType
	};

	/** @brief Any thread. Compares the vtable, so only the exact classes count. */
	std::optional<GateNode::Kind> GateKindOf(const RE::NiAVObject& a_node);

	/** @brief The nodes on an object's chain, itself included, that the portal culls act on. */
	struct GateFacts
	{
		std::vector<GateNode> gates;  // nearest first
	};

	/** @brief Any thread. OutOfWorld: no gates. Pending: ask again. */
	ChainState GateFactsOf(const void* a_object, GateFacts& a_out);

	struct NearestGate
	{
		ChainState state = ChainState::Unknown;
		std::uint32_t hit = 0;      // the nearest gate's a_test answer that isn't kNoGateHit
		const void* top = nullptr;  // the chain's last node, a_object itself when out of the world
	};
	inline constexpr std::uint32_t kNoGateHit = ~std::uint32_t{ 0 };

	/** @brief Any thread. The nearest gate a_test accepts, for each object. One tree version answers all, and shared ancestors are walked once. */
	void NearestGatesOf(std::span<const void* const> a_objects, std::uint32_t (*a_test)(const void* a_context, const void* a_node), const void* a_context,
		std::span<NearestGate> a_out);

	/** @brief Main thread, as a cut is sent. Every attach whose objects the main thread has adopted is numbered below a_number. */
	void NoteCut(std::uint64_t a_number);
}
