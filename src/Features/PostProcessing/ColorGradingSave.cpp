#include "ColorGradingSave.h"

#include "Features/PostProcessing/ColorGrading.h"
#include "RenderGraph/HostCopy.h"
#include "Utils/FileLane.h"

#include <DirectXTex.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <optional>
#include <utility>

namespace ColorGradingSave
{
	namespace
	{
		constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

		struct Picture
		{
			const char* file = nullptr;
			std::uint32_t width = 0, height = 0, depth = 1;
			std::shared_ptr<RenderGraph::HostCopy> copy;
		};

		struct Images
		{
			FrameAnchors::Texture output, lut;
		};

		std::atomic<bool> requested = false;
		std::optional<Images> drawn;
		std::deque<std::vector<Picture>> copying;  // one entry per request, in the order they were submitted

		/** @brief On the file lane. */
		void Write(const Picture& a_picture, const std::filesystem::path& a_folder)
		{
			DirectX::ScratchImage image;
			const bool volume = a_picture.depth > 1;
			DX::ThrowIfFailed(volume ? image.Initialize3D(kFormat, a_picture.width, a_picture.height, a_picture.depth, 1) :
									   image.Initialize2D(kFormat, a_picture.width, a_picture.height, 1, 1));
			const auto bytes = a_picture.copy->Bytes(0);
			const std::size_t pitch = a_picture.copy->RowPitch();
			for (std::size_t z = 0; z < a_picture.depth; ++z) {
				const auto* target = image.GetImage(0, 0, z);
				for (std::size_t y = 0; y < a_picture.height; ++y)
					std::memcpy(target->pixels + y * target->rowPitch, bytes.subspan((z * a_picture.height + y) * pitch, target->rowPitch).data(), target->rowPitch);
			}
			const auto path = a_folder / a_picture.file;
			DX::ThrowIfFailed(DirectX::SaveToDDSFile(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::DDS_FLAGS_NONE, path.c_str()));
			logger::info("[Color Grading] Saved {}", Util::PathHelpers::ToUtf8(path));
		}

		void WriteAll(const std::vector<Picture>& a_pictures)
		{
			try {
				const std::filesystem::path folder = kFolder;
				std::filesystem::create_directories(folder);
				for (const auto& picture : a_pictures)
					Write(picture, folder);
			} catch (const std::exception& e) {
				logger::error("[Color Grading] The LUT and the output image could not be saved: {}", e.what());
			}
		}

		std::vector<Picture> Submit(const Images& a_images)
		{
			using RenderGraph::HostCopy;
			std::vector<Picture> pictures;
			if (a_images.lut) {
				constexpr std::uint32_t dim = ColorGrading::LUTDim;
				pictures.push_back({ "PP_ColorGrading_BakedLUT.dds", dim, dim, dim, HostCopy::SubmitTexture("cs.pp.save-lut", a_images.lut, dim) });
			}
			pictures.push_back({ "PP_ColorGrading_ColorOutput.dds", a_images.output.Width(), a_images.output.Height(), 1,
				HostCopy::SubmitTexture("cs.pp.save-output", a_images.output) });
			return pictures;
		}
	}

	void Request() { requested.store(true, std::memory_order_relaxed); }

	bool Requested() { return requested.load(std::memory_order_relaxed); }

	void Drawn(const FrameAnchors::Texture& a_output, const FrameAnchors::Texture& a_lut)
	{
		if (requested.exchange(false, std::memory_order_relaxed))
			drawn = Images{ a_output, a_lut };
	}

	void Service()
	{
		if (const auto images = std::exchange(drawn, std::nullopt)) {
			try {
				copying.push_back(Submit(*images));
			} catch (const std::exception& e) {
				logger::error("[Color Grading] The LUT and the output image could not be copied: {}", e.what());
			}
		}
		while (!copying.empty() && std::ranges::all_of(copying.front(), [](const Picture& a_picture) { return a_picture.copy->Done(); })) {
			Util::MenuFiles().PostSave([pictures = std::move(copying.front())] { WriteAll(pictures); });
			copying.pop_front();
		}
	}
}
