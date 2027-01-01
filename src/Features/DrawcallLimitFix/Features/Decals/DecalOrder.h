#pragma once

#include <ankerl/unordered_dense.h>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer::Api
{
	class CoordinatorComponentContext;
}

namespace DCLF::Features::Decals
{
	/** @brief Where the engine's main registration reaches a geometry. Geometry under a BSOrderedNode registers after the list's plain appends. */
	struct OrderKey
	{
		bool ordered = false;
		std::vector<std::uint32_t> path;
	};

	inline bool Before(const OrderKey& a_a, const OrderKey& a_b)
	{
		if (a_a.ordered != a_b.ordered)
			return !a_a.ordered;
		return std::lexicographical_compare(a_a.path.begin(), a_a.path.end(), a_b.path.begin(), a_b.path.end());
	}

	struct OrderedDecal
	{
		std::uint64_t chain;
		OrderKey key;
		std::uint32_t object;
		// Places under a decal node count from the end of its array, so adding or removing one shifts all of them.
		const RE::NiAVObject* decalNode = nullptr;
	};

	/** @brief Scene lane. */
	struct DecalOrder
	{
		// By object. The chain packs group (from 1, in the top four bits), technique and sub-pass.
		ankerl::unordered_dense::map<std::uint32_t, std::uint64_t> memberDecals;
		std::vector<std::uint32_t> decalsChanged;
		// The mirror did not hold their parents. They sort without a path until the next change keys them again.
		std::vector<std::uint32_t> unplaced;
		// In draw order, so a change re-keys only the decals it names.
		std::vector<OrderedDecal> kept;
		std::vector<std::uint32_t> decalOrdered;
	};
}
