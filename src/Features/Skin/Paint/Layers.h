#pragma once
#include "TintSlots.h"
#include <set>

namespace SkinPaint
{
	struct Material
	{
		int roughness = 50, metallic = 0;
		bool operator==(const Material&) const = default;
	};
	using Materials = std::map<LayerID, Material>;

	inline bool HasConfiguredTints(const Materials& settings)
	{
		// Tint is ordered after the geometry parts, including bound slot zero.
		return !settings.empty() && settings.rbegin()->first.part == Part::Tint;
	}

	// The menu indexes tints by type. The player stores all tints in one array.
	struct EditSession
	{
		Materials saved;
		std::optional<LayerID> id;
		std::optional<Material> preview;
		bool removing = false;
		static constexpr int unsupported = -1;
		static constexpr int mappingPending = -2;

	private:
		struct TintCommit
		{
			TintKey key;
			TintSlot expected;
			std::optional<Material> value;  // Empty for Reset Material.
		};
		std::optional<TintCommit> pending;
		std::optional<TintKey> selectedTint;
		TintSlots masks;

		LayerID binding() const
		{
			return selectedTint ? masks.at(*selectedTint).binding : *id;
		}

		void remap(const std::map<LayerID, LayerID>& moves, const TintSlots& previous)
		{
			// Extract every source before insertion so a swap cannot overwrite
			// either material. No physical indices are used for bound values.
			Materials moved;
			for (const auto& [from, to] : moves)
				if (auto item = saved.extract(from); item)
					moved.emplace(to, item.mapped());
			// Empty slots move too. A late texture can recover a dormant save,
			// but it must not inherit paint from a removed live occupant.
			std::set<LayerID> resolving;
			for (const auto& [from, to] : moves) {
				if (from.texture == to.texture)
					saved.erase(to);
				else if (saved.contains(to))
					resolving.insert(to);
			}
			if (!resolving.empty())
				for (const auto& [key, slot] : previous)
					if (resolving.contains(slot.binding))
						saved.erase(slot.binding);
			for (const auto& [to, value] : moved)
				saved.insert_or_assign(to, value);

			// Version 1 knows only the old array index. Bind it once when its
			// slot first becomes available, without replacing a newer record.
			for (const auto& [key, slot] : masks) {
				if (!slot.binding.bound())
					continue;
				if (auto item = saved.extract(slot.physical); item)
					saved.try_emplace(slot.binding, item.mapped());
			}
		}

	public:
		bool setMasks(TintSlots lookup)
		{
			const auto moves = BindTints(lookup, masks);
			if (lookup == masks)
				return false;
			auto changed = [&](TintKey key, const TintSlot& expected) {
				auto it = lookup.find(key);
				return it == lookup.end() || !expected.sameTarget(it->second);
			};
			bool notify = false;
			if (selectedTint && changed(*selectedTint, masks.at(*selectedTint))) {
				notify = preview.has_value() || removing;
				finish(false);
			}
			if (pending && changed(pending->key, pending->expected)) {
				pending.reset();
				notify = true;
			}
			masks.swap(lookup);
			if (HasConfiguredTints(saved))
				remap(moves, lookup);
			return notify;
		}

		std::optional<LayerID> resolve(int type, int slot) const
		{
			if (slot < 0 || slot > 4095)
				return {};
			if (type >= 256 && type <= 259)
				return LayerID{ static_cast<Part>(type - 256), static_cast<unsigned>(slot) };
			if (type < 0 || type > 14)
				return {};
			auto it = masks.find({ type, slot });
			return it != masks.end() ? it->second.physical : std::optional<LayerID>{};
		}
		int begin(int type, int slot)
		{
			finish(false);
			if (slot < 0 || slot > 4095)
				return unsupported;
			if (pending && type >= 0 && type <= 14)
				return mappingPending;
			id = resolve(type, slot);
			if (!id)
				return type >= 0 && type <= 14 ? mappingPending : unsupported;
			if (id->part == Part::Tint)
				selectedTint = TintKey{ type, slot };
			auto it = saved.find(binding());
			Material v = it == saved.end() ? Material{} : it->second;
			return v.roughness * 101 + v.metallic;
		}
		void update(int r, int m)
		{
			if (id && unsigned(r) <= 100 && unsigned(m) <= 100) {
				removing = false;
				preview = Material{ r, m };
			}
		}
		void resetMaterial()
		{
			preview.reset();
			removing = id.has_value();
		}
		void apply(Materials& target) const
		{
			if (!id)
				return;
			if (removing)
				target.erase(*id);
			else if (preview)
				target[*id] = *preview;
		}
		// Only a fresh game-thread lookup can authorize a tint write.
		// Return true when the caller needs to schedule that lookup.
		bool finish(bool accept)
		{
			const bool verify = accept && selectedTint && id && (preview || removing);
			if (verify)
				pending = TintCommit{ *selectedTint, masks.at(*selectedTint), preview };
			else if (accept && !selectedTint)
				apply(saved);
			selectedTint.reset();
			id.reset();
			preview.reset();
			removing = false;
			return verify;
		}
		bool awaitingTint() const { return pending.has_value(); }
		bool confirmTint(TintSlots live)
		{
			if (!pending)
				return false;
			setMasks(std::move(live));
			if (!pending)
				return false;
			const auto& layer = masks.at(pending->key).binding;
			if (pending->value)
				saved[layer] = *pending->value;
			else
				saved.erase(layer);
			pending.reset();
			return true;
		}
		void menuChanged(bool opening)
		{
			finish(false);
			// A queued accept still needs its reference mapping for validation.
			// begin() blocks new tint edits until that check completes.
			if (opening && !pending)
				masks.clear();
		}
		void invalidate()
		{
			finish(false);
			pending.reset();
			masks.clear();
		}
		Materials effective() const
		{
			Materials result;
			for (const auto& [layer, value] : saved)
				if (layer.part != Part::Tint)
					result.emplace(layer, value);
			for (const auto& [key, slot] : masks)
				if (auto it = saved.find(slot.binding); it != saved.end())
					result.emplace(slot.physical, it->second);
			// Keep the accepted preview visible until the game thread confirms
			// the write. setMasks drops pending edits whose target changed.
			if (pending) {
				if (pending->value)
					result[pending->expected.physical] = *pending->value;
				else
					result.erase(pending->expected.physical);
			}
			apply(result);
			return result;
		}
	};
}
