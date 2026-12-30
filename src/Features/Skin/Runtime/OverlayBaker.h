#pragma once

#include "../Material/Material.h"
#include "Utils/ContentHash.h"

#include <condition_variable>
#include <mutex>

namespace SkinOverlays
{
	struct Entry;
	struct Baked
	{
		std::array<std::string, 2> paths;
		std::string diagnostic;
	};

	/// A single worker prepares GPU work and persists the compressed results.
	class Baker
	{
	public:
		Baked Build(const SkinMaterials::Overlays& a_layers, const std::weak_ptr<Entry>& a_owner);
		/// Called by the Skin prepass, the only owner of the immediate context.
		void Update(ID3D11DeviceContext* a_context);
		void Cancel();

	private:
		struct Source
		{
			size_t width, height;
			Util::ContentHash::Hash128 hash;
		};
		std::unordered_map<std::string, Source> sources;
		size_t bytesUntilTrim = 0;

		struct Dispatch;
		std::mutex mutex;
		std::condition_variable completed;
		Dispatch* pending = nullptr;
		bool stopped = false;
		winrt::com_ptr<ID3D11ComputeShader> composite, downsample, encode;
		static void Check(HRESULT a_result);
		void Submit(Dispatch& a_dispatch, const std::weak_ptr<Entry>& a_owner);
		std::array<std::vector<uint8_t>, 2> Bake(std::span<const SkinMaterials::Overlay* const> a_layers, uint32_t a_width, uint32_t a_height, const std::weak_ptr<Entry>& a_owner);
	};
}
