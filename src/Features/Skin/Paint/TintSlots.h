#pragma once

#include "LayerID.h"
#include <map>
#include <set>

namespace SkinPaint
{
	using TintKey = std::pair<int, int>;

	// A race or sex change can rebuild a mask at the same address.
	struct Appearance
	{
		uint32_t race = 0;
		uint32_t sex = 0;
		bool operator==(const Appearance&) const = default;
	};

	// Only compare the live token. Never dereference it or put it in a file.
	struct TintSlot
	{
		LayerID physical;
		uintptr_t object;
		LayerID binding;
		Appearance appearance;

		TintSlot(LayerID layer) : physical(layer), object(0), binding(layer) {}
		TintSlot(unsigned slot, uintptr_t token, uint8_t type, uint64_t texture, Appearance owner = {}) :
			physical{ Part::Tint, slot }, object(token), binding{ Part::Tint, 0, false, type, 1, texture }, appearance(owner) {}
		bool operator==(const TintSlot&) const = default;

		bool sameTarget(const TintSlot& other) const
		{
			return appearance == other.appearance && physical == other.physical && object == other.object &&
			       (!binding.texture || !other.binding.texture || binding.texture == other.binding.texture);
		}
	};
	using TintSlots = std::map<TintKey, TintSlot>;

	// Stable FNV-1a identifier over the case-insensitive game resource name.
	inline uint64_t TintTexture(std::string_view path)
	{
		if (path.size() >= 9 && !_strnicmp(path.data(), "textures", 8) && (path[8] == '\\' || path[8] == '/'))
			path.remove_prefix(9);
		if (path.empty())
			return 0;
		uint64_t value = 14695981039346656037ull;
		for (unsigned char c : path) {
			if (c == '/')
				c = '\\';
			if (c >= 'A' && c <= 'Z')
				c += 'a' - 'A';
			value = (value ^ c) * 1099511628211ull;
		}
		return value;
	}

	// Resolve type-relative menu entries independently of alpha or GPU readiness.
	// Duplicate textures use occurrence order on disk. While the same objects
	// survive a reorder, keep the material with its original owner.
	inline std::map<LayerID, LayerID> BindTints(TintSlots& live, const TintSlots& previous)
	{
		std::map<uintptr_t, LayerID> objects;
		if (!live.empty() && !previous.empty() && live.begin()->second.appearance == previous.begin()->second.appearance) {
			for (const auto& [key, slot] : previous)
				if (slot.object)
					objects.emplace(slot.object, slot.binding);
		}

		std::map<std::pair<uint8_t, uint64_t>, uint16_t> counts;
		std::map<LayerID, LayerID> moves;
		for (auto& [key, slot] : live) {
			auto& binding = slot.binding;
			if (!binding.bound())
				continue;
			const auto prior = objects.find(slot.object);
			const bool known = prior != objects.end() && prior->second.tintType == binding.tintType;
			if (known && !binding.texture)
				binding.texture = prior->second.texture;
			binding.slot = counts[{ binding.tintType, binding.texture }]++;
		}
		for (auto& [key, slot] : live) {
			auto& binding = slot.binding;
			if (!binding.bound())
				continue;
			binding.groupSize = counts.at({ binding.tintType, binding.texture });
			const auto prior = objects.find(slot.object);
			if (prior != objects.end() && prior->second.tintType == binding.tintType &&
				prior->second != binding && (!prior->second.texture || prior->second.texture == binding.texture))
				moves.emplace(prior->second, binding);
		}
		if (moves.empty())
			return moves;

		// New tints have no incoming move, but still occupy their bindings.
		std::set<LayerID> occupied;
		for (const auto& [key, slot] : live)
			if (slot.binding.bound())
				occupied.insert(slot.binding);

		// Trace every incoming edge, including placeholders that gained a texture.
		std::map<LayerID, LayerID> incoming;
		for (const auto& [from, to] : moves)
			incoming.emplace(to, from);
		for (const auto& [end, source] : incoming) {
			if (moves.contains(end))
				continue;
			auto start = source;
			while (incoming.contains(start))
				start = incoming.at(start);
			if (start.texture == end.texture && start.groupSize == end.groupSize && !occupied.contains(start))
				moves.emplace(end, start);
		}
		return moves;
	}
}
