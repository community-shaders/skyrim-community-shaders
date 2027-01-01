#include "MoonTexture.h"

#include "Utils/DDS.h"

namespace
{
	/** @brief Matches ColorManagement::LEGACY_TEXTURE_GAMMA, the decode TextureToWorking applies under Linear Lighting. */
	constexpr float kLegacyTextureGamma = 1.8f;
	constexpr auto kDecodeFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
	/** @brief Largest side worth measuring: a mean needs no more, and a 2K top mip stalls the main thread for ~100 ms. */
	constexpr size_t kMaxMeasuredSize = 256;

	/** @brief Decodes the texture's largest mip within kMaxMeasuredSize (the smallest it has otherwise) and averages its colour weighted by alpha, as the disc is alpha blended. */
	std::optional<float3> Measure(const std::string& resourcePath, bool linearLighting)
	{
		DirectX::ScratchImage source, decoded;
		if (!Util::LoadDDS(resourcePath, source))
			return std::nullopt;
		const auto& measured = Util::FindMip(source, kMaxMeasuredSize);
		const HRESULT decodeResult = DirectX::IsCompressed(measured.format) ? DirectX::Decompress(measured, kDecodeFormat, decoded) :
		                                                                      DirectX::Convert(measured, kDecodeFormat, DirectX::TEX_FILTER_DEFAULT, 0.f, decoded);
		if (FAILED(decodeResult))
			return std::nullopt;

		const auto& image = *decoded.GetImage(0, 0, 0);
		std::array<double, 3> sum{};
		for (size_t y = 0; y < image.height; ++y) {
			const auto* row = reinterpret_cast<const float*>(image.pixels + y * image.rowPitch);
			for (size_t x = 0; x < image.width; ++x) {
				const float* texel = row + x * 4;
				for (size_t channel = 0; channel < sum.size(); ++channel) {
					const float value = std::max(texel[channel], 0.f);
					sum[channel] += (linearLighting ? std::pow(value, kLegacyTextureGamma) : value) * texel[3];
				}
			}
		}
		const double texelCount = static_cast<double>(image.width * image.height);
		return float3(static_cast<float>(sum[0] / texelCount), static_cast<float>(sum[1] / texelCount), static_cast<float>(sum[2] / texelCount));
	}
}

std::optional<float3> MoonTexture::GetMeanColor(std::string_view path, bool linearLighting)
{
	if (path.empty())
		return std::nullopt;

	static std::array<std::unordered_map<std::string, std::optional<float3>>, 2> caches;
	auto& cache = caches[linearLighting];
	auto resourcePath = Util::ResourcePath(path);
	if (const auto found = cache.find(resourcePath); found != cache.end())
		return found->second;

	const auto mean = Measure(resourcePath, linearLighting);
	if (!mean)
		logger::warn("[Physical Sky] Cannot read moon texture '{}'; its disc falls back to vanilla brightness", resourcePath);
	return cache.emplace(std::move(resourcePath), mean).first->second;
}
