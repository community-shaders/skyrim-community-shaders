#include "FileSystem.h"
#include "FileRename.h"
#include "Globals.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Utils/Modules.h"
#include <Windows.h>
#include <cmath>
#include <commdlg.h>
#include <dxgi.h>
#include <filesystem>
#include <fstream>
#include <psapi.h>

namespace Util
{
	HWND GameWindow()
	{
		DXGI_SWAP_CHAIN_DESC desc{};
		auto* chain = globals::d3d::swapChain;
		return chain && SUCCEEDED(chain->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
	}

	DialogOwner::DialogOwner() :
		game(GameWindow()), onGameThread(game && GetWindowThreadProcessId(game, nullptr) == GetCurrentThreadId())
	{
		RenderGraph::Engine::Native::RenderThread::EnterDialog();
		if (onGameThread)
			return;
		// It covers the game's window, unseen, so the dialog opens over the game.
		RECT area{};
		if (game)
			GetWindowRect(game, &area);
		standIn = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, area.left, area.top, area.right - area.left,
			area.bottom - area.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
		if (!standIn)
			logger::warn("Could not make the owner window of a dialog (Win32 error {}): the dialog may open behind the game", GetLastError());
	}

	DialogOwner::~DialogOwner()
	{
		if (standIn) {
			// Windows would activate whatever lies below. This doesn't wait for the game's thread.
			if (game)
				SetForegroundWindow(game);
			DestroyWindow(standIn);
		}
		RenderGraph::Engine::Native::RenderThread::LeaveDialog();
	}

	FileDialogResult ShowFileDialog(const FileDialogOptions& a_options)
	{
		std::array<wchar_t, 32768> buffer{};
		const auto initial = a_options.initial.wstring();
		if (initial.size() >= buffer.size())
			return { {}, FNERR_BUFFERTOOSMALL };
		std::copy(initial.begin(), initial.end(), buffer.begin());
		OPENFILENAMEW dialog{};
		dialog.lStructSize = static_cast<DWORD>(sizeof(dialog));
		const DialogOwner owner;
		dialog.hwndOwner = owner.Window();
		dialog.lpstrFilter = a_options.filter;
		dialog.lpstrFile = buffer.data();
		dialog.nMaxFile = static_cast<DWORD>(buffer.size());
		dialog.lpstrDefExt = a_options.extension;
		dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
		               (a_options.save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
		if (a_options.multiple && !a_options.save)
			dialog.Flags |= OFN_ALLOWMULTISELECT;
		if (!(a_options.save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog)))
			return { {}, CommDlgExtendedError() };

		FileDialogResult result;
		const std::filesystem::path first(buffer.data());
		const wchar_t* next = buffer.data() + first.native().size() + 1;
		if (!a_options.multiple || a_options.save || !*next)
			result.paths.push_back(first);
		else
			while (*next) {
				result.paths.push_back(first / next);
				next += std::wcslen(next) + 1;
			}
		return result;
	}

	// Path helper utilities implementation
	namespace PathHelpers
	{
		std::filesystem::path GetDataPath()
		{
			try {
				// Get the current process (game) executable path
				wchar_t buffer[MAX_PATH];
				DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
				if (length == 0 || length == MAX_PATH) {
					throw std::runtime_error("Failed to get module filename");
				}

				auto executablePath = std::filesystem::path(buffer);

				auto gamePath = executablePath.parent_path();
				auto dataPath = gamePath / "Data";
				return dataPath;
			} catch (const std::exception& e) {
				// Fallback to current_path if Windows API method fails
				logger::warn("Failed to get game path via Windows API, falling back to current_path: {}", e.what());
				return std::filesystem::current_path() / "Data";
			}
		}

		std::filesystem::path GetCommunityShaderPath()
		{
			return GetDataPath() / "SKSE" / "Plugins" / "CommunityShaders";
		}

		std::filesystem::path GetRuntimeDir()
		{
			const std::filesystem::path plugin = ModulePath(ModuleAt(reinterpret_cast<const void*>(&GetRuntimeDir)));
			return plugin.empty() ? plugin : plugin.parent_path() / "CommunityShaders" / "bin";
		}

		std::filesystem::path GetImGuiIniPath()
		{
			return GetDataPath() / "SKSE" / "Plugins" / "CommunityShaders_ImGui.ini";
		}

		std::filesystem::path GetInterfacePath()
		{
			return GetDataPath() / "Interface" / "CommunityShaders";
		}

		std::filesystem::path GetFontsPath()
		{
			return GetInterfacePath() / "Fonts";
		}

		std::filesystem::path GetIconsPath()
		{
			return GetInterfacePath() / "Icons";
		}

		std::filesystem::path GetIconFontsPath()
		{
			return GetIconsPath() / "glyphs";
		}

		std::filesystem::path GetCursorsPath()
		{
			return GetInterfacePath() / "Cursors";
		}

		std::filesystem::path GetSettingsUserPath()
		{
			return GetCommunityShaderPath() / "SettingsUser.json";
		}

		std::filesystem::path GetThemesPath()
		{
			return GetCommunityShaderPath() / "Themes";
		}

		std::filesystem::path GetLutsPath()
		{
			return GetCommunityShaderPath() / kLutsSubdir;
		}

		std::filesystem::path GetTranslationsPath()
		{
			return GetCommunityShaderPath() / "Translations";
		}

		std::filesystem::path GetSceneSettingsPath()
		{
			return GetCommunityShaderPath() / "SceneSettings";
		}

		std::filesystem::path GetUnifiedWaterCachePath()
		{
			return GetCommunityShaderPath() / "UnifiedWaterCache";
		}

		std::filesystem::path GetShadersPath()
		{
			return GetDataPath() / "Shaders";
		}

		std::filesystem::path GetFeaturesPath()
		{
			return GetShadersPath() / "Features";
		}

		std::filesystem::path GetCurrentModuleRealPath()
		{
			try {
				const auto selfModule = Util::ModuleAt(reinterpret_cast<const void*>(&GetCurrentModuleRealPath));
				if (!selfModule)
					return {};
				// Mod Organizer 2 makes GetModuleFileNameW (Util::ModulePath) give the virtual path. This call it leaves alone.
				wchar_t buffer[MAX_PATH]{};
				DWORD size = GetModuleFileNameExW(GetCurrentProcess(), selfModule, buffer, MAX_PATH);
				if (size == 0 || size == MAX_PATH) {
					throw std::runtime_error("Failed to get module filename");
				}
				return std::filesystem::path(buffer);
			} catch (const std::exception& e) {
				logger::error("GetCurrentModuleRealPath: Exception caught: {}", e.what());
				return {};
			}
		}

		std::filesystem::path GetRootRealPath()
		{
			static std::filesystem::path cachedPath = []() {
				std::filesystem::path dllPath = GetCurrentModuleRealPath();
				if (dllPath.empty())
					return std::filesystem::path{};
				return dllPath.parent_path().parent_path().parent_path();
			}();
			return cachedPath;
		}

		std::filesystem::path GetShadersRealPath()
		{
			return GetRootRealPath() / "Shaders";
		}

		std::filesystem::path GetThemesRealPath()
		{
			return GetRootRealPath() / "SKSE" / "Plugins" / "CommunityShaders" / "Themes";
		}

		namespace
		{
			/** @brief A CommunityShaders subfolder under the real mod root, or its in-game path when the root is unknown. */
			std::filesystem::path GetCommunityShaderRealPath(const std::filesystem::path& relativePath)
			{
				const auto realRoot = GetRootRealPath();
				return realRoot.empty() ? GetCommunityShaderPath() / relativePath :
				                          realRoot / "SKSE" / "Plugins" / "CommunityShaders" / relativePath;
			}
		}

		std::filesystem::path GetEffects11PresetsRealPath()
		{
			return GetCommunityShaderRealPath(kEffects11PresetsSubdir);
		}

		std::filesystem::path GetUnifiedPresetsRealPath()
		{
			return GetCommunityShaderRealPath(kUnifiedPresetsSubdir);
		}

		std::filesystem::path GetLutsRealPath()
		{
			return GetCommunityShaderRealPath(kLutsSubdir);
		}

		std::vector<std::filesystem::path> GetCommunityShaderScanRoots(const std::filesystem::path& relativePath)
		{
			std::vector<std::filesystem::path> roots{ GetCommunityShaderPath() / relativePath };
			if (const auto realRoot = GetRootRealPath(); !realRoot.empty()) {
				auto realPath = realRoot / "SKSE" / "Plugins" / "CommunityShaders" / relativePath;
				std::error_code ec;
				if (!std::filesystem::equivalent(roots.front(), realPath, ec))
					roots.push_back(std::move(realPath));
			}
			return roots;
		}

		std::string ToUtf8(const std::filesystem::path& path)
		{
			const auto text = path.u8string();
			return { reinterpret_cast<const char*>(text.data()), text.size() };
		}

		std::string ToGenericUtf8(const std::filesystem::path& path)
		{
			const auto text = path.generic_u8string();
			return { reinterpret_cast<const char*>(text.data()), text.size() };
		}

		std::filesystem::path FromUtf8(std::string_view text)
		{
			return std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size());
		}

		namespace
		{
			bool IsHiddenLibraryPrefix(wchar_t first)
			{
				return first == L'_' || first == L'.';
			}
		}

		bool IsHiddenLibraryEntry(std::string_view name)
		{
			return !name.empty() && IsHiddenLibraryPrefix(static_cast<unsigned char>(name.front()));
		}

		bool IsHiddenLibraryEntry(const std::filesystem::path& name)
		{
			const auto& native = name.native();
			return !native.empty() && IsHiddenLibraryPrefix(native.front());
		}

		std::vector<std::filesystem::path> ListCommunityShaderEntries(const std::filesystem::path& relativePath, bool directories)
		{
			std::vector<std::filesystem::path> found;
			const auto isListed = [&](const std::filesystem::path& name) {
				return std::ranges::any_of(found, [&](const auto& path) {
					return _wcsicmp(path.filename().c_str(), name.c_str()) == 0;
				});
			};
			for (const auto& root : GetCommunityShaderScanRoots(relativePath)) {
				std::error_code ec;
				for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
					std::error_code typeEc;
					const bool wantedType = directories ? entry.is_directory(typeEc) : entry.is_regular_file(typeEc);
					const auto name = entry.path().filename();
					if (wantedType && !name.empty() && !IsHiddenLibraryEntry(name) && !isListed(name))
						found.push_back(entry.path());
				}
			}
			return found;
		}

		std::vector<std::filesystem::path> GetUnifiedPackPaths(const std::string& packId)
		{
			std::vector<std::filesystem::path> packPaths;
			const auto packFolder = FromUtf8(packId);
			for (const auto& root : GetCommunityShaderScanRoots(kUnifiedPresetsSubdir)) {
				std::error_code ec;
				if (std::filesystem::is_directory(root / packFolder, ec))
					packPaths.push_back(root / packFolder);
			}
			return packPaths;
		}

		std::filesystem::path GetUnifiedPackPath(const std::string& packId)
		{
			const auto packPaths = GetUnifiedPackPaths(packId);
			return packPaths.empty() ? GetCommunityShaderScanRoots(kUnifiedPresetsSubdir).front() / FromUtf8(packId) : packPaths.front();
		}

		std::filesystem::path GetFeaturesRealPath()
		{
			return GetShadersRealPath() / "Features";
		}

		std::filesystem::path GetRealPathFromDataRelative(const std::filesystem::path& dataRelativePath)
		{
			std::filesystem::path root = GetRootRealPath();
			if (root.empty())
				return {};
			auto it = dataRelativePath.begin();
			// Skip leading "Data" — MO2 maps the game's Data directory to the mod's physical root
			if (it != dataRelativePath.end() && _wcsicmp(it->c_str(), L"Data") == 0)
				++it;
			for (; it != dataRelativePath.end(); ++it)
				root /= *it;
			return root;
		}

		std::filesystem::path GetFeatureIniPath(const std::string& featureName)
		{
			return GetFeaturesPath() / (featureName + ".ini");
		}

		std::filesystem::path GetFeatureShaderPath(const std::string& featureName)
		{
			return GetFeaturesPath() / featureName;
		}

		std::filesystem::path GetLogPath()
		{
			auto path = logger::log_directory();
			if (!path) {
				return {};
			}
			*path /= std::format("{}.log", std::string(Plugin::NAME));
			return *path;
		}
	}

	// File system utilities implementation
	namespace FileHelpers
	{
		DeletionResult SafeDelete(const std::string& path, const std::string& description)
		{
			DeletionResult result;
			result.deletedDescription = description + ": " + path;

			if (path.empty() || !std::filesystem::exists(path)) {
				result.success = true;  // Consider non-existent files as successfully "deleted"
				return result;
			}

			try {
				if (std::filesystem::is_directory(path)) {
					std::filesystem::remove_all(path);
				} else {
					std::filesystem::remove(path);
				}
				result.success = true;
				logger::info("Deleted {}: {}", description, path);
			} catch (const std::filesystem::filesystem_error& e) {
				result.success = false;
				result.errorMessage = e.what();
				logger::error("Failed to delete {}: {} - {}", description, path, e.what());
			}

			return result;
		}

		void EnsureDirectoryExists(const std::filesystem::path& path)
		{
			std::error_code ec;
			std::filesystem::create_directories(path, ec);
			if (ec) {
				logger::warn("Failed to create directory '{}': {}", Util::PathHelpers::ToUtf8(path), ec.message());
			}
		}

		bool OpenWithShell(const std::filesystem::path& path)
		{
			// ShellExecute returns a value above 32 on success.
			constexpr intptr_t kShellExecuteSuccessThreshold = 32;
			const auto result = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
			return reinterpret_cast<intptr_t>(result) > kShellExecuteSuccessThreshold;
		}

		std::string SanitizeFileName(std::string name)
		{
			// Trim
			constexpr std::string_view trimLeadingChars = " \t\r\n\v\f-";
			auto first = name.find_first_not_of(trimLeadingChars);
			if (first == std::string::npos)
				return "";
			constexpr std::string_view trimTrailingChars = " \t\r\n\v\f.";
			// Nothing but dots and spaces would leave "." or "..", which name a directory rather than a file.
			const auto last = name.find_last_not_of(trimTrailingChars);
			if (last == std::string::npos || last < first)
				return "";
			name = name.substr(first, last - first + 1);

			// Replace invalid characters
			std::replace_if(name.begin(), name.end(), [](char c) {
				auto u = static_cast<unsigned char>(c);
				// Only perform "illegal" checks if it's a standard ASCII character (0-127)
				if (u < 128u) {
					return c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
					       c == '"' || c == '<' || c == '>' || c == '|' ||
					       u < 32u || u == 127u;
				}
				return false; }, '_');

			// Windows reserved device names
			static constexpr const char* reserved[] = {
				"CON", "PRN", "AUX", "NUL",
				"COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
				"LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
			};

			for (const char* r : reserved) {
				if (Util::IEquals(name, r)) {
					name += '_';
					break;
				}
			}

			// Limit length, backing off to a UTF-8 lead byte so no character is cut in half.
			constexpr size_t kMaxFileNameBytes = 255;
			if (name.length() > kMaxFileNameBytes) {
				constexpr unsigned char kContinuationMask = 0xC0, kContinuationBits = 0x80;
				size_t length = kMaxFileNameBytes;
				while (length > 0 && (static_cast<unsigned char>(name[length]) & kContinuationMask) == kContinuationBits)
					--length;
				name.resize(length);
			}

			return name;
		}

		namespace
		{
			/** @brief Truncating binary write, down to the disk. Returns ERROR_SUCCESS or the Win32 error that stopped it. */
			DWORD WriteRawContent(const std::filesystem::path& path, std::string_view content)
			{
				const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (file == INVALID_HANDLE_VALUE)
					return ::GetLastError();
				DWORD error = ERROR_SUCCESS;
				while (!content.empty() && error == ERROR_SUCCESS) {
					constexpr std::size_t kMostAtOnce = 1 << 30;
					DWORD written = 0;
					if (!::WriteFile(file, content.data(), static_cast<DWORD>((std::min)(content.size(), kMostAtOnce)), &written, nullptr))
						error = ::GetLastError();
					content.remove_prefix(written);
				}
				if (error == ERROR_SUCCESS && !::FlushFileBuffers(file))
					error = ::GetLastError();
				::CloseHandle(file);
				return error;
			}
		}

		bool WriteFileAtomically(const std::filesystem::path& path, std::string_view content, std::string_view context)
		{
			std::error_code ec;
			if (!path.parent_path().empty()) {
				std::filesystem::create_directories(path.parent_path(), ec);
				if (ec) {
					logger::error("Could not create directory for {} '{}': {}", context, Util::PathHelpers::ToUtf8(path), ec.message());
					return false;
				}
			}

			// Process and thread qualified so concurrent writers cannot collide on the temporary.
			auto temporaryPath = path;
			temporaryPath += std::format(".{}.{}.tmp", ::GetCurrentProcessId(), ::GetCurrentThreadId());
			// It is on the disk before it takes the target's name, so that a power cut can't leave the name on an empty file.
			if (const DWORD writeError = WriteRawContent(temporaryPath, content); writeError != ERROR_SUCCESS) {
				logger::error("Could not write temporary {} file '{}' (Win32 error {})", context, Util::PathHelpers::ToUtf8(temporaryPath), writeError);
				std::filesystem::remove(temporaryPath, ec);
				return false;
			}

			std::error_code moveError;
			Util::RenameSerialized(temporaryPath, path, moveError);
			if (!moveError)
				return true;

			// Virtual filesystems can reject the replace while still allowing a direct write.
			const bool wroteDirectly = WriteRawContent(path, content) == ERROR_SUCCESS;
			std::filesystem::remove(temporaryPath, ec);
			if (wroteDirectly) {
				logger::warn("Replaced {} '{}' by direct write (Win32 error {})", context, Util::PathHelpers::ToUtf8(path), moveError.value());
				return true;
			}
			logger::error("Could not replace {} '{}' (Win32 error {})", context, Util::PathHelpers::ToUtf8(path), moveError.value());
			return false;
		}

		bool WriteJsonAtomically(const std::filesystem::path& path, const nlohmann::json& data, int indent, std::string_view context)
		{
			std::string serialized;
			try {
				serialized = data.dump(indent);
			} catch (const std::exception& e) {
				logger::error("Could not serialize {} '{}': {}", context, Util::PathHelpers::ToUtf8(path), e.what());
				return false;
			}
			return WriteFileAtomically(path, serialized, context);
		}

		namespace
		{
			/** @brief Logs why a JSON file was rejected and hands the reason to the caller when requested. */
			void ReportReadFailure(const std::filesystem::path& path, std::string_view context, std::string reason, std::string* error)
			{
				logger::warn("Could not read {} '{}': {}", context, Util::PathHelpers::ToUtf8(path), reason);
				if (error)
					*error = std::move(reason);
			}
		}

		template <class Json>
		std::optional<Json> ReadJsonFile(const std::filesystem::path& path, std::string_view context, std::uintmax_t maxBytes, std::string* error)
		{
			std::ifstream file(path, std::ios::binary);
			if (!file.is_open())
				return std::nullopt;
			try {
				if (!maxBytes)
					return Json::parse(file);
				// One byte past the limit proves it was exceeded, and the parse sees only the bytes measured.
				std::string text(maxBytes + 1, '\0');
				file.read(text.data(), static_cast<std::streamsize>(text.size()));
				text.resize(static_cast<size_t>(file.gcount()));
				if (file.bad() || (file.fail() && !file.eof())) {
					ReportReadFailure(path, context, "failed to read the open file", error);
					return std::nullopt;
				}
				if (text.size() > maxBytes) {
					ReportReadFailure(path, context, std::format("exceeds the {} byte limit", maxBytes), error);
					return std::nullopt;
				}
				return Json::parse(text);
			} catch (const std::exception& e) {
				ReportReadFailure(path, context, e.what(), error);
				return std::nullopt;
			}
		}

		template std::optional<nlohmann::json> ReadJsonFile<nlohmann::json>(const std::filesystem::path&, std::string_view, std::uintmax_t, std::string*);
		template std::optional<nlohmann::ordered_json> ReadJsonFile<nlohmann::ordered_json>(const std::filesystem::path&, std::string_view, std::uintmax_t, std::string*);

		std::optional<nlohmann::json> ReadJsonObject(const std::filesystem::path& path, std::string_view context, std::uintmax_t maxBytes, std::string* error)
		{
			auto document = ReadJsonFile(path, context, maxBytes, error);
			if (document && !document->is_object()) {
				ReportReadFailure(path, context, "root is not a JSON object", error);
				return std::nullopt;
			}
			return document;
		}
	}
}

std::vector<SettingsDiffEntry> Util::FileSystem::DiffJson(const nlohmann::json& userJson, const nlohmann::json& testJson, float epsilon)
{
	std::vector<SettingsDiffEntry> diffEntries;

	try {
		auto diff = nlohmann::json::diff(userJson, testJson);

		for (const auto& change : diff) {
			try {
				std::string op = change.value("op", "");
				std::string path = change.value("path", "");
				std::string aVal, bVal;

				if (op == "replace") {
					auto aJson = userJson.at(nlohmann::json::json_pointer(path));
					auto bJson = testJson.at(nlohmann::json::json_pointer(path));

					// If both values are numbers, check if difference is within epsilon (double precision)
					if (aJson.is_number() && bJson.is_number()) {
						double aDouble = aJson.get<double>();
						double bDouble = bJson.get<double>();
						if (std::abs(aDouble - bDouble) < static_cast<double>(epsilon)) {
							continue;  // Skip insignificant numeric differences
						}
					}

					aVal = aJson.dump();
					bVal = bJson.dump();
				} else if (op == "add") {
					aVal = "(none)";
					bVal = testJson.at(nlohmann::json::json_pointer(path)).dump();
				} else if (op == "remove") {
					aVal = userJson.at(nlohmann::json::json_pointer(path)).dump();
					bVal = "(none)";
				} else {
					logger::warn("Unknown JSON diff operation '{}' at path '{}'", op, path);
					continue;
				}

				diffEntries.push_back({ path, aVal, bVal });
			} catch (const std::exception& e) {
				logger::warn("Failed to process JSON diff change: {}", e.what());
				// Continue processing other changes
			}
		}
	} catch (const std::exception& e) {
		logger::warn("Failed to compute JSON diff: {}", e.what());
	}

	return diffEntries;
}
