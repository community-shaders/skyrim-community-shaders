#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

/**
 * @brief The render graph side of Bink: the movie texture, the staging buffers and the Present anchor's client. BinkHooks.cpp decides per tick
 * whether the graph draws. MakeLayout runs on the thread that makes the tiles, the rest on the render thread, and a pass may record on a worker,
 * which reads only the frame its run's commit stored.
 */
namespace RenderGraph::Engine::Bink
{
	/** @brief The video rectangle, and the quad in clip space. */
	struct TileDesc
	{
		std::uint32_t x = 0, y = 0, width = 0, height = 0;
		float rect[4]{};  // left, top, right, bottom
	};

	/** @brief In the engine's order: whole-tile rows with their right edge tile, then the bottom row. */
	struct Layout
	{
		std::uint32_t videoWidth = 0, videoHeight = 0;
		std::vector<TileDesc> tiles;
	};

	/**
	 * @brief The tiles and quads BSMovie::CreateTileTextures (SE 87904, AE 90275) makes. The edge sizes are the edge tiles' power-of-two sizes, or 0
	 * when the video divides evenly.
	 */
	Layout MakeLayout(std::uint32_t a_videoWidth, std::uint32_t a_videoHeight, std::uint32_t a_tileSize, std::uint32_t a_columns, std::uint32_t a_rows,
		std::uint32_t a_edgeWidth, std::uint32_t a_edgeHeight, float a_scale, float a_x, float a_y, std::uint32_t a_screenWidth, std::uint32_t a_screenHeight);

	namespace Graph
	{
		class Movie;

		/** @brief A failure is fatal. */
		void Setup();

		/**
		 * @brief Whether this tick may draw on the graph. If not, it queues nothing: it lags while the UI stage's schedule does not hold the client's
		 * newest registration, or is a tap error when the graph path is down.
		 */
		bool Begin();

		/** @brief Null only for a layout with no tiles. */
		std::shared_ptr<Movie> CreateMovie(const Layout& a_layout, std::uint32_t a_tileSize);

		/** @brief Where the decoder writes a tile. Null when no staging buffer is free. */
		std::byte* Lock(Movie& a_movie, std::uint32_t a_tile, std::uint32_t& a_rowPitch);

		/**
		 * @brief Queues the movie's frame for the Present anchor, onto the frame's interface target (Engine::UiTargets). False when there is nothing
		 * to draw.
		 */
		bool Queue(const std::shared_ptr<Movie>& a_movie);

		/**
		 * @brief Makes the frame the tick decoded the movie's last one. A tick that lags queues nothing, and the next tick may draw without decoding:
		 * it then shows this frame, as the engine's tiles would.
		 */
		void EndTick(Movie& a_movie);

		/** @brief Resets for the next movie. The client stays registered. */
		void MovieEnded();
	}
}
