#include "SceneOverwriteFiles.h"

#include "SceneSettingsInternal.h"
#include "Utils/FileSystem.h"
#include "Utils/PathKey.h"

#include <algorithm>

using namespace SceneSettingsInternal;

std::shared_ptr<const SceneOverwriteFiles> SceneOverwriteFiles::Read(const std::vector<std::filesystem::path>& a_roots)
{
	auto files = std::make_shared<SceneOverwriteFiles>();
	std::vector<std::filesystem::path> above;
	for (const auto& root : a_roots)
		files->Add(root, above);
	return files;
}

void SceneOverwriteFiles::Add(const std::filesystem::path& a_directory, std::vector<std::filesystem::path>& a_above)
{
	std::error_code ec;
	if (!std::filesystem::is_directory(a_directory, ec))
		return;
	auto real = std::filesystem::canonical(a_directory, ec);
	if (ec)
		real = a_directory;
	if (std::ranges::contains(a_above, real)) {
		logger::warn("[SceneSettings] '{}' leads back to a folder it is in, so it is skipped", Util::PathHelpers::ToUtf8(a_directory));
		return;
	}
	const auto [added, isNew] = directories.try_emplace(Util::FileSystemPathKey(a_directory));
	if (!isNew)
		return;
	auto& directory = added->second;
	directory.files = GetSortedJsonFiles(a_directory, "scene overwrite files");
	for (const auto& file : directory.files) {
		nlohmann::json document;
		if (ReadBoundedSceneJson(file, document))
			documents.emplace(Util::FileSystemPathKey(file), std::move(document));
		else
			logger::warn("[SceneSettings] Overwrite '{}' is invalid or exceeds {} bytes", Util::PathHelpers::ToUtf8(file), kMaxSceneOverwriteFileSize);
	}
	directory.directories = GetSortedDirectoryPaths(a_directory, true, "scene overwrite folders");
	// A map's elements stay in place while the subfolders are added.
	a_above.push_back(std::move(real));
	for (const auto& child : directory.directories)
		Add(child, a_above);
	a_above.pop_back();
}

const SceneOverwriteFiles::Directory* SceneOverwriteFiles::Find(const std::filesystem::path& a_directory) const
{
	const auto found = directories.find(Util::FileSystemPathKey(a_directory));
	return found != directories.end() ? &found->second : nullptr;
}

const std::vector<std::filesystem::path>& SceneOverwriteFiles::Directories(const std::filesystem::path& a_directory) const
{
	static const std::vector<std::filesystem::path> none;
	const auto* directory = Find(a_directory);
	return directory ? directory->directories : none;
}

const std::vector<std::filesystem::path>& SceneOverwriteFiles::Files(const std::filesystem::path& a_directory) const
{
	static const std::vector<std::filesystem::path> none;
	const auto* directory = Find(a_directory);
	return directory ? directory->files : none;
}

const nlohmann::json* SceneOverwriteFiles::Document(const std::filesystem::path& a_file) const
{
	const auto found = documents.find(Util::FileSystemPathKey(a_file));
	return found != documents.end() ? &found->second : nullptr;
}
