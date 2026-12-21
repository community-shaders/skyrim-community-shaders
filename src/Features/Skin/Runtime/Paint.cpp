#include "Paint.h"
#include "../Paint/Session.h"
#include "Globals.h"
#include "PaintMasks.h"
#include "Surfaces.h"
#include <RE/T/TintMask.h>
#include <cmath>

namespace SkinPaint
{
	namespace
	{
		bool installed = false;
		// Only the main-thread task reads the player tint list and loads game textures.
		// The render thread consumes a complete snapshot and keeps SRVs alive between draws.
		struct Snapshot
		{
			Materials settings;
			Masks::Stack tints;
			bool hasConfiguredTints = false;
		};
		Snapshot next, current;
		bool changed = false;
		std::atomic_bool scheduled{};
		std::atomic_uint world{};
		Masks::SRV* mask = nullptr;

		auto PlayerTints(RE::PlayerCharacter* pc)
		{
			auto& runtime = pc->GetPlayerRuntimeData();
			auto* list = runtime.overlayTintMasks;
			if (!list || list->empty())
				list = &runtime.tintMasks;
			return list;
		}

		constexpr size_t tintTypeCount = 256;
		TintSlots MapTints(const auto* list)
		{
			TintSlots lookup;
			if (list && list->size() <= 4096) {
				std::array<int, tintTypeCount> counts{};
				for (unsigned i = 0; i < list->size(); ++i) {
					auto* tint = (*list)[i];
					if (!tint)
						continue;
					auto type = static_cast<unsigned>(tint->type.underlying());
					if (type >= counts.size())
						continue;
					LayerID id{ Part::Tint, i };
					lookup[{ int(type), counts[type]++ }] = id;
				}
			}
			return lookup;
		}

		void Collect(unsigned epoch)
		{
			if (epoch != world)
				return;
			auto* pc = RE::PlayerCharacter::GetSingleton();
			if (!pc) {
				dirty = true;
				return;
			}
			Snapshot data;
			{
				std::scoped_lock lock(guard);
				data.settings = edit.effective();
				data.hasConfiguredTints = HasConfiguredTints(data.settings);
			}
			auto* list = PlayerTints(pc);
			auto lookup = MapTints(list);
			if (data.hasConfiguredTints && !lookup.empty()) {
				auto value = data.settings.lower_bound({ Part::Tint, 0 });
				for (; value != data.settings.end() && value->first.part == Part::Tint; ++value) {
					const auto slot = value->first.slot;
					if (slot >= list->size())
						break;
					auto* tint = (*list)[slot];
					if (!tint || static_cast<unsigned>(tint->type.underlying()) >= tintTypeCount ||
						!tint->texture || !std::isfinite(tint->alpha) || tint->alpha <= 0)
						continue;
					const auto* textureName = tint->texture->textureName.c_str();
					if (!textureName)
						continue;
					std::string path = textureName;
					if (path.empty() || path.contains("..") || path.contains(':'))
						continue;
					if (_strnicmp(path.c_str(), "textures\\", 9))
						path = "textures\\" + path;
					RE::NiPointer<RE::NiTexture> tex;
					RE::BSShaderManager::GetTexture(path.c_str(), true, tex, false);
					if (!tex || tex->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get())
						continue;
					auto* resource = static_cast<RE::NiSourceTexture*>(tex.get())->rendererTexture;
					if (resource && resource->resourceView) {
						auto& layer = data.tints.emplace_back();
						layer.tex.copy_from(reinterpret_cast<Masks::SRV*>(resource->resourceView));
						layer.value = value->second;
						layer.opacity = std::min(tint->alpha, 1.f);
					}
				}
			}
			std::scoped_lock lock(guard);
			if (epoch != world)
				return;
			if (edit.setMasks(std::move(lookup))) {
				// Never publish a draft built against the previous mapping.
				data.settings = edit.saved;
				data.hasConfiguredTints = HasConfiguredTints(data.settings);
				data.tints.clear();
				dirty = true;
			}
			next = std::move(data);
			changed = true;
		}
	}
	TintSlots ReadTintSlots()
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		return pc ? MapTints(PlayerTints(pc)) : TintSlots{};
	}
	void Install()
	{
		if (!installed) {
			installed = Picker::Install();
			Reload();
		}
	}
	void Reload()
	{
		if (installed) {
			mask = nullptr;
			Masks::Reload();
			dirty = true;
		}
	}
	// Caller holds guard. The picker can outlive the render resources.
	static void ReleaseSnapshots()
	{
		++world;
		next = {};
		current = {};
		mask = nullptr;
		Masks::Release();
		changed = false;
		dirty = true;
	}
	void Reset()
	{
		std::scoped_lock lock(guard);
		ReleaseSnapshots();
		edit.invalidate();
	}
	void Prepass(bool a_enabled)
	{
		if (!installed)
			return;
		static bool enabled = true;
		if (!a_enabled) {
			if (enabled) {
				std::scoped_lock lock(guard);
				ReleaseSnapshots();
			}
			enabled = false;
			return;
		}
		enabled = true;
		const auto now = GetTickCount64();
		static uint64_t last = 0;
		const bool pickerOpen = Picker::IsOpen();
		const bool due = (pickerOpen || current.hasConfiguredTints) && now - last > (pickerOpen ? 120u : 900u);
		if (!scheduled && (dirty.exchange(false) || due)) {
			last = now;
			scheduled = true;
			SKSE::GetTaskInterface()->AddTask([epoch = world.load()] {
				Collect(epoch);
				scheduled = false;
			});
		}
		Picker::Schedule(now);
		const bool compiled = Masks::PublishShader();
		{
			std::scoped_lock lock(guard);
			if (changed) {
				current = std::move(next);
				changed = false;
			} else if (!compiled) {
				return;
			}
		}
		mask = Masks::Compose(current.tints);
	}
	void Bind(RE::BSRenderPass* a_pass, const std::optional<LayerID>& a_overlay, float4& a_params, winrt::com_ptr<ID3D11ShaderResourceView>& a_mask)
	{
		if (current.settings.empty() || !a_pass || !a_pass->geometry)
			return;
		auto* g = a_pass->geometry;
		const auto* material = a_pass->shaderProperty ? a_pass->shaderProperty->material : nullptr;
		if (!a_overlay && (!mask || !material || material->GetFeature() != RE::BSShaderMaterial::Feature::kFaceGen))
			return;
		if (!SkinSurfaces::Belongs(g, RE::PlayerCharacter::GetSingleton()))
			return;
		if (a_overlay) {
			auto it = current.settings.find(*a_overlay);
			if (it != current.settings.end())
				a_params = { it->second.roughness / 100.f, it->second.metallic / 100.f, 1, 0 };
		} else if (SkinSurfaces::IsHead(g)) {
			a_mask.copy_from(mask);
			a_params = { 0, 0, 0, 1 };
		}
	}
}
