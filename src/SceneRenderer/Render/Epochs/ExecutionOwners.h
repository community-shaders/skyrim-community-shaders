#pragma once

// What an epoch's execution holds until the GPU retires it: what it reads, and the scene's content owners, which own the descriptors its
// rows name.

#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	struct SceneBuffers;

	class ExecutionOwners
	{
	public:
		/** @brief Render thread, on the graph's cleanup queue. False without one, and then nothing can be submitted. */
		static ExecutionOwners Make();

		explicit operator bool() const { return list != nullptr; }
		void Add(std::shared_ptr<const void> a_owner)
		{
			if (a_owner)
				list->push_back(std::move(a_owner));
		}
		/** @brief For a commit that adds what only this execution reads. */
		std::vector<std::shared_ptr<const void>>& List() { return *list; }
		/** @brief At the end of the record step: a_scene's content owners as they now stand. */
		void Seal(SceneBuffers* a_scene);
		/** @brief What the execution is submitted with. */
		std::shared_ptr<const void> Handle() const { return list; }

	private:
		std::shared_ptr<std::vector<std::shared_ptr<const void>>> list;
	};
}
