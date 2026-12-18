#pragma once

// Core's depth pyramids (HZBs): the main view's and each two-pass view set's. Each keeps, per layer, the camera its last build
// was drawn with, so a cull can test last frame's depth with the camera that drew it.
// The gpu-occlusion feature switches them on by registering the pyramid producer (Api/DepthPyramid.h).

#include "SceneRenderer/Api/Views.h"

#include <ORGModuleServices/Passes/HzbPass.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace org
{
	class Buffer;
	class PixelBuffer;
}

namespace SceneRenderer::Draws
{
	/** @brief The camera a pyramid layer was last built with. Render thread. */
	struct PyramidHistory
	{
		std::array<float, 16> viewProj{};  // camera-relative, unjittered, as LatchCullCamera takes it
		std::array<float, 3> eye{};
		bool valid = false;  // false until a build has used the camera, and after the texture is made anew
	};

	/** @brief A pyramid Core keeps across frames. Its texture holds history, so it is never aliased. */
	struct DepthPyramid
	{
		std::shared_ptr<org::PixelBuffer> texture;
		std::shared_ptr<org::Buffer> counter;  // SPD's finished groups, a word per layer
		org::services::HzbLayout layout;
		std::vector<PyramidHistory> history;  // per layer
	};

	/**
	 * @brief The pyramids by entry: kMain for the main view's, and one per view set. A new entry replaces the old one, whose
	 * holders keep it until they let go.
	 */
	class DepthPyramidStore
	{
	public:
		static constexpr std::size_t kMain = 0;
		static constexpr std::size_t kEntries = 1 + Api::kMaxViewSets;
		static constexpr std::size_t EntryOf(Api::ViewSetId a_set) { return 1 + a_set.index; }

		static DepthPyramidStore& Get();

		/** @brief Whether pyramids are made at all: the gpu-occlusion feature registered the producer. Any thread, after install. */
		static bool Enabled();

		/**
		 * @brief Makes entry a_entry's pyramid for a_layout, named a_name, with its counter "<a_name>-counter". The counter starts
		 * unzeroed: its first user zeroes it before the first build. Render thread or the build executor.
		 */
		std::shared_ptr<DepthPyramid> Make(std::size_t a_entry, std::string_view a_name, const org::services::HzbLayout& a_layout);
		/** @brief Entry a_entry's pyramid, null when none was made. */
		std::shared_ptr<DepthPyramid> Of(std::size_t a_entry) const;

	private:
		mutable std::mutex lock;
		std::array<std::shared_ptr<DepthPyramid>, kEntries> entries;
	};
}
