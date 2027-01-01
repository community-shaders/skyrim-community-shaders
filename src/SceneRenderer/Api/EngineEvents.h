#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "SceneRenderer/Api/RegistrationId.h"

namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer::Api
{
	class KeySink;

	/**
	 * @brief Runs where DCLF writes the results of its culls and fades onto the owned roots, which are the fade roots it lists. One of the two is enough.
	 *
	 * - updateEntry: main thread at Main::Update's entry, in registration order.
	 * - afterWrites: main thread, after every updateEntry.
	 */
	struct OwnedRootsObserver
	{
		void (*updateEntry)() = nullptr;
		void (*afterWrites)() = nullptr;
	};

	using EngineChannelId = RegistrationId<struct EngineChannelTag>;

	/**
	 * @brief A feature's engine events for the components, in one of two kinds.
	 *
	 * - With a drain, a key queue of its own, fed by its hooks after the engine write. Every scene pass drains it at its start, so a writer that
	 *   also pushes a mirror update pushes the update before the key. The keys reach the components' keys hooks after the batch's attaches and
	 *   detaches, channel by channel in registration order.
	 * - Without one, its events go on the scene's own stack (PushStacked), ordered with the attaches and detaches around them. Each wakes a pass.
	 *
	 * - drain: scene lane, the only consumer. Moves every key pushed so far into a_sink, oldest first, and never dereferences one.
	 */
	struct EngineChannel
	{
		std::string_view name;
		std::size_t (*drain)(KeySink& a_sink) = nullptr;
	};

	/** @brief An event on the scene's stack. Pinned roots stay alive while the batch holds its pins. Never dereference the named ones. */
	struct Stacked
	{
		std::uint64_t token = 0;
		std::span<const void* const> pinned, named;
		std::int64_t stampNs = 0;
	};

	/** @brief Who receives a move event. Placements is for keys only FrameValues knows, such as a BSOrderedNode. */
	enum class MoveReach : std::uint8_t
	{
		WithPlacements,
		Placements,
	};

	// A node class whose OnVisible visits its own ordered list instead of its children: a BGSDecalNode's decals. Features/Decals defines both.
	bool HasOrderedList(const void* a_rtti);
	/** @brief Appends the list, once per captured node, on the thread that captures it. */
	void CaptureOrderedList(const RE::NiAVObject& a_node, std::vector<const void*>& a_out);

	/** @brief Node record fields a feature's hook may push. FadeAmount is the fade node's float at +0x100. */
	inline constexpr std::uint32_t kNodeFieldCaptured = 1u << 21;
	inline constexpr std::uint32_t kNodeFieldFadeAmount = 1u << 20;
}
