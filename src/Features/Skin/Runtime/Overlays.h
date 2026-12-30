#pragma once

#include "OverlayBaker.h"

#include <future>
#include <map>

namespace SkinOverlays
{
	using Textures = std::array<RE::NiPointer<RE::NiSourceTexture>, 2>;
	using Views = std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2>;
	struct Live;
	std::shared_ptr<Live> PrepareLive(const SkinMaterials::Overlays& a_layers);
	Views DrawLive(Live& a_live, const SkinMaterials::Overlays& a_layers);

	/// Only the player has editable native tints. Keep the original draw and apply its colour delta once.
	struct FaceTints
	{
		SkinMaterials::Overlays original, edited;
		std::shared_ptr<Live> gpu;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 3> views;
		bool recolored = false;
		void Update(RE::PlayerCharacter& a_player, const std::map<std::string, SkinMaterials::Overlay>& a_overrides);
	};

	struct Entry
	{
		SkinMaterials::Overlays layers;
		std::future<Baked> pending;
		Textures textures;
		Views live;
		std::string diagnostic;
		std::chrono::steady_clock::time_point startAt{};
	};

	/// Geometry owns the engine references. The queue only tracks live requests.
	class Queue
	{
	public:
		~Queue() { Reset(); }
		std::shared_ptr<Entry> Request(const SkinMaterials::Overlays& a_layers, bool a_editing);
		void Update(const SkinMaterials::Overlays& a_dragging = {});
		void Reset();

	private:
		struct Worker;
		std::shared_ptr<Worker> worker;
		std::shared_ptr<Baker> baker;
		std::vector<std::weak_ptr<Entry>> requests;
		void Submit(const std::shared_ptr<Entry>& a_entry);
	};
}
