// frame/contents.* as they are written (ContentsFile.h).

#include "ContentsFile.h"

#include "Anchor.h"

#include <rhi_helpers.h>

#include <xxhash.h>

#include <algorithm>
#include <map>
#include <span>
#include <tuple>

namespace Diagnostics::Sections
{
	namespace
	{
		using Record = org::capture::ContentsRecord;
		using json = nlohmann::ordered_json;

		/** @brief The file that has a copy's texture whole, or empty. */
		std::string_view Elsewhere(const Record::Copy& a_copy)
		{
			if (a_copy.what != Record::What::Full)
				return {};
			if (a_copy.input && a_copy.pass == Anchor::kComposite && std::ranges::find(Anchor::kSurface, a_copy.name) != Anchor::kSurface.end())
				return "screen/surface";
			if (a_copy.name == Anchor::kObjectPicture)
				return "mesh/object-picture.bin";
			return {};
		}

		struct Layout
		{
			std::size_t row = 0, texel = 0;  // bytes; 0: stored as it is
		};

		Layout LayoutOf(const Record::Copy& a_copy)
		{
			Layout layout;
			if (a_copy.what == Record::What::Reduced)
				layout = { std::size_t{ a_copy.gridWidth } * 8, 8 };
			else if (a_copy.what == Record::What::Full)
				layout = { static_cast<std::size_t>(a_copy.rowPitch), rhi::helpers::BytesPerBlock(a_copy.format) };
			return layout.texel && layout.row && layout.row % layout.texel == 0 ? layout : Layout{};
		}

		void Append(std::string& a_out, std::span<const std::uint8_t> a_bytes, Layout a_layout)
		{
			const auto at = a_out.size();
			a_out.resize(at + a_bytes.size());
			auto* const out = reinterpret_cast<std::uint8_t*>(a_out.data() + at);
			if (!a_layout.texel) {
				std::ranges::copy(a_bytes, out);
				return;
			}
			const auto texels = a_layout.row / a_layout.texel, rows = a_bytes.size() / a_layout.row, plane = texels * rows;
			// A device may leave the padding off the last row.
			std::ranges::copy(a_bytes.subspan(rows * a_layout.row), out + rows * a_layout.row);
			for (std::size_t y = 0; y < rows; ++y) {
				const auto* row = a_bytes.data() + y * a_layout.row;
				for (std::size_t place = 0; place < a_layout.texel; ++place) {
					auto* const to = out + place * plane + y * texels;
					if (y)
						for (std::size_t x = 0; x < texels; ++x)
							to[x] = static_cast<std::uint8_t>(row[x * a_layout.texel + place] - row[x * a_layout.texel + place - a_layout.row]);
					else
						for (std::size_t x = 0; x < texels; ++x)
							to[x] = row[x * a_layout.texel + place];
				}
			}
		}
	}

	ContentsFiles PackContents(const Record& a_record)
	{
		ContentsFiles out;
		const auto file = [&](std::string_view a_name) -> const std::string& {
			const auto found = std::ranges::find(a_record.files, a_name, &org::capture::FrameRecord::File::name);
			if (found == a_record.files.end())
				throw std::runtime_error("the record has no " + std::string(a_name));
			return found->bytes;
		};
		const std::string &lines = file("contents.jsonl"), &bytes = file("contents.bin");
		std::string rows, packed;
		packed.reserve(bytes.size() / 2);
		std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::size_t, std::size_t>, std::size_t> stored;
		std::size_t copy = 0;
		for (std::size_t from = 0; from < lines.size();) {
			const auto end = (std::min)(lines.find('\n', from), lines.size());
			const std::string_view line(lines.data() + from, end - from);
			from = end + 1;
			if (!line.starts_with(R"({"kind":"copy")")) {
				rows.append(line) += '\n';
				continue;
			}
			// The index has the copies in the order of their rows.
			const auto& indexed = a_record.index.at(copy++);
			auto row = json::parse(line);
			if (const auto place = Elsewhere(indexed); !place.empty()) {
				row["kind"] = "elsewhere";
				row["file"] = place;
				row.erase("offset");
				++out.elsewhere;
			} else {
				const std::span source(reinterpret_cast<const std::uint8_t*>(bytes.data()) + indexed.offset, static_cast<std::size_t>(indexed.bytes));
				const auto layout = LayoutOf(indexed);
				const auto hash = XXH3_128bits(source.data(), source.size());
				const auto [at, added] = stored.try_emplace({ hash.high64, hash.low64, source.size(), layout.row, layout.texel }, packed.size());
				if (added)
					Append(packed, source, layout);
				else
					++out.repeats;
				row["offset"] = at->second;
				if (layout.texel)
					row["packed"] = { layout.row, layout.texel };
			}
			rows.append(row.dump()) += '\n';
		}
		if (copy != a_record.index.size())
			throw std::runtime_error("the record's rows and its index differ");
		out.files.push_back({ "contents.jsonl", std::move(rows) });
		out.files.push_back({ "contents.bin", std::move(packed) });
		return out;
	}
}
