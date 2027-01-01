#pragma once

// Shading fields: a shading row field whose value belongs to an owner, such as an actor, rather than to the object's property.
// It is captured once per owner at the frame's start and copied to the owner's members. Every other slot's field is zero.

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Api/ObjectContributors.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace SceneRenderer::Api
{
	class ShadingFieldCapture;

	/** @brief Core owns the fields' byte layout. */
	enum class ShadingRowField : std::uint8_t
	{
		SkinPerGeometry,  // Advanced Skin's SkinPerGeometry (PS b7), a float4
		LandscapeSeams,   // per-quad weight, data and borrowed layer descriptors stored as index + 1, zero when inactive
		SkinMaterial,     // Advanced Skin's material table row (a uint), zero for the disabled profile
		Count,
	};

	/** @brief A slot's new owner in a published entry class, or null when the slot is not a member. clear drops all members. */
	struct ClassMemberChange
	{
		std::uint32_t slot = 0;
		const RE::TESObjectREFR* owner = nullptr;  // identity only
		bool clear = false;
	};

	struct ShadingFieldMembership
	{
		std::span<const ClassMemberChange> changes;
	};

	inline constexpr std::size_t kShadingFieldValueFloats = 8;

	struct ShadingFieldValue
	{
		std::uint32_t slot = ~0u;
		ShadingRowField field = ShadingRowField::Count;
		std::array<float, kShadingFieldValueFloats> value{};
		std::shared_ptr<const void> resources;  // keeps the value's descriptors alive until the frame's GPU work completes
	};

	/**
	 * @brief A shading field and the entry class whose members carry it.
	 *
	 * - members: None means the capture tracks geometry itself and clears its own retired slots.
	 * - membership: the game half, once per publication with changes, in publication order.
	 * - capture: the game half. A value stays until the next put, or until the slot leaves the class.
	 * - rowsOf: the row set whose row the value names. The GPU does not check that row, so the capture gives rows out through NamedRows,
	 *   and the row set posts their demand.
	 */
	struct ShadingFieldContribution
	{
		std::string_view name;
		ShadingRowField field = ShadingRowField::Count;
		EntryClass members = EntryClass::None;
		void (*membership)(const ShadingFieldMembership& a_membership) = nullptr;
		void (*capture)(ShadingFieldCapture& a_capture) = nullptr;
		FrameRowSetId rowsOf;
	};
}
