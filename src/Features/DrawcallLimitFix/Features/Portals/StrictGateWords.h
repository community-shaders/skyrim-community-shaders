#pragma once

#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace DCLF::Portals
{
	/**
	 * @brief The words the strict lights' gate test reads, on the GPU by PortalPrograms.hlsli's StrictGateRejects: the numbers of gates and
	 * contexts, each context's programs as a byte offset into the words, each gate's verdict per context, then the programs.
	 */
	inline constexpr std::uint32_t kGateHeaderWords = 2;
	constexpr std::size_t GateProgramsWord(std::uint32_t a_context) { return std::size_t(kGateHeaderWords) + a_context; }
	constexpr std::size_t GateVerdictWord(std::uint32_t a_contexts, std::uint32_t a_gate, std::uint32_t a_context)
	{
		return kGateHeaderWords + (std::size_t(a_gate) + 1) * a_contexts + a_context;
	}

	/** @brief a_verdict(gate, context) gives a gate's word (GateWord). */
	template <class Verdict>
	std::vector<std::uint32_t> EncodeStrictGates(std::uint32_t a_gates, std::span<const ContextHold> a_contexts, Verdict&& a_verdict)
	{
		const auto contexts = static_cast<std::uint32_t>(a_contexts.size());
		std::vector<std::uint32_t> words(GateVerdictWord(contexts, a_gates, 0));
		words[0] = a_gates;
		words[1] = contexts;
		for (std::uint32_t g = 0; g < a_gates; ++g)
			for (std::uint32_t c = 0; c < contexts; ++c)
				words[GateVerdictWord(contexts, g, c)] = a_verdict(g, *a_contexts[c]);
		for (std::uint32_t c = 0; c < contexts; ++c) {
			words[GateProgramsWord(c)] = static_cast<std::uint32_t>(words.size() * sizeof(std::uint32_t));
			words.insert(words.end(), a_contexts[c]->programs.begin(), a_contexts[c]->programs.end());
		}
		return words;
	}
}
