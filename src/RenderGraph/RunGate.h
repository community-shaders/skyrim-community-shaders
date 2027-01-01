#pragma once

#include <Render/RunGate.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace org
{
	class RecordingContext;
}

namespace org::services
{
	struct ComputeProgram;
}
using ComputeProgram = org::services::ComputeProgram;

namespace RenderGraph
{
	/**
	 * @brief org::RunGate with the host's current run and ComputeProgram dispatches. A run starts with every entry closed, so
	 * work only happens through entries its commit opened. Open and Close write the run's lease, so they belong inside
	 * a commit, or in a stage's staging window from OpenInputs to its commit. Record helpers run on the recording thread.
	 */
	class RunGate : public org::RunGate
	{
	public:
		using org::RunGate::RunGate;

		/** @brief A closed gate. No host or no entries is fatal. Render thread. */
		static std::shared_ptr<RunGate> Create(std::string_view a_name, std::uint32_t a_entries = 1);

		using org::RunGate::Close;
		using org::RunGate::OpenDispatch;
		using org::RunGate::OpenDraw;

		void Close() const { Close(Current()); }

		void OpenDispatch(std::uint32_t a_entry, std::uint32_t a_x, std::uint32_t a_y = 1, std::uint32_t a_z = 1) const
		{
			OpenDispatch(Current(), a_entry, a_x, a_y, a_z);
		}

		/** @brief The default is the fullscreen triangle. */
		void OpenDraw(std::uint32_t a_entry, std::uint32_t a_vertices = 3, std::uint32_t a_instances = 1) const
		{
			OpenDraw(Current(), a_entry, a_vertices, a_instances);
		}

		/** @brief A commit's own run, inside one. */
		static org::RunRef Current();

		void Dispatch(org::RecordingContext& a_recording, const ComputeProgram& a_program, std::span<const std::uint32_t> a_constants, std::uint32_t a_entry) const;
	};
}
