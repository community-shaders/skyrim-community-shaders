#include "Features/SnowDeformation/PluginLand.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <stb_image.h>

namespace SnowPluginLand
{
	namespace
	{
		constexpr size_t kHeaderSize = 24;
		constexpr uint32_t kFlagDeleted = 0x00000020;
		constexpr uint32_t kFlagCompressed = 0x00040000;
		// A LAND record inflates to about 11 KB; anything far larger is not one.
		constexpr uint32_t kMaxInflated = 1u << 22;
		// Tamriel's cells take about 170 MB of Skyrim.esm; a group past this bound is not read.
		constexpr size_t kMaxWorldBytes = size_t(1) << 30;

		constexpr int32_t kGroupTop = 0;
		constexpr int32_t kGroupWorldChildren = 1;
		constexpr int32_t kGroupExteriorBlock = 4;
		constexpr int32_t kGroupExteriorSubBlock = 5;
		constexpr int32_t kGroupCellChildren = 6;
		constexpr int32_t kGroupCellTemporary = 9;

		// A quadrant holds 17 x 17 land vertices.
		constexpr uint32_t kQuadSide = 17;
		constexpr uint32_t kQuadPoints = kQuadSide * kQuadSide;
		constexpr uint32_t kQuadTexels = kCellTexels / 2;

		constexpr uint32_t Tag(const char (&a_text)[5])
		{
			return uint32_t(uint8_t(a_text[0])) | uint32_t(uint8_t(a_text[1])) << 8 | uint32_t(uint8_t(a_text[2])) << 16 | uint32_t(uint8_t(a_text[3])) << 24;
		}

		template <class T>
		T Read(std::span<const uint8_t> a_data, size_t a_offset)
		{
			T value;
			std::memcpy(&value, a_data.data() + a_offset, sizeof(T));
			return value;
		}

		/// A record or a group, header included.
		struct Entry
		{
			uint32_t type = 0;
			size_t offset = 0;
			size_t size = 0;
			uint32_t flags = 0;
			uint32_t label = 0;
			int32_t groupType = -1;

			[[nodiscard]] bool IsGroup(int32_t a_type) const { return type == Tag("GRUP") && groupType == a_type; }
			[[nodiscard]] std::span<const uint8_t> Body(std::span<const uint8_t> a_data) const { return a_data.subspan(offset + kHeaderSize, size - kHeaderSize); }
		};

		/// Reads the entry at a_offset; false when it does not fit inside a_data.
		bool ReadEntry(std::span<const uint8_t> a_data, size_t a_offset, Entry& a_entry)
		{
			if (a_offset > a_data.size() || a_data.size() - a_offset < kHeaderSize)
				return false;
			a_entry.type = Read<uint32_t>(a_data, a_offset);
			a_entry.offset = a_offset;
			const size_t size = Read<uint32_t>(a_data, a_offset + 4);
			if (a_entry.type == Tag("GRUP")) {
				a_entry.size = size;
				a_entry.label = Read<uint32_t>(a_data, a_offset + 8);
				a_entry.groupType = Read<int32_t>(a_data, a_offset + 12);
				a_entry.flags = 0;
			} else {
				a_entry.size = size + kHeaderSize;
				a_entry.flags = Read<uint32_t>(a_data, a_offset + 8);
				a_entry.label = 0;
				a_entry.groupType = -1;
			}
			return a_entry.size >= kHeaderSize && a_entry.size <= a_data.size() - a_offset;
		}

		/// Calls a_visit for each entry of a container body until one does not fit.
		template <class Visit>
		void ForEachEntry(std::span<const uint8_t> a_body, Visit&& a_visit)
		{
			Entry entry;
			for (size_t offset = 0; ReadEntry(a_body, offset, entry); offset += entry.size)
				if (!a_visit(entry))
					return;
		}

		/// A record's fields, inflated into a_scratch when the record is compressed.
		bool RecordFields(std::span<const uint8_t> a_data, const Entry& a_record, std::vector<uint8_t>& a_scratch, std::span<const uint8_t>& a_fields)
		{
			const auto raw = a_record.Body(a_data);
			if ((a_record.flags & kFlagCompressed) == 0) {
				a_fields = raw;
				return true;
			}
			if (raw.size() < 4)
				return false;
			const uint32_t inflated = Read<uint32_t>(raw, 0);
			if (inflated > kMaxInflated || raw.size() - 4 > size_t(INT32_MAX))
				return false;
			a_scratch.resize(inflated);
			const int written = stbi_zlib_decode_buffer(reinterpret_cast<char*>(a_scratch.data()), int(inflated),
				reinterpret_cast<const char*>(raw.data()) + 4, int(raw.size() - 4));
			if (written != int(inflated))
				return false;
			a_fields = a_scratch;
			return true;
		}

		/// Calls a_visit(type, data) for each field; an XXXX field carries the size of the one after it.
		template <class Visit>
		void ForEachField(std::span<const uint8_t> a_fields, Visit&& a_visit)
		{
			size_t offset = 0;
			size_t longSize = 0;
			while (a_fields.size() - offset >= 6) {
				const uint32_t type = Read<uint32_t>(a_fields, offset);
				size_t size = Read<uint16_t>(a_fields, offset + 4);
				offset += 6;
				if (type != Tag("XXXX") && longSize != 0)
					size = std::exchange(longSize, 0);
				if (size > a_fields.size() - offset)
					return;
				const auto data = a_fields.subspan(offset, size);
				offset += size;
				if (type == Tag("XXXX")) {
					if (size == 4)
						longSize = Read<uint32_t>(data, 0);
				} else if (!a_visit(type, data)) {
					return;
				}
			}
		}

		struct Layer
		{
			int16_t order = 0;
			bool snow = false;
			std::array<float, kQuadPoints> opacity{};
		};

		/// Blends a cell's layers in their order and averages the vertices each texel spans.
		void ComposeLand(std::span<const uint8_t> a_fields, const FormTest& a_isSnow, CellSnow& a_cell)
		{
			bool baseSnow[4] = {};
			std::vector<Layer> layers[4];
			uint32_t openQuad = 4;
			ForEachField(a_fields, [&](uint32_t a_type, std::span<const uint8_t> a_field) {
				if (a_type == Tag("BTXT") && a_field.size() >= 5) {
					if (const uint8_t quad = a_field[4]; quad < 4)
						baseSnow[quad] = a_isSnow(Read<uint32_t>(a_field, 0));
				} else if (a_type == Tag("ATXT") && a_field.size() >= 8) {
					openQuad = a_field[4];
					if (openQuad < 4) {
						auto& layer = layers[openQuad].emplace_back();
						layer.order = Read<int16_t>(a_field, 6);
						layer.snow = a_isSnow(Read<uint32_t>(a_field, 0));
					}
				} else if (a_type == Tag("VTXT") && openQuad < 4) {
					auto& opacity = layers[openQuad].back().opacity;
					for (size_t offset = 0; a_field.size() - offset >= 8; offset += 8)
						if (const uint16_t point = Read<uint16_t>(a_field, offset); point < kQuadPoints)
							opacity[point] = Read<float>(a_field, offset + 4);
					openQuad = 4;
				}
				return true;
			});

			for (uint32_t quad = 0; quad < 4; ++quad) {
				std::array<float, kQuadPoints> snow;
				snow.fill(baseSnow[quad] ? 1.0f : 0.0f);
				std::stable_sort(layers[quad].begin(), layers[quad].end(), [](const Layer& a_left, const Layer& a_right) { return a_left.order < a_right.order; });
				for (const auto& layer : layers[quad]) {
					const float target = layer.snow ? 1.0f : 0.0f;
					for (uint32_t point = 0; point < kQuadPoints; ++point)
						snow[point] += (target - snow[point]) * layer.opacity[point];
				}

				// Quadrants run south-west, south-east, north-west, north-east.
				const uint32_t texelX0 = (quad & 1) * kQuadTexels;
				const uint32_t texelY0 = (quad >> 1) * kQuadTexels;
				for (uint32_t texelY = 0; texelY < kQuadTexels; ++texelY) {
					for (uint32_t texelX = 0; texelX < kQuadTexels; ++texelX) {
						float sum = 0.0f;
						for (uint32_t pointY = 0; pointY < 3; ++pointY)
							for (uint32_t pointX = 0; pointX < 3; ++pointX)
								sum += snow[(texelY * 2 + pointY) * kQuadSide + texelX * 2 + pointX];
						a_cell.snow[(texelY0 + texelY) * kCellTexels + texelX0 + texelX] = uint8_t(std::clamp(sum / 9.0f, 0.0f, 1.0f) * 255.0f + 0.5f);
					}
				}
			}
		}

		struct WorldReader
		{
			const FormTest& isSnow;
			std::vector<CellSnow>& cells;
			std::vector<uint8_t> scratch;

			/// Walks exterior blocks, sub-blocks and the cells inside them.
			void ReadCells(std::span<const uint8_t> a_body)
			{
				bool haveCell = false;
				int32_t cellX = 0;
				int32_t cellY = 0;
				ForEachEntry(a_body, [&](const Entry& a_entry) {
					if (a_entry.IsGroup(kGroupExteriorBlock) || a_entry.IsGroup(kGroupExteriorSubBlock)) {
						ReadCells(a_entry.Body(a_body));
					} else if (a_entry.type == Tag("CELL")) {
						haveCell = false;
						std::span<const uint8_t> fields;
						if ((a_entry.flags & kFlagDeleted) == 0 && RecordFields(a_body, a_entry, scratch, fields)) {
							ForEachField(fields, [&](uint32_t a_type, std::span<const uint8_t> a_field) {
								if (a_type != Tag("XCLC") || a_field.size() < 8)
									return true;
								cellX = Read<int32_t>(a_field, 0);
								cellY = Read<int32_t>(a_field, 4);
								haveCell = true;
								return false;
							});
						}
					} else if (a_entry.IsGroup(kGroupCellChildren)) {
						if (std::exchange(haveCell, false))
							ReadCellLand(a_entry.Body(a_body), cellX, cellY);
					}
					return true;
				});
			}

			/// The LAND record sits in the cell's temporary children.
			void ReadCellLand(std::span<const uint8_t> a_children, int32_t a_cellX, int32_t a_cellY)
			{
				ForEachEntry(a_children, [&](const Entry& a_group) {
					if (!a_group.IsGroup(kGroupCellTemporary))
						return true;
					const auto temporary = a_group.Body(a_children);
					ForEachEntry(temporary, [&](const Entry& a_record) {
						if (a_record.type != Tag("LAND"))
							return true;
						std::span<const uint8_t> fields;
						if ((a_record.flags & kFlagDeleted) == 0 && RecordFields(temporary, a_record, scratch, fields)) {
							auto& cell = cells.emplace_back();
							cell.x = a_cellX;
							cell.y = a_cellY;
							ComposeLand(fields, isSnow, cell);
						}
						return false;
					});
					return false;
				});
			}
		};

		/// Reads the header of the entry at a_offset of the file; false at the end of the file. The entry's size is not checked against the file.
		bool ReadEntryAt(const ReadAt& a_read, uint64_t a_offset, Entry& a_entry)
		{
			std::array<uint8_t, kHeaderSize> header;
			if (!a_read(a_offset, header))
				return false;
			const std::span<const uint8_t> bytes = header;
			a_entry.type = Read<uint32_t>(bytes, 0);
			const size_t size = Read<uint32_t>(bytes, 4);
			const bool group = a_entry.type == Tag("GRUP");
			a_entry.offset = 0;
			a_entry.size = group ? size : size + kHeaderSize;
			a_entry.flags = group ? 0 : Read<uint32_t>(bytes, 8);
			a_entry.label = group ? Read<uint32_t>(bytes, 8) : 0;
			a_entry.groupType = group ? Read<int32_t>(bytes, 12) : -1;
			return a_entry.size >= kHeaderSize;
		}

		/// Calls a_visit(entry, offset) for each entry in a byte range of the file, reading headers only.
		template <class Visit>
		void ForEachEntryAt(const ReadAt& a_read, uint64_t a_begin, uint64_t a_end, Visit&& a_visit)
		{
			Entry entry;
			for (uint64_t offset = a_begin; a_end - offset >= kHeaderSize && ReadEntryAt(a_read, offset, entry) && entry.size <= a_end - offset; offset += entry.size)
				if (!a_visit(entry, offset))
					return;
		}

		bool IsPlugin(const ReadAt& a_read, Entry& a_header)
		{
			return ReadEntryAt(a_read, 0, a_header) && a_header.type == Tag("TES4");
		}
	}

	std::vector<std::string> ReadMasters(const ReadAt& a_read)
	{
		std::vector<std::string> masters;
		Entry header;
		if (!IsPlugin(a_read, header) || (header.flags & kFlagCompressed) != 0 || header.size > kMaxInflated)
			return masters;
		std::vector<uint8_t> fields(header.size - kHeaderSize);
		if (!a_read(kHeaderSize, fields))
			return masters;
		ForEachField(fields, [&](uint32_t a_type, std::span<const uint8_t> a_field) {
			if (a_type == Tag("MAST")) {
				const auto* text = reinterpret_cast<const char*>(a_field.data());
				masters.emplace_back(text, strnlen(text, a_field.size()));
			}
			return true;
		});
		return masters;
	}

	bool ReadWorldLand(const ReadAt& a_read, const FormTest& a_isWorld, const FormTest& a_isSnow, std::vector<CellSnow>& a_cells)
	{
		Entry header;
		if (!IsPlugin(a_read, header))
			return false;
		// Top-level groups run to the end of the file; the first read past it ends the walk.
		ForEachEntryAt(a_read, header.size, UINT64_MAX, [&](const Entry& a_top, uint64_t a_topOffset) {
			if (!a_top.IsGroup(kGroupTop) || a_top.label != Tag("WRLD"))
				return true;
			ForEachEntryAt(a_read, a_topOffset + kHeaderSize, a_topOffset + a_top.size, [&](const Entry& a_world, uint64_t a_worldOffset) {
				if (!a_world.IsGroup(kGroupWorldChildren) || !a_isWorld(a_world.label) || a_world.size - kHeaderSize > kMaxWorldBytes)
					return true;
				std::vector<uint8_t> children(a_world.size - kHeaderSize);
				if (a_read(a_worldOffset + kHeaderSize, children)) {
					WorldReader reader{ a_isSnow, a_cells, {} };
					reader.ReadCells(children);
				}
				return true;
			});
			return false;
		});
		return true;
	}
}
