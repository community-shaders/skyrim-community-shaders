#include "OverlayThumbnails.h"

#include "../Runtime/Textures.h"
#include "Globals.h"
#include "Utils/D3D.h"

#include <BS_thread_pool.hpp>
#include <DirectXTex.h>
#include <fstream>

namespace SkinEditor
{
	namespace
	{
		using winrt::com_ptr;
		constexpr UINT Size = 256;
		struct Mip
		{
			DirectX::ScratchImage pixels;
			DirectX::TexMetadata source;
		};

		// The index contains loose files from virtual Data only. Seek directly to the display mip
		// rather than materializing an entire 4K texture for each cell.
		Mip ReadMip(const std::string& a_path)
		{
			using namespace DirectX;
			std::ifstream stream(std::filesystem::path("Data") / std::filesystem::u8path(a_path), std::ios::binary);
			std::array<uint8_t, 148> header{};
			stream.read(reinterpret_cast<char*>(header.data()), header.size());
			DDSMetaData dds{};
			const auto meta = SkinTextures::Metadata({ header.data(), static_cast<size_t>(stream.gcount()) }, &dds);
			if (meta.IsPMAlpha() || meta.format == DXGI_FORMAT_BC5_UNORM || meta.width > 8192 || meta.height > 8192)
				throw std::runtime_error("Unsupported preview DDS");
			auto width = meta.width, height = meta.height;
			size_t offset = dds.IsDX10() ? 148 : 128;
			for (size_t mip = 1; mip < meta.mipLevels && std::max(width, height) > Size; ++mip) {
				size_t pitch, bytes;
				DX::ThrowIfFailed(ComputePitch(meta.format, width, height, pitch, bytes));
				offset += bytes;
				width = std::max<size_t>(1, width / 2);
				height = std::max<size_t>(1, height / 2);
			}
			Mip result;
			result.source = meta;
			DX::ThrowIfFailed(result.pixels.Initialize2D(MakeLinear(meta.format), width, height, 1, 1));
			stream.clear();
			stream.seekg(offset);
			if (!stream.read(reinterpret_cast<char*>(result.pixels.GetPixels()), result.pixels.GetPixelsSize()))
				throw std::runtime_error("Incomplete preview mip");
			// Some packs omit mipmaps. Downsample those off the rendering thread.
			if (std::max(width, height) > Size || (IsCompressed(meta.format) && (width % 4 || height % 4))) {
				if (IsCompressed(meta.format)) {
					ScratchImage decoded;
					DX::ThrowIfFailed(Decompress(*result.pixels.GetImage(0, 0, 0), DXGI_FORMAT_R8G8B8A8_UNORM, decoded));
					result.pixels = std::move(decoded);
				}
				const auto extent = std::max(width, height);
				if (extent > Size) {
					ScratchImage resized;
					DX::ThrowIfFailed(Resize(*result.pixels.GetImage(0, 0, 0), std::max<size_t>(1, width * Size / extent),
						std::max<size_t>(1, height * Size / extent), TEX_FILTER_LINEAR | TEX_FILTER_FORCE_NON_WIC, resized));
					result.pixels = std::move(resized);
				}
			}
			return result;
		}
	}

	struct OverlayThumbnails::State
	{
		struct Entry
		{
			Image image;
			std::future<Mip> read;
			int used = -1;
		};
		BS::thread_pool<> worker{ 1 };
		std::unordered_map<std::string, Entry> cache;
		int frame = -1;
		int uploaded = 0;
	};

	void OverlayThumbnails::Clear()
	{
		// A running read owns only its path. Closing the picker need not wait for it.
		if (state) {
			state->worker.purge();
			state->cache.clear();
		}
	}

	const OverlayThumbnails::Image& OverlayThumbnails::Get(const std::string& a_path)
	{
		using namespace std::chrono_literals;
		static const Image pending;
		if (!state)
			state = std::make_shared<State>();
		auto& s = *state;
		const int frame = ImGui::GetFrameCount();
		if (s.frame != frame) {
			s.frame = frame;
			s.uploaded = 0;
		}
		// ImGui keeps raw SRV pointers until end of frame. Never evict a view already submitted.
		if (!s.cache.contains(a_path) && s.cache.size() >= 64) {
			const auto oldest = std::ranges::min_element(s.cache, {}, [](const auto& item) { return item.second.used; });
			if (oldest->second.used == frame)
				return pending;
			s.cache.erase(oldest);
		}
		auto& entry = s.cache[a_path];
		entry.used = frame;
		if (!entry.image.view && !entry.image.failed) {
			try {
				if (!entry.read.valid()) {
					if (s.worker.get_tasks_total() < 4)
						entry.read = s.worker.submit_task([path = a_path] { return ReadMip(path); });
				} else if (s.uploaded < 2 && entry.read.wait_for(0s) == std::future_status::ready) {
					++s.uploaded;
					auto mip = entry.read.get();
					auto& image = entry.image;
					auto& pixels = mip.pixels;
					DX::ThrowIfFailed(DirectX::CreateShaderResourceView(globals::d3d::device, pixels.GetImages(), pixels.GetImageCount(), pixels.GetMetadata(), image.view.put()));
					Util::SetResourceName(image.view.get(), "Skin::Thumbnail SRV");
					com_ptr<ID3D11Resource> texture;
					image.view->GetResource(texture.put());
					Util::SetResourceName(texture.get(), "Skin::Thumbnail");
					image.width = mip.source.width;
					image.height = mip.source.height;
					image.format = mip.source.format;
				}
			} catch (const std::exception& e) {
				entry.image.view = nullptr;
				entry.image.failed = true;
				logger::debug("[Advanced Skin] Preview {}: {}", a_path, e.what());
			}
		}
		return entry.image;
	}
}
