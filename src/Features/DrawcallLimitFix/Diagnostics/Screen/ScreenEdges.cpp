#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenRecording.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include <algorithm>
#include <cmath>
#include <iterator>

// The pictures: the check for a straight edge at an earlier render size, and the image files.

namespace DCLF::Screen
{
	namespace
	{
		constexpr int kW = static_cast<int>(kWidth), kH = static_cast<int>(kHeight);

		float Texel(const Picture& a_picture, std::size_t a_index, std::size_t a_channel)
		{
			const auto half = a_picture.texels[a_index * 4 + a_channel];
			// Infinite and not-a-number, by the bits: the build's fast float model folds isfinite away.
			return (half & 0x7C00) == 0x7C00 ? 0.0f : DirectX::PackedVector::XMConvertHalfToFloat(half);
		}

		/** @brief The value a_share of the way up a_values, which it reorders. */
		float Quantile(std::vector<float>& a_values, double a_share)
		{
			if (a_values.empty())
				return 0.0f;
			const auto at = a_values.begin() + static_cast<std::ptrdiff_t>(static_cast<double>(a_values.size() - 1) * a_share);
			std::nth_element(a_values.begin(), at, a_values.end());
			return *at;
		}

		/** @brief One channel, squeezed so that a step in the dark counts as one in the light does. */
		std::vector<float> Plane(const Picture& a_picture, std::size_t a_channel)
		{
			std::vector<float> plane(std::size_t(kW) * kH), sample;
			for (std::size_t i = 0; i < plane.size(); ++i) {
				plane[i] = Texel(a_picture, i, a_channel);
				if (i % 7 == 0)
					sample.push_back(std::abs(plane[i]));
			}
			const float scale = std::max(Quantile(sample, 0.5), 1e-5f);
			for (auto& value : plane)
				value = std::asinh(value / scale);
			return plane;
		}

		/** @brief The step over a line of the picture: its middle value, and the share of the line with that sign. */
		struct LineStep
		{
			float size = 0.0f, agree = 0.0f;
		};

		/** @brief The step over column (or row) a_line along [a_from, a_to). */
		LineStep StepAt(const std::vector<float>& a_plane, bool a_column, int a_line, int a_from, int a_to)
		{
			if (a_line < 3 || a_line + 4 > (a_column ? kW : kH) || a_to - a_from < 8)
				return {};
			const auto at = [&](int a_across, int a_along) {
				return a_column ? a_plane[std::size_t(a_along) * kW + a_across] : a_plane[std::size_t(a_across) * kW + a_along];
			};
			std::vector<float> steps;
			steps.reserve(static_cast<std::size_t>(a_to - a_from));
			// The texels at the line are left out: an upsampled buffer blurs its edge over them.
			for (int i = a_from; i < a_to; ++i)
				steps.push_back((at(a_line + 2, i) + at(a_line + 3, i) - at(a_line - 3, i) - at(a_line - 2, i)) * 0.5f);
			const float size = Quantile(steps, 0.5);
			const auto same = std::ranges::count_if(steps, [&](float a_step) { return a_step * size > 0.0f; });
			return { size, static_cast<float>(same) / static_cast<float>(steps.size()) };
		}

		/** @brief Whether a step runs along [0, a_end) of the line near a_line, stands out from its surroundings and stops at a_end. */
		bool EdgeAt(const std::vector<float>& a_plane, bool a_column, int a_line, int a_end)
		{
			const int limit = a_column ? kW : kH, length = a_column ? kH : kW;
			LineStep best;
			int where = a_line;
			for (int line = a_line - 1; line <= a_line + 1; ++line)
				if (const auto step = StepAt(a_plane, a_column, line, 1, a_end - 2); std::abs(step.size) > std::abs(best.size)) {
					best = step;
					where = line;
				}
			if (std::abs(best.size) < 0.01f || best.agree < 0.75f)
				return false;
			std::vector<float> around;
			for (int line = std::max(3, where - 60); line <= std::min(limit - 4, where + 60); ++line)
				if (std::abs(line - where) > 5)
					around.push_back(std::abs(StepAt(a_plane, a_column, line, 1, a_end - 2).size));
			if (around.size() < 12 || std::abs(best.size) < 3.0f * Quantile(around, 0.9))
				return false;
			// Past the corner both sides are outside the old size, so the step ends there. A wall's does not.
			if (length - a_end >= length / 10) {
				const auto past = StepAt(a_plane, a_column, where, a_end + 3, length - 1);
				if (past.size * best.size > 0.0f && std::abs(past.size) > 0.35f * std::abs(best.size))
					return false;
			}
			return true;
		}
	}

	std::vector<Edge> FindEdges(const Picture& a_picture, Size a_render, Size a_display, const std::vector<Size>& a_earlier)
	{
		std::vector<Edge> edges;
		if (!a_display)
			return edges;
		std::vector<Edge> wanted;
		// Outside the present size a texture holds old frames, which end at old sizes by right.
		for (const auto size : a_earlier)
			if (size.width < a_render.width && size.height < a_render.height)
				wanted.push_back({ .size = size });
		if (wanted.empty())
			return edges;
		for (std::size_t channel = 0; channel < 4; ++channel) {
			const auto plane = Plane(a_picture, channel);
			for (auto& edge : wanted) {
				const int column = static_cast<int>(std::lround(double(edge.size.width) / a_display.width * kW)) - 1;
				const int row = static_cast<int>(std::lround(double(edge.size.height) / a_display.height * kH)) - 1;
				const bool right = EdgeAt(plane, true, column, row), bottom = EdgeAt(plane, false, row, column);
				edge.both |= right && bottom;
				edge.right |= right;
				edge.bottom |= bottom;
			}
		}
		std::ranges::copy_if(wanted, std::back_inserter(edges), [](const Edge& a_edge) { return a_edge.right || a_edge.bottom; });
		return edges;
	}

	std::string Encode(const Picture& a_picture, float& a_white, bool a_lossless)
	{
		std::vector<float> sample;
		bool grey = true;
		for (std::size_t i = 0; i < std::size_t(kW) * kH; ++i) {
			grey = grey && Texel(a_picture, i, 1) == 0.0f && Texel(a_picture, i, 2) == 0.0f;
			for (std::size_t c = 0; c < 3 && i % 5 == 0; ++c)
				sample.push_back(std::abs(Texel(a_picture, i, c)));
		}
		const float most = *std::ranges::max_element(sample);
		const float high = Quantile(sample, 0.99);
		a_white = std::max(high > 1e-6f ? high : most, 1e-6f);
		DirectX::ScratchImage image;
		if (FAILED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, 1, 1)))
			return {};
		const auto* target = image.GetImage(0, 0, 0);
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x) {
				auto* texel = target->pixels + y * target->rowPitch + x * 4;
				for (std::size_t c = 0; c < 3; ++c) {
					const float value = std::abs(Texel(a_picture, std::size_t(y) * kW + x, grey ? 0 : c)) / a_white;
					texel[c] = static_cast<std::uint8_t>(std::lround(std::pow(std::min(value, 1.0f), 1.0f / 2.2f) * 255.0f));
				}
				texel[3] = 255;
			}
		DirectX::Blob blob;
		if (FAILED(DirectX::SaveToWICMemory(*target, DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(a_lossless ? DirectX::WIC_CODEC_PNG : DirectX::WIC_CODEC_JPEG), blob)))
			return {};
		return { reinterpret_cast<const char*>(blob.GetBufferPointer()), blob.GetBufferSize() };
	}

	std::string EncodeValues(const Picture& a_picture, float& a_white, std::size_t& a_nonFinite)
	{
		const std::size_t width = a_picture.width, height = a_picture.height;
		a_white = 1.0f;
		a_nonFinite = 0;
		for (std::size_t i = 0; i < width * height; ++i)
			for (std::size_t c = 0; c < 3; ++c) {
				a_nonFinite += (a_picture.texels[i * 4 + c] & 0x7C00) == 0x7C00 ? 1u : 0u;
				a_white = std::max(a_white, Texel(a_picture, i, c));  // zero for one that is not finite
			}
		// An infinity shows as white. A value that is no number, or below zero, shows as black.
		const auto encoded = [&](std::size_t a_index, std::size_t a_channel) {
			if (a_picture.texels[a_index * 4 + a_channel] == 0x7C00)
				return std::uint16_t(65535);
			return static_cast<std::uint16_t>(std::lround(std::max(0.0f, Texel(a_picture, a_index, a_channel)) / a_white * 65535.0f));
		};
		DirectX::ScratchImage image;
		if (FAILED(image.Initialize2D(DXGI_FORMAT_R16G16B16A16_UNORM, width, height, 1, 1)))
			return {};
		const auto* target = image.GetImage(0, 0, 0);
		for (std::size_t y = 0; y < height; ++y) {
			auto* row = reinterpret_cast<std::uint16_t*>(target->pixels + y * target->rowPitch);
			for (std::size_t x = 0; x < width; ++x) {
				for (std::size_t c = 0; c < 3; ++c)
					row[x * 4 + c] = encoded(y * width + x, c);
				row[x * 4 + 3] = 65535;
			}
		}
		DirectX::Blob blob;
		if (FAILED(DirectX::SaveToWICMemory(*target, DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), blob)))
			return {};
		return { reinterpret_cast<const char*>(blob.GetBufferPointer()), blob.GetBufferSize() };
	}
}
