#include "RefusedNames.h"

#include "RenderGraph/Async/Lanes.h"
#include "Utils/Hash.h"

#include <DirectXTex.h>

#include <atomic>
#include <map>
#include <string>
#include <vector>

namespace DCLF
{
	namespace
	{
		/** @brief A texture for the streaming lane to read. look is an entry of Looks::byPath, which stays where it is. */
		struct ReadJob
		{
			std::string path;
			std::atomic<RefusedNames::Look>* look = nullptr;
		};

		/** @brief The diffuse textures looked at so far by path, and the lane that reads them. The scene lane alone uses the map. */
		struct Looks
		{
			std::map<std::string, std::atomic<RefusedNames::Look>> byPath;
			::RenderGraph::Frame::JobLane<ReadJob>* lane = nullptr;  // made on first use, lives as long as the process
		};

		Looks& TextureLooks()
		{
			static auto* looks = new Looks;
			return *looks;
		}

		/** @brief Lowercase, backslashed path relative to Data, as BSResourceNiBinaryStream expects. */
		std::string ResourcePath(std::string_view a_path)
		{
			constexpr std::string_view kDataPrefix = "data\\";
			std::string result(a_path);
			std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
			if (result.starts_with(kDataPrefix))
				result.erase(0, kDataPrefix.size());
			return result;
		}

		bool Clear(const DirectX::Image& a_level)
		{
			constexpr auto kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			DirectX::ScratchImage decoded;
			const DirectX::Image* image = &a_level;
			if (a_level.format != kFormat) {
				const HRESULT result = DirectX::IsCompressed(a_level.format) ? DirectX::Decompress(a_level, kFormat, decoded) :
				                                                               DirectX::Convert(a_level, kFormat, DirectX::TEX_FILTER_DEFAULT, 0.f, decoded);
				if (FAILED(result))
					return false;
				image = decoded.GetImage(0, 0, 0);
			}
			for (std::size_t y = 0; y < image->height; ++y) {
				const auto* row = image->pixels + y * image->rowPitch;
				for (std::size_t x = 0; x < image->width; ++x)
					if (row[x * 4 + 3] != 0)
						return false;
			}
			return true;
		}

		RefusedNames::Look Read(const std::string& a_path)
		{
			using Look = RefusedNames::Look;
			RE::BSResourceNiBinaryStream stream(a_path);
			if (!stream.good())
				return Look::Shows;
			std::vector<std::uint8_t> bytes(stream.stream->totalSize);
			DirectX::ScratchImage source;
			if (bytes.empty() || !stream.read(bytes.data(), static_cast<std::uint32_t>(bytes.size())) ||
				FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)) ||
				!DirectX::HasAlpha(source.GetMetadata().format))
				return Look::Shows;
			// The smallest level first: it settles almost every texture that shows, and only a clear one is decoded whole.
			for (std::size_t level = source.GetMetadata().mipLevels; level-- > 0;)
				if (const auto* image = source.GetImage(level, 0, 0); !image || !Clear(*image))
					return Look::Shows;
			return Look::Blank;
		}

		RefusedNames::Look LookOfTexture(const char* a_path)
		{
			using Look = RefusedNames::Look;
			if (!a_path || !*a_path)
				return Look::Shows;
			auto& looks = TextureLooks();
			const auto [entry, added] = looks.byPath.try_emplace(ResourcePath(a_path), Look::Unread);
			auto& look = entry->second;
			if (!added)
				return look.load(std::memory_order_relaxed);
			// Reading an archive blocks on the disk.
			if (!looks.lane)
				looks.lane = new ::RenderGraph::Frame::JobLane<ReadJob>({ "DCLF refused textures", ::RenderGraph::Frame::Executor::Streaming },
					[](ReadJob& a_job) { a_job.look->store(Read(a_job.path), std::memory_order_relaxed); });
			if (!looks.lane->Post({ entry->first, &look }))
				look.store(Look::Shows, std::memory_order_relaxed);
			return look.load(std::memory_order_relaxed);
		}
	}

	RefusedNames::Look RefusedNames::LookOf(const SceneCapture::LeafView& a_leaf)
	{
		const auto* property = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!property || !a_leaf.alpha)
			return Look::Shows;
		// NiAlphaProperty's packed flags.
		const auto field = [flags = a_leaf.alpha->flags](std::uint32_t a_shift, std::uint32_t a_mask) { return (flags >> a_shift) & a_mask; };
		constexpr std::uint32_t kOne = 0, kSrcAlpha = 6, kInvSrcAlpha = 7;
		constexpr std::uint32_t kGreater = 4, kGreaterEqual = 6;
		const bool blendHides = a_leaf.AlphaBlending() && field(1, 0xF) == kSrcAlpha && (field(5, 0xF) == kInvSrcAlpha || field(5, 0xF) == kOne);
		const bool testHides = a_leaf.AlphaTesting() && (field(10, 0x7) == kGreater || (field(10, 0x7) == kGreaterEqual && a_leaf.alpha->threshold != 0));
		if (!blendHides && !testHides)
			return Look::Shows;
		if (property->materialAlpha <= 0.0f || property->alpha <= 0.0f)
			return Look::Blank;
		return LookOfTexture(property->diffuseName.c_str());
	}

	RefusedNames::Claim RefusedNames::Take(Ineligible a_reason, bool a_hidden, std::string_view a_name, std::string_view a_parent)
	{
		const auto reason = static_cast<std::size_t>(a_reason);
		if (reason >= kReasons || names[a_hidden][reason] >= kNamesPerReason)
			return Claim::Skipped;
		Util::Fnv1a key;
		key.Mix(static_cast<std::uint64_t>(reason) * 2 + a_hidden);
		key.Mix(std::hash<std::string_view>{}(a_name));
		key.Mix(std::hash<std::string_view>{}(a_parent));
		if (!named.insert(key.value).second)
			return Claim::Skipped;
		return ++names[a_hidden][reason] == kNamesPerReason ? Claim::Last : Claim::Named;
	}

	bool RefusedNames::Full(Ineligible a_reason) const
	{
		const auto reason = static_cast<std::size_t>(a_reason);
		return reason >= kReasons || (names[0][reason] >= kNamesPerReason && names[1][reason] >= kNamesPerReason);
	}
}
