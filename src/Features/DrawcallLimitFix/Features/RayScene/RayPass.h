#pragma once

// What the ray scene's passes in the depth epoch share. All are recorded at execution from the run's value, and skip a run that has none.

#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "SceneRenderer/Extensions/PassContext.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace DCLF::Features::RayScene
{
	inline void Barrier(rhi::CommandList& a_commands)
	{
		const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
		a_commands.Barriers({ {}, {}, { &barrier, 1 } });
	}

	template <class State>
	struct RunFrame
	{
		std::shared_ptr<const State> state;
	};

	/** @brief State has the scene's Resources as resources. kBatchOnly: it also skips a run without a batch. */
	template <class Pass, class State, class Bindings, bool kBatchOnly = false>
	class RunPass : public org::TypedRenderGraphPass<Pass, RunFrame<State>, Bindings>
	{
	public:
		static constexpr bool kRecordOnWorker = true;

		explicit RunPass(std::shared_ptr<const State> a_state) :
			state(std::move(a_state)) {}
		void Revision(std::vector<std::uint64_t>&) const {}
		RunFrame<State> Prepare(const Bindings&, const org::PassPrepareContext&) const { return { state }; }
		static bool SkipsAtExecution(const Bindings&, const RunFrame<State>& a_frame, const org::PassRecordContext& a_recording)
		{
			const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
			return !run || (kBatchOnly && run->region == ~0u);
		}

	protected:
		std::shared_ptr<const State> state;
	};

	/** @brief Install. a_setup makes the State, or null when the pass has nothing to work on. */
	template <class Pass, class State>
	void RegisterRunPass(Api::InstallContext& a_context, std::string_view a_key, std::string_view a_name, Api::PassKind a_kind, std::shared_ptr<const void> (*a_setup)(const Api::PassSetup&), bool (*a_present)())
	{
		const auto make = [](const Api::PassContext& a_pass) -> std::shared_ptr<org::RenderPass> {
			auto state = a_pass.State<State>();
			return state ? std::make_shared<Pass>(std::move(state)) : nullptr;
		};
		a_context.RegisterPass({ .key = a_key, .passName = a_name, .kind = a_kind, .make = make, .setup = a_present() ? a_setup : nullptr, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = a_present });
	}
}
