// What the screen/ folder's report is made from, read out of the capture's own records: the played frame's commands and values, and the
// copies of what the anchor frame's passes wrote. Packaging worker.

#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenCapture.h"

#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenRecording.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <tuple>
#include <unordered_map>

namespace DCLF::Screen
{
	namespace
	{
		using Contents = org::capture::ContentsRecord;
		using org::capture::FrameRecord;

		const std::string* FileOf(const std::vector<FrameRecord::File>& a_files, std::string_view a_name)
		{
			const auto found = std::ranges::find(a_files, a_name, &FrameRecord::File::name);
			return found == a_files.end() ? nullptr : &found->bytes;
		}

		/** @brief Calls a_read with each object of a .jsonl file. */
		template <class F>
		void Lines(const std::vector<FrameRecord::File>& a_files, std::string_view a_name, F&& a_read)
		{
			const auto* text = FileOf(a_files, a_name);
			if (!text)
				return;
			for (std::size_t at = 0; at < text->size();) {
				const auto end = (std::min)(text->find('\n', at), text->size());
				if (end > at)
					a_read(json::parse(text->begin() + static_cast<std::ptrdiff_t>(at), text->begin() + static_cast<std::ptrdiff_t>(end)));
				at = end + 1;
			}
		}

		// ---- The played frame. ----

		void ReadCommands(const json& a_commands, Note& a_note)
		{
			using Kind = Command::Kind;
			std::optional<Command> counts;
			// A viewport may hold a value that is no number.
			const auto whole = [](const json& a_value) { return a_value.is_number() ? static_cast<std::int32_t>(std::lround(a_value.get<double>())) : 0; };
			const auto area = [&](Kind a_kind, const json& a_x, const json& a_y, const json& a_width, const json& a_height) {
				a_note.commands.push_back({ .kind = a_kind, .x = whole(a_x), .y = whole(a_y), .a = static_cast<std::uint32_t>(whole(a_width)), .b = static_cast<std::uint32_t>(whole(a_height)) });
			};
			for (const auto& command : a_commands) {
				const auto& op = command.at("op").get_ref<const std::string&>();
				if (op == "targets")
					area(Kind::Area, command.at("x"), command.at("y"), command.at("width"), command.at("height"));
				else if (op == "viewports" || op == "scissors") {
					for (const auto& each : command.at("areas"))
						area(op == "viewports" ? Kind::Viewport : Kind::Scissor, each.at(0), each.at(1), each.at(2), each.at(3));
				} else if (op == "dispatch")
					a_note.commands.push_back({ .kind = Kind::Dispatch, .a = command.at("x"), .b = command.at("y"), .c = command.at("z") });
				else if (op == "copy-size")
					a_note.commands.push_back({ .kind = Kind::Copy, .a = command.at("width"), .b = command.at("height") });
				else if (op == "counts-from")
					counts = Command{ .kind = Kind::Indirect, .draw = command.at("draw"), .offset = command.at("offset"), .block = command.at("block") };
				else if (op == "execute-indirect") {
					a_note.commands.push_back(counts.value_or(Command{ .kind = Kind::Indirect }));
					counts.reset();
				} else if (op == "push")
					a_note.constants.push_back(command.at("words").get<std::vector<std::uint32_t>>());
			}
		}

		void ReadFrame(Recording& a_r, const FrameRecord& a_frame)
		{
			if (const auto* info = FileOf(a_frame.files, "frame.json"))
				a_r.playedFrame = json::parse(*info).value("renderFrame", std::uint64_t(0));
			Lines(a_frame.files, "resources.jsonl", [&](const json& a_resource) {
				if (a_resource.value("type", "") != "texture2d")
					return;
				// Textures of one name (a pool's copies) have one shape.
				auto& texture = a_r.textures[a_resource.value("name", "")];
				texture.shape = { a_resource.value("width", 0u), a_resource.value("height", 0u), a_resource.value("format", "") };
				texture.known = true;
			});

			std::unordered_map<std::uint64_t, json> recordings;
			Lines(a_frame.files, "recordings.jsonl", [&](json a_recording) {
				const auto id = a_recording.at("id").get<std::uint64_t>();
				recordings.emplace(id, std::move(a_recording));
			});
			std::set<std::string> schedules;
			std::set<std::string> used;
			Lines(a_frame.files, "submissions.jsonl", [&](const json& a_event) {
				if (a_event.at("kind") == "ticket") {
					const auto file = a_event.value("schedule", "");
					const auto* text = schedules.insert(file).second ? FileOf(a_frame.files, file) : nullptr;
					if (!text)
						return;
					const auto schedule = json::parse(*text);
					const auto& executions = schedule.at("executions");
					const std::size_t which = executions.empty() ? 0 : executions.back().value("schedule", std::size_t(0));
					if (which >= schedule.at("schedules").size())
						return;
					for (const auto& executable : schedule.at("schedules")[which].at("executables")) {
						const auto& resources = executable.at("resources");
						std::vector<const json*> ordered;
						for (const auto& pass : executable.at("passes"))
							ordered.push_back(&pass);
						const auto place = [](const json* a_pass) { return std::pair(a_pass->at("batch").get<std::uint32_t>(), a_pass->at("position").get<std::uint32_t>()); };
						std::ranges::stable_sort(ordered, {}, place);
						for (const auto* pass : ordered) {
							FramePass entry{ .name = pass->at("name"), .stage = a_event.at("name") };
							for (const auto& access : pass->at("accesses")) {
								const auto& resource = resources.at(access.at("resource").get<std::size_t>());
								if (!resource.at("hasLayout").get<bool>())
									continue;
								const auto& name = resource.at("name").get_ref<const std::string&>();
								auto& list = access.at("write").get<bool>() ? entry.writes : entry.reads;
								if (std::ranges::find(list, name) == list.end())
									list.push_back(name);
								used.insert(name);
								a_r.textures[name].acrossFrames |= resource.value("acrossFrames", false);
							}
							a_r.passes.push_back(std::move(entry));
						}
					}
					return;
				}
				if (a_event.at("kind") != "submit")
					return;
				for (const auto& list : a_event.at("lists")) {
					const auto found = recordings.find(list.value("recording", std::uint64_t(0)));
					if (found == recordings.end())
						continue;
					const auto& recording = found->second;
					for (const auto& entry : recording.at("entries")) {
						if (!entry.at("pass").is_string() || entry.value("skipped", false))
							continue;
						auto& note = a_r.notes.emplace_back(Note{ .pass = entry.at("pass"), .ticket = list.value("ticket", a_event.value("ticket", std::uint64_t(0))), .kept = recording.value("kept", false), .frame = recording.value("madeFrame", std::uint64_t(0)), .cut = recording.value("cut", false) });
						if (const auto size = recording.find("render"); size != recording.end() && size->size() == 2)
							note.render = { size->at(0), size->at(1) };
						ReadCommands(entry.at("commands"), note);
					}
				}
			});
			std::erase_if(a_r.textures, [&](const auto& a_texture) { return !used.contains(a_texture.first); });

			if (const auto* values = FileOf(a_frame.files, "values.bin"))
				Lines(a_frame.files, "values.jsonl", [&](const json& a_block) {
					const auto at = a_block.at("at").get<std::size_t>(), size = a_block.at("bytes").get<std::size_t>();
					if (at + size > values->size())
						return;
					const auto* bytes = reinterpret_cast<const std::byte*>(values->data()) + at;
					a_r.blocks[a_block.at("block")].push_back({ .ticket = a_block.at("ticket"), .bytes = { bytes, bytes + size } });
				});
		}

		// ---- The copies of the anchor frame. ----

		using Rgba = std::array<float, 4>;

		template <class T>
		T Load(const char* a_at)
		{
			T value;
			std::memcpy(&value, a_at, sizeof(T));
			return value;
		}

		struct Reader
		{
			std::uint32_t bytes = 0;  // of a texel
			Rgba (*read)(const char*) = nullptr;
		};

		/** @brief How a full copy's texels are read, by the format's meaning. Nothing for one no picture is made of. */
		Reader ReaderOf(rhi::Format a_format)
		{
			using namespace DirectX;
			using enum rhi::Format;
			switch (a_format) {
			case R32G32B32A32_Float:
			case R32G32B32A32_Typeless:
				return { 16, [](const char* a_at) { return Load<Rgba>(a_at); } };
			case R16G16B16A16_Float:
			case R16G16B16A16_Typeless:
				return { 8, [](const char* a_at) {
							const auto h = Load<std::array<std::uint16_t, 4>>(a_at);
							return Rgba{ PackedVector::XMConvertHalfToFloat(h[0]), PackedVector::XMConvertHalfToFloat(h[1]), PackedVector::XMConvertHalfToFloat(h[2]), PackedVector::XMConvertHalfToFloat(h[3]) };
						} };
			case R16G16B16A16_UNorm:
				return { 8, [](const char* a_at) {
							const auto v = Load<std::array<std::uint16_t, 4>>(a_at);
							return Rgba{ v[0] / 65535.0f, v[1] / 65535.0f, v[2] / 65535.0f, v[3] / 65535.0f };
						} };
			case R11G11B10_Float:
				return { 4, [](const char* a_at) {
							const auto packed = Load<PackedVector::XMFLOAT3PK>(a_at);
							XMFLOAT3 v;
							XMStoreFloat3(&v, PackedVector::XMLoadFloat3PK(&packed));
							return Rgba{ v.x, v.y, v.z, 1.0f };
						} };
			case R10G10B10A2_UNorm:
			case R10G10B10A2_Typeless:
				return { 4, [](const char* a_at) {
							const auto v = Load<std::uint32_t>(a_at);
							return Rgba{ (v & 1023) / 1023.0f, ((v >> 10) & 1023) / 1023.0f, ((v >> 20) & 1023) / 1023.0f, (v >> 30) / 3.0f };
						} };
			case R8G8B8A8_UNorm:
			case R8G8B8A8_UNorm_sRGB:
			case R8G8B8A8_Typeless:
				return { 4, [](const char* a_at) {
							const auto v = Load<std::array<std::uint8_t, 4>>(a_at);
							return Rgba{ v[0] / 255.0f, v[1] / 255.0f, v[2] / 255.0f, v[3] / 255.0f };
						} };
			case B8G8R8A8_UNorm:
			case B8G8R8A8_UNorm_sRGB:
			case B8G8R8A8_Typeless:
				return { 4, [](const char* a_at) {
							const auto v = Load<std::array<std::uint8_t, 4>>(a_at);
							return Rgba{ v[2] / 255.0f, v[1] / 255.0f, v[0] / 255.0f, v[3] / 255.0f };
						} };
			case R32G32_Float:
			case R32G32_Typeless:
				return { 8, [](const char* a_at) {
							const auto v = Load<std::array<float, 2>>(a_at);
							return Rgba{ v[0], v[1], 0.0f, 1.0f };
						} };
			case R16G16_Float:
			case R16G16_Typeless:
				return { 4, [](const char* a_at) {
							const auto h = Load<std::array<std::uint16_t, 2>>(a_at);
							return Rgba{ PackedVector::XMConvertHalfToFloat(h[0]), PackedVector::XMConvertHalfToFloat(h[1]), 0.0f, 1.0f };
						} };
			case R16G16_UNorm:
				return { 4, [](const char* a_at) {
							const auto v = Load<std::array<std::uint16_t, 2>>(a_at);
							return Rgba{ v[0] / 65535.0f, v[1] / 65535.0f, 0.0f, 1.0f };
						} };
			case R8G8_UNorm:
			case R8G8_Typeless:
				return { 2, [](const char* a_at) {
							const auto v = Load<std::array<std::uint8_t, 2>>(a_at);
							return Rgba{ v[0] / 255.0f, v[1] / 255.0f, 0.0f, 1.0f };
						} };
			case R32_Float:
			case R32_Typeless:
			case D32_Float:
			case R32G8X24_Typeless:
			case D32_Float_S8X24_UInt:
				return { 4, [](const char* a_at) { return Rgba{ Load<float>(a_at), 0.0f, 0.0f, 1.0f }; } };
			case R24G8_Typeless:
			case D24_UNorm_S8_UInt:
				return { 4, [](const char* a_at) { return Rgba{ (Load<std::uint32_t>(a_at) & 0xFFFFFF) / 16777215.0f, 0.0f, 0.0f, 1.0f }; } };
			case R16_Float:
				return { 2, [](const char* a_at) { return Rgba{ PackedVector::XMConvertHalfToFloat(Load<std::uint16_t>(a_at)), 0.0f, 0.0f, 1.0f }; } };
			case R16_UNorm:
			case R16_Typeless:
			case D16_UNorm:
				return { 2, [](const char* a_at) { return Rgba{ Load<std::uint16_t>(a_at) / 65535.0f, 0.0f, 0.0f, 1.0f }; } };
			case R8_UNorm:
			case R8_Typeless:
				return { 1, [](const char* a_at) { return Rgba{ static_cast<std::uint8_t>(*a_at) / 255.0f, 0.0f, 0.0f, 1.0f }; } };
			default:
				return {};
			}
		}

		void PutTexel(Picture& a_picture, std::size_t a_index, const Rgba& a_texel)
		{
			for (std::size_t c = 0; c < 4; ++c)
				a_picture.texels[a_index * 4 + c] = DirectX::PackedVector::XMConvertFloatToHalf(a_texel[c]);
		}

		struct Copies
		{
			const std::string& bytes;

			Picture Start(const Contents::Copy& a_copy) const
			{
				return { .texture = a_copy.name, .pass = a_copy.pass, .before = a_copy.input, .shape = { a_copy.width, a_copy.height, {} } };
			}

			/** @brief The reduced picture on the pictures' grid. */
			std::optional<Picture> Reduced(const Contents::Copy& a_copy) const
			{
				if (a_copy.integer || a_copy.depth > 1 || !a_copy.gridWidth || !a_copy.gridHeight || a_copy.bytes < std::uint64_t(a_copy.gridWidth) * a_copy.gridHeight * 8)
					return std::nullopt;
				auto picture = Start(a_copy);
				picture.texels.resize(std::size_t(kWidth) * kHeight * 4);
				const auto* from = bytes.data() + a_copy.offset;
				for (std::uint32_t y = 0; y < kHeight; ++y)
					for (std::uint32_t x = 0; x < kWidth; ++x)
						std::memcpy(&picture.texels[(std::size_t(y) * kWidth + x) * 4],
							from + (std::size_t(y * a_copy.gridHeight / kHeight) * a_copy.gridWidth + x * a_copy.gridWidth / kWidth) * 8, 8);
				return picture;
			}

			/** @brief A grid of a_width by a_height texels over a_region of the texture, from a full copy. Nothing when the copy has not all of it. */
			std::optional<Picture> Full(const Contents::Copy& a_copy, std::uint32_t a_width, std::uint32_t a_height, Region a_region) const
			{
				const auto reader = ReaderOf(a_copy.format);
				if (!reader.read)
					return std::nullopt;
				auto picture = Start(a_copy);
				picture.region = a_region;
				picture.width = a_width;
				picture.height = a_height;
				picture.texels.resize(std::size_t(a_width) * a_height * 4);
				const auto at = [](std::uint32_t a_index, std::uint32_t a_count, float a_from, float a_share, std::uint32_t a_size) {
					return (std::min)(static_cast<std::uint32_t>((a_from + (a_index + 0.5) / a_count * a_share) * a_size), a_size - 1);
				};
				for (std::uint32_t y = 0; y < a_height; ++y) {
					// The part was cut on whole texels, so a texel at its edge may lie just outside.
					const auto row = std::clamp(at(y, a_height, a_region.top, a_region.height, a_copy.height), a_copy.y, a_copy.y + a_copy.rows - 1) - a_copy.y;
					for (std::uint32_t x = 0; x < a_width; ++x) {
						const auto column = std::clamp(at(x, a_width, a_region.left, a_region.width, a_copy.width), a_copy.x, a_copy.x + a_copy.columns - 1) - a_copy.x;
						const auto offset = row * a_copy.rowPitch + std::uint64_t(column) * reader.bytes;
						if (offset + reader.bytes > a_copy.bytes)
							return std::nullopt;
						PutTexel(picture, std::size_t(y) * a_width + x, reader.read(bytes.data() + a_copy.offset + offset));
					}
				}
				return picture;
			}
		};

		void ReadPictures(Recording& a_r, const Contents& a_contents)
		{
			using What = Contents::What;
			const auto* bytes = FileOf(a_contents.files, "contents.bin");
			if (!bytes) {
				a_r.left.push_back("the pictures: the frame's copies have no bytes");
				return;
			}
			const Copies copies{ *bytes };
			const auto screen = [&](const Contents::Copy& a_copy) {
				const auto found = a_r.textures.find(a_copy.name);
				return !a_copy.mip && !a_copy.slice && found != a_r.textures.end() && IsScreenSized(a_r, { a_copy.width, a_copy.height, {} });
			};
			const auto add = [&](std::vector<Picture>& a_set, std::optional<Picture> a_picture) {
				if (!a_picture)
					return;
				// The frame's resources name the format.
				a_picture->shape.format = a_r.textures[a_picture->texture].shape.format;
				a_set.push_back(std::move(*a_picture));
			};

			// The last copy of each texture, and those around the composite.
			std::map<std::string_view, const Contents::Copy*> lastReduced, lastFull, latest;
			for (const auto& copy : a_contents.index) {
				if (copy.input || copy.what == What::Buffer || !screen(copy))
					continue;
				(copy.what == What::Reduced ? lastReduced : lastFull)[copy.name] = &copy;
			}
			const Region whole;
			for (const auto& copy : a_contents.index) {
				if (copy.what == What::Buffer || !screen(copy))
					continue;
				if (copy.what == What::Reduced) {
					latest[copy.name] = &copy;
					if (copy.kept)
						add(a_r.before, copies.Reduced(copy));
					else if (!copy.input && (copy.pass == kComposite || lastReduced[copy.name] == &copy))
						add(a_r.used, copies.Reduced(copy));
				} else if (copy.input && copy.pass == kComposite) {
					if (copy.columns == copy.width && copy.rows == copy.height) {
						add(a_r.used, copies.Full(copy, kWidth, kHeight, whole));
					} else if (const auto writer = latest.find(copy.name); writer != latest.end()) {
						// The copy has the middle alone. What the last pass left there is what the composite reads.
						auto picture = copies.Reduced(*writer->second);
						if (picture) {
							picture->pass = copy.pass;
							picture->before = true;
						}
						add(a_r.used, std::move(picture));
					}
				}
			}

			// A grid's worth of display pixels at the middle of the screen.
			const auto display = a_r.history.display;
			if (!display) {
				a_r.left.push_back("detail: the display's size is not known");
				return;
			}
			const float width = (std::min)(1.0f, float(kWidth) / float(display.width)), height = (std::min)(1.0f, float(kHeight) / float(display.height));
			const Region middle{ .left = 0.5f - width * 0.5f, .top = 0.5f - height * 0.5f, .width = width, .height = height };
			bool composite = false;
			for (const auto& copy : a_contents.index) {
				composite = composite || copy.pass == kComposite;
				if (copy.what != What::Full || !screen(copy))
					continue;
				if (copy.pass == kComposite || (!copy.input && lastFull[copy.name] == &copy))
					add(a_r.detail, copies.Full(copy, kWidth, kHeight, middle));
				if (copy.pass == kComposite && copy.input && std::ranges::find(::Diagnostics::Anchor::kSurface, copy.name) != ::Diagnostics::Anchor::kSurface.end())
					add(a_r.surface, copies.Full(copy, copy.width, copy.height, whole));
			}
			if (!composite)
				a_r.left.push_back("detail and surface: the deferred composite did not run");

			// Why a texture has none.
			Lines(a_contents.files, "contents.jsonl", [&](const json& a_line) {
				if (a_line.value("kind", "") != "pass" || !a_line.contains("left"))
					return;
				for (const auto& left : a_line.at("left"))
					if (const auto texture = a_r.textures.find(left.at(0).get_ref<const std::string&>()); texture != a_r.textures.end())
						texture->second.noPicture = left.at(1);
			});
			for (const auto& each : a_contents.failed)
				a_r.left.push_back("the pictures of " + each);
			if (!a_contents.overBudget.empty())
				a_r.left.push_back(fmt::format("{} copies the capture's budget had no room for (manifest.json, contents)", a_contents.overBudget.size()));
		}
	}

	Recording Read(const ::Diagnostics::Anchor::Result& a_anchor, ::RenderGraph::Frame::SizeHistory::History a_history)
	{
		Recording r;
		r.history = std::move(a_history);
		r.pictureFrame = a_anchor.anchorFrame;
		r.milliseconds = a_anchor.milliseconds;
		r.presents = a_anchor.presents;
		r.cameras = a_anchor.cameras;
		if (a_anchor.played)
			ReadFrame(r, *a_anchor.played);
		else
			r.left.push_back("the passes: the capture has no frame/");
		if (a_anchor.contents)
			ReadPictures(r, *a_anchor.contents);
		else
			r.left.push_back("the pictures: " + a_anchor.noContents);
		return r;
	}
}
