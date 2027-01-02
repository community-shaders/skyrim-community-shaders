#pragma once

namespace MoonTexture
{
	struct Mean
	{
		bool ready = false;
		std::optional<float3> color;
	};

	/**
	* @brief Mean linear colour times alpha over a moon texture's top mip, decoded as Sky.hlsl's TextureToWorking does.
	* It is not ready until a worker has read the texture. Render thread.
	* @param path Texture path as the engine stores it, e.g. "Data/Textures/Sky/Masser_full.dds"; loose or archived.
	* @param linearLighting Whether Linear Lighting's legacy texture gamma decode applies.
	* @return No colour when the texture cannot be read. Cached per path and mode.
	*/
	Mean GetMeanColor(std::string_view path, bool linearLighting);
}
