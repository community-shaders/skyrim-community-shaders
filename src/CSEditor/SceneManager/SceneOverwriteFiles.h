#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

/** @brief The files under the preset packs' scene folders. Nothing changes after Read, so a worker can make it for the render side. */
class SceneOverwriteFiles
{
public:
	/** @brief Any thread. */
	static std::shared_ptr<const SceneOverwriteFiles> Read(const std::vector<std::filesystem::path>& a_roots);

	bool Contains(const std::filesystem::path& a_directory) const { return Find(a_directory) != nullptr; }
	/** @brief In path order. */
	const std::vector<std::filesystem::path>& Directories(const std::filesystem::path& a_directory) const;
	/** @brief The .json files, in path order. */
	const std::vector<std::filesystem::path>& Files(const std::filesystem::path& a_directory) const;
	/** @brief Null when the file is too large or not a JSON object. */
	const nlohmann::json* Document(const std::filesystem::path& a_file) const;

private:
	struct Directory
	{
		std::vector<std::filesystem::path> directories, files;
	};

	void Add(const std::filesystem::path& a_directory);
	const Directory* Find(const std::filesystem::path& a_directory) const;

	// By Util::FileSystemPathKey, as a pack may spell a folder in another case.
	std::map<std::wstring, Directory> directories;
	std::map<std::wstring, nlohmann::json> documents;
};
