#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/** @brief Startup check that the loaded DLL is the official signed release and the installed shaders match the ones it was built with. */
namespace Integrity
{
	/** @brief One shipped shader; the table is generated at build time by cmake/GenerateShaderManifest.cmake. */
	struct ShaderManifestEntry
	{
		std::string_view path;    // Install path relative to Data, e.g. "Shaders/Common/Color.hlsli"
		std::string_view owner;   // Owning feature short name, empty for core
		std::string_view sha256;  // Lowercase hex
	};

	/** @brief The generated table of shipped shaders. */
	std::span<const ShaderManifestEntry> GetShaderManifest();

	/** @brief Outcome of the Authenticode check on the loaded DLL. */
	enum class DllStatus
	{
		Official,       // Signed by the pinned release certificate, digest intact
		Unsigned,       // No Authenticode signature: local, PR or fork build
		Tampered,       // Signed, then modified
		UnknownSigner,  // Valid signature from another certificate
		Error           // Verification could not run
	};

	/** @brief Result of the startup check: DLL signature status and shaders that differ from this build. */
	struct Report
	{
		DllStatus dll = DllStatus::Error;
		std::string dllSha256;
		std::vector<std::string> modifiedShaders;      // Install paths that differ from this build
		std::vector<std::string> featurePackageFiles;  // Differ, but belong to a separately installed feature package that may come from another build
		size_t checkedShaders = 0;

		/** @brief Needs Attention findings: one for any modified shaders. The DLL status is log-only so the UI gives no hint what to bypass. */
		size_t IssueCount() const
		{
			return static_cast<size_t>(!modifiedShaders.empty());
		}
	};

	/** @brief Starts the check on a background thread. Call once. */
	void Start();

	/** @brief The finished report, or nullptr before Start() or while the check is running. */
	const Report* GetReport();
}
