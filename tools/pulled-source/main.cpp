// Writes the pulled builds' form of shader files, as the game makes it before it compiles them.
//   pulled-source <shader folder> <output folder> <file>...
// Exit code 0 when every file was rewritten.
#include "SceneRenderer/Gpu/Pipelines/PulledSource.h"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>

namespace
{
	int Run(const std::filesystem::path& a_shaders, const std::filesystem::path& a_output, const std::vector<std::string>& a_files)
	{
		std::vector<std::filesystem::path> sources;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(a_shaders))
			if (entry.is_regular_file() && (entry.path().extension() == ".hlsl" || entry.path().extension() == ".hlsli"))
				sources.push_back(entry.path());
		const auto eager = SceneRenderer::PulledSource::EagerRowNames(sources);

		// The game's inputs (ShaderPrograms.cpp, PulledOptions): the engine's texture registers but the shadow mask's, and the features'
		// material textures.
		using namespace SceneRenderer::PulledSource;
		Options options;
		options.eager = &eager;
		for (std::size_t r = 0; r < kEngineTextures; ++r)
			options.materialTexture[r] = r != options.shadowMaskSlot;
		for (std::size_t r = 0; r < kFeatureTextures; ++r)
			options.materialTexture[kFirstFeatureTexture + r] = true;

		int failed = 0;
		for (const auto& name : a_files) {
			std::ifstream file(a_shaders / name, std::ios::binary);
			if (!file) {
				std::fprintf(stderr, "%s: cannot be read\n", name.c_str());
				++failed;
				continue;
			}
			const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
			const auto result = SceneRenderer::PulledSource::Rewrite(text, options);
			if (!result.error.empty()) {
				std::fprintf(stderr, "%s: %s\n", name.c_str(), result.error.c_str());
				++failed;
				continue;
			}
			const auto path = a_output / name;
			std::filesystem::create_directories(path.parent_path());
			std::ofstream out(path, std::ios::binary);
			out.write(result.source.data(), static_cast<std::streamsize>(result.source.size()));
			out.close();
			if (!out) {
				std::fprintf(stderr, "%s: cannot be written\n", path.string().c_str());
				++failed;
				continue;
			}
			std::printf("%s: %u textures, %u samplers and %u block members read from the draw's rows\n", name.c_str(), result.textures, result.samplers, result.members);
		}
		return failed ? 1 : 0;
	}
}

int main(int a_count, char** a_arguments)
{
	if (a_count < 4) {
		std::fprintf(stderr, "usage: pulled-source <shader folder> <output folder> <file>...\n");
		return 2;
	}
	try {
		return Run(a_arguments[1], a_arguments[2], { a_arguments + 3, a_arguments + a_count });
	} catch (const std::exception& e) {
		std::fprintf(stderr, "pulled-source: %s\n", e.what());
		return 1;
	}
}
