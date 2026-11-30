#include "MoonTexture.h"

#include "RenderGraph/Async/Lanes.h"

#include <DirectXTex.h>
#include <mutex>
#include <unordered_map>

namespace
{
	/** @brief Matches ColorManagement::LEGACY_TEXTURE_GAMMA, the decode TextureToWorking applies under Linear Lighting. */
	constexpr float kLegacyTextureGamma = 1.8f;
	constexpr std::string_view kDataPrefix = "data\\";
	constexpr auto kDecodeFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;

	/** @brief Lowercase, backslashed path relative to Data, as BSResourceNiBinaryStream expects. */
	std::string ResourcePath(std::string_view path)
	{
		std::string result(path);
		std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
		if (result.starts_with(kDataPrefix))
			result.erase(0, kDataPrefix.size());
		return result;
	}

	/** @brief Decodes the texture's top mip and averages its colour weighted by alpha, as the disc is alpha blended. */
	std::optional<float3> Measure(const std::string& resourcePath, bool linearLighting)
	{
		RE::BSResourceNiBinaryStream stream(resourcePath);
		if (!stream.good())
			return std::nullopt;
		std::vector<uint8_t> bytes(stream.stream->totalSize);
		if (!stream.read(bytes.data(), static_cast<uint32_t>(bytes.size())))
			return std::nullopt;

		DirectX::ScratchImage source, decoded;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
			return std::nullopt;
		const auto& top = *source.GetImage(0, 0, 0);
		const HRESULT decodeResult = DirectX::IsCompressed(top.format) ? DirectX::Decompress(top, kDecodeFormat, decoded) :
		                                                                 DirectX::Convert(top, kDecodeFormat, DirectX::TEX_FILTER_DEFAULT, 0.f, decoded);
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

namespace
{
	/** @brief A queued measurement: the resource path and the decode mode. */
	struct MeasureJob
	{
		std::string resourcePath;
		bool linearLighting = false;
	};

	/** @brief The measurements by mode and path, and the lane that makes them. */
	struct MeanCache
	{
		std::mutex mutex;
		std::array<std::unordered_map<std::string, MoonTexture::Mean>, 2> means;  // a queued path holds a mean that is not ready
		RenderGraph::Frame::JobLane<MeasureJob>* lane = nullptr;                  // made on first use, lives as long as the process
	};

	MeanCache& Cache()
	{
		static MeanCache s_cache;
		return s_cache;
	}

	/** @brief Runs one measurement on the lane and stores it. */
	void RunMeasure(MeasureJob& a_job)
	{
		const auto mean = Measure(a_job.resourcePath, a_job.linearLighting);
		if (!mean)
			logger::warn("[Physical Sky] Cannot read moon texture '{}'; its disc falls back to vanilla brightness", a_job.resourcePath);
		auto& cache = Cache();
		std::scoped_lock lock(cache.mutex);
		cache.means[a_job.linearLighting][a_job.resourcePath] = { .ready = true, .color = mean };
	}
}

MoonTexture::Mean MoonTexture::GetMeanColor(std::string_view path, bool linearLighting)
{
	if (path.empty())
		return { .ready = true };

	auto resourcePath = ResourcePath(path);
	auto& cache = Cache();
	{
		std::scoped_lock lock(cache.mutex);
		auto& means = cache.means[linearLighting];
		if (const auto found = means.find(resourcePath); found != means.end())
			return found->second;
		means.emplace(resourcePath, Mean{});
		// Reading an archive blocks on the disk, so the decode runs on the streaming lane.
		if (!cache.lane)
			cache.lane = new RenderGraph::Frame::JobLane<MeasureJob>({ "Physical Sky moon textures", RenderGraph::Frame::Executor::Streaming }, RunMeasure);
	}
	if (!cache.lane->Post(MeasureJob{ resourcePath, linearLighting })) {
		std::scoped_lock lock(cache.mutex);
		cache.means[linearLighting][resourcePath] = { .ready = true };
	}
	return {};
}
