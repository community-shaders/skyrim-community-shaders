#pragma once

#include "SceneRenderer/Render/Readback/Readbacks.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"

#include <Render/RunReadback.h>

#include <array>
#include <cstdint>
#include <memory>

namespace org
{
	class Buffer;
	class RenderPass;
}

namespace SceneRenderer::Draws
{
	/**
	 * @brief The main count buffer, copied to the host after every colour epoch of the GPU-driven graph and read without a wait. It serves
	 * every graph build.
	 */
	class CountReadback
	{
	public:
		using Words = std::array<std::uint32_t, kCountWords>;
		/** @brief A colour run, as its commit knows it. */
		struct Run
		{
			std::uint32_t stamp = 0;        // the culling latch's
			bool foliage = false;           // its cell can light trees from IDs
			std::uint32_t inputs = 0;       // the draws it culls
			std::uint32_t renderFrame = 0;  // State::frameCountAtomic
		};
		struct Committed
		{
			Run last;           // the last run in the committed run's region
			bool read = false;  // whether the words hold its counts
		};

		CountReadback();

		/** @brief The colour epoch's copy of a_counts, after the last pass that counts. */
		std::shared_ptr<org::RenderPass> MakePass(const std::shared_ptr<org::Buffer>& a_counts) const;

		/**
		 * @brief Render thread, in the colour epoch's commit. Reads the counts of the last run in a_run's region, which is done, into
		 * a_words. Then notes a_noted for the next one. A run that copied nothing leaves another stamp in its region and is not read.
		 */
		Committed Commit(const org::RunRef& a_run, const Run& a_noted, Words& a_words);
		/** @brief Render thread, in a commit without the copy (the CPU pipeline's). Runs from before it are then not read later as recent ones. */
		void Drop() { runs = {}; }

	private:
		struct Noted
		{
			Run run;
			bool pending = false;
		};
		std::shared_ptr<org::RunReadback> readback;
		std::array<Noted, kReadbackRanges> runs{};  // by region, render thread
	};
}
