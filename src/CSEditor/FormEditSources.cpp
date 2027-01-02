#include "FormEditSources.h"

#include "EditorWindow.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "SceneManager/SceneSettingsInternal.h"
#include "Utils/FileLane.h"
#include "Utils/FileSystem.h"
#include "Widget.h"

#include <functional>
#include <map>
#include <optional>

namespace FormEditSources
{
	namespace
	{
		struct Files
		{
			FormKeySet userKeys, packKeys;
			std::map<FormKey, Document, FormKeyLess> documents;  // the effective edits
			Document editorSettings;
		};

		/** @brief Copied for the worker. */
		struct Paths
		{
			std::filesystem::path userRoot;
			std::vector<std::filesystem::path> packRoots;
			std::filesystem::path editorSettings;
		};

		// Render side.
		std::optional<Files> files;  // the last complete read, kept up to date with the user's saves
		Util::FileRead<Files> pending;

		const Files& Current()
		{
			static const Files none{};
			return files ? *files : none;
		}

		/** @brief What a worker read before a save may be older than the file. */
		void ReadAgainIfPending()
		{
			if (pending.Pending())
				RequestFiles();
		}

		/** @brief Visits each .json file in every save folder under @p formsRoot. */
		void ForEachFormFile(const std::filesystem::path& formsRoot,
			const std::function<void(std::string_view folder, const std::filesystem::path& file)>& visit)
		{
			for (const auto folder : Widget::kSaveFolderNames) {
				const auto directory = formsRoot / std::filesystem::path(folder);
				std::error_code ec;
				if (!std::filesystem::is_directory(directory, ec))
					continue;
				for (const auto& file : SceneSettingsInternal::GetSortedJsonFiles(directory, "form edit files"))
					visit(folder, file);
			}
		}

		Paths CurrentPaths()
		{
			return { Util::PathHelpers::GetCommunityShaderPath(), UnifiedPresetCatalog::GetSingleton().GetActivePackRoots(), EditorWindow::GetSettingsPath() };
		}

		FormKeySet ScanPacks(const Paths& a_paths)
		{
			FormKeySet keys;
			for (const auto& root : a_paths.packRoots)
				keys.merge(ScanKeys(GetPackFormsRoot(root)));
			return keys;
		}

		/** @brief The user's file, else the first active pack's, else an empty path. */
		std::filesystem::path ResolveFile(const Paths& a_paths, const FormKey& a_key)
		{
			std::error_code ec;
			if (auto userFile = GetFilePath(a_paths.userRoot, a_key); std::filesystem::exists(userFile, ec))
				return userFile;
			for (const auto& root : a_paths.packRoots) {
				auto path = GetFilePath(GetPackFormsRoot(root), a_key);
				if (std::filesystem::is_regular_file(path, ec))
					return path;
			}
			return {};
		}

		/** @brief Empty for an empty path or a missing file. */
		Document ReadDocument(const std::filesystem::path& a_path, std::string_view a_context)
		{
			Document document;
			std::error_code ec;
			if (a_path.empty() || !std::filesystem::exists(a_path, ec))
				return document;
			document.path = Util::PathHelpers::ToUtf8(a_path);
			document.content = Util::FileHelpers::ReadJsonFile(a_path, a_context, 0, &document.error);
			return document;
		}

		/** @brief What ReadDocument would give for a file just written with a_content. */
		Document Written(const std::filesystem::path& a_path, const nlohmann::json& a_content)
		{
			Document document;
			document.path = Util::PathHelpers::ToUtf8(a_path);
			document.content.emplace(a_content);
			return document;
		}

		/** @brief Worker, or the render side for an editor that opens before a worker is done. */
		Files ReadAll(const Paths& a_paths)
		{
			Files read;
			read.userKeys = ScanKeys(a_paths.userRoot);
			read.packKeys = ScanPacks(a_paths);
			for (const auto* keys : { &read.userKeys, &read.packKeys })
				for (const auto& key : *keys)
					if (!read.documents.contains(key))
						read.documents.emplace(key, ReadDocument(ResolveFile(a_paths, key), "editor widget settings"));
			read.editorSettings = ReadDocument(a_paths.editorSettings, "editor settings");
			return read;
		}

		FormKeySet Adopt(Files&& a_read)
		{
			auto changed = Current().packKeys;
			files = std::move(a_read);
			changed.insert(files->packKeys.begin(), files->packKeys.end());
			return changed;
		}
	}

	std::filesystem::path GetPackFormsRoot(const std::filesystem::path& packRoot)
	{
		return packRoot / kFormsSubdir;
	}

	std::filesystem::path GetFilePath(const std::filesystem::path& formsRoot, const FormKey& key)
	{
		return formsRoot / key.first / (key.second + ".json");
	}

	FormKeySet ScanKeys(const std::filesystem::path& formsRoot)
	{
		FormKeySet keys;
		ForEachFormFile(formsRoot, [&](std::string_view folder, const std::filesystem::path& file) {
			keys.emplace(std::string(folder), Util::PathHelpers::ToUtf8(file.stem()));
		});
		return keys;
	}

	std::vector<std::filesystem::path> ListPackFormFiles(const std::filesystem::path& packRoot)
	{
		std::vector<std::filesystem::path> files;
		ForEachFormFile(GetPackFormsRoot(packRoot), [&](std::string_view, const std::filesystem::path& file) {
			files.push_back(file);
		});
		return files;
	}

	bool HasPackFormFiles(const std::filesystem::path& packRoot)
	{
		return !ScanKeys(GetPackFormsRoot(packRoot)).empty();
	}

	std::filesystem::path FindPackFile(const FormKey& key)
	{
		std::error_code ec;
		for (const auto& root : UnifiedPresetCatalog::GetSingleton().GetActivePackRoots()) {
			const auto path = GetFilePath(GetPackFormsRoot(root), key);
			if (std::filesystem::is_regular_file(path, ec))
				return path;
		}
		return {};
	}

	void RequestFiles()
	{
		static auto* lane = new Util::FileLane("CS Editor files");
		pending.Start(*lane, [paths = CurrentPaths()] { return ReadAll(paths); });
	}

	std::optional<FormKeySet> TakeFiles()
	{
		if (!files && !pending.Pending())
			RequestFiles();
		auto read = pending.Take();
		if (!read)
			return std::nullopt;
		return Adopt(std::move(*read));
	}

	void EnsureFiles()
	{
		if (files)
			return;
		pending.Cancel();
		Adopt(ReadAll(CurrentPaths()));
	}

	void Reset()
	{
		pending.Cancel();
		files.reset();
	}

	Document Read(const FormKey& key)
	{
		const auto& documents = Current().documents;
		const auto found = documents.find(key);
		return found != documents.end() ? found->second : Document{};
	}

	const Document& ReadEditorSettings() { return Current().editorSettings; }

	void NoteSaved(const FormKey& key, const nlohmann::json& content)
	{
		if (files) {
			files->userKeys.insert(key);
			files->documents.insert_or_assign(key, Written(GetFilePath(Util::PathHelpers::GetCommunityShaderPath(), key), content));
		}
		ReadAgainIfPending();
	}

	void NoteDeleted(const FormKey& key)
	{
		if (files) {
			files->userKeys.erase(key);
			files->documents.erase(key);
			if (files->packKeys.contains(key))
				files->documents.emplace(key, ReadDocument(ResolveFile(CurrentPaths(), key), "editor widget settings"));
		}
		ReadAgainIfPending();
	}

	void NoteEditorSettingsSaved(const nlohmann::json& content)
	{
		if (files)
			files->editorSettings = Written(EditorWindow::GetSettingsPath(), content);
		ReadAgainIfPending();
	}

	const FormKeySet& GetPackFormKeys() { return Current().packKeys; }

	bool HasUserFile(const FormKey& key) { return Current().userKeys.contains(key); }

	bool HasFormEdits() { return !Current().userKeys.empty() || !Current().packKeys.empty(); }

	std::string GetActivePackName()
	{
		const auto& catalog = UnifiedPresetCatalog::GetSingleton();
		const auto* pack = catalog.FindPack(catalog.GetActivePackId());
		return pack ? pack->name : catalog.GetActivePackId();
	}

	FormKeySet GetUserKeys() { return Current().userKeys; }

	FormKeySet GetEffectiveKeys()
	{
		auto keys = GetUserKeys();
		keys.insert(Current().packKeys.begin(), Current().packKeys.end());
		return keys;
	}

	bool ReadFormEdits(const FormKeySet& keys, std::vector<FormEdit>& out)
	{
		bool readAll = true;
		const auto paths = CurrentPaths();
		for (const auto& key : keys) {
			const auto path = ResolveFile(paths, key);
			if (auto edit = Util::FileHelpers::ReadJsonFile(path, "form edit"))
				out.push_back({ key, std::move(*edit) });
			else
				readAll = false;
		}
		return readAll;
	}
}
