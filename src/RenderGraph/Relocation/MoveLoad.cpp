#include "RenderGraph/Relocation/MoveLoad.h"

#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/PixelBuffer.h>
#include <Resources/Relocation.h>
#include <Resources/TextureDescription.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <memory>
#include <span>
#include <thread>
#include <vector>

namespace RenderGraph::Relocation
{
	namespace
	{
		constexpr std::uint32_t kSide = 256;
		// Batches a texture rests before its next move, so that its last one has switched by then.
		constexpr std::size_t kTurns = 4;

		class MoveLoad final : public org::relocation::IRelocationSource
		{
		public:
			explicit MoveLoad(std::size_t a_moves) :
				moves(a_moves)
			{}

			~MoveLoad() override { Stop(); }

			/** @brief False when the textures can't be made. */
			bool Start(org::GraphHost& a_host)
			{
				const auto& uploads = org::host::GetRuntime(a_host).Uploads();
				if (!uploads)
					return false;
				const std::vector<std::uint32_t> texels(std::size_t{ kSide } * kSide, 0xFF808080u);
				const rhi::helpers::SubresourceData contents{ texels.data(), kSide * 4, std::size_t{ kSide } * kSide * 4 };
				org::TextureDescription desc{};
				desc.contentLifetime = rhi::ContentLifetime::Persistent;
				desc.type = rhi::ResourceType::Texture2D;
				desc.format = rhi::Format::R8G8B8A8_UNorm;
				desc.hasSRV = true;
				desc.srvFormat = desc.format;
				desc.imageDimensions.push_back({ kSide, kSide, 0, 0 });
				org::Resource::ScopedECSRegistrationSuppression noEntity;
				for (std::size_t i = 0; i < moves * kTurns; ++i) {
					auto texture = org::PixelBuffer::CreateShared(desc);
					texture->SetName(std::format("cs.move-load-{}", i));
					uploads->UploadTextureSubresources(org::runtime::UploadTarget::FromShared(texture), desc.format, kSide, kSide, 1, 1, 1, &contents, 1,
						__FILE__, __LINE__);
					Seal(texture);
					textures.push_back(std::move(texture));
				}
				worker = std::jthread([this](std::stop_token a_stop) { Run(a_stop); });
				return true;
			}

			void Stop()
			{
				worker.request_stop();
				taken.fetch_add(1, std::memory_order_release);
				taken.notify_all();
				if (worker.joinable())
					worker.join();
				delete ready.exchange(nullptr, std::memory_order_acq_rel);
				batch.reset();
				textures.clear();
			}

			std::size_t Poll(std::span<org::relocation::Relocation> a_out) override
			{
				if (!batch) {
					batch.reset(ready.exchange(nullptr, std::memory_order_acq_rel));
					if (!batch)
						return 0;
					next = 0;
					taken.fetch_add(1, std::memory_order_release);
					taken.notify_all();
				}
				std::size_t written = 0;
				while (written < a_out.size() && next < batch->size())
					a_out[written++] = std::move(*(*batch)[next++]);
				if (next == batch->size())
					batch.reset();
				return written;
			}

		private:
			using Batch = std::vector<std::unique_ptr<org::relocation::Relocation>>;

			void Run(std::stop_token a_stop)
			{
				std::size_t turn = 0;
				while (!a_stop.stop_requested()) {
					const auto seen = taken.load(std::memory_order_acquire);
					if (ready.load(std::memory_order_acquire)) {
						taken.wait(seen, std::memory_order_acquire);
						continue;
					}
					auto made = std::make_unique<Batch>();
					for (std::size_t i = 0; i < moves; ++i, turn = (turn + 1) % textures.size())
						if (auto relocation = org::relocation::MakeGraphRelocation(textures[turn], org::relocation::Source::Stress))
							made->push_back(std::move(relocation));
					if (made->empty())
						std::this_thread::yield();
					else
						ready.store(made.release(), std::memory_order_release);
				}
			}

			const std::size_t moves;
			std::vector<std::shared_ptr<org::Resource>> textures;  // the worker reads it from its start to its end
			std::atomic<Batch*> ready{ nullptr };                  // the worker stores it only when empty; the commit takes it
			std::atomic<std::uint32_t> taken{ 0 };
			std::unique_ptr<Batch> batch;  // owner thread: what Poll has not given out yet
			std::size_t next = 0;          // owner thread
			std::jthread worker;
		};

		std::shared_ptr<MoveLoad> load;  // render owner
	}

	void MoveLoadFrame()
	{
		static const auto moves = static_cast<std::size_t>(Switches::Number("CS_ORG_MOVE_LOAD"));
		static bool tried = false;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!moves || tried || !host)
			return;
		tried = true;
		auto made = std::make_shared<MoveLoad>(moves);
		if (!made->Start(*host)) {
			logger::error("[ORG] relocation: the move load has no upload service");
			return;
		}
		load = std::move(made);
		org::relocation::Service::Get().AddSource(load);
		logger::info("[ORG] relocation: CS_ORG_MOVE_LOAD moves {} textures of {} KB at each commit", moves, kSide * kSide * 4 / 1024);
	}

	void StopMoveLoad()
	{
		if (!load)
			return;
		org::relocation::Service::Get().RemoveSource(load.get());
		load->Stop();
		load.reset();
	}
}
