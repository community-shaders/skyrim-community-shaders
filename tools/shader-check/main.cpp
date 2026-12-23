// shader-check: runs ShaderCheck over SPIR-V files, or over the shaders a game run left in the shader store. Prints one line per
// finding. Exit code 0 without errors, 1 with an error, 2 when a module could not be checked.
#include "ShaderCheck.h"

#include <ORGModuleServices/ShaderStore.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace
{
	struct Module
	{
		std::string name;
		std::vector<std::uint32_t> words;
		std::vector<ShaderCheck::Finding> findings;
		std::string error;
		double milliseconds = 0.0;
	};

	int Usage()
	{
		std::fputs(
			"shader-check [--related] [--times] [-j N] <file.spv>...\n"
			"shader-check [--related] [--times] [-j N] --store <Data/ShaderCacheORG/v3> [--keys <file>] [--extract <folder>]\n"
			"  --related  also the forms close to a failing one\n"
			"  --times    each module's check time and size\n"
			"  --keys     only the store's artifacts named in the file, one 32-digit key per line\n"
			"  --extract  writes the modules with a finding there, as <key>.spv\n",
			stderr);
		return 2;
	}

	void Check(std::vector<Module>& a_modules, const ShaderCheck::Options& a_options, unsigned a_jobs)
	{
		std::atomic<std::size_t> next{ 0 };
		std::vector<std::jthread> workers;
		for (unsigned i = 0; i < a_jobs; ++i)
			workers.emplace_back([&] {
				for (std::size_t index; (index = next.fetch_add(1)) < a_modules.size();) {
					auto& module = a_modules[index];
					const auto start = std::chrono::steady_clock::now();
					module.findings = ShaderCheck::Check(module.words, a_options, module.error);
					module.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				}
			});
	}
}

int main(int a_count, char** a_arguments)
{
	std::vector<std::string> files;
	std::string store, keys, extract;
	ShaderCheck::Options options;
	bool times = false;
	unsigned jobs = 1;
	for (int i = 1; i < a_count; ++i) {
		const std::string argument = a_arguments[i];
		const auto value = [&]() -> std::string { return i + 1 < a_count ? a_arguments[++i] : ""; };
		if (argument == "--related")
			options.related = true;
		else if (argument == "--times")
			times = true;
		else if (argument == "-j")
			jobs = std::max(1, std::atoi(value().c_str()));
		else if (argument == "--store")
			store = value();
		else if (argument == "--keys")
			keys = value();
		else if (argument == "--extract")
			extract = value();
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
		std::unordered_set<std::string> wanted;
		if (!keys.empty()) {
			std::ifstream stream(keys);
			for (std::string line; std::getline(stream, line);)
				wanted.insert(line.substr(0, 32));
		}
		org::services::ShaderStoreOptions storeOptions;
		storeOptions.sourceRoot = ".";
		storeOptions.cacheDirectory = store;
		storeOptions.readOnly = true;
		const org::services::ShaderStore opened(std::move(storeOptions));
		opened.ForEachArtifact([&](const org::services::ShaderStoreHash& a_key, std::uint8_t a_format, std::span<const std::byte> a_binary) {
			auto name = a_key.ToHex();
			// ShaderBinaryFormat::Spirv.
			if (a_format != 1 || (!keys.empty() && !wanted.contains(name)))
				return;
			Module module{ std::move(name) };
			module.words.resize(a_binary.size() / 4);
			std::memcpy(module.words.data(), a_binary.data(), module.words.size() * 4);
			modules.push_back(std::move(module));
		});
		if (modules.empty()) {
			std::fprintf(stderr, "no SPIR-V artifacts in %s\n", store.c_str());
			return 2;
		}
	}

	Check(modules, options, jobs);

	std::size_t errors = 0, warnings = 0, related = 0, allowed = 0;
	double total = 0.0, longest = 0.0;
	for (const auto& module : modules) {
		total += module.milliseconds;
		longest = std::max(longest, module.milliseconds);
		if (times)
			std::printf("time %s %.3f ms %zu bytes\n", module.name.c_str(), module.milliseconds, module.words.size() * 4);
		if (!module.error.empty()) {
			unreadable = true;
			std::printf("%s: not checked: %s\n", module.name.c_str(), module.error.c_str());
		}
		for (const auto& finding : module.findings) {
			const auto level = ShaderCheck::Name(finding.level), hazard = ShaderCheck::Name(finding.hazard);
			std::string place = module.name;
			if (finding.line)
				place += " " + finding.file + "(" + std::to_string(finding.line) + ")";
			std::string use = finding.useLine ? " (used at " + finding.useFile + "(" + std::to_string(finding.useLine) + "))" : "";
			std::printf("%s: %s %.*s %s %s: %s%s\n", place.c_str(), finding.allowed.empty() ? std::string(level).c_str() : "allowed", int(hazard.size()), hazard.data(),
				finding.stage.c_str(), finding.entryPoint.c_str(), finding.allowed.empty() ? finding.message.c_str() : finding.allowed.c_str(), use.c_str());
			if (!finding.allowed.empty())
				++allowed;
			else
				++(finding.level == ShaderCheck::Level::Error ? errors : finding.level == ShaderCheck::Level::Warning ? warnings :
																														related);
		}
		if (!extract.empty() && !module.findings.empty()) {
			std::ofstream stream(extract + "/" + module.name + ".spv", std::ios::binary);
			stream.write(reinterpret_cast<const char*>(module.words.data()), std::streamsize(module.words.size() * 4));
		}
	}
	std::printf("%zu modules: %zu errors, %zu warnings, %zu related, %zu allowed. Check time %.1f ms, longest %.1f ms\n", modules.size(), errors, warnings, related, allowed, total, longest);
	return unreadable ? 2 : errors ? 1 :
	                                 0;
}
