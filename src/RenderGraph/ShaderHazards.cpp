#include "RenderGraph/ShaderHazards.h"

#if defined(CS_SHADER_DEBUG_BUILD)

#	include <ORGModuleServices/ShaderCompiler.h>
#	include <ORGModuleServices/ShaderStore.h>
#	include <ShaderCheck.h>

#	include "I18n/I18n.h"
#	include "RenderGraph/Fatal.h"
#	include "ShaderCheckVersion.h"
#	include "Utils/SharedShaderStore.h"

#	include <charconv>
#	include <fstream>
#	include <intrin.h>
#	include <unordered_set>

namespace RenderGraph
{
	namespace
	{
		using org::services::ShaderArtifact;
		using org::services::ShaderBinaryFormat;
		using org::services::ShaderCompiler;
		using org::services::ShaderCompileRequest;
		using org::services::ShaderStoreHash;

		struct HashOfHash
		{
			std::size_t operator()(const ShaderStoreHash& a_hash) const noexcept { return static_cast<std::size_t>(a_hash.low); }
		};

		/**
		 * @brief The modules that earlier checks found nothing in. The set from the file never changes after the setup, so every compile
		 * thread reads it without a lock. This run's own go to the file, for the next start, and to a table of atomics: many variants
		 * compile to the same module.
		 */
		class CleanModules
		{
		public:
			CleanModules()
			{
				if (!Util::ShaderStoreSaves())
					return;
				// The name holds the checker's version, so another version's results are never read.
				const std::filesystem::path folder = std::filesystem::path(L"Data/ShaderCache") / Util::kShaderStoreDirName;
				const std::string prefix = "shader-check-", name = prefix + CS_SHADER_CHECK_VERSION ".txt";
				std::error_code ec;
				for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
					const auto other = it->path().filename().wstring();
					std::error_code removeError;
					if (other.starts_with(std::wstring(prefix.begin(), prefix.end())) && other != std::wstring(name.begin(), name.end()))
						std::filesystem::remove(it->path(), removeError);
				}
				std::ifstream stream(folder / name);
				for (std::string line; std::getline(stream, line);) {
					ShaderStoreHash hash;
					if (line.size() == 32 && Parse(std::string_view(line).substr(0, 16), hash.high) && Parse(std::string_view(line).substr(16), hash.low))
						known.insert(hash);
				}
				stream.close();
				file = ::CreateFileW((folder / name).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (file == INVALID_HANDLE_VALUE)
					logger::warn("[Shader check] The list of checked modules can't be written (error {}): the next start checks them again", ::GetLastError());
			}

			bool Contains(const ShaderStoreHash& a_hash) const
			{
				if (known.contains(a_hash))
					return true;
				for (std::size_t i = 0; i < kProbes; ++i)
					if (recent[(a_hash.low + i) % recent.size()].load(std::memory_order_relaxed) == a_hash.high)
						return true;
				return false;
			}
			std::size_t Size() const { return known.size(); }

			/** @brief One append per module: Windows puts each whole at the file's end, whichever thread or game instance writes it. */
			void Add(const ShaderStoreHash& a_hash)
			{
				// Without a free slot the module is only checked again when it comes back.
				for (std::size_t i = 0; i < kProbes; ++i) {
					std::uint64_t empty = 0;
					if (recent[(a_hash.low + i) % recent.size()].compare_exchange_strong(empty, a_hash.high, std::memory_order_relaxed) || empty == a_hash.high)
						break;
				}
				if (file == INVALID_HANDLE_VALUE)
					return;
				const std::string line = a_hash.ToHex() + "\n";
				DWORD written = 0;
				::WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
			}

		private:
			static bool Parse(std::string_view a_text, std::uint64_t& a_value)
			{
				const auto [end, error] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), a_value, 16);
				return error == std::errc{} && end == a_text.data() + a_text.size();
			}

			static constexpr std::size_t kProbes = 16;
			std::unordered_set<ShaderStoreHash, HashOfHash> known;
			std::array<std::atomic<std::uint64_t>, 32768> recent{};  // each the high half of a hash, near the slot its low half names
			HANDLE file = INVALID_HANDLE_VALUE;
		};

		std::vector<ShaderCheck::Finding> Check(const ShaderArtifact& a_artifact, std::string& a_error)
		{
			ShaderCheck::Options options;
			// A rewritten source has lost its comments, but its #line directives still name the file.
			options.readSource = [](const std::string& a_path) -> std::optional<std::string> {
				std::ifstream stream(a_path, std::ios::binary);
				if (!stream)
					return std::nullopt;
				return std::string(std::istreambuf_iterator<char>(stream), {});
			};
			return ShaderCheck::Check({ reinterpret_cast<const std::uint32_t*>(a_artifact.binary.data()), a_artifact.binary.size() / sizeof(std::uint32_t) }, options, a_error);
		}

		class HazardCheck
		{
		public:
			explicit HazardCheck(ShaderCompiler& a_compiler) :
				compiler(a_compiler)
			{
				logger::info("[Shader check] Checks every SPIR-V module for driver hazards; {} are known to be clean (checker {})", clean.Size(), CS_SHADER_CHECK_VERSION);
			}

			void Inspect(const ShaderCompileRequest& a_request, const ShaderArtifact& a_artifact)
			{
				// The rebuild with debug info below comes back here.
				thread_local bool naming = false;
				if (naming || a_artifact.format != ShaderBinaryFormat::Spirv)
					return;
				ULONG64 before = 0, after = 0;
				::QueryThreadCycleTime(::GetCurrentThread(), &before);
				const auto hash = org::services::HashShaderBytes(a_artifact.binary);
				const bool known = clean.Contains(hash);
				if (!known) {
					std::string error;
					auto findings = Check(a_artifact, error);
					if (!error.empty())
						Fatal("Shader check", std::format("{} could not be checked: {}", a_request.sourceName, error));
					if (findings.empty()) {
						clean.Add(hash);
					} else {
						// Lines and the annotations on them need debug info.
						if (!a_request.debugInfo) {
							naming = true;
							auto request = a_request;
							request.debugInfo = true;
							request.keepInMemory = false;
							const auto named = compiler.CompileHere(std::move(request));
							naming = false;
							auto namedFindings = named ? Check(named, error) : std::vector<ShaderCheck::Finding>{};
							// Fewer findings would hide one: then the module's own are reported, without lines.
							if (namedFindings.size() >= findings.size())
								findings = std::move(namedFindings);
						}
						Report(a_request, findings);
					}
				}
				::QueryThreadCycleTime(::GetCurrentThread(), &after);
				Count(known, after - before);
			}

		private:
			void Report(const ShaderCompileRequest& a_request, const std::vector<ShaderCheck::Finding>& a_findings) const
			{
				std::string fatal;
				for (const auto& finding : a_findings) {
					if (!finding.allowed.empty())
						continue;
					const auto text = std::format("{} (entry point {}, {}), {}: {}: {}", a_request.sourceName, finding.entryPoint, finding.stage,
						finding.line ? std::format("{}({})", finding.file, finding.line) : "line unknown", ShaderCheck::Name(finding.hazard), finding.message);
					if (finding.level != ShaderCheck::Level::Error) {
						logger::warn("[Shader check] {}", text);
						continue;
					}
					logger::error("[Shader check] {}", text);
					if (fatal.empty())
						fatal = text;
				}
				if (!fatal.empty())
					Fatal("Shader check", fatal,
						{ .what = T("ui.fatal.shader_hazard", "A shader contains code that is risky for a graphics driver's compiler. Only development builds check this."),
							.advice = T("ui.fatal.shader_hazard_advice", "Change the shader at the line below. docs/development/shader-rules.md shows safe forms, and how to allow a line with a reason.") });
			}

			void Count(bool a_known, std::uint64_t a_cycles)
			{
				const auto spent = cycles.fetch_add(a_cycles, std::memory_order_relaxed) + a_cycles;
				const auto remembered = knownCount.fetch_add(a_known, std::memory_order_relaxed) + a_known;
				const auto total = count.fetch_add(1, std::memory_order_relaxed) + 1;
				if (total % 250)
					return;
				// Thread cycle times count at the time stamp counter's rate.
				LARGE_INTEGER now, frequency;
				::QueryPerformanceCounter(&now);
				::QueryPerformanceFrequency(&frequency);
				const double seconds = double(now.QuadPart - startTime.QuadPart) / double(frequency.QuadPart);
				const double cyclesPerMs = double(__rdtsc() - startStamp) / (seconds * 1000.0);
				logger::info("[Shader check] {} modules so far: {} checked, {} known to be clean; {:.0f} ms of CPU time on the compile threads", total, total - remembered, remembered,
					double(spent) / cyclesPerMs);
			}

			ShaderCompiler& compiler;
			CleanModules clean;
			std::atomic<std::uint64_t> count{ 0 }, knownCount{ 0 }, cycles{ 0 };
			const std::uint64_t startStamp = __rdtsc();
			const LARGE_INTEGER startTime = [] {
				LARGE_INTEGER now;
				::QueryPerformanceCounter(&now);
				return now;
			}();
		};
	}

	void InstallShaderHazardCheck(ShaderCompiler& a_compiler)
	{
		a_compiler.Inspect([check = std::make_shared<HazardCheck>(a_compiler)](const ShaderCompileRequest& a_request, const ShaderArtifact& a_artifact) {
			check->Inspect(a_request, a_artifact);
		});
	}
}

#endif
