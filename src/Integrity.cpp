#include "Integrity.h"

#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <future>

#include "Feature.h"
#include "Utils/FileSystem.h"
#include "Utils/Sha256.h"

namespace
{
	// SHA-256 of the DER-encoded release signing certificate (public); rotate together with the CS_SIGNING_PFX_BASE64 secret
	constexpr std::string_view kReleaseCertSha256 = "862b3d60d40fc8fa5c46d4b7c9097c67e62ae1510f3b87536b8e3429ae5bdb11";

	std::shared_future<Integrity::Report> check;

	/** @brief Lowercase hex SHA-256 of the certificate that signed the file in a verified WinTrust state. */
	std::optional<std::string> GetSignerCertSha256(HANDLE a_stateData)
	{
		auto* provider = WTHelperProvDataFromStateData(a_stateData);
		auto* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
		auto* cert = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
		if (!cert || !cert->pCert)
			return std::nullopt;
		return Util::Sha256({ reinterpret_cast<const std::byte*>(cert->pCert->pbCertEncoded), cert->pCert->cbCertEncoded });
	}

	/** @brief Maps a WinVerifyTrust result to a status; a valid digest is official only when signed by the pinned certificate. */
	Integrity::DllStatus Classify(LONG a_result, HANDLE a_stateData)
	{
		switch (a_result) {
		case TRUST_E_NOSIGNATURE:
		case TRUST_E_SUBJECT_FORM_UNKNOWN:
			return Integrity::DllStatus::Unsigned;
		case TRUST_E_BAD_DIGEST:
			return Integrity::DllStatus::Tampered;
		// The self-signed root is never trusted by Windows; the pinned fingerprint replaces chain trust
		case ERROR_SUCCESS:
		case CERT_E_UNTRUSTEDROOT:
		case CERT_E_CHAINING:
		case CERT_E_EXPIRED:
			{
				const auto signer = GetSignerCertSha256(a_stateData);
				return signer && *signer == kReleaseCertSha256 ? Integrity::DllStatus::Official : Integrity::DllStatus::UnknownSigner;
			}
		default:
			logger::warn("Integrity: WinVerifyTrust failed with 0x{:08X}", static_cast<uint32_t>(a_result));
			return Integrity::DllStatus::Error;
		}
	}

	/** @brief Authenticode status of a file, offline (no revocation or URL retrieval). */
	Integrity::DllStatus VerifySignature(const std::filesystem::path& a_path)
	{
		WINTRUST_FILE_INFO fileInfo{};
		fileInfo.cbStruct = sizeof(fileInfo);
		fileInfo.pcwszFilePath = a_path.c_str();

		WINTRUST_DATA trustData{};
		trustData.cbStruct = sizeof(trustData);
		trustData.dwUIChoice = WTD_UI_NONE;
		trustData.fdwRevocationChecks = WTD_REVOKE_NONE;
		trustData.dwUnionChoice = WTD_CHOICE_FILE;
		trustData.pFile = &fileInfo;
		trustData.dwStateAction = WTD_STATEACTION_VERIFY;
		trustData.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

		GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
		const LONG result = WinVerifyTrust(nullptr, &action, &trustData);
		const auto status = Classify(result, trustData.hWVTStateData);
		trustData.dwStateAction = WTD_STATEACTION_CLOSE;
		WinVerifyTrust(nullptr, &action, &trustData);
		return status;
	}

	/** @brief Hashes each installed manifest shader; only core files that differ count as modified, as separate feature packages may come from another build. */
	void CheckShaders(Integrity::Report& a_report)
	{
		const auto dataPath = Util::PathHelpers::GetDataPath();
		for (const auto& entry : Integrity::GetShaderManifest()) {
			const auto path = dataPath / entry.path;
			std::error_code ec;
			if (!std::filesystem::exists(path, ec))
				continue;
			const auto hash = Util::Sha256File(path);
			if (!hash) {
				logger::warn("Integrity: could not read shader {}", entry.path);
				continue;
			}
			++a_report.checkedShaders;
			if (*hash == entry.sha256)
				continue;
			const bool isCore = entry.owner.empty() || FeatureVersions::FEATURE_CORE_NAMES.contains(entry.owner);
			(isCore ? a_report.modifiedShaders : a_report.featurePackageFiles).emplace_back(entry.path);
		}
	}

	/** @brief Writes the report to CommunityShaders.log for support. */
	void LogReport(const Integrity::Report& a_report)
	{
		const auto status = magic_enum::enum_name(a_report.dll);
		logger::info("Integrity: DLL sha256 {}, signature {}", a_report.dllSha256, status);
		if (a_report.dll != Integrity::DllStatus::Official)
			logger::warn("Integrity: this is not an official Community Shaders release build ({})", status);
		logger::info("Integrity: checked {} shader files, {} modified, {} differ in separately installed feature packages",
			a_report.checkedShaders, a_report.modifiedShaders.size(), a_report.featurePackageFiles.size());
		for (const auto& path : a_report.modifiedShaders)
			logger::warn("Integrity: modified shader {}", path);
		for (const auto& path : a_report.featurePackageFiles)
			logger::info("Integrity: shader differs in separately installed feature package {}", path);
	}

	Integrity::Report RunCheck()
	{
		Integrity::Report report;
		try {
			const auto dllPath = Util::PathHelpers::GetCurrentModuleRealPath();
			report.dll = dllPath.empty() ? Integrity::DllStatus::Error : VerifySignature(dllPath);
			report.dllSha256 = Util::Sha256File(dllPath).value_or("unknown");
			CheckShaders(report);
		} catch (const std::exception& e) {
			logger::error("Integrity: check failed: {}", e.what());
		}
		LogReport(report);
		return report;
	}
}

namespace Integrity
{
	void Start()
	{
		assert(!check.valid());
		check = std::async(std::launch::async, RunCheck).share();
	}

	const Report* GetReport()
	{
		if (!check.valid() || check.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
			return nullptr;
		return &check.get();
	}
}
