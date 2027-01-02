// shader-check: runs ShaderCheck over SPIR-V files, or over the shaders a game run left in the shader store. Prints one line per
// finding. Exit code 0 without errors, 1 with an error, 2 when a module could not be checked.
#include "ShaderCheck.h"

#include <ORGModuleServices/ShaderStore.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
	struct Module
	{
		std::string name;
		std::vector<std::uint32_t> words;
		std::vector<ShaderCheck::Finding> findings;
		std::string error;
	};

	int Usage()
	{
		std::fputs(
			"shader-check [-j N] <file.spv>...\n"
			"shader-check [-j N] --store <Data/ShaderCacheORG/v3>\n",
			stderr);
		return 2;
	}

	void Check(std::vector<Module>& a_modules, unsigned a_jobs)
	{
		std::atomic<std::size_t> next{ 0 };
		std::vector<std::jthread> workers;
		for (unsigned i = 0; i < a_jobs; ++i)
			workers.emplace_back([&] {
				for (std::size_t index; (index = next.fetch_add(1)) < a_modules.size();) {
					auto& module = a_modules[index];
					module.findings = ShaderCheck::Check(module.words, module.error);
				}
			});
	}
}

int main(int a_count, char** a_arguments)
{
	std::vector<std::string> files;
	std::string store;
	unsigned jobs = 1;
	for (int i = 1; i < a_count; ++i) {
		const std::string argument = a_arguments[i];
		const auto value = [&]() -> std::string { return i + 1 < a_count ? a_arguments[++i] : ""; };
		if (argument == "-j")
			jobs = std::max(1, std::atoi(value().c_str()));
		else if (argument == "--store")
			store = value();
		else if (argument.starts_with("-"))
			return Usage();
		else
			files.push_back(argument);
	}
	if (files.empty() == store.empty())
		return Usage();

	std::vector<Module> modules;
	bool unreadable = false;
	for (const auto& file : files) {
		std::ifstream stream(file, std::ios::binary);
		const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
		Module module{ file };
		module.words.resize(bytes.size() / 4);
		std::memcpy(module.words.data(), bytes.data(), module.words.size() * 4);
		modules.push_back(std::move(module));
	}
	if (!store.empty()) {
		org::services::ShaderStoreOptions storeOptions;
		storeOptions.sourceRoot = ".";
		storeOptions.cacheDirectory = store;
		storeOptions.readOnly = true;
		const org::services::ShaderStore opened(std::move(storeOptions));
		opened.ForEachArtifact([&](const org::services::ShaderStoreHash& a_key, std::uint8_t a_format, std::span<const std::byte> a_binary) {
			// ShaderBinaryFormat::Spirv.
			if (a_format != 1)
				return;
			Module module{ a_key.ToHex() };
			module.words.resize(a_binary.size() / 4);
			std::memcpy(module.words.data(), a_binary.data(), module.words.size() * 4);
			modules.push_back(std::move(module));
		});
		if (modules.empty()) {
			std::fprintf(stderr, "no SPIR-V artifacts in %s\n", store.c_str());
			return 2;
		}
	}

	Check(modules, jobs);

	std::size_t errors = 0, warnings = 0;
	for (const auto& module : modules) {
		if (!module.error.empty()) {
			unreadable = true;
			std::printf("%s: not checked: %s\n", module.name.c_str(), module.error.c_str());
		}
		for (const auto& finding : module.findings) {
			std::string place = module.name;
			if (finding.line)
				place += " " + finding.file + "(" + std::to_string(finding.line) + ")";
			std::string use = finding.useLine ? " (used at " + finding.useFile + "(" + std::to_string(finding.useLine) + "))" : "";
			std::printf("%s: %s %s %s %s: %s%s\n", place.c_str(), ShaderCheck::Name(finding.level).data(), ShaderCheck::Name(finding.hazard).data(),
				finding.stage.c_str(), finding.entryPoint.c_str(), finding.message.c_str(), use.c_str());
			++(finding.level == ShaderCheck::Level::Error ? errors : warnings);
		}
	}
	std::printf("%zu modules: %zu errors, %zu warnings\n", modules.size(), errors, warnings);
	return unreadable ? 2 : errors ? 1 :
	                                 0;
}
