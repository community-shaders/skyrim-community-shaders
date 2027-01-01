// Standard library only: tools/pulled-source builds it, so CI compiles what the game does.
#include "SceneRenderer/Gpu/Pipelines/PulledSource.h"

#include <cctype>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>

namespace SceneRenderer::PulledSource
{
	namespace
	{
		// A block's row and its stage's place in it (DCLFObjects.hlsli).
		struct PulledBlock
		{
			const char* row = nullptr;
			const char* offset = nullptr;
		};

		PulledBlock PulledBlockOf(const std::string& a_name)
		{
			return a_name == "PerMaterial" ? PulledBlock{ "DCLFMaterialRowAddress", "kDCLFMaterialBlock" } : PulledBlock{ "DCLFPipelineRowAddress", "kDCLFEmptyBlock" };
		}

		const char* PulledRowLoad(const std::string& a_type)
		{
			return a_type == "float4"   ? "DCLFRowFloat4" :
			       a_type == "float3"   ? "DCLFRowFloat3" :
			       a_type == "float2"   ? "DCLFRowFloat2" :
			       a_type == "float"    ? "DCLFRowFloat" :
			       a_type == "uint"     ? "DCLFRowUint" :
			       a_type == "int"      ? "(int)DCLFRowUint" :
			       a_type == "float3x3" ? "DCLFRowFloat3x3" :
			       a_type == "float3x4" ? "DCLFRowFloat3x4" :
			                              "DCLFRowFloat4x4";
		}

		struct PulledRewrite
		{
			std::ostringstream out;
			std::string blockName;
			PulledBlock block{};
			bool inBlock = false, opened = false;
			std::ostringstream assignments;  // the block's DCLFPer<Block>Statics body, with its #if lines
			std::uint32_t textures = 0, samplers = 0, members = 0, lazy = 0;
			const Options* options = nullptr;
		};

		bool MaterialTexture(const Options& a_options, std::size_t a_register)
		{
			return a_register < a_options.materialTexture.size() && a_options.materialTexture[a_register];
		}

		// A block member becomes a static assigned from the row, or a macro. False when the rows cannot hold it.
		bool PulledMember(const std::smatch& a_match, PulledRewrite& a_rewrite)
		{
			auto& out = a_rewrite.out;
			auto& assignments = a_rewrite.assignments;
			const auto& block = a_rewrite.block;
			const std::string type = a_match[3].str(), name = a_match[4].str();
			const bool matrix = type.find('x') != std::string::npos;
			// A column-major matrix's registers are its columns, so it is the transpose of the rows. No arrays of matrices.
			if (matrix && a_match[5].matched)
				return false;
			const bool columns = matrix && !a_match[2].matched;
			if (columns && type != "float4x4" && type != "float3x3")
				return false;  // the transpose of a non-square load has another type
			const std::uint32_t component = a_match[7].matched ? static_cast<std::uint32_t>(std::string("xyzw").find(a_match[7].str()[0])) : 0u;
			const std::uint32_t offset = static_cast<std::uint32_t>(std::stoul(a_match[6].str())) * 16 + component * 4;
			const auto source = [&](std::uint32_t a_offset) {
				const auto load = std::format("{}({}, {} + {})", PulledRowLoad(type), block.row, block.offset, a_offset);
				return columns ? "transpose(" + load + ")" : load;
			};
			// Loaded where it is read: statics loaded at entry hold registers for the whole stage, and a large block like Landscape's spills.
			if (!a_match[5].matched && !a_rewrite.options->eager->contains(name)) {
				out << a_match[1].str() << "#define " << name << " (" << source(offset) << ")" << a_match[8].str() << "\n";
				++a_rewrite.members;
				++a_rewrite.lazy;
				return true;
			}
			out << a_match[1].str() << "static " << a_match[2].str() << type << " " << name << (a_match[5].matched ? "[" + a_match[5].str() + "]" : std::string{}) << ";" << a_match[8].str()
			    << "\n";
			if (a_match[5].matched) {
				const auto count = static_cast<std::uint32_t>(std::stoul(a_match[5].str()));
				for (std::uint32_t e = 0; e < count; ++e)
					assignments << "\t" << name << "[" << e << "] = " << source(offset + 16 * e) << ";\n";
			} else {
				assignments << "\t" << name << " = " << source(offset) << ";\n";
			}
			++a_rewrite.members;
			return true;
		}

		// False when it is not a line it knows.
		bool PulledBlockLine(const std::string& a_line, PulledRewrite& a_rewrite)
		{
			static const std::regex member(
				R"(^(\s*)(row_major\s+)?(float|float2|float3|float4|uint|int|float3x3|float3x4|float4x4)\s+(\w+)\s*(?:\[\s*(\d+)\s*\])?\s*:\s*packoffset\(\s*c(\d+)(?:\.([xyzw]))?\s*\)\s*;(.*)$)");
			auto& out = a_rewrite.out;
			std::smatch m;
			const auto first = a_line.find_first_not_of(" \t");
			const std::string trimmed = first == std::string::npos ? std::string{} : a_line.substr(first);
			if (!a_rewrite.opened && trimmed == "{") {
				a_rewrite.opened = true;
				out << "\n";
			} else if (trimmed.rfind("};", 0) == 0 || trimmed == "}") {  // Effect.hlsl closes a block without the semicolon
				a_rewrite.inBlock = false;
				out << "void DCLF" << a_rewrite.blockName << "Statics()\n{\n"
				    << a_rewrite.assignments.str() << "}\n";
			} else if (trimmed.empty() || trimmed[0] == '#' || trimmed.rfind("//", 0) == 0) {
				out << a_line << "\n";
				if (!trimmed.empty() && trimmed[0] == '#')
					a_rewrite.assignments << a_line << "\n";
			} else if (std::regex_match(a_line, m, member)) {
				return PulledMember(m, a_rewrite);
			} else {
				return false;
			}
			return true;
		}

		// A material texture becomes a function reading at the row's index, behind a macro of its name. A wave can hold lanes of several draws of
		// one indirect call, so the index goes through DCLF_ROW_INDEX (DCLFObjects.hlsli).
		void PulledTexture(const std::smatch& a_match, PulledRewrite& a_rewrite)
		{
			const std::string type = a_match[2].str(), name = a_match[3].str(), slot = a_match[4].str();
			const std::string index = std::stoul(slot) == a_rewrite.options->shadowMaskSlot ? std::string("DCLFPipelineTextureIndex()") : "DCLFMaterialTextureIndex(" + slot + ")";
			a_rewrite.out << a_match[1].str() << type << " DCLFRow_" << name << "() { " << type << " r = ResourceDescriptorHeap[DCLF_ROW_INDEX(" << index << ")]; return r; }\n#define " << name
			              << " DCLFRow_" << name << "()" << a_match[5].str() << "\n";
			++a_rewrite.textures;
		}

		// As PulledTexture, for the row's samplers.
		void PulledSampler(const std::smatch& a_match, PulledRewrite& a_rewrite)
		{
			const std::string type = a_match[2].str(), name = a_match[3].str(), slot = a_match[4].str();
			const std::string index = std::stoul(slot) == a_rewrite.options->shadowMaskSlot ? std::string("DCLFPipelineSamplerIndex()") : "DCLFMaterialSamplerIndex(" + slot + ")";
			a_rewrite.out << a_match[1].str() << type << " DCLFRow_" << name << "() { " << type << " r = SamplerDescriptorHeap[DCLF_ROW_INDEX(" << index << ")]; return r; }\n#define " << name
			              << " DCLFRow_" << name << "()" << a_match[5].str() << "\n";
			// The foliage's lighting samples some textures with the mip bias in the sampler (Lighting.hlsl, LIGHTING_SAMPLE_MIP).
			if (type == "SamplerState")
				a_rewrite.out << "#if defined(DCLF_FOLIAGE_LIGHT)\nSamplerState DCLFBiased_DCLFRow_" << name << "() { SamplerState r = SamplerDescriptorHeap[DCLF_ROW_INDEX(FoliageBiasedSampler("
				              << index << "))]; return r; }\n#endif\n";
			++a_rewrite.samplers;
		}

		// A pulled draw binds nothing at the registers the rows hold.
		bool DeclaresRowRegister(const std::string& a_line, const Options& a_options)
		{
			static const std::regex declared(R"(\bregister\s*\(\s*([tsb])(\d{1,4})\b)");
			const std::string code = a_line.substr(0, a_line.find("//"));
			for (std::sregex_iterator it(code.begin(), code.end(), declared), end; it != end; ++it) {
				const char kind = (*it)[1].str()[0];
				const auto slot = std::stoul((*it)[2].str());
				if (kind == 't' ? MaterialTexture(a_options, slot) || slot == a_options.shadowMaskSlot :
					kind == 's' ? slot < a_options.samplerSlots :
								  slot <= 2 || slot == 4)  // DrawPipelinesImpl.h, CheckPulledBindings
					return true;
			}
			return false;
		}
	}

	std::unordered_set<std::string> EagerRowNames(const std::vector<std::filesystem::path>& a_files)
	{
		const auto names = [&] {
			std::unordered_set<std::string> out;
			const auto word = [](char a_c) { return std::isalnum(static_cast<unsigned char>(a_c)) || a_c == '_'; };
			for (const auto& path : a_files) {
				std::ifstream file(path, std::ios::binary);
				const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
				for (std::size_t i = 0; i < text.size(); ++i) {
					if (text[i] == '.' && i + 1 < text.size() && (std::isalpha(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '_')) {
						std::size_t end = i + 1;
						while (end < text.size() && word(text[end]))
							++end;
						out.emplace(text.substr(i + 1, end - i - 1));
					} else if (text[i] == '=' && (i + 1 >= text.size() || text[i + 1] != '=') && i > 0 && text[i - 1] != '=' && text[i - 1] != '!' &&
							   text[i - 1] != '<' && text[i - 1] != '>') {
						std::size_t end = i;
						if (std::strchr("+-*/|&^%", text[end - 1]))
							--end;
						while (end > 0 && std::isspace(static_cast<unsigned char>(text[end - 1])))
							--end;
						if (end > 0 && text[end - 1] == ']') {  // an element's write
							while (end > 0 && text[end - 1] != '[')
								--end;
							if (end > 0)
								--end;
						}
						std::size_t begin = end;
						while (begin > 0 && word(text[begin - 1]))
							--begin;
						if (begin < end)
							out.emplace(text.substr(begin, end - begin));
					}
				}
			}
			return out;
		}();
		return names;
	}

	/**
	 * @brief Rewrites a shader for a pulled build: its row inputs are read from the rows the draw's sequence names. A plain draw call binds
	 * once for draws of many pipeline slots, so nothing it binds may come from a row.
	 * Works line by line, so each replacement stays in its #if branch. A row block's line or register it does not know is an error.
	 */
	Result Rewrite(std::string_view a_source, const Options& a_options)
	{
		const std::string text(a_source);
		static const std::regex texture(R"(^(\s*)((?:Texture2D|TextureCube|Texture2DArray|Texture3D)(?:\s*<[^>]*>)?)\s+(\w+)\s*:\s*register\(\s*t(\d+)\s*\)\s*;(.*)$)");
		static const std::regex sampler(R"(^(\s*)(SamplerState|SamplerComparisonState)\s+(\w+)\s*:\s*register\(\s*s(\d+)\s*\)\s*;(.*)$)");
		static const std::regex cbuffer(R"(^\s*cbuffer\s+(PerTechnique|PerMaterial|PerGeometry)\s*:\s*register\(\s*b([012])\s*\).*$)");
		// Lighting's declarations, which its menu build reads another way.
		static const std::regex lighting(R"(^(\s*)LIGHTING_(SRV|SAMPLER)\((.+), (\w+), (\d+)\)(.*)$)");
		std::istringstream in(text);
		PulledRewrite rewrite;
		rewrite.options = &a_options;
		auto& out = rewrite.out;
		std::string line;
		auto fail = [&](const std::string& a_line) {
			Result failed;
			failed.error = std::format("{} block, not understood: {}", rewrite.blockName, a_line);
			return failed;
		};
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			std::smatch m;
			if (rewrite.inBlock) {
				if (!PulledBlockLine(line, rewrite))
					return fail(line);
				continue;
			}
			if (std::regex_match(line, m, lighting))
				line = std::format("{}{} {} : register({}{});{}", m[1].str(), m[3].str(), m[4].str(), m[2].str() == "SRV" ? "t" : "s", m[5].str(), m[6].str());
			if (std::regex_match(line, m, cbuffer)) {
				rewrite.inBlock = true;
				rewrite.opened = false;
				rewrite.blockName = m[1].str();
				rewrite.block = PulledBlockOf(rewrite.blockName);
				rewrite.assignments.str({});
				out << "// " << rewrite.blockName << ": the draw's " << (rewrite.blockName == "PerMaterial" ? "material" : "pipeline") << " row's (DCLF_PULLED)\n";
			} else if (std::regex_match(line, m, texture) &&
					   (MaterialTexture(a_options, std::stoul(m[4].str())) || std::stoul(m[4].str()) == a_options.shadowMaskSlot)) {
				PulledTexture(m, rewrite);
			} else if (std::regex_match(line, m, sampler) && std::stoul(m[4].str()) < a_options.samplerSlots) {  // s0-s15
				PulledSampler(m, rewrite);
			} else if (DeclaresRowRegister(line, a_options)) {
				Result failed;
				failed.error = std::format("a declaration of the draw's rows, not understood: {}", line);
				return failed;
			} else {
				out << line << "\n";
			}
		}
		if (rewrite.inBlock)
			return fail("the file ends inside it");
		Result result;
		result.source = out.str();
		result.textures = rewrite.textures;
		result.samplers = rewrite.samplers;
		result.members = rewrite.members;
		result.lazy = rewrite.lazy;
		return result;
	}
}
