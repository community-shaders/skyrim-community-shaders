#pragma once

// Which structures a budget keeps: the nearest ones that fit it together. The rule looks at all of them at once, so it gives the same answer
// in whatever order they came, and rests while the eye does. Nothing here knows the engine or the graph (tests/DrawcallLimitFixCPU).

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <optional>
#include <vector>

namespace DCLF::Features::RayScene
{
	struct Share
	{
		float distance = FLT_MAX;  // 0: kept whatever the others take
		std::uint64_t triangles = 0;
		std::uint64_t bytes = 0;  // 0: not known yet
		bool has = false;         // it has its structure
		std::uint32_t index = 0;  // another one for each, which decides between two at one distance

		// One that comes has to be this much nearer than one that stays, so a small step of the eye does not exchange the two.
		static constexpr float kComeWithin = 0.9f;
		float Rank() const { return has ? distance * kComeWithin : distance; }
		bool Before(const Share& a_other) const { return Rank() != a_other.Rank() ? Rank() < a_other.Rank() : index < a_other.index; }
	};

	/** @brief How far a budget reaches. By default everything has room. */
	struct Cut
	{
		std::optional<Share> first;  // the nearest one without room
		std::uint64_t most = ~0ull;  // of one
		double bytesPerTriangle = 0.0;

		std::uint64_t BytesOf(const Share& a_share) const { return a_share.bytes ? a_share.bytes : static_cast<std::uint64_t>(static_cast<double>(a_share.triangles) * bytesPerTriangle); }

		bool Keeps(const Share& a_share) const
		{
			if (BytesOf(a_share) > most)
				return false;
			return !first || a_share.distance <= 0.0f || a_share.Before(*first);
		}
	};

	/** @brief The cut that a_shares fit a_room with. The size of an unbuilt one is guessed from those that are known. */
	inline Cut CutOf(std::vector<Share> a_shares, std::uint64_t a_room)
	{
		constexpr double kUsualBytesPerTriangle = 64.0;
		Cut cut;
		std::uint64_t bytes = 0, triangles = 0;
		for (const auto& share : a_shares)
			if (share.bytes) {
				bytes += share.bytes;
				triangles += share.triangles;
			}
		cut.bytesPerTriangle = triangles ? static_cast<double>(bytes) / static_cast<double>(triangles) : kUsualBytesPerTriangle;
		std::uint64_t all = 0;
		for (const auto& share : a_shares)
			all += cut.BytesOf(share);
		if (all <= a_room)
			return cut;
		// One that takes most of a small budget would send all others away.
		cut.most = a_room / 2;
		std::sort(a_shares.begin(), a_shares.end(), [](const Share& a_left, const Share& a_right) { return a_left.Before(a_right); });
		std::uint64_t taken = 0;
		for (const auto& share : a_shares) {
			const std::uint64_t wanted = cut.BytesOf(share);
			if (wanted > cut.most)
				continue;
			taken += wanted;
			if (taken > a_room) {
				// Those that nobody measured yet are not sent away.
				if (share.distance != FLT_MAX)
					cut.first = share;
				break;
			}
		}
		return cut;
	}
}
