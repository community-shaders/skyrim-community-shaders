#pragma once
#include "LayerID.h"
#include <map>

namespace SkinPaint
{
	struct Material
	{
		int roughness = 50, metallic = 0;
		bool operator==(const Material&) const = default;
	};
	using Materials = std::map<LayerID, Material>;
	using TintKey = std::pair<int, int>;
	using TintSlots = std::map<TintKey, LayerID>;

	inline bool HasConfiguredTints(const Materials& settings)
	{
		const auto first = settings.lower_bound({ Part::Tint, 0 });
		return first != settings.end() && first->first.part == Part::Tint;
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
			LayerID expected;
			std::optional<Material> value;  // Empty for Reset Material.
		};
		std::optional<TintCommit> pending;
		std::optional<TintKey> selectedTint;
		TintSlots masks;

	public:
		// The absolute slot is valid only while this exact picker key still maps to it.
		// Ignore unrelated changes, but cancel a remapped draft before it can be saved.
		bool setMasks(TintSlots lookup)
		{
			if (lookup == masks)
				return false;
			masks.swap(lookup);
			if (selectedTint && resolve(selectedTint->first, selectedTint->second) != id) {
				finish(false);
				return true;
			}
			return false;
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
			return it != masks.end() ? it->second : std::optional<LayerID>{};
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
			auto it = saved.find(*id);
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
				pending = TintCommit{ *selectedTint, *id, preview };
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
			const auto change = *pending;
			pending.reset();
			setMasks(std::move(live));
			if (resolve(change.key.first, change.key.second) != change.expected)
				return false;
			if (change.value)
				saved[change.expected] = *change.value;
			else
				saved.erase(change.expected);
			return true;
		}
		void invalidate()
		{
			finish(false);
			pending.reset();
			masks.clear();
		}
		Materials effective() const
		{
			Materials result = saved;
			apply(result);
			return result;
		}
	};
}
