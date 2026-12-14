// Adapted from hakasapl/HorizonFix, WaterSkirt.cpp (GPL-3.0 with Modding Exception).
#include "Coverage.h"

#include "Utils/Game.h"

namespace HorizonWater
{
	namespace
	{
		// WRLD OFST data, keyed by the canonical TESFile* in TESWorldSpace::unk1D0.
		// Bounds are inclusive, in world units. A zero record offset means no exterior cell.
		struct CellOffsets
		{
			const uint32_t* offsets;
			float minX, minY, maxX, maxY;
		};

		struct Footprint
		{
			float x, y, halfX, halfY;
		};
	}

	void Coverage::MarkCell(int x, int y)
	{
		const int block = y / kBlockCells * 3 + x / kBlockCells;
		const int subtile = y % kBlockCells / kSubtileCells * kDivisions + x % kBlockCells / kSubtileCells;
		const int bit = y % kSubtileCells * kSubtileCells + x % kSubtileCells;
		touched[block] = true;
		cells[block][subtile] |= static_cast<uint16_t>(1u << bit);
	}

	void Coverage::ReadMap(RE::TESWorldSpace* world, int originX, int originY)
	{
		*this = {};
		if (originX > INT16_MAX || originY > INT16_MAX || originX <= INT16_MIN - kWidth || originY <= INT16_MIN - kWidth)
			return;

		world = Util::GetLandDataWorldspace(world);
		// Master files load exterior cells lazily. Reading the offset tables avoids loading
		// any cells (or seeking in the engine's files) just to find the edge of the map.
		if (const auto files = world->sourceFiles.array) {
			for (const RE::TESFile* file : *files) {
				if (!file || file->recordFlags.none(RE::TESFile::RecordFlag::kMaster))
					continue;
				while (file->threadSafeParent)
					file = file->threadSafeParent;
				const auto it = world->unk1D0.find(reinterpret_cast<RE::UnkKey>(file));
				if (it == world->unk1D0.end())
					continue;
				const auto table = reinterpret_cast<const CellOffsets*>(it->second);
				if (!table || !table->offsets)
					continue;

				int minX, minY, maxX, maxY;
				Util::WorldToCell(RE::NiPoint2{ table->minX, table->minY }, minX, minY);
				Util::WorldToCell(RE::NiPoint2{ table->maxX, table->maxY }, maxX, maxY);
				if (minX < INT16_MIN || minY < INT16_MIN || maxX > INT16_MAX || maxY > INT16_MAX || maxX < minX || maxY < minY)
					continue;
				const size_t width = maxX - minX + 1;
				for (int y = std::max(originY, minY); y <= std::min(originY + kWidth - 1, maxY); ++y) {
					const auto row = table->offsets + (y - minY) * width;
					for (int x = std::max(originX, minX); x <= std::min(originX + kWidth - 1, maxX); ++x) {
						if (row[x - minX])
							MarkCell(x - originX, y - originY);
					}
				}
			}
		}

		// Non-master plugins register cells directly. Clip before narrowing to CellID
		// (Y first) so out-of-range cells can't wrap to the opposite edge of the map.
		for (int y = std::max<int>(originY, INT16_MIN); y <= std::min<int>(originY + kWidth - 1, INT16_MAX); ++y) {
			for (int x = std::max<int>(originX, INT16_MIN); x <= std::min<int>(originX + kWidth - 1, INT16_MAX); ++x) {
				const RE::CellID id{ static_cast<int16_t>(y), static_cast<int16_t>(x) };
				if (world->cellMap.contains(id))
					MarkCell(x - originX, y - originY);
			}
		}
	}

	void Coverage::AddWater(int originX, int originY)
	{
		const auto water = RE::TESWaterSystem::GetSingleton();
		if (!water)
			return;

		// Copy under the engine lock, rasterize outside it. The multibounds are tighter than
		// the bounding circle, whose overhang would leave gaps beside large water meshes.
		static std::vector<Footprint> footprints;
		footprints.clear();
		{
			const RE::BSSpinLockGuard guard(water->lock);
			for (const auto& object : water->waterObjects) {
				if (!object)
					continue;
				const auto first = footprints.size();
				for (const auto& box : object->multiBounds) {
					if (box && box->size.x > 0 && box->size.y > 0)
						footprints.push_back({ box->center.x, box->center.y, box->size.x, box->size.y });
				}
				if (first == footprints.size() && object->shape) {
					const auto& bound = object->shape->worldBound;
					if (bound.radius > 0)
						footprints.push_back({ bound.center.x, bound.center.y, bound.radius, bound.radius });
				}
			}
		}

		for (const auto& box : footprints) {
			const float left = (box.x - box.halfX) / kCellSize - originX;
			const float right = (box.x + box.halfX) / kCellSize - originX;
			const float bottom = (box.y - box.halfY) / kCellSize - originY;
			const float top = (box.y + box.halfY) / kCellSize - originY;
			if (right < 0 || top < 0 || left > kWidth || bottom > kWidth)
				continue;

			// Even partial overlap switches a block to the finer grid. Only mark whole
			// cells inside the box, allowing a small tolerance for cell-aligned edges.
			for (int i = 0; i < 9; ++i) {
				const int x = i % 3 * kBlockCells;
				const int y = i / 3 * kBlockCells;
				if (left <= x + kBlockCells && right >= x && bottom <= y + kBlockCells && top >= y)
					touched[i] = true;
			}
			constexpr float epsilon = 0.01f;
			const int x0 = static_cast<int>(std::ceil(std::max(0.0f, left - epsilon)));
			const int y0 = static_cast<int>(std::ceil(std::max(0.0f, bottom - epsilon)));
			const int x1 = static_cast<int>(std::floor(std::min(float(kWidth), right + epsilon)));
			const int y1 = static_cast<int>(std::floor(std::min(float(kWidth), top + epsilon)));
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
					MarkCell(x, y);
		}
	}
}
