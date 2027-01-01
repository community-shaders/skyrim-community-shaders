#include "Utils/CompiledShaders.h"

#include <ORGModuleServices/ShaderStore.h>

#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/SharedShaderStore.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace Util::CompiledShaders
{
	namespace
	{
		constexpr std::size_t kMostLogged = 200;    // A changed shader file can compile thousands: the rest are only in the file.
		constexpr std::size_t kMostListed = 20000;  // Shader edits over many sessions must not grow the file without end.

		std::filesystem::path ListPath() { return ShaderStoreFolder() / L"compiled-shaders.txt"; }

		/** @brief The path below the Shaders folder, so the list holds no folder names of the player's. */
		std::string SourceName(std::string a_source)
		{
			std::ranges::replace(a_source, '\\', '/');
			constexpr std::string_view folder = "shaders/";
			const auto found = std::ranges::search(a_source, folder, [](char a_left, char a_right) { return std::tolower(static_cast<unsigned char>(a_left)) == a_right; });
			if (!found.empty())
				return std::string(found.end(), a_source.end());
			return a_source.substr(a_source.rfind('/') + 1);
		}

		/** @brief One line of the list: format, file, entry point, target and defines, with tabs between them. */
		std::string LineOf(const org::services::ShaderCompileRequest& a_request)
		{
			std::string line = a_request.format == org::services::ShaderBinaryFormat::Spirv ? "spirv" : "dxil";
			line += '\t' + SourceName(a_request.sourceName) + '\t' + WStringToString(a_request.entryPoint) + '\t' + WStringToString(a_request.target) + '\t';
			for (bool first = true; const auto& define : a_request.defines) {
				if (!std::exchange(first, false))
					line += ' ';
				line += WStringToString(define.name);
				if (!define.value.empty())
					line += '=' + WStringToString(define.value);
			}
			std::erase_if(line, [](char a_char) { return a_char == '\n' || a_char == '\r'; });
			return line;
		}

		/** @brief The list on disk and in memory. Compile threads add to it. */
		class List
		{
		public:
			explicit List(bool a_saves) : saves(a_saves)
			{
				if (!saves)
					return;
				// A list of another version says nothing about what this package lacks.
				const auto version = "# compiled shaders of " + Plugin::VERSION.string() + ' ' + std::string(Plugin::BUILD_DESCRIBE);
				std::string line;
				if (std::ifstream in(ListPath()); in && std::getline(in, line) && line == version)
					while (std::getline(in, line))
						known.insert(line);
				else
					std::ofstream(ListPath(), std::ios::trunc) << version << '\n';
			}

			void Add(const org::services::ShaderCompileRequest& a_request)
			{
				auto line = LineOf(a_request);
				std::lock_guard lock(mutex);
				if (known.size() >= kMostListed || !known.insert(line).second)
					return;
				if (saves)
					std::ofstream(ListPath(), std::ios::app) << line << '\n';
				if (++logged > kMostLogged)
					return;
				std::ranges::replace(line, '\t', ' ');
				logger::info("Shader compiled, not in the package: {}", line);
				if (logged == kMostLogged)
					logger::info("More compiled shaders are listed in {} only", PathHelpers::ToUtf8(ListPath()));
			}

		private:
			std::mutex mutex;
			std::unordered_set<std::string> known;
			std::size_t logged = 0;
			const bool saves;
		};
	}

	org::services::ShaderCompiler::Inspector Inspect(org::services::ShaderCompiler::Inspector a_next)
	{
		const auto store = SharedShaderStore();
		if (!store->IndexInfo().shippedVariants)
			return a_next;
		return [list = std::make_shared<List>(store->Persistent() && store->OwnsIndex()), next = std::move(a_next)](
				   const org::services::ShaderCompileRequest& a_request, const org::services::ShaderArtifact& a_artifact) {
			if (!a_artifact.fromCache && !a_request.debugInfo)
				list->Add(a_request);
			if (next)
				next(a_request, a_artifact);
		};
	}

	std::vector<std::filesystem::path> VariantLists()
	{
		std::vector<std::filesystem::path> lists;
		for (const auto name : { L"compiled-shaders.txt", L"dclf-pipelines-vulkan.txt", L"dclf-pipelines-d3d12.txt", L"engine-draw-programs.txt" }) {
			std::error_code error;
			if (auto path = ShaderStoreFolder() / name; std::filesystem::is_regular_file(path, error))
				lists.push_back(std::move(path));
		}
		return lists;
	}
}
