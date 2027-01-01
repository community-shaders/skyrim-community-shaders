#include "EnginePorts/Textures/SideTextures.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Textures/SlotView.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Async/Lanes.h"
#include "Utils/D3D.h"
#include "Utils/PrivateData.h"

#include <DirectXTex.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::SideTextures
{
	namespace
	{
		namespace ForeignDraws = Tripwire::ForeignDraws;

		struct SideCopy
		{
			const ID3D11ShaderResourceView* view = nullptr;  // an identity
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			D3D11_TEXTURE2D_DESC texture{};
			std::uint64_t watch = 0;
			const std::chrono::steady_clock::time_point asked = std::chrono::steady_clock::now();

			std::mutex lock;
			std::shared_ptr<const Textures::Texture> current;
			bool settled = false;
			std::vector<std::function<void()>> waiters;
			bool loggedNoMemory = false;  // the lane's

			~SideCopy() { ForeignDraws::UnwatchSideTexture(watch); }
		};

		RenderGraph::Frame::JobLane<std::function<void()>>& Lane()
		{
			// Never destroyed: a view may end while the process does.
			static auto* s_lane = new RenderGraph::Frame::JobLane<std::function<void()>>({ "plugin texture copies", RenderGraph::Frame::Executor::Preparation },
				[](std::function<void()>& a_job) { a_job(); });
			return *s_lane;
		}

		// {5C0E7B1D-93A4-4F6E-8D27-61B0F2C9A35E} is a followed view's SideCopy (CopyToken).
		constexpr GUID kCopyTag{ 0x5c0e7b1d, 0x93a4, 0x4f6e, { 0x8d, 0x27, 0x61, 0xb0, 0xf2, 0xc9, 0xa3, 0x5e } };

		/**
		 * @brief A followed view's private data. The copy ends on the lane, since the view may die under the side device's lock, and the end of a
		 * watch takes a lock under which that device is used.
		 */
		struct CopyToken
		{
			std::shared_ptr<SideCopy> copy;
			~CopyToken()
			{
				(void)Lane().Post([ended = std::move(copy)] {});
			}
		};

		/**
		 * @brief Keeps the texture's D3D11 handles too. Create copies the mapped bytes before it returns. Null when it cannot (logged by Create),
		 * with a_noMemory for a lack of memory, which passes.
		 */
		std::shared_ptr<const Textures::Texture> Make(const ForeignDraws::SideTextureMapping& a_contents, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_view, bool& a_noMemory)
		{
			// A view may have another size of texel only for a video format, which no material reads.
			std::size_t ownRow = 0, viewRow = 0, slice = 0;
			const auto width = a_contents.desc.Width, height = a_contents.desc.Height;
			if (!DirectX::IsTypeless(a_contents.desc.Format) && (FAILED(DirectX::ComputePitch(a_contents.desc.Format, width, height, ownRow, slice)) ||
																	FAILED(DirectX::ComputePitch(a_view.Format, width, height, viewRow, slice)) || ownRow != viewRow))
				return nullptr;
			// The first slice's levels come first, then the next one's.
			const auto slot = Textures::SlotViewOf(a_view);
			if (!slot || std::size_t(slot->firstSlice + slot->slices) * a_contents.desc.MipLevels > a_contents.levels.size())
				return nullptr;
			Textures::CreateInfo info;
			info.width = a_contents.desc.Width;
			info.height = a_contents.desc.Height;
			info.mips = a_contents.desc.MipLevels;
			// A typeless texture has the same bytes in the view's own format.
			info.format = a_view.Format;
			info.initialData = a_contents.levels.data() + std::size_t(slot->firstSlice) * info.mips;
			info.srv = slot->desc;
			info.depthOrArraySize = slot->slices;
			if (slot->desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBE)
				info.miscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
			info.name = fmt::format("Plugin texture {}x{}", info.width, info.height);
			info.writtenOnce = true;
			info.convert = true;
			struct Kept
			{
				Textures::Created created;
				std::shared_ptr<const Textures::Texture> texture;
			};
			auto kept = std::make_shared<Kept>();
			if (!Textures::Create(info, kept->created)) {
				a_noMemory = kept->created.noMemory;
				return nullptr;
			}
			kept->texture = Textures::Find(kept->created.view.get());
			auto* const texture = kept->texture.get();
			return texture ? std::shared_ptr<const Textures::Texture>(std::move(kept), texture) : nullptr;
		}

#if !defined(CS_RELEASE_PROFILE)
		std::atomic<std::uint32_t> g_refusedCopies{ 0 };

		bool RefuseCopy()
		{
			auto left = g_refusedCopies.load(std::memory_order_relaxed);
			while (left && !g_refusedCopies.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {}
			return left != 0;
		}
#else
		constexpr bool RefuseCopy() { return false; }
#endif

		/** @brief The lane. Null contents can never be read. Then answers who waited for the first copy. False to be called again with the same contents. */
		bool Update(SideCopy& a_copy, const ForeignDraws::SideTextureMapping* a_contents)
		{
			bool noMemory = a_contents && RefuseCopy();
			auto made = a_contents && !noMemory ? Make(*a_contents, a_copy.desc, noMemory) : nullptr;
			if (noMemory) {
				if (!std::exchange(a_copy.loggedNoMemory, true))
					logger::warn("[ORG] side textures: another plugin's texture ({}x{}, {} mips, {}) could not be copied for lack of memory; it is tried again until there is some",
						a_copy.texture.Width, a_copy.texture.Height, a_copy.texture.MipLevels, Util::FormatName(a_copy.desc.Format));
				return false;
			}
			const bool copied = made != nullptr;
			bool first = false;
			std::vector<std::function<void()>> waiters;
			{
				std::scoped_lock lock(a_copy.lock);
				first = !a_copy.settled;
				if (copied)
					a_copy.current.swap(made);
				a_copy.settled = true;
				waiters.swap(a_copy.waiters);
			}
			static std::atomic<std::uint32_t> s_logged{ 0 };
			if (first && s_logged.fetch_add(1, std::memory_order_relaxed) < 16)
				logger::info("[ORG] side textures: another plugin's texture ({}x{}, {} mips, {} slices, {}) is on a material; {} after {:.1f} ms", a_copy.texture.Width, a_copy.texture.Height,
					a_copy.texture.MipLevels, a_copy.texture.ArraySize, Util::FormatName(a_copy.desc.Format), copied ? "native made its copy" : "it could not be copied",
					std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - a_copy.asked).count());
			if (copied)
				DCLF::GpuTextures::Get().NoteViewChanged(a_copy.view);
			for (auto& run : waiters)
				run();
			return true;
		}

		std::shared_ptr<SideCopy> Tagged(ID3D11ShaderResourceView* a_view)
		{
			const auto token = Util::PrivateData<CopyToken>::Of(a_view, kCopyTag);
			return token ? token->value.copy : nullptr;
		}

		std::shared_ptr<SideCopy> CopyOf(ID3D11ShaderResourceView* a_view)
		{
			if (!a_view || Tripwire::IsHandle(a_view))
				return nullptr;
			if (auto copy = Tagged(a_view))
				return copy;
			winrt::com_ptr<ID3D11Resource> resource;
			a_view->GetResource(resource.put());
			// A mirror's contents are native's own, and only current in a present that draws with it.
			if (!resource || Tripwire::IsHandle(resource.get()) || ForeignDraws::EngineMirrors::Of(resource.get()))
				return nullptr;
			const auto texture = resource.try_as<ID3D11Texture2D>();
			if (!texture)
				return nullptr;
			// Two threads may ask for a new view at once.
			static std::mutex s_making;
			std::scoped_lock lock(s_making);
			if (auto copy = Tagged(a_view))
				return copy;
			auto copy = std::make_shared<SideCopy>();
			copy->view = a_view;
			a_view->GetDesc(&copy->desc);
			texture->GetDesc(&copy->texture);
			copy->watch = ForeignDraws::WatchSideTexture(texture.get(), [weak = std::weak_ptr(copy)](std::shared_ptr<ForeignDraws::SideTextureMapping> a_contents) {
				(void)Lane().Post([weak, contents = std::move(a_contents)] {
					const auto held = weak.lock();
					const bool done = !held || Update(*held, contents.get());
					if (!contents)
						return;
					contents->again = !done;
					contents->read.store(true, std::memory_order_release);
				});
			});
			if (!copy->watch)
				return nullptr;
			Util::PrivateData<CopyToken>::Make(copy)->Attach(a_view, kCopyTag);
			return copy;
		}
	}

#if !defined(CS_RELEASE_PROFILE)
	void RefuseCopies(std::uint32_t a_count) { g_refusedCopies.store(a_count, std::memory_order_relaxed); }
#endif

	bool Follow(ID3D11ShaderResourceView* a_view) { return CopyOf(a_view) != nullptr; }

	bool Waiting(ID3D11ShaderResourceView* a_view)
	{
		const auto copy = CopyOf(a_view);
		if (!copy)
			return false;
		std::scoped_lock lock(copy->lock);
		return !copy->settled;
	}

	bool WhenSettled(ID3D11ShaderResourceView* a_view, std::function<void()> a_run)
	{
		const auto copy = CopyOf(a_view);
		if (!copy)
			return false;
		std::scoped_lock lock(copy->lock);
		if (copy->settled)
			return false;
		copy->waiters.push_back(std::move(a_run));
		return true;
	}

	std::shared_ptr<const Textures::Texture> Current(ID3D11ShaderResourceView* a_view)
	{
		// Engine views are handles, so this costs them one check.
		const auto copy = a_view && !Tripwire::IsHandle(a_view) ? Tagged(a_view) : nullptr;
		if (!copy)
			return nullptr;
		std::scoped_lock lock(copy->lock);
		return copy->current;
	}
}
