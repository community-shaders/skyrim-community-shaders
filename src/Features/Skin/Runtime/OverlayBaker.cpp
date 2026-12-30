#include "OverlayBaker.h"

#include "../Editor/Files.h"
#include "Textures.h"
#include "Utils/FileSystem.h"

#include <DirectXTex.h>
#include <bit>
#include <fstream>

namespace SkinOverlays
{
	namespace
	{
		using namespace DirectX;
		using namespace Util::ContentHash;
		using SkinEditor::Bytes;
		using SkinMaterials::Overlay;

		constexpr auto Folder = R"(textures\communityshaders\skinoverlays\)";

		Hash128 Digest(const Bytes& a, const Bytes& b)
		{
			return CombineHashes(HashBytes(a.data(), a.size()), HashBytes(b.data(), b.size()));
		}

		using Paths = std::array<std::filesystem::path, 3>;

		// A matching digest also detects missing, truncated or mismatched members of a pair.
		bool Cached(const Paths& files, size_t width, size_t height)
		{
			std::array<char, 32> expected{};
			std::ifstream marker(files[2], std::ios::binary);
			if (!marker.read(expected.data(), expected.size()))
				return false;
			try {
				std::array<Bytes, 2> data;
				for (size_t i = 0; i < 2; ++i) {
					if (std::filesystem::file_size(files[i]) > width * height * 2 + 512)
						return false;
					data[i] = SkinEditor::ReadResource(SkinEditor::UTF8(files[i]));
					const auto meta = SkinTextures::Metadata(data[i]);
					if (meta.width != width || meta.height != height || meta.mipLevels != std::bit_width(std::max(width, height)) ||
						meta.format != (i ? DXGI_FORMAT_BC5_UNORM : DXGI_FORMAT_BC7_UNORM))
						return false;
				}
				if (Digest(data[0], data[1]).ToHex() != std::string_view(expected.data(), expected.size()))
					return false;
				std::error_code ec;
				std::filesystem::last_write_time(files[2], std::filesystem::file_time_type::clock::now(), ec);
				return true;
			} catch (const std::exception&) {
				return false;
			}
		}

		Paths Locations(std::string_view stem)
		{
			const auto dir = Util::PathHelpers::GetDataPath() / Folder;
			return { dir / std::format("{}_color.dds", stem), dir / std::format("{}_rm.dds", stem), dir / std::format("{}.hash", stem) };
		}

		// Only remove our own complete sets. Give recently published files time to reach the engine.
		void Trim(const std::filesystem::path& dir)
		{
			using namespace std::chrono_literals;
			using Time = std::filesystem::file_time_type;
			struct Item
			{
				Time last;
				Paths files;
				uintmax_t bytes;
			};
			std::vector<Item> items;
			uintmax_t total = 0;
			std::error_code ec;
			for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
				const auto stem = it->path().stem().string();
				if (it->path().extension() != ".hash" || stem.size() != 32 || stem.find_first_not_of("0123456789abcdef") != std::string::npos)
					continue;
				const auto files = Locations(stem);
				const auto last = it->last_write_time(ec);
				if (ec)
					break;
				uintmax_t bytes = 0;
				for (const auto& file : files) {
					std::error_code sizeError;
					const auto size = std::filesystem::file_size(file, sizeError);
					if (!sizeError)
						bytes += size;
				}
				total += bytes;
				if (last < Time::clock::now() - 5min)
					items.push_back({ last, files, bytes });
			}
			std::ranges::sort(items, {}, &Item::last);
			for (const auto& item : items) {
				if (total <= 2ull * 1024 * 1024 * 1024)
					break;
				for (const auto& file : item.files)
					std::filesystem::remove(file, ec);
				total -= item.bytes;
			}
		}
	}

	void Baker::Check(HRESULT a_result)
	{
		if (FAILED(a_result))
			throw std::runtime_error(I18n::GetSingleton()->Format("feature.skin.texture_operation_failed", { { "code", std::format("{:08X}", static_cast<uint32_t>(a_result)) } }, "Texture operation failed ({code})."));
	}

	Baked Baker::Build(const SkinMaterials::Overlays& a_layers, const std::weak_ptr<Entry>& a_owner)
	{
		Baked result;
		auto key = HashString("SkinOverlays/4/GPU-BC7-linear/BC5");
		size_t width = 0, height = 0;
		std::vector<const Overlay*> active;
		for (const auto& layer : a_layers) {
			if (a_owner.expired())
				return {};
			try {
				if (!sources.contains(layer.source)) {
					const auto bytes = SkinEditor::FindResource(layer.source);
					if (!bytes)
						throw std::runtime_error(T("feature.skin.overlay_missing_dds", "DDS not found."));
					size_t topMipBytes;
					const auto meta = SkinTextures::OverlayMetadata(*bytes, topMipBytes);
					sources.emplace(layer.source, Source{ meta.width, meta.height, HashBytes(bytes->data(), bytes->size()) });
				}
				const auto& source = sources.at(layer.source);
				if (source.width * source.height > width * height ||
					(source.width * source.height == width * height && source.width > width)) {
					width = source.width;
					height = source.height;
				}
				active.push_back(&layer);
				const std::array values{ layer.color[0], layer.color[1], layer.color[2], layer.opacity, layer.roughness, layer.metallic };
				key = CombineHashes(CombineHashes(key, source.hash), HashBytes(values.data(), sizeof(values)));
			} catch (const std::exception& e) {
				result.diagnostic += layer.source + ": " + e.what() + "\n";
			}
		}
		if (active.empty())
			return result;
		if (width % 4 || height % 4)
			throw std::runtime_error(T("feature.skin.overlay_dds_dimensions", "The largest overlay DDS must have dimensions divisible by 4 for block compression."));

		const auto stem = CombineHashes(key, { width, height }).ToHex();
		const auto files = Locations(stem);
		if (!Cached(files, width, height)) {
			auto [rgba, rm] = Bake(active, static_cast<uint32_t>(width), static_cast<uint32_t>(height), a_owner);
			if (a_owner.expired())
				return {};
			const auto digest = Digest(rgba, rm).ToHex();
			const auto bytes = rgba.size() + rm.size();
			const std::array<SkinEditor::Output, 3> outputs{ { { files[0], std::move(rgba) }, { files[1], std::move(rm) }, { files[2], Bytes(digest.begin(), digest.end()) } } };
			SkinEditor::Publish(outputs, false);
			// Avoid walking the whole cache on every slider adjustment.
			if (bytes >= bytesUntilTrim) {
				Trim(files[2].parent_path());
				bytesUntilTrim = 128 * 1024 * 1024;
			} else {
				bytesUntilTrim -= bytes;
			}
		}
		result.paths = { std::string(Folder) + files[0].filename().string(), std::string(Folder) + files[1].filename().string() };
		return result;
	}
}
