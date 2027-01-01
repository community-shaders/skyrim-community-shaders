#pragma once

#include <cstdint>
#include <exception>
#include <unordered_map>

namespace SceneRenderer
{
	// Lifecycle IDs for tracked geometry and their actors. Coordinator thread only. The counter never goes back, so a new world cannot reuse an
	// old publication's ID.
	class SceneIdentity
	{
	public:
		std::uint64_t Next()
		{
			const auto value = next++;
			// Wrapping would allow ABA, so fail closed long before a publication could name an unrelated object.
			if (!value)
				std::terminate();
			return value;
		}
		/** @brief One more geometry of a_actor. The actor keeps its ID until each has left. */
		std::uint64_t Join(const void* a_actor)
		{
			auto& group = groups[a_actor];
			if (!group.members++)
				group.identity = Next();
			return group.identity;
		}
		void Leave(const void* a_actor)
		{
			if (const auto it = groups.find(a_actor); it != groups.end() && !--it->second.members)
				groups.erase(it);
		}

	private:
		struct Group
		{
			std::uint64_t identity = 0;
			std::uint32_t members = 0;
		};
		std::uint64_t next = 1;
		std::unordered_map<const void*, Group> groups;
	};
}
