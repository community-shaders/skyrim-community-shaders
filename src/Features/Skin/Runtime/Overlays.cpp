#include "Overlays.h"

#include "Globals.h"

#include <BS_thread_pool.hpp>

namespace SkinOverlays
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		struct GameTexture
		{
			RE::NiPointer<RE::NiSourceTexture> texture;
			UINT width, height, levels;
			DXGI_FORMAT format;
		};

		// The engine can strip top mips. Use the dimensions of the actual SRV.
		GameTexture LoadGameTexture(const std::string& a_path)
		{
			RE::NiPointer<RE::NiTexture> texture;
			RE::BSShaderManager::GetTexture(a_path.c_str(), true, texture, false);
			if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get())
				throw std::runtime_error(a_path);
			RE::NiPointer<RE::NiSourceTexture> source(static_cast<RE::NiSourceTexture*>(texture.get()));
			const auto* renderer = source->rendererTexture;
			if (!renderer || !renderer->texture || !renderer->resourceView)
				throw std::runtime_error(a_path);
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			REX::W32::AsReal(renderer->resourceView)->GetDesc(&view);
			if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
				throw std::runtime_error(a_path);
			D3D11_TEXTURE2D_DESC desc{};
			static_cast<ID3D11Texture2D*>(REX::W32::AsReal(renderer->texture))->GetDesc(&desc);
			const auto mip = view.Texture2D.MostDetailedMip;
			if (mip >= desc.MipLevels)
				throw std::runtime_error(a_path);
			return { std::move(source), std::max(1u, desc.Width >> mip), std::max(1u, desc.Height >> mip), view.Texture2D.MipLevels, view.Format };
		}

		Textures LoadPair(const Baked& a_baked)
		{
			auto color = LoadGameTexture(a_baked.paths[0]);
			auto surface = LoadGameTexture(a_baked.paths[1]);
			if (color.format != DXGI_FORMAT_BC7_UNORM || surface.format != DXGI_FORMAT_BC5_UNORM ||
				color.width != surface.width || color.height != surface.height || color.levels != surface.levels)
				throw std::runtime_error(a_baked.paths[0]);
			return { std::move(color.texture), std::move(surface.texture) };
		}
	}

	struct Queue::Worker
	{
		BS::thread_pool<> pool{ 1 };
		std::optional<BS::thread_pool<>> preview;
		SkinMaterials::Overlays sources;
		std::future<std::shared_ptr<Live>> loading;
		std::shared_ptr<Live> live;
		std::weak_ptr<Entry> displayed;

		void Release()
		{
			if (preview)
				preview->purge();
			sources.clear();
			loading = {};
			live.reset();
			displayed.reset();
		}

		bool Draw(const std::shared_ptr<Entry>& a_entry)
		{
			using namespace std::chrono_literals;
			const auto& layers = a_entry->layers;
			if (!std::ranges::equal(sources, layers, {}, &SkinMaterials::Overlay::source, &SkinMaterials::Overlay::source)) {
				Release();
				sources = layers;
				// A background bake may be waiting for several prepasses on the render thread.
				if (!preview)
					preview.emplace(1);
				loading = preview->submit_task([layers] { return PrepareLive(layers); });
			}
			if (loading.valid()) {
				if (loading.wait_for(0s) != std::future_status::ready)
					return true;
				live = loading.get();
			}
			if (!live)
				return false;
			if (!a_entry->live[0]) {
				// The pair is reused only for this gesture. Detach any other owner before writing.
				if (auto previous = displayed.lock())
					previous->live = {};
				a_entry->live = DrawLive(*live, layers);
				displayed = a_entry;
			}
			return true;
		}
	};

	void Queue::Submit(const std::shared_ptr<Entry>& a_entry)
	{
		if (!worker)
			worker = std::make_shared<Worker>();
		if (!baker)
			baker = std::make_shared<Baker>();
		a_entry->pending = worker->pool.submit_task([owner = std::weak_ptr(a_entry), layers = a_entry->layers, job = baker] {
			return job->Build(layers, owner);
		});
	}

	std::shared_ptr<Entry> Queue::Request(const SkinMaterials::Overlays& a_layers, bool a_editing)
	{
		if (a_layers.empty())
			return {};
		auto layers = a_layers;
		std::erase_if(layers, [](const auto& layer) { return !layer.Active(); });
		if (layers.empty())
			return {};
		for (const auto& request : requests)
			if (const auto active = request.lock(); active && active->layers == layers)
				return active;

		auto entry = std::make_shared<Entry>();
		entry->layers = std::move(layers);
		requests.emplace_back(entry);
		// Coalesce short slider gestures without changing the bake resolution.
		if (a_editing)
			entry->startAt = Clock::now() + std::chrono::milliseconds(60);
		else
			Submit(entry);
		return entry;
	}

	void Queue::Update(const SkinMaterials::Overlays& a_dragging)
	{
		using namespace std::chrono_literals;
		if (worker && a_dragging.empty() && !worker->sources.empty())
			worker->Release();
		if (baker)
			baker->Update(globals::d3d::context);
		if (requests.empty())
			return;
		std::erase_if(requests, [](const auto& request) { return request.expired(); });
		bool loaded = false;
		for (const auto& request : requests) {
			const auto entry = request.lock();
			if (!entry)
				continue;
			// Draw the latest values directly into two GPU targets. Compress only on release.
			if (entry->startAt != Clock::time_point{} && entry->layers == a_dragging) {
				if (!worker)
					worker = std::make_shared<Worker>();
				try {
					if (worker->Draw(entry))
						continue;
				} catch (const std::exception& error) {
					worker->live.reset();
					logger::warn("[Advanced Skin] Live overlays: {}", error.what());
				}
			}
			try {
				if (entry->startAt != Clock::time_point{} && (entry->live[0] || Clock::now() >= entry->startAt)) {
					entry->startAt = {};
					Submit(entry);
				}
				if (loaded || !entry->pending.valid() || entry->pending.wait_for(0s) != std::future_status::ready)
					continue;
				const auto baked = entry->pending.get();
				entry->diagnostic = baked.diagnostic;
				entry->textures = baked.paths[0].empty() ? Textures{} : LoadPair(baked);
			} catch (const std::exception& e) {
				entry->textures = {};
				entry->diagnostic = e.what();
			}
			entry->live = {};
			if (!entry->diagnostic.empty())
				logger::warn("[Advanced Skin] Overlay: {}", entry->diagnostic);
			// Limit native texture loading to one pair per frame.
			loaded = true;
		}
	}

	void Queue::Reset()
	{
		requests.clear();
		if (worker)
			worker->Release();
		if (baker)
			baker->Cancel();
		baker.reset();
	}
}
