#include "Utils/SpirvPlacement.h"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <unordered_map>

namespace Util::Spirv
{
	namespace
	{
		constexpr uint32_t kHeaderWords = 5;

		// The opcodes, storage classes and decorations this file reads, from the SPIR-V specification.
		constexpr uint32_t OpFunction = 54;
		constexpr uint32_t OpVariable = 59;
		constexpr uint32_t OpDecorate = 71;
		constexpr uint32_t kStorageInput = 1;
		constexpr uint32_t kDecorationFlat = 14;
		constexpr uint32_t kDecorationLocation = 30;
		constexpr uint32_t kDecorationComponent = 31;

		std::string Upper(std::string a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
			return a_text;
		}

		/** @brief The storage class of each of a module's global variables, by id. */
		std::unordered_map<uint32_t, uint32_t> StorageOfVariables(std::span<const uint32_t> a_module)
		{
			std::unordered_map<uint32_t, uint32_t> storage;
			for (size_t i = kHeaderWords; i < a_module.size();) {
				const uint32_t length = a_module[i] >> 16;
				const uint32_t op = a_module[i] & 0xffff;
				if (!length || i + length > a_module.size() || op == OpFunction)
					break;
				if (op == OpVariable && length >= 4)
					storage[a_module[i + 2]] = a_module[i + 3];
				i += length;
			}
			return storage;
		}
	}

	std::vector<IoPlacement> PlaceLikeFxc(std::span<const IoVariable> a_variables, bool a_packs)
	{
		struct Register
		{
			uint32_t used = 0;
			uint32_t mode = 0;
		};
		constexpr uint32_t kFlat = kDecorationFlat;

		std::vector<IoPlacement> placements;
		placements.reserve(a_variables.size());
		std::vector<Register> registers;
		for (const auto& variable : a_variables) {
			const auto name = Upper(variable.semantic);
			if (name == "SV_DEPTH" || name == "SV_COVERAGE" || name == "SV_DEPTHGREATEREQUAL" || name == "SV_DEPTHLESSEQUAL") {
				placements.push_back({ kNoLocation, 0 });
				continue;
			}
			if (name == "SV_TARGET") {
				placements.push_back({ variable.semanticIndex, 0 });
				continue;
			}
			const uint32_t mode = variable.type == ComponentType::Float ? variable.interpolation : kFlat;
			const bool system = variable.builtIn || name.starts_with("SV_");
			if (a_packs && variable.registers == 1 && !system) {
				const auto fits = std::ranges::find_if(registers, [&](const Register& a_register) { return a_register.mode == mode && a_register.used + variable.components <= 4; });
				if (fits != registers.end()) {
					placements.push_back({ static_cast<uint32_t>(fits - registers.begin()), fits->used });
					fits->used += variable.components;
					continue;
				}
			}
			placements.push_back({ static_cast<uint32_t>(registers.size()), 0 });
			for (uint32_t r = 0; r < variable.registers; ++r)
				registers.push_back({ variable.registers > 1 || system ? 4 : variable.components, mode });
		}
		return placements;
	}

	std::vector<uint32_t> PlaceVariables(std::span<const uint32_t> a_module, const org::services::ShaderReflection& a_interface, std::span<const IoPlacement> a_inputs,
		std::span<const IoPlacement> a_outputs)
	{
		// Interface locations to placements, per direction. A built-in has no location, so it has no entry.
		auto placementsByLocation = [](std::span<const IoVariable> a_variables, std::span<const IoPlacement> a_placements) {
			std::unordered_map<uint32_t, IoPlacement> map;
			for (size_t i = 0; i < a_variables.size(); ++i)
				if (a_variables[i].location != kNoLocation)
					map[a_variables[i].location] = a_placements[i];
			return map;
		};
		const auto inputs = placementsByLocation(a_interface.stageInputs, a_inputs);
		const auto outputs = placementsByLocation(a_interface.stageOutputs, a_outputs);
		const auto storageOf = StorageOfVariables(a_module);

		std::vector<uint32_t> result(a_module.begin(), a_module.begin() + kHeaderWords);
		result.reserve(a_module.size() + 32);
		for (size_t i = kHeaderWords; i < a_module.size();) {
			const uint32_t length = a_module[i] >> 16;
			if (!length || i + length > a_module.size())
				break;
			const auto instruction = a_module.subspan(i, length);
			i += length;
			if ((instruction[0] & 0xffff) == OpDecorate && instruction[2] == kDecorationLocation) {
				const auto storage = storageOf.find(instruction[1]);
				const auto& map = storage != storageOf.end() && storage->second == kStorageInput ? inputs : outputs;
				if (const auto placement = map.find(instruction[3]); placement != map.end() && placement->second.reg != kNoLocation) {
					result.insert(result.end(), { instruction[0], instruction[1], kDecorationLocation, placement->second.reg });
					if (placement->second.component)
						result.insert(result.end(), { (4u << 16) | OpDecorate, instruction[1], kDecorationComponent, placement->second.component });
					continue;
				}
			}
			result.insert(result.end(), instruction.begin(), instruction.end());
		}
		return result;
	}
}
