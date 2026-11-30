#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <optional>

/**
 * @brief Spreads a water reflection's cubemap refresh over successive updates.
 * The engine refreshes a water cubemap with two single-face calls per update, the second clearing the
 * scene lists. The schedule holds the first call and renders only the next face of a fixed rotation in
 * place of the pair, so each update draws one face. Other face masks and batch sizes render unchanged.
 */
struct WaterReflectionSchedule
{
	/** @brief Arguments of one BSCubeMapCamera::RenderCubemap call. */
	struct Draw
	{
		int faceMask;
		bool arg3;
		bool clearScenes;
		bool arg5;
	};

	/** @brief Renders @p draw through @p render, or folds the native two-call update into one rotating face. */
	template <class Render>
	void Submit(Draw draw, Render&& render)
	{
		const bool first = !inBatch;
		inBatch = !draw.clearScenes;
		if (first && inBatch && IsSingleFace(draw.faceMask)) {
			pending = draw;
			return;
		}
		if (pending) {
			const auto held = *pending;
			pending.reset();
			if (draw.clearScenes && IsSingleFace(draw.faceMask)) {
				draw.faceMask = 1 << faceOrder[nextFace];
				nextFace = (nextFace + 1) % faceOrder.size();
			} else {
				render(held);
			}
		}
		render(draw);
	}

private:
	static constexpr std::array faceOrder{ 0, 1, 4, 2, 3, 5 };
	static constexpr bool IsSingleFace(int mask)
	{
		const auto bits = static_cast<unsigned int>(mask);
		return bits < (1u << faceOrder.size()) && std::has_single_bit(bits);
	}
	std::size_t nextFace = 0;
	std::optional<Draw> pending;
	bool inBatch = false;
};
