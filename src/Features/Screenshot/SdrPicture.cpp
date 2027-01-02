#include "SdrPicture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace
{
	constexpr float kPqMaxNits = 10000.0f;
	// Of the paper white: brighter pixels are compressed.
	constexpr float kShoulder = 0.8f;

	/** @brief Linear light over the paper white for each PQ value, in steps finer than those of a 10-bit frame. */
	std::vector<float> PqTable(float a_paperWhite)
	{
		constexpr float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 32.0f;
		constexpr float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 128.0f, c3 = 2392.0f / 128.0f;
		std::vector<float> table(4096);
		for (std::size_t i = 0; i < table.size(); ++i) {
			const float p = std::pow(static_cast<float>(i) / static_cast<float>(table.size() - 1), 1.0f / m2);
			table[i] = std::pow((std::max)(p - c1, 0.0f) / (c2 - c3 * p), 1.0f / m1) * kPqMaxNits / a_paperWhite;
		}
		return table;
	}

	/** @brief a_peak becomes 1, and the slope at the shoulder stays 1. */
	float Compress(float a_value, float a_peak)
	{
		if (a_value <= kShoulder || a_peak <= 1.0f)
			return (std::min)(a_value, 1.0f);
		const float t = (std::min)((a_value - kShoulder) / (a_peak - kShoulder), 1.0f);
		const float slope = (a_peak - kShoulder) / (1.0f - kShoulder);
		return kShoulder + (1.0f - kShoulder) * slope * t / (1.0f + (slope - 1.0f) * t);
	}

	std::uint8_t ToByte(float a_linear) { return static_cast<std::uint8_t>(std::pow(a_linear, 1.0f / 2.2f) * 255.0f + 0.5f); }

	HRESULT FromHdr(const DirectX::Image& a_frame, const Screenshot::HdrEncoding& a_hdr, DirectX::ScratchImage& a_out)
	{
		if (const HRESULT result = a_out.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, a_frame.width, a_frame.height, 1, 1); FAILED(result))
			return result;
		const auto& target = *a_out.GetImage(0, 0, 0);
		const auto table = PqTable(a_hdr.paperWhite);
		const float peak = a_hdr.peakNits / a_hdr.paperWhite;
		return DirectX::EvaluateImage(a_frame, [&](const DirectX::XMVECTOR* a_pixels, std::size_t a_width, std::size_t a_row) {
			auto* out = target.pixels + a_row * target.rowPitch;
			for (std::size_t x = 0; x < a_width; ++x, out += 4) {
				DirectX::XMFLOAT4 pq;
				DirectX::XMStoreFloat4(&pq, DirectX::XMVectorSaturate(a_pixels[x]));
				const auto linear = [&](float a_value) { return table[static_cast<std::size_t>(a_value * static_cast<float>(table.size() - 1) + 0.5f)]; };
				const float r = linear(pq.x), g = linear(pq.y), b = linear(pq.z);
				// BT.2020 to BT.709
				std::array<float, 3> colour{
					(std::max)(1.660491f * r - 0.587641f * g - 0.072850f * b, 0.0f),
					(std::max)(-0.124550f * r + 1.132900f * g - 0.008349f * b, 0.0f),
					(std::max)(-0.018151f * r - 0.100579f * g + 1.118730f * b, 0.0f),
				};
				// One factor for the three channels keeps the hue.
				const float brightest = std::ranges::max(colour);
				const float scale = brightest > kShoulder ? Compress(brightest, peak) / brightest : 1.0f;
				for (std::size_t i = 0; i < colour.size(); ++i)
					out[i] = ToByte(colour[i] * scale);
				out[3] = 255;
			}
		});
	}

	HRESULT FromSdr(const DirectX::Image& a_frame, DirectX::ScratchImage& a_out)
	{
		const HRESULT result = a_frame.format == DXGI_FORMAT_R8G8B8A8_UNORM ?
		                           a_out.InitializeFromImage(a_frame) :
		                           DirectX::Convert(a_frame, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_SRGB, DirectX::TEX_THRESHOLD_DEFAULT, a_out);
		if (FAILED(result))
			return result;
		// Nothing reads the alpha of a back buffer, so it holds anything.
		const auto& image = *a_out.GetImage(0, 0, 0);
		for (std::size_t y = 0; y < image.height; ++y)
			for (std::size_t x = 0; x < image.width; ++x)
				image.pixels[y * image.rowPitch + x * 4 + 3] = 255;
		return S_OK;
	}
}

std::shared_ptr<const DirectX::ScratchImage> Screenshot::MakeSdrPicture(const DirectX::Image& a_frame, std::optional<HdrEncoding> a_hdr)
{
	auto picture = std::make_shared<DirectX::ScratchImage>();
	return SUCCEEDED(a_hdr ? FromHdr(a_frame, *a_hdr, *picture) : FromSdr(a_frame, *picture)) ? picture : nullptr;
}
