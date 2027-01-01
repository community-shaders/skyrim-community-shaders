#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace DirectX
{
	class ScratchImage;
}

namespace GraphResources
{
	class Texture2D;
	class Texture3D;
}

namespace RenderGraph
{
	/** @brief A persistent graph texture with a_image's contents: a 2D texture, an array or a cubemap, with its mips. Null when it cannot be
	*  made. Render thread. */
	std::unique_ptr<GraphResources::Texture2D> MakeImageTexture(const DirectX::ScratchImage& a_image, std::string a_name);

	/** @brief MakeImageTexture for a volume. */
	std::unique_ptr<GraphResources::Texture3D> MakeVolumeTexture(const DirectX::ScratchImage& a_image, std::string a_name);

	/** @brief Loads a DDS file (as MakeImageTexture) and publishes it under a_id. At setup, render thread. Fatal when the file cannot be read. */
	std::unique_ptr<GraphResources::Texture2D> PublishFileTexture(const std::filesystem::path& a_path, std::string_view a_id);
}
