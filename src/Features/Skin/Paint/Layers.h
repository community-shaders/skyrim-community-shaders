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
	using TintSlots = std::map<std::pair<int, int>, LayerID>;
	// Keep the same identifiers as standalone PBR Makeup co-saves. The menu supplies an index
	// relative to one type, while the player stores all tints in one array.
	struct EditSession
	{
		Materials saved;
		TintSlots masks;
		std::optional<LayerID> id;
		std::optional<Material> preview;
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
			preview.reset();
			id = resolve(type, slot);
			if (!id)
				return -1;
			auto it = saved.find(*id);
			Material v = it == saved.end() ? Material{} : it->second;
			return v.roughness * 101 + v.metallic;
		}
		void update(int r, int m)
		{
			if (id.has_value() && unsigned(r) <= 100 && unsigned(m) <= 100)
				preview = Material{ r, m };
		}
		void finish(bool accept)
		{
			if (accept && preview && id.has_value())
				saved[*id] = *preview;
			id.reset();
			preview.reset();
		}
		Materials effective() const
		{
			Materials result = saved;
			if (preview && id.has_value())
				result[*id] = *preview;
			return result;
		}
	};

}
