#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief A D3D11 frame's GPU time, split into the engine's phases and Community Shaders' passes.
 *
 * For the diagnostic capture where no render graph times the frame. Compiled into every build and makes no query until Start, so
 * a player's capture needs no switch and no restart.
 *
 * Sections split the frame without gaps: each lasts until the next begins, and together they are the frame. Ranges are the
 * profiler's passes and the features' frame callbacks, nested inside the sections.
 *
 * A timestamp is written when the work before it has finished. A GPU waiting for the render thread inside a section counts as that
 * section's time, so the times are the GPU's cost only in frames where the render thread waited for the GPU.
 *
 * Render thread only.
 */
namespace GpuFrameTimer
{
	struct Range
	{
		std::string name;
		const char* section = "";
		double inclusiveMs = 0.0;
		double exclusiveMs = 0.0;  // without the ranges inside it
	};

	struct SectionTime
	{
		const char* name = "";
		double ms = 0.0;
	};

	/** @brief One frame the GPU finished, from after one Present to before the next. */
	struct Frame
	{
		std::uint64_t renderFrame = 0;  // State::frameCount of the frame
		double ms = 0.0;
		std::vector<SectionTime> sections;  // one entry per name, in the order the frame reached them
		std::vector<Range> ranges;
	};

	namespace detail
	{
		inline bool running = false;
		std::uint64_t EnterSection(const char* a_name);
		void LeaveSection(std::uint64_t a_frame);
		void NameSection(const char* a_name);
		void BeginRange(std::string_view a_name);
		void EndRange();
	}

	/** @brief Times the frames from the next one on. Empty on success, or why they cannot be timed. */
	std::string Start();

	/** @brief Stops and releases the queries. Frames not yet taken are lost. */
	void Stop();

	/** @brief Whether Start was called and Stop not yet. */
	inline bool Running() { return detail::running; }

	/** @brief The frames the GPU has finished since the last call, oldest first. */
	std::vector<Frame> Take();

	/** @brief Frames not timed since Start: the GPU was too far behind, or its clock changed during the frame. */
	std::uint64_t Missed();

	/** @brief Right before the Present call. */
	void EndFrame();

	/** @brief After the Present call. Also closes a frame whose Present was skipped. */
	void BeginFrame();

	/** @brief A range around CS's own work. Every begin needs an end, whether or not the timer runs. */
	inline void BeginRange(std::string_view a_name)
	{
		if (detail::running)
			detail::BeginRange(a_name);
	}
	inline void EndRange()
	{
		if (detail::running)
			detail::EndRange();
	}

	/** @brief From here on, the current section is a_name. a_name must be a literal. */
	inline void NameSection(const char* a_name)
	{
		if (detail::running)
			detail::NameSection(a_name);
	}

	/** @brief A section for the scope. The section around it goes on when the scope ends. The name must be a literal. */
	class Section
	{
	public:
		explicit Section(const char* a_name) :
			frame(detail::running ? detail::EnterSection(a_name) : 0) {}
		~Section()
		{
			if (frame)
				detail::LeaveSection(frame);
		}
		Section(const Section&) = delete;
		Section& operator=(const Section&) = delete;

	private:
		std::uint64_t frame;  // 0 when the section was not recorded
	};
}
