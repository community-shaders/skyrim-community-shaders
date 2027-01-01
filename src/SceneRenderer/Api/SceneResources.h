#pragma once

#include "SceneRenderer/Api/RegistrationId.h"
#include "SceneRenderer/Api/TableFamilies.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace org
{
	class Buffer;
	class Resource;
	class VersionedBuffer;
}

namespace SceneRenderer::Api
{
	class SceneResourcesSetup;
	class SceneResourcesRequirements;
	class SceneResourcesSealed;

	using SceneResourcesId = RegistrationId<struct SceneResourcesTag>;

	/** @brief Buffers that hold one of `unit` in each of their units. Core grows them with the count, and an object past what they hold waits. */
	struct SceneBufferGroup
	{
		enum class Unit : std::uint8_t
		{
			FamilyRow,
			Object,
			StreamVertex,
		};
		Unit unit = Unit::Object;
		TableFamilyId family;     // of FamilyRow
		std::uint32_t least = 0;  // asked for whatever the count is
		std::vector<std::shared_ptr<org::VersionedBuffer>> buffers;
	};

	/** @brief What Core does with a feature's buffers, listed by its setup (SceneResourcesSetup). */
	struct SceneBufferList
	{
		struct Latch
		{
			std::shared_ptr<org::Buffer> buffer;  // or versioned
			std::shared_ptr<org::VersionedBuffer> versioned;
			std::size_t bytes = 0;
		};
		std::vector<SceneBufferGroup> groups;
		std::vector<Latch> latched;
		std::vector<std::shared_ptr<org::Resource>> plain;
	};

	/** @brief One feature's scene resources, by registration. */
	struct SceneResourcesState
	{
		std::shared_ptr<void> state;  // null when its setup made none, and then the list is empty
		SceneBufferList buffers;
	};

	/**
	 * @brief A feature's programs and buffers, held with the scene's tables. The state belongs to the render thread. Other threads may read
	 * only the handles setup made, which are never replaced.
	 *
	 * - setup: render thread, once, before the passes' setups. It also lists its buffers. A null result means none, and neither require nor sealed runs.
	 * - require: snapshot builder, per revision: what the buffers must hold before a set seals, for those that no group covers. It may read
	 *   only the posted input words and the object count, because a revision where those did not change is kept without calling it.
	 * - postInputs: render thread, also before setup and when setup made nothing. Writes inputWords zeroed words. A change makes a new revision.
	 * - sealed: snapshot builder, once a revision's set seals, before any of its shapes.
	 */
	struct SceneResources
	{
		std::string_view name;
		std::shared_ptr<void> (*setup)(SceneResourcesSetup& a_setup) = nullptr;
		void (*require)(const SceneResourcesRequirements& a_requirements) = nullptr;
		void (*postInputs)(std::span<std::uint32_t> a_words) = nullptr;
		std::uint32_t inputWords = 0;
		void (*sealed)(const SceneResourcesSealed& a_sealed) = nullptr;
	};
}
