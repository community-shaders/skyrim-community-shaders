// Main::RenderWorld's sun occlusion query (query index 1). The render side draws it and publishes its answers (SubmitSunQuery), and the game side
// writes the sun's results here as Sun::UpdateOcclusionQueries does. The engine's query functions are not called.

#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace DCLF::Features::Sky
{
	namespace
	{
		// Sky::sun is the Sun the world render uses.
		inline constexpr Engine::Offset kSun{ { 415034 }, { 528089 } };
		// UpdateOcclusionQueries' sample weight: a visibility of 1 - min(count, 1500) * weight.
		inline constexpr Engine::Offset kSampleWeight{ { 254682 }, { 304462 } };

		// Sun's: the query geometry, whether its results were read since the last submit, its accumulator.
		constexpr std::size_t kQueryGeometry = 0x28;
		constexpr std::size_t kResultsRead = 0x4C;
		constexpr std::size_t kAccumulator = 0x50;
		// The accumulator's query block: the lowest count, a result still pending, the visibility the game reads, three entries.
		constexpr std::size_t kLowestCount = 0x60;
		constexpr std::size_t kAnyPending = 0x64;
		constexpr std::size_t kVisibility = 0x68;
		constexpr std::size_t kEntries = 0x70;
		constexpr std::size_t kEntryStride = 0x18;
		constexpr std::uint32_t kMainQuery = 1;
		constexpr std::uint32_t kMaxCount = 1500;

		struct Stats
		{
			std::uint64_t answers = 0;
			std::uint64_t lagSum = 0;
		} stats;

		/** @brief Sun::UpdateOcclusionQueries (SE 25801, AE 26355) with CS's answers as the main accumulator's query 1. Game thread. */
		void ApplyAnswers(std::byte* a_sun)
		{
			Engine::At<bool>(a_sun, kResultsRead) = true;
			auto* accumulator = Engine::At<std::byte*>(a_sun, kAccumulator);
			if (!accumulator)
				return;
			const bool main = accumulator == Engine::Global<std::byte*>(Engine::Address::kMainAccumulator);
			const float weight = Engine::Global<float>(kSampleWeight);
			const auto visibilityOf = [weight](std::uint32_t a_count) { return a_count ? 1.0f - static_cast<float>((std::min)(a_count, kMaxCount)) * weight : 1.0f; };
			float best = 0.0f;
			std::uint32_t lowest = 0x7fffffff;
			for (std::uint32_t i = 0; i < 3; ++i) {
				auto* entry = accumulator + kEntries + i * kEntryStride;
				auto& visibility = Engine::At<float>(entry, 0x8);
				auto& count = Engine::At<std::uint32_t>(entry, 0xC);
				if (main && i == kMainQuery) {
					static std::uint32_t taken = 0;  // the last answer's query
					const auto answer = SkyDraws::LastSunAnswer();
					const auto drawn = SkyDraws::LastSunQuery();
					if (answer.query != taken) {
						taken = answer.query;
						visibility = visibilityOf(answer.samples);
						count = answer.samples;
						Engine::At<bool>(entry, 0x14) = false;
						++stats.answers;
						stats.lagSum += drawn - answer.query;
						if (stats.answers == 1)
							logger::info("[DCLF] sky: the first sun occlusion answer reached the game side: {} samples, query {} of {}", answer.samples, answer.query, drawn);
						if (stats.answers % 1000 == 0)
							logger::info("[DCLF] sky: {} sun occlusion answers, {:.2f} queries late on average", stats.answers,
								static_cast<double>(stats.lagSum) / static_cast<double>(stats.answers));
					} else {
						// The last result stays. The engine sends a query every update, but several updates can pass between two renders here, and the emptied entries
						// would read as a sun in full view.
						if (drawn != taken) {
							++Engine::At<std::uint32_t>(entry, 0x10);
							Engine::At<bool>(accumulator, kAnyPending) = true;
						}
						return;
					}
				}
				if (visibility > 0.0f || count != 0) {
					best = (std::max)(best, visibility);
					lowest = (std::min)(lowest, count);
				}
			}
			Engine::At<float>(accumulator, kVisibility) = lowest < 10 ? 1.0f : best;
			Engine::At<bool>(accumulator, kAnyPending) = false;
			Engine::At<std::uint32_t>(accumulator, kLowestCount) = lowest;
			for (std::uint32_t i = 0; i < 3; ++i)
				Engine::At<std::uint64_t>(accumulator + kEntries + i * kEntryStride, 0x8) = 0;
		}

		void CaptureAnswers(Snapshot::Builder& a_builder)
		{
			if (a_builder.Built().kind != Snapshot::FrameKind::World)
				return;
			auto* sun = Engine::Global<std::byte*>(kSun);
			if (!sun)
				return;
			ApplyAnswers(sun);
			// Sun::SubmitOcclusionQuery takes the accumulator it submits to. The render side submits to the main one.
			if (Engine::At<RE::BSGeometry*>(sun, kQueryGeometry))
				Engine::At<RE::NiPointer<RE::BSShaderAccumulator>>(sun, kAccumulator) = RE::NiPointer<RE::BSShaderAccumulator>(
					Engine::Global<RE::BSShaderAccumulator*>(Engine::Address::kMainAccumulator));
		}
	}

	RE::BSGeometry* SunQueryGeometryNow()
	{
		auto* sun = Engine::Global<std::byte*>(kSun);
		return sun ? Engine::At<RE::BSGeometry*>(sun, kQueryGeometry) : nullptr;
	}

	void InstallSunQuery()
	{
		Snapshot::RegisterCapture(&CaptureAnswers);
	}
}
