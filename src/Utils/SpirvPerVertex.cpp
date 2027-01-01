#include "Utils/SpirvPerVertex.h"

#include <algorithm>
#include <unordered_set>

namespace Util::Spirv
{
	namespace
	{
		constexpr uint32_t kHeaderWords = 5;

		// The opcodes and decorations this file reads, from the SPIR-V specification.
		constexpr uint32_t OpFunction = 54;
		constexpr uint32_t OpDecorate = 71;
		constexpr uint32_t kDecorationFlat = 14;
		constexpr uint32_t kDecorationPerVertex = 5285;
	}

	std::vector<uint32_t> PerVertexWithoutFlat(std::span<const uint32_t> a_module)
	{
		// Calls a_visit with each instruction before the functions, and returns the rest.
		const auto walk = [&](auto&& a_visit) {
			size_t i = kHeaderWords;
			while (i < a_module.size()) {
				const uint32_t length = a_module[i] >> 16;
				if (!length || i + length > a_module.size() || (a_module[i] & 0xffff) == OpFunction)
					break;
				a_visit(a_module.subspan(i, length));
				i += length;
			}
			return a_module.subspan(std::min(i, a_module.size()));
		};
		const auto decorates = [](std::span<const uint32_t> a_instruction, uint32_t a_decoration) {
			return (a_instruction[0] & 0xffff) == OpDecorate && a_instruction.size() >= 3 && a_instruction[2] == a_decoration;
		};
		std::unordered_set<uint32_t> perVertex;
		walk([&](std::span<const uint32_t> a_instruction) {
			if (decorates(a_instruction, kDecorationPerVertex))
				perVertex.insert(a_instruction[1]);
		});
		std::vector<uint32_t> result(a_module.begin(), a_module.begin() + std::min<size_t>(kHeaderWords, a_module.size()));
		result.reserve(a_module.size());
		const auto rest = walk([&](std::span<const uint32_t> a_instruction) {
			if (!decorates(a_instruction, kDecorationFlat) || !perVertex.contains(a_instruction[1]))
				result.insert(result.end(), a_instruction.begin(), a_instruction.end());
		});
		result.insert(result.end(), rest.begin(), rest.end());
		return result;
	}
}
