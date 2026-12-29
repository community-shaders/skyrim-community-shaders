#include "DDS.h"

namespace Util
{
	std::string ResourcePath(std::string_view path)
	{
		constexpr std::string_view kDataPrefix = "data\\";
		std::string result(path);
		std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
		if (result.starts_with(kDataPrefix))
			result.erase(0, kDataPrefix.size());
		return result;
	}

	bool LoadDDS(const std::string& resourcePath, DirectX::ScratchImage& image)
	{
		RE::BSResourceNiBinaryStream stream(resourcePath);
		if (!stream.good())
			return false;

		std::vector<uint8_t> bytes(stream.stream->totalSize);
		if (bytes.empty() || !stream.read(bytes.data(), static_cast<uint32_t>(bytes.size())))
			return false;

		return SUCCEEDED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, image));
	}

	const DirectX::Image& FindMip(const DirectX::ScratchImage& image, size_t maxSize)
	{
		const auto& metadata = image.GetMetadata();
		size_t mip = 0;
		while (mip + 1 < metadata.mipLevels && std::max(metadata.width, metadata.height) >> mip > maxSize)
			++mip;
		return *image.GetImage(mip, 0, 0);
	}
}
