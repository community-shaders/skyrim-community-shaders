#include "TerrainLOD4.h"

#include "../ExtendedMaterials.h"

namespace
{
	constexpr std::uint32_t kLevel = 4;
	constexpr std::string_view kFolder = "Generated\\";  // kApartFolder in CS-LOD's TerrainLod.cpp
	constexpr std::string_view kData = "Data\\";

	using NameFile = void(char*, std::uint32_t, const char*, std::int16_t, std::int16_t, std::uint32_t);

	// "...\Tamriel\Tamriel.4.0.0.BTR" to "...\Tamriel\Generated\Tamriel.4.0.0.BTR". False when it doesn't fit.
	bool MoveToFolder(char* a_path, std::uint32_t a_size)
	{
		std::string path(a_path);
		const auto slash = path.rfind('\\');
		if (slash == std::string::npos || path.size() + kFolder.size() >= a_size)
			return false;
		path.insert(slash + 1, kFolder);
		std::memcpy(a_path, path.c_str(), path.size() + 1);
		return true;
	}

	bool Exists(std::string_view a_path)
	{
		return RE::BSResourceNiBinaryStream(std::string(a_path.substr(kData.size()))).good();
	}

	/** @brief Which meshes a block has. */
	struct Meshes
	{
		bool generated = false;
		bool original = false;
	};

	// The game names a block's files again each time it comes into view, from its loading threads. LOD is only made at
	// launch, before any of it is named, so each block is looked up once.
	std::mutex blocksMutex;
	std::unordered_map<std::string, Meshes> blocks;

	// A block's mesh names its textures' paths too, so its files are all generated or none are.
	bool UseGenerated(const char* a_world, std::int16_t a_x, std::int16_t a_y);

	template <std::size_t Kind>
	struct Name
	{
		static void thunk(char* a_path, std::uint32_t a_size, const char* a_world, std::int16_t a_x, std::int16_t a_y, std::uint32_t a_level)
		{
			func(a_path, a_size, a_world, a_x, a_y, a_level);
			if (a_level == kLevel && UseGenerated(a_world, a_x, a_y))
				MoveToFolder(a_path, a_size);
		}
		static inline REL::Relocation<NameFile> func;
	};
	using MeshName = Name<0>;
	using DiffuseName = Name<1>;
	using NormalName = Name<2>;

	bool UseGenerated(const char* a_world, std::int16_t a_x, std::int16_t a_y)
	{
		std::array<char, MAX_PATH> original{};
		MeshName::func(original.data(), static_cast<std::uint32_t>(original.size()), a_world, a_x, a_y, kLevel);
		std::optional<Meshes> meshes;
		{
			std::scoped_lock lock(blocksMutex);
			if (const auto it = blocks.find(original.data()); it != blocks.end())
				meshes = it->second;
		}
		if (!meshes) {
			auto generated = original;
			meshes.emplace();
			meshes->generated = MoveToFolder(generated.data(), static_cast<std::uint32_t>(generated.size())) && Exists(generated.data());
			meshes->original = meshes->generated && Exists(original.data());
			std::scoped_lock lock(blocksMutex);
			blocks.emplace(original.data(), *meshes);
		}
		const auto& extendedMaterials = globals::features::extendedMaterials;
		return meshes->generated && (!meshes->original || !extendedMaterials.loaded || !extendedMaterials.TerrainVTActive());
	}

	// The function that formats a_format, by the string it loads (lea r8, [rip + x]): the three are next to each other, among
	// others that differ only in it.
	std::uintptr_t FindNaming(std::string_view a_format)
	{
		constexpr std::size_t kFunctionSize = 0x40;
		constexpr std::array<std::uint8_t, 3> loadFormat{ 0x4C, 0x8D, 0x05 };
		const auto [first, last] = REL::Module::IsAE() ? std::pair{ 31948, 31950 } : std::pair{ 31139, 31147 };
		const auto rdata = REL::Module::get().segment(REL::Segment::rdata);
		for (int id = first; id <= last; ++id) {
			const auto function = REL::ID(static_cast<std::uint64_t>(id)).address();
			const std::span code(reinterpret_cast<const std::uint8_t*>(function), kFunctionSize);
			const auto load = std::ranges::search(code, loadFormat);
			if (load.empty() || code.end() - load.end() < 4)
				continue;
			std::int32_t offset;
			std::memcpy(&offset, &*load.begin() + loadFormat.size(), sizeof(offset));
			const auto text = reinterpret_cast<std::uintptr_t>(&*load.begin()) + loadFormat.size() + sizeof(offset) + offset;
			if (text < rdata.address() || text + a_format.size() >= rdata.address() + rdata.size())
				continue;
			// With its terminator, so that "%i.DDS" isn't the start of a longer one.
			const auto* string = reinterpret_cast<const char*>(text);
			if (string[a_format.size()] == '\0' && _strnicmp(string, a_format.data(), a_format.size()) == 0)
				return function;
		}
		return 0;
	}
}

bool TerrainLOD4::Install()
{
	const auto mesh = FindNaming("Data\\Meshes\\Terrain\\%s\\%s.%i.%i.%i.BTR");
	const auto diffuse = FindNaming("Data\\Textures\\Terrain\\%s\\%s.%i.%i.%i.DDS");
	const auto normal = FindNaming("Data\\Textures\\Terrain\\%s\\%s.%i.%i.%i_n.DDS");
	// All or none: a generated mesh with the load order's textures, or the other way round, wouldn't match.
	return mesh && diffuse && normal && stl::detour_thunks<MeshName, DiffuseName, NormalName>({ mesh, diffuse, normal });
}
