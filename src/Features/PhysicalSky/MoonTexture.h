#pragma once

namespace MoonTexture
{
	/** @brief A moon texture's measurement: whether it is done, and its mean (nullopt when the texture cannot be read). */
	struct Mean
	{
		bool ready = false;
		std::optional<float3> color;
	};

	/**
	 * @brief Any thread. Mean linear colour times alpha over a moon texture's top mip, decoded as Sky.hlsl's TextureToWorking does.
	 * The first call for a path queues the read and decode on a streaming job and returns not ready. Later calls return the result
	 * once the job finished. Nothing waits.
	 * @param path Texture path as the engine stores it, e.g. "Data/Textures/Sky/Masser_full.dds"; loose or archived.
	 * @param linearLighting Whether Linear Lighting's legacy texture gamma decode applies.
	 * @return The measurement. Cached per path and mode.
	 */
	Mean GetMeanColor(std::string_view path, bool linearLighting);
}
