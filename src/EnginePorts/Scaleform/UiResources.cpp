#include "EnginePorts/Scaleform/UiResources.h"

#include "EnginePorts/Scaleform/UiStream.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"

#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace RenderGraph::Engine::Scaleform::UiResources
{
	namespace
	{
		// The two vtables sit 0x110 bytes apart on SE and AE, so the target's is found from the texture's id.
		constexpr std::size_t kTextureSlots = 17;
		constexpr std::size_t kTargetSlots = 8;
		constexpr std::uintptr_t kTargetVtableOffset = 0x110;

		// GImage formats.
		constexpr std::uint32_t kImageARGB = 1;
		constexpr std::uint32_t kImageRGB = 2;
		constexpr std::uint32_t kImageA8 = 9;
		constexpr std::uint32_t kImageDXT1 = 10;
		constexpr std::uint32_t kImageDXT3 = 11;
		constexpr std::uint32_t kImageDXT5 = 12;
		constexpr std::uint32_t kImageDepthStencil = 0x12E;  // InitDynamicTexture's depth-stencil format
		// ImageTexUsage.
		constexpr std::uint32_t kUsageRenderTarget = 0x40;
		constexpr std::uint8_t kDynamicFill = 0x40;

		std::array<void*, kTextureSlots + 1> g_textureVtable{};
		std::array<void*, kTargetSlots + 1> g_targetVtable{};

		struct VideoMode
		{
			std::mutex mutex;
			winrt::com_ptr<ID3D11Device> device;
			winrt::com_ptr<ID3D11DeviceContext> context;
			std::atomic<bool> set{ false };
		};

		VideoMode& Mode()
		{
			static VideoMode s_mode;
			return s_mode;
		}

		/** @brief A write into a texture after its creation, applied with the stream it belongs to. */
		struct Upload
		{
			std::uint64_t sequence = 0;
			winrt::com_ptr<ID3D11Texture2D> texture;
			UINT subresource = 0;
			bool whole = false;
			D3D11_BOX box{};
			UINT rowPitch = 0;
			std::vector<std::byte> bytes;
			// Set for a texture's new version (StartVersion): this one is copied into texture, and there are no bytes.
			winrt::com_ptr<ID3D11Texture2D> copyOf;
		};

		struct Uploads
		{
			// Held to move entries, never for a copy or an upload.
			std::mutex mutex;
			std::deque<Upload> queue;
		};

		Uploads& Queue()
		{
			static Uploads s_uploads;
			return s_uploads;
		}

		// The stream an upload made now belongs to: the open one, or the next.
		std::atomic<std::uint64_t> g_uploadSequence{ 1 };

		std::atomic<std::uint64_t> g_newVersions{ 0 };

		std::atomic<std::uint64_t> g_appliedSequence{ 0 };

		Texture* AsTexture(RE::GTexture* a_texture) { return reinterpret_cast<Texture*>(a_texture); }

		void SwapRef(RE::GTexture*& a_slot, RE::GTexture* a_value)
		{
			AddRef(a_value);
			Release(a_slot);
			a_slot = a_value;
		}

		/** @brief GTexture's and GRenderTarget's CallHandlers (SE 86490): each change handler's OnChange(renderer, event). */
		void CallHandlers(std::uint8_t a_multiple, void* a_handlers, void* a_renderer, std::int32_t a_event)
		{
			using OnChange = void (*)(void*, void*, std::int32_t);
			const auto call = [&](void* a_handler) { (*static_cast<OnChange**>(a_handler))[1](a_handler, a_renderer, a_event); };
			if (!a_multiple) {
				if (a_handlers)
					call(a_handlers);
				return;
			}
			// A handler may remove itself, so the array is copied first.
			const auto* array = static_cast<void* const*>(a_handlers);
			const auto* data = static_cast<void* const*>(array[0]);
			const auto size = reinterpret_cast<std::uintptr_t>(array[1]);
			const std::vector<void*> copy(data, data + size);
			for (auto* handler : copy)
				call(handler);
		}

		/** @brief The GFx base destructor's part: frees a handler array (GFx's heap). */
		void FreeHandlers(std::uint8_t a_multiple, void* a_handlers)
		{
			if (!a_multiple || !a_handlers)
				return;
			auto** array = static_cast<void**>(a_handlers);
			RE::GMemory::Free(array[0]);
			RE::GMemory::Free(array);
		}

		void ReleaseData(Texture& a_texture)
		{
			Tripwire::ForeignDraws::UnwatchSideTexture(std::exchange(a_texture.sideWatch, 0));
			if (auto* texture = std::exchange(a_texture.texture, nullptr))
				texture->Release();
			if (auto* view = std::exchange(a_texture.view, nullptr))
				view->Release();
			delete[] a_texture.mapped;
			a_texture.mapped = nullptr;
			a_texture.mappedSize = 0;
		}

		void DataChanged(Texture& a_texture)
		{
			CallHandlers(a_texture.multipleHandlers, a_texture.handlers, a_texture.renderer, 0);
		}

		/** @brief Logs once why a texture has no contents. False, for the caller to return. */
		bool Fail(const char* a_why)
		{
			static Util::ReasonLog s_failed("[ORG] Scaleform: a texture of GFx's has no contents", spdlog::level::warn);
			s_failed.Report(a_why);
			return false;
		}

		/** @brief Makes the texture from a_texture's desc, and its view. */
		bool Make(Texture& a_texture, const D3D11_SUBRESOURCE_DATA* a_data, bool a_view)
		{
			auto* device = Device();
			if (!device)
				return Fail("there is no device before the video mode");
			ID3D11Texture2D* made = nullptr;
			if (FAILED(device->CreateTexture2D(&a_texture.desc, a_data, &made)) || !made)
				return Fail("CreateTexture2D failed");
			Util::SetResourceName(made, "Scaleform::Texture %ux%u format %u", a_texture.desc.Width, a_texture.desc.Height, static_cast<unsigned>(a_texture.desc.Format));
			ID3D11ShaderResourceView* view = nullptr;
			if (a_view && FAILED(device->CreateShaderResourceView(made, nullptr, &view))) {
				made->Release();
				return Fail("CreateShaderResourceView failed");
			}
			a_texture.texture = made;
			a_texture.view = view;
			return true;
		}

		std::uint32_t BytesPerPixel(DXGI_FORMAT a_format)
		{
			return a_format == DXGI_FORMAT_A8_UNORM ? 1u : 4u;
		}

		void ExpandRgb(const std::uint8_t* a_from, std::uint8_t* a_to, std::uint32_t a_width)
		{
			for (std::uint32_t x = 0; x < a_width; ++x, a_from += 3, a_to += 4) {
				a_to[0] = a_from[0];
				a_to[1] = a_from[1];
				a_to[2] = a_from[2];
				a_to[3] = 0xFF;
			}
		}

		/** @brief Queues a_upload for the stream open now. Numbered under the lock, so the queue is in stream order whichever threads add to it. */
		void Queue(Upload a_upload)
		{
			auto& uploads = UiResources::Queue();
			std::scoped_lock lock(uploads.mutex);
			a_upload.sequence = g_uploadSequence.load(std::memory_order_acquire);
			uploads.queue.push_back(std::move(a_upload));
		}

		/** @brief Queues a copy of a whole level's a_size bytes. */
		void QueueLevel(ID3D11Texture2D* a_texture, std::size_t a_level, UINT a_rowPitch, const void* a_bytes, std::size_t a_size)
		{
			const auto* const bytes = static_cast<const std::byte*>(a_bytes);
			Upload upload;
			upload.texture.copy_from(a_texture);
			upload.subresource = static_cast<UINT>(a_level);
			upload.whole = true;
			upload.rowPitch = a_rowPitch;
			upload.bytes.assign(bytes, bytes + a_size);
			Queue(std::move(upload));
		}

		/**
		 * @brief Whether writing a_rects would change what a draw of the open stream reads: a stream's uploads are all applied before its
		 * first draw. The glyph cache writes a glyph over one it dropped, which text drawn earlier in the frame may still show.
		 */
		bool OverwritesDrawn(const Texture& a_texture, std::int32_t a_level, std::int32_t a_count, const RE::GTexture::UpdateRect* a_rects)
		{
			const float width = static_cast<float>((std::max)(a_texture.desc.Width >> a_level, 1u));
			const float height = static_cast<float>((std::max)(a_texture.desc.Height >> a_level, 1u));
			for (std::int32_t i = 0; i < a_count; ++i) {
				const auto& rect = a_rects[i];
				const float x = static_cast<float>(rect.dest.x), y = static_cast<float>(rect.dest.y);
				// Neighbouring glyphs may share a texel of padding, which overwrites nothing that is seen.
				const float uv[4] = { (x + 1.0f) / width, (y + 1.0f) / height, (x + static_cast<float>(rect.src.right - rect.src.left) - 1.0f) / width,
					(y + static_cast<float>(rect.src.bottom - rect.src.top) - 1.0f) / height };
				if (uv[0] < uv[2] && uv[1] < uv[3] && OpenStreamDrew(reinterpret_cast<const RE::GTexture*>(&a_texture), uv))
					return true;
			}
			return false;
		}

		/** @brief Gives a_texture new memory with the old contents, for writes that draws already recorded must not see. */
		bool StartVersion(Texture& a_texture)
		{
			auto* device = Device();
			// A watched side texture keeps writing the memory it knows.
			if (!device || !a_texture.view || a_texture.sideWatch || a_texture.desc.Usage != D3D11_USAGE_DEFAULT || a_texture.desc.BindFlags != D3D11_BIND_SHADER_RESOURCE)
				return false;
			winrt::com_ptr<ID3D11Texture2D> made;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			if (FAILED(device->CreateTexture2D(&a_texture.desc, nullptr, made.put())) || FAILED(device->CreateShaderResourceView(made.get(), nullptr, view.put())))
				return false;
			Util::SetResourceName(made.get(), "Scaleform::Texture %ux%u format %u", a_texture.desc.Width, a_texture.desc.Height, static_cast<unsigned>(a_texture.desc.Format));
			Upload copy;
			copy.texture = made;
			copy.copyOf.copy_from(a_texture.texture);
			Queue(std::move(copy));
			a_texture.texture->Release();
			a_texture.view->Release();
			a_texture.texture = made.detach();
			a_texture.view = view.detach();
			g_newVersions.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		/** @brief Before a write over what the open stream has drawn: gives a_texture new memory, or logs that the draws show the new contents. */
		void KeepDrawn(Texture& a_texture)
		{
			if (StartVersion(a_texture))
				return;
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::warn("[ORG] Scaleform: a texture written after a draw of the same frame read it could not get new memory; the draw shows the new contents (logged once)");
		}

		void* TextureDestroy(Texture* a_self, std::uint32_t a_flags)
		{
			ReleaseData(*a_self);
			FreeHandlers(a_self->multipleHandlers, a_self->handlers);
			if (a_flags & 1)
				delete a_self;
			return a_self;
		}

		/** @brief InitTexture (slot 1, SE 82865): the image's top level, the only one the UI's samplers read. */
		bool TextureInit(Texture* a_self, const RE::GImageBase* a_image, std::uint32_t)
		{
			if (!a_self->renderer || !Device())
				return Fail("there is no device before the video mode");
			ReleaseData(*a_self);
			if (!a_image || !a_image->data) {
				Fail("its image has no data");
				DataChanged(*a_self);
				return false;
			}
			const auto& image = *a_image;
			const std::uint32_t format = image.format.underlying();
			DXGI_FORMAT dxgi;
			switch (format) {
			case kImageARGB:
			case kImageRGB:
				dxgi = DXGI_FORMAT_R8G8B8A8_UNORM;
				break;
			case kImageA8:
				dxgi = DXGI_FORMAT_A8_UNORM;
				break;
			case kImageDXT1:
				dxgi = DXGI_FORMAT_BC1_UNORM;
				break;
			case kImageDXT3:
				dxgi = DXGI_FORMAT_BC2_UNORM;
				break;
			case kImageDXT5:
				dxgi = DXGI_FORMAT_BC3_UNORM;
				break;
			default:
				return Fail("the D3D1x renderer does not take its format either");
			}
			std::vector<std::uint8_t> rgba;
			D3D11_SUBRESOURCE_DATA data{ image.data, image.pitch, 0 };
			if (format == kImageRGB) {
				rgba.resize(std::size_t(image.width) * 4 * image.height);
				for (std::uint32_t y = 0; y < image.height; ++y)
					ExpandRgb(image.data + std::size_t(y) * image.pitch, rgba.data() + std::size_t(y) * image.width * 4, image.width);
				data = { rgba.data(), image.width * 4, 0 };
			}
			a_self->desc = {};
			a_self->desc.Width = image.width;
			a_self->desc.Height = image.height;
			a_self->desc.MipLevels = 1;
			a_self->desc.ArraySize = 1;
			a_self->desc.Format = dxgi;
			a_self->desc.SampleDesc.Count = 1;
			a_self->desc.Usage = D3D11_USAGE_DEFAULT;
			a_self->desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (!Make(*a_self, &data, true))
				return false;
			DataChanged(*a_self);
			return true;
		}

		/** @brief InitDynamicTexture (slot 2, SE 82859). */
		bool TextureInitDynamic(Texture* a_self, std::int32_t a_width, std::int32_t a_height, std::uint32_t a_format, std::int32_t a_mipmaps, std::uint32_t a_usage)
		{
			if (!a_self->renderer || !Device())
				return Fail("there is no device before the video mode");
			ReleaseData(*a_self);
			auto& desc = a_self->desc;
			desc = {};
			if (a_format == kImageARGB)
				desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			else if (a_format == kImageA8)
				desc.Format = DXGI_FORMAT_A8_UNORM;
			else if (a_format == kImageDepthStencil)
				desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
			else
				return Fail("the D3D1x renderer does not take its format either");
			const bool depth = a_format == kImageDepthStencil;
			desc.Width = static_cast<UINT>(a_width);
			desc.Height = static_cast<UINT>(a_height);
			desc.MipLevels = static_cast<UINT>(a_mipmaps + 1);
			desc.ArraySize = 1;
			desc.SampleDesc.Count = 1;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (a_usage & kUsageRenderTarget)
				desc.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			const std::uint32_t bpp = BytesPerPixel(desc.Format);
			std::vector<std::uint8_t> fill(std::size_t(desc.Width) * desc.Height * bpp, kDynamicFill);
			std::vector<D3D11_SUBRESOURCE_DATA> data;
			for (UINT level = 0, width = desc.Width; level < desc.MipLevels; ++level, width = (std::max)(width >> 1, 1u))
				data.push_back({ fill.data(), width * bpp, 0 });
			return Make(*a_self, depth ? nullptr : data.data(), !depth);
		}

		/** @brief Update (slot 3, SE 82940): each rectangle of a_image into the level. The glyph cache writes through it. */
		void TextureUpdate(Texture* a_self, std::int32_t a_level, std::int32_t a_count, const RE::GTexture::UpdateRect* a_rects, const RE::GImageBase* a_image)
		{
			// An image texture has its top level only.
			if (!a_self->texture || a_count <= 0 || !a_rects || !a_image || a_level < 0 || static_cast<UINT>(a_level) >= a_self->desc.MipLevels)
				return;
			const std::uint32_t format = a_image->format.underlying();
			if (format >= kImageDXT1 && format <= kImageDXT5)
				RenderGraph::Fatal("Scaleform", "GFx updated a compressed texture by rectangles, which the D3D1x renderer cannot do either");
			const std::uint32_t bpp = format == kImageARGB ? 4u : format == kImageRGB ? 3u :
			                                                                            1u;
			// An RGB image's texture was made as RGBA.
			const std::uint32_t texelBytes = format == kImageRGB ? 4u : bpp;
			if (texelBytes != BytesPerPixel(a_self->desc.Format)) {
				static Util::ReasonLog s_mismatch("[ORG] Scaleform: a texture update is left out", spdlog::level::warn);
				(void)s_mismatch.Report("its image has another pixel size than the texture");
				return;
			}
			if (OverwritesDrawn(*a_self, a_level, a_count, a_rects))
				KeepDrawn(*a_self);
			for (std::int32_t i = 0; i < a_count; ++i) {
				const auto& rect = a_rects[i];
				const auto width = static_cast<std::uint32_t>(rect.src.right - rect.src.left);
				const auto height = static_cast<std::uint32_t>(rect.src.bottom - rect.src.top);
				if (!width || !height || rect.src.right < rect.src.left || rect.src.bottom < rect.src.top)
					continue;
				Upload upload;
				upload.texture.copy_from(a_self->texture);
				upload.subresource = static_cast<UINT>(a_level);
				upload.box = { static_cast<UINT>(rect.dest.x), static_cast<UINT>(rect.dest.y), 0, static_cast<UINT>(rect.dest.x) + width,
					static_cast<UINT>(rect.dest.y) + height, 1 };
				upload.rowPitch = width * texelBytes;
				upload.bytes.resize(std::size_t(upload.rowPitch) * height);
				const std::uint8_t* from = a_image->data + std::size_t(a_image->pitch) * rect.src.top + std::size_t(bpp) * rect.src.left;
				for (std::uint32_t row = 0; row < height; ++row) {
					auto* to = upload.bytes.data() + std::size_t(row) * upload.rowPitch;
					const auto* source = from + std::size_t(row) * a_image->pitch;
					if (format == kImageRGB)
						ExpandRgb(source, reinterpret_cast<std::uint8_t*>(to), width);
					else
						std::memcpy(to, source, upload.rowPitch);
				}
				UiResources::Queue(std::move(upload));
			}
		}

		std::uint32_t LevelOffset(const D3D11_TEXTURE2D_DESC& a_desc, std::uint32_t a_level, std::uint32_t& a_width, std::uint32_t& a_height)
		{
			const std::uint32_t bpp = BytesPerPixel(a_desc.Format);
			std::uint32_t offset = 0;
			a_width = a_desc.Width;
			a_height = a_desc.Height;
			for (std::uint32_t level = 0; level < a_level; ++level) {
				offset += a_width * a_height * bpp;
				a_width = (std::max)(a_width >> 1, 1u);
				a_height = (std::max)(a_height >> 1, 1u);
			}
			return offset;
		}

		/** @brief Map (slot 4): a CPU copy of the levels, written back as uploads at Unmap. Keeps what was written before. */
		std::int32_t TextureMap(Texture* a_self, std::int32_t a_level, std::int32_t a_count, RE::GTexture::MapRect* a_maps, std::uint32_t)
		{
			if (!a_self->texture || a_count <= 0 || !a_maps || a_level < 0 || static_cast<UINT>(a_level + a_count) > a_self->desc.MipLevels)
				return 0;
			if (!a_self->mapped) {
				std::uint32_t width = 0, height = 0;
				a_self->mappedSize = LevelOffset(a_self->desc, a_self->desc.MipLevels, width, height);
				a_self->mapped = new std::uint8_t[a_self->mappedSize];
				std::memset(a_self->mapped, kDynamicFill, a_self->mappedSize);
			}
			const std::uint32_t bpp = BytesPerPixel(a_self->desc.Format);
			for (std::int32_t i = 0; i < a_count; ++i) {
				std::uint32_t width = 0, height = 0;
				const auto offset = LevelOffset(a_self->desc, static_cast<std::uint32_t>(a_level + i), width, height);
				a_maps[i] = { width, height, a_self->mapped + offset, width * bpp, 0 };
			}
			return 1;
		}

		bool TextureUnmap(Texture* a_self, std::int32_t a_level, std::int32_t a_count, RE::GTexture::MapRect*, std::uint32_t)
		{
			if (!a_self->texture || !a_self->mapped || a_count <= 0 || a_level < 0)
				return false;
			// Whole levels are written, so any draw that read the texture would change.
			if (OpenStreamReads(reinterpret_cast<const RE::GTexture*>(a_self)))
				KeepDrawn(*a_self);
			const std::uint32_t bpp = BytesPerPixel(a_self->desc.Format);
			for (std::int32_t i = 0; i < a_count && static_cast<UINT>(a_level + i) < a_self->desc.MipLevels; ++i) {
				std::uint32_t width = 0, height = 0;
				const auto offset = LevelOffset(a_self->desc, static_cast<std::uint32_t>(a_level + i), width, height);
				QueueLevel(a_self->texture, static_cast<std::size_t>(a_level + i), width * bpp, a_self->mapped + offset, width * height * bpp);
			}
			return true;
		}

		/** @brief A worker: queues a_contents for a_copy. */
		void QueueSideContents(const winrt::com_ptr<ID3D11Texture2D>& a_copy, const Tripwire::ForeignDraws::SideTextureMapping& a_contents)
		{
			for (std::size_t level = 0; level < a_contents.desc.MipLevels; ++level) {
				const auto& from = a_contents.levels[level];
				QueueLevel(a_copy.get(), level, from.SysMemPitch, from.pSysMem, from.SysMemSlicePitch);
			}
		}

		/**
		 * @brief InitTexture from a D3D11 texture (slot 12, SE 82864). Another plugin's texture lives on the side device (ForeignDraws), which
		 * native can't read, so CS's texture is a copy that follows it (PNG icon injectors, live maps).
		 */
		bool TextureInitExternal(Texture* a_self, ID3D11Texture2D* a_texture)
		{
			if (!a_self->renderer || !Device())
				return Fail("there is no device before the video mode");
			ReleaseData(*a_self);
			if (D3D11_TEXTURE2D_DESC desc{}; Tripwire::ForeignDraws::DescribeSideTexture(a_texture, desc)) {
				a_self->desc = desc;
				a_self->desc.ArraySize = 1;  // a movie shows the first slice
				a_self->desc.Usage = D3D11_USAGE_DEFAULT;
				a_self->desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				a_self->desc.CPUAccessFlags = 0;
				a_self->desc.MiscFlags = 0;
				// Empty until the watch hands over the first contents: the plugin's draws into its texture may still wait for a present.
				if (!Make(*a_self, nullptr, true)) {
					ReleaseData(*a_self);
					return false;
				}
				winrt::com_ptr<ID3D11Texture2D> copy;
				copy.copy_from(a_self->texture);
				a_self->sideWatch = Tripwire::ForeignDraws::WatchSideTexture(a_texture, [copy](std::shared_ptr<Tripwire::ForeignDraws::SideTextureMapping> a_contents) {
					if (!a_contents)
						return;
					(void)RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Preparation, "UI side texture contents", [copy, contents = std::move(a_contents)] {
						QueueSideContents(copy, *contents);
						contents->read.store(true, std::memory_order_release);
					});
				});
				DataChanged(*a_self);
				return true;
			}
			if (a_texture) {
				a_texture->GetDesc(&a_self->desc);
				ID3D11ShaderResourceView* view = nullptr;
				if (FAILED(Device()->CreateShaderResourceView(a_texture, nullptr, &view)))
					return Fail("CreateShaderResourceView failed");
				a_texture->AddRef();
				a_self->texture = a_texture;
				a_self->view = view;
			}
			DataChanged(*a_self);
			return true;
		}

		/** @brief Bind (slot 16) sets the D3D11 context's stages. Only the D3D1x renderer calls it. */
		void TextureBind(Texture*, std::uint32_t, std::int32_t, std::int32_t)
		{
			RenderGraph::Fatal("Scaleform", "something bound a CS UI texture to the D3D11 context (GTextureD3D1x::Bind)");
		}

		void* TargetDestroy(RenderTarget* a_self, std::uint32_t a_flags)
		{
			Release(a_self->depth);
			Release(a_self->target);
			FreeHandlers(a_self->multipleHandlers, a_self->handlers);
			if (a_flags & 1)
				delete a_self;
			return a_self;
		}

		/** @brief InitRenderTarget (slot 1, SE 82861). CS makes no views, since the replay draws pushed targets into scratch images. */
		bool TargetInit(RenderTarget* a_self, RE::GTexture* a_target, RE::GTexture* a_depth, RE::GTexture* a_stencil)
		{
			a_self->rtv = nullptr;
			a_self->dsv = nullptr;
			SwapRef(a_self->target, a_target);
			if (a_target) {
				a_self->width = AsTexture(a_target)->desc.Width;
				a_self->height = AsTexture(a_target)->desc.Height;
			}
			if (auto* depth = a_depth ? a_depth : a_stencil)
				SwapRef(a_self->depth, depth);
			CallHandlers(a_self->multipleHandlers, a_self->handlers, a_self->renderer, 0);
			return true;
		}

		/** @brief InitRenderTarget with the engine's views (slot 7, SE 82862): borrowed, as the D3D1x renderer keeps them. */
		bool TargetInitViews(RenderTarget* a_self, void* const* a_views)
		{
			a_self->rtv = static_cast<ID3D11RenderTargetView*>(a_views[0]);
			a_self->dsv = static_cast<ID3D11DepthStencilView*>(a_views[2]);
			CallHandlers(a_self->multipleHandlers, a_self->handlers, a_self->renderer, 0);
			return true;
		}

		template <class Fn>
		void Set(void** a_vtable, std::size_t a_slot, Fn a_function)
		{
			a_vtable[a_slot] = reinterpret_cast<void*>(a_function);
		}
	}

	void Install()
	{
		static bool s_installed = false;
		if (s_installed)
			return;
		s_installed = true;
		const auto textureVtable = REL::RelocationID(292188, 243114).address();
		std::memcpy(g_textureVtable.data(), reinterpret_cast<void* const*>(textureVtable) - 1, sizeof(g_textureVtable));
		std::memcpy(g_targetVtable.data(), reinterpret_cast<void* const*>(textureVtable + kTargetVtableOffset) - 1, sizeof(g_targetVtable));
		if (g_textureVtable[1 + 3] != reinterpret_cast<void*>(REL::RelocationID(82940, 85058).address()) ||
			g_targetVtable[1 + 1] != reinterpret_cast<void*>(REL::RelocationID(82861, 84982).address()))
			RenderGraph::Fatal("Scaleform", "GFx's texture or render target vtable is not the one CS copies");
		void** texture = g_textureVtable.data() + 1;
		Set(texture, 0, &TextureDestroy);
		Set(texture, 1, &TextureInit);
		Set(texture, 2, &TextureInitDynamic);
		Set(texture, 3, &TextureUpdate);
		Set(texture, 4, &TextureMap);
		Set(texture, 5, &TextureUnmap);
		Set(texture, 12, &TextureInitExternal);
		Set(texture, 14, &ReleaseData);  // a reference is passed as the pointer
		Set(texture, 16, &TextureBind);
		void** target = g_targetVtable.data() + 1;
		Set(target, 0, &TargetDestroy);
		Set(target, 1, &TargetInit);
		Set(target, 7, &TargetInitViews);
		logger::info("[ORG] Scaleform: GFx's textures and render targets are CS objects; their contents and later writes go through CS");
	}

	RE::GTexture* CreateTexture(void* a_renderer)
	{
		auto* texture = new Texture{};
		texture->vtable = g_textureVtable.data() + 1;
		texture->refCount = 1;
		texture->renderer = a_renderer;
		return reinterpret_cast<RE::GTexture*>(texture);
	}

	RenderTarget* CreateRenderTarget(void* a_renderer)
	{
		auto* target = new RenderTarget{};
		target->vtable = g_targetVtable.data() + 1;
		target->refCount = 1;
		target->renderer = a_renderer;
		return target;
	}

	bool IsTexture(const RE::GTexture* a_texture)
	{
		return a_texture && *reinterpret_cast<void* const*>(a_texture) == g_textureVtable.data() + 1;
	}

	void AddRef(void* a_object)
	{
		if (a_object)
			_InterlockedIncrement(&static_cast<Texture*>(a_object)->refCount);
	}

	void Release(void* a_object)
	{
		if (!a_object || _InterlockedDecrement(&static_cast<Texture*>(a_object)->refCount) != 0)
			return;
		using Destroy = void* (*)(void*, std::uint32_t);
		(*static_cast<Destroy**>(a_object))[0](a_object, 1);
	}

	void SetVideoMode(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
	{
		auto& mode = Mode();
		std::scoped_lock lock(mode.mutex);
		if (!a_device || !a_context)
			return;
		mode.device.copy_from(a_device);
		mode.context.copy_from(a_context);
		mode.set.store(true, std::memory_order_release);
	}

	void ResetVideoMode()
	{
		Mode().set.store(false, std::memory_order_release);
	}

	bool VideoModeSet()
	{
		return Mode().set.load(std::memory_order_acquire);
	}

	ID3D11Device* Device()
	{
		return Mode().device.get();
	}

	ID3D11DeviceContext* Context()
	{
		return Mode().context.get();
	}

	RenderTarget* AcquireTempTarget(void* a_renderer, std::uint32_t a_width, std::uint32_t a_height)
	{
		// None is released: a frame's draws name these textures by address.
		static std::vector<RenderTarget*> s_targets;
		const auto free = std::ranges::find_if(s_targets, [](const RenderTarget* a_target) { return AsTexture(a_target->target)->refCount < 2; });
		RenderTarget* target = nullptr;
		if (free != s_targets.end()) {
			target = *free;
		} else {
			target = s_targets.emplace_back(CreateRenderTarget(a_renderer));
			target->target = CreateTexture(a_renderer);
		}
		auto& desc = AsTexture(target->target)->desc;
		desc = {};
		desc.Width = target->width = a_width;
		desc.Height = target->height = a_height;
		desc.MipLevels = desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		return target;
	}

	void CloseStream(std::uint64_t a_sequence)
	{
		g_uploadSequence.store(a_sequence + 1, std::memory_order_release);
	}

	void ApplyUploads(std::uint64_t a_sequence)
	{
		auto& uploads = Queue();
		std::deque<Upload> ready;
		{
			std::scoped_lock lock(uploads.mutex);
			while (!uploads.queue.empty() && uploads.queue.front().sequence <= a_sequence) {
				ready.push_back(std::move(uploads.queue.front()));
				uploads.queue.pop_front();
			}
		}
		if (ready.empty())
			return;
		auto* context = Context();
		if (!context)
			RenderGraph::Fatal("Scaleform", "a UI texture upload before the video mode was set");
		auto textures = std::make_shared<std::vector<winrt::com_ptr<ID3D11Texture2D>>>();
		textures->reserve(ready.size());
		for (auto& upload : ready) {
			if (upload.copyOf) {
				context->CopyResource(upload.texture.get(), upload.copyOf.get());
				textures->push_back(std::move(upload.copyOf));
				textures->push_back(std::move(upload.texture));
				continue;
			}
			context->UpdateSubresource(upload.texture.get(), upload.subresource, upload.whole ? nullptr : &upload.box, upload.bytes.data(), upload.rowPitch, 0);
			textures->push_back(std::move(upload.texture));
		}
		std::uint64_t applied = g_appliedSequence.load(std::memory_order_relaxed);
		while (applied < a_sequence && !g_appliedSequence.compare_exchange_weak(applied, a_sequence, std::memory_order_relaxed)) {}
		RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::move(textures));
	}

	std::size_t PendingUploads(ID3D11Resource* a_texture)
	{
		auto& uploads = Queue();
		std::scoped_lock lock(uploads.mutex);
		return static_cast<std::size_t>(std::ranges::count_if(uploads.queue, [&](const Upload& a_upload) { return a_upload.texture.get() == a_texture; }));
	}

	std::uint64_t AppliedSequence()
	{
		return g_appliedSequence.load(std::memory_order_relaxed);
	}

	std::uint64_t UploadSequence()
	{
		return g_uploadSequence.load(std::memory_order_relaxed);
	}

	std::uint64_t NewVersions()
	{
		return g_newVersions.load(std::memory_order_relaxed);
	}
}
