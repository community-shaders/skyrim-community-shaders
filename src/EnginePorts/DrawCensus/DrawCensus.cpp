#include "EnginePorts/DrawCensus/DrawCensus.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "Utils/CodeAddress.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <intrin.h>
#include <string>
#include <string_view>
#include <utility>

namespace RenderGraph::Engine::DrawCensus
{
	namespace
	{
		namespace CodeAddress = Util::CodeAddress;

		/** @brief The game's code above a dropped draw, innermost first. */
		struct Stack
		{
			std::array<void*, 12> game{};
			std::size_t count = 0;
			void* viaCs = nullptr;  // the first CS code among it
		};

		/**
		 * @brief Empty unless the engine made the call. DispatchCSShader jumps into the context, so a dispatch's caller can be a CS hook of
		 * that function. The code that called the hook decides then.
		 */
		Stack Walk(const void* a_caller)
		{
			Stack stack;
			std::array<void*, 48> frames{};
			const auto count = RtlCaptureStackBackTrace(0, static_cast<DWORD>(frames.size()), frames.data(), nullptr);
			const auto end = frames.begin() + count;
			auto frame = std::find(frames.begin(), end, a_caller);
			if (frame == end || CodeAddress::IsOwnCode(a_caller))
				frame = std::find_if_not(frames.begin(), end, [](const void* a_frame) { return CodeAddress::IsOwnCode(a_frame); });
			if (frame == end || !CodeAddress::IsGameCode(*frame))
				return stack;
			for (; frame != end && stack.count < stack.game.size(); ++frame) {
				if (CodeAddress::IsGameCode(*frame))
					stack.game[stack.count++] = *frame;
				else if (!stack.viaCs && CodeAddress::IsOwnCode(*frame))
					stack.viaCs = *frame;
			}
			return stack;
		}

		std::string DescribeStack(const Stack& a_stack)
		{
			std::string text;
			for (std::size_t i = 0; i < a_stack.count; ++i)
				text += fmt::format("{}{}", i ? " <- " : "", CodeAddress::Describe(a_stack.game[i]));
			if (a_stack.viaCs)
				text += fmt::format(" (via CS {})", CodeAddress::Describe(a_stack.viaCs));
			return text;
		}

		/** @brief The bound shaders' technique ids, which name the material or effect. */
		std::string DescribeShaders()
		{
			auto* const* vertex = CS_ENGINE_READ(Shaders, globals::game::currentVertexShader);
			auto* const* pixel = CS_ENGINE_READ(Shaders, globals::game::currentPixelShader);
			return fmt::format("vertex shader {:#x}, pixel shader {:#x}", vertex && *vertex ? (*vertex)->id : 0u, pixel && *pixel ? (*pixel)->id : 0u);
		}

		std::atomic<bool (*)(const void*, void*, void*)> g_foreignSubmit{ nullptr };

		/** @brief The plugin whose scene the engine is submitting on this thread. */
		thread_local const void* t_plugin = nullptr;

		/** @brief Every engine scene view goes through it. */
		struct SubmitAccumulator
		{
			static void thunk(void* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				void* const caller = _ReturnAddress();
				if (const auto take = g_foreignSubmit.load(std::memory_order_acquire); take && take(caller, a_camera, a_accumulator))
					return;
				const void* const judged = Tripwire::ForeignDraws::JudgedCaller(caller);
				const bool plugins = !CodeAddress::IsGameCode(judged) && !CodeAddress::IsOwnCode(judged);
				const void* const outer = std::exchange(t_plugin, plugins ? judged : t_plugin);
				func(a_camera, a_accumulator, a_flags);
				t_plugin = outer;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		stl::detour_thunk<SubmitAccumulator>(REL::RelocationID(99789, 106436));
		if (!SubmitAccumulator::func.address())
			logger::error("[ORG] scene views: the SubmitAccumulator detour did not attach; other plugins' scenes are not recognised");
	}

	void NoteCall(std::uint16_t a_slot, void* a_caller)
	{
		const auto names = Tripwire::SlotNames(Tripwire::Kind::DeviceContext);
		const std::string_view name = a_slot < names.size() ? names[a_slot] : "";
		if (!name.starts_with("Draw") && !name.starts_with("Dispatch"))
			return;
		static auto* const seen = new Util::OnceSet;  // never destroyed: the engine may draw during shutdown
		if (t_plugin) {
			if (seen->First(t_plugin))
				logger::error("[ORG] scene views: the scene from {} fell through to the engine, so it is not drawn", CodeAddress::Describe(t_plugin));
			return;
		}
		const auto stack = Walk(a_caller);
		// The tripwire logs a call of CS or of another plugin.
		if (!stack.count || !seen->First(a_caller, stack.game[0], stack.game[1], stack.game[2], stack.game[3]))
			return;
		const auto what = fmt::format("engine {} at {}; {}", name, DescribeStack(stack), DescribeShaders());
		logger::error("[ORG] engine draws: {}: dropped by the engine's context (logged once per call stack)", what);
#if !defined(CS_RELEASE_PROFILE)
		Frame::Driver::NoteTapError(Frame::Driver::TapError::EngineDraw, Frame::SegmentId::Count, what);
#endif
	}

	void SetForeignSubmit(bool (*a_take)(const void* a_caller, void* a_camera, void* a_accumulator))
	{
		g_foreignSubmit.store(a_take, std::memory_order_release);
	}
}
