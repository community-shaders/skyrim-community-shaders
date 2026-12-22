#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenCapture.h"
#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenRecording.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <objbase.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <optional>
#include <set>
#include <span>

// The folder's files, made on the packaging worker from what the capture took.

namespace DCLF::Screen
{
	namespace
	{
		namespace Sizes = ::RenderGraph::PassSizes;
		namespace Taps = ::RenderGraph::ScreenTaps;
		using Kind = Sizes::Command::Kind;

		const char* const kReadme =
			"The capture's screen folder: which screen buffer has the wrong size, and which pass made it, and what the lighting was made\n"
			"from at the middle of the screen. Start with summary.txt. Its findings come first.\n"
			"\n"
			"summary.txt       The findings, the sizes of the session and what the section could not take.\n"
			"passes.csv        Every pass of the frame in order.\n"
			"                  recorded: 'did not run', 'frame' for a pass recorded for each frame, else the frame its kept recording was made in, with\n"
			"                  the render size then. A revision records ahead of its switch, so that can be the size before.\n"
			"                  given: what the recording holds. Areas, viewports and scissors are width x height (+x+y when not at the\n"
			"                  corner), groups are dispatch groups. A gate is counts the frame wrote for the recording to read, closed\n"
			"                  when it had no work.\n"
			"                  fits: the size a command matches (1/8: an eighth of it, as groups of 8x8 give).\n"
			"                  verdict: OLD SIZE, or 'mixed' when the pass has recordings for both sizes and the one in use is not known.\n"
			"                  constants: the sizes and ratios found in its push constants.\n"
			"buffers.csv       Every screen-sized texture: shape, format, the pass that wrote it last and the counts it wrote it with, its\n"
			"                  pictures, the value each picture shows as white, and the edge check.\n"
			"constants.csv     Sizes and ratios found by value in the blocks the frame wrote for its passes.\n"
			"size-history.csv  The session's changes of render size, ratios, upscaler, quality, display size and frame generation.\n"
			"before/           Pictures of the buffers that outlive the frame, at its end. Every other stage ran the recordings it had when\n"
			"                  the capture was asked for, so a value kept in a recording still shows here.\n"
			"used/             Pictures of every buffer after its last write, and of the deferred composite's inputs and targets right\n"
			"                  before it (@cs.deferred.composite) and after it (@after-...). Taken where the buffer is used, since short-lived buffers share memory.\n"
			"                  The stages were built again for them, which cures a value kept in a recording.\n"
			"detail/           What the deferred composite lights with, every texel of a crop at the middle of the screen, as PNG: its inputs\n"
			"                  and targets as in used/, and what the passes that wrote its inputs read, two passes back (the shadow mask and\n"
			"                  its screen-space shadows and depth, the ambient occlusion, the normals). The crop is 480x270 display pixels;\n"
			"                  a buffer at a fraction of the display shows each of its texels as a block. A pattern on a surface (stripes,\n"
			"                  banding, dots) starts in the first of them that has it. detail.csv has each picture's buffer, format and white.\n"
			"surface/          Three of those inputs over the whole frame, every texel, right before the composite: the lit colour (kMAIN), the\n"
			"                  normals and roughness (kRAWINDIRECT_DOWNSCALED, encoded as in GBuffer.hlsli) and the ambient occlusion. 16-bit\n"
			"                  PNGs of the values themselves, linear, 65535 being surface.json's whiteIs. For a pattern on a character: poses/\n"
			"                  has the vertices, their normals and the bones of the same frames. surface.json has the pictures' frame and each\n"
			"                  frame's camera, its ns on the clock of the renders in poses.bin and its matrices laid out as in mesh/frame.json.\n"
			"\n"
			"The edge check looks at the right and the bottom edge of every earlier render size inside the present one, for a step that\n"
			"runs the whole edge, stops at its corner and stands out from the picture around it. Both edges are a finding. One is only\n"
			"listed in buffers.csv, since a wall or the horizon can do that. The water buffers keep old pixels where the frame draws no water, so an old edge in\n"
			"them need not be on the screen.\n"
			"\n"
			"Not covered: buffers inside DLSS, FSR and the driver; what Drawcall Limit Fix records in secondary lists; pictures of\n"
			"integer, multisampled, array and volume textures; a kept size in any other form than a size, its inverse or its ratio to the\n"
			"display.\n";

		std::string Text(Size a_size) { return fmt::format("{}x{}", a_size.width, a_size.height); }

		/** @brief CSV text: quoted, its quotes doubled. */
		std::string Quoted(std::string_view a_text)
		{
			std::string out = "\"";
			for (const char c : a_text) {
				if (c == '"')
					out += '"';
				out += c;
			}
			return out + '"';
		}

		template <class Range>
		std::string Join(const Range& a_items, std::string_view a_between = "; ")
		{
			std::string text;
			for (const auto& item : a_items) {
				if (!text.empty())
					text += a_between;
				text += item;
			}
			return text;
		}

		/** @brief The fraction (1, 2, 4 ... 64) of a_size that a_x by a_y is, rounded either way, or zero. */
		std::uint32_t FractionOf(Size a_size, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_slack)
		{
			for (std::uint32_t k = 1; k <= 64; k *= 2) {
				const auto fits = [&](std::uint32_t a_value, std::uint32_t a_full) { return a_value + a_slack >= a_full / k && a_value <= (a_full + k - 1) / k + a_slack; };
				if (fits(a_x, a_size.width) && fits(a_y, a_size.height))
					return k;
			}
			return 0;
		}

		struct Match
		{
			Size size;
			std::uint32_t fraction = 0;
			bool old = false;
			explicit operator bool() const { return fraction != 0; }
		};

		/** @brief The session's sizes as the checks use them. */
		struct SizeSet
		{
			Size render, display;
			std::vector<Size> earlier;  // neither the present render size nor the display's

			explicit SizeSet(const Recording& a_r) :
				render(a_r.history.render), display(a_r.history.display)
			{
				for (const auto size : a_r.history.renderSizes)
					if (size != render && size != display)
						earlier.push_back(size);
			}

			/** @brief The size two counts or extents stand for. The present sizes win, with a texel of slack. */
			Match Of(std::uint32_t a_x, std::uint32_t a_y) const
			{
				// Small counts fit many sizes.
				if (a_x < 16 || a_y < 9)
					return {};
				for (const auto size : { render, display })
					if (size)
						if (const auto k = FractionOf(size, a_x, a_y, 1))
							return { size, k, false };
				for (const auto size : earlier)
					if (const auto k = FractionOf(size, a_x, a_y, 0))
						return { size, k, true };
				return {};
			}

			std::string Describe(const Match& a_match) const
			{
				const auto* what = a_match.old ? "EARLIER render size" : a_match.size == render ? "render size" :
				                                                                                  "display size";
				return a_match.fraction == 1 ? fmt::format("{} {}", what, Text(a_match.size)) : fmt::format("{} {} 1/{}", what, Text(a_match.size), a_match.fraction);
			}
		};

		/** @brief A size, inverse or ratio found in constants. */
		struct Constant
		{
			std::size_t word = 0;
			std::string form, value;
			Size size;
			bool old = false;
		};

		/** @brief Each pair of neighbouring words that is a size of the session, its inverse, or its ratio to the display. */
		std::vector<Constant> FindSizes(std::span<const std::uint32_t> a_words, const SizeSet& a_sizes)
		{
			std::vector<std::pair<Size, bool>> known;
			if (a_sizes.render)
				known.emplace_back(a_sizes.render, false);
			if (a_sizes.display && a_sizes.display != a_sizes.render)
				known.emplace_back(a_sizes.display, false);
			for (const auto size : a_sizes.earlier)
				known.emplace_back(size, true);
			const auto close = [](double a_value, double a_target, double a_tolerance) { return std::abs(a_value - a_target) <= a_tolerance; };
			// By its bits: the build's fast float model folds isfinite away.
			const auto finite = [](std::uint32_t a_word) { return (a_word & 0x7F800000u) != 0x7F800000u; };
			std::vector<Constant> found;
			for (std::size_t i = 0; i + 1 < a_words.size(); ++i) {
				const auto u0 = a_words[i], u1 = a_words[i + 1];
				const double f0 = std::bit_cast<float>(u0), f1 = std::bit_cast<float>(u1);
				for (const auto& [size, old] : known) {
					const double w = size.width, h = size.height;
					if (u0 == size.width && u1 == size.height)
						found.push_back({ i, "integers", fmt::format("{} {}", u0, u1), size, old });
					else if (!finite(u0) || !finite(u1))
						continue;
					else if (close(f0, w, 0.01) && close(f1, h, 0.01))
						found.push_back({ i, "size", fmt::format("{:.6g} {:.6g}", f0, f1), size, old });
					else if (close(f0 * w, 1.0, 1e-4) && close(f1 * h, 1.0, 1e-4))
						found.push_back({ i, "1/size", fmt::format("{:.6g} {:.6g}", f0, f1), size, old });
					else if (a_sizes.display && size != a_sizes.display && close(f0, w / a_sizes.display.width, 2e-5) && close(f1, h / a_sizes.display.height, 2e-5))
						found.push_back({ i, "ratio to the display", fmt::format("{:.6g} {:.6g}", f0, f1), size, old });
					else
						continue;
					break;
				}
			}
			return found;
		}

		/** @brief An indirect command's counts as the frame wrote them, or nothing when no captured block holds them. */
		std::optional<std::array<std::uint32_t, 3>> CountsOf(const Recording& a_r, const Sizes::Command& a_command)
		{
			const auto found = a_r.blocks.find(a_command.block);
			if (a_command.block.empty() || found == a_r.blocks.end())
				return std::nullopt;
			std::array<std::uint32_t, 3> best{};
			std::uint64_t most = 0;
			for (const auto& region : found->second) {
				std::array<std::uint32_t, 3> counts{};
				if (region.size() < a_command.offset + sizeof(counts))
					continue;
				std::memcpy(counts.data(), region.data() + a_command.offset, sizeof(counts));
				const auto work = std::uint64_t{ counts[0] } * counts[1] * (a_command.draw ? 1u : counts[2]);
				if (work > most) {
					most = work;
					best = counts;
				}
			}
			return best;
		}

		/** @brief One recording of a pass, read. */
		struct Given
		{
			std::string text;               // its commands
			std::vector<std::string> fits;  // beside matches
			std::vector<Match> matches;
			bool old = false, present = false;  // it has a command at an earlier size, at a present one
		};

		Given Read(const Recording& a_r, const SizeSet& a_sizes, const Sizes::Note& a_note)
		{
			Given given;
			std::vector<std::string> parts;
			for (const auto& command : a_note.commands) {
				const auto corner = command.x || command.y ? fmt::format("+{}+{}", command.x, command.y) : std::string{};
				std::uint32_t x = command.a, y = command.b;
				switch (command.kind) {
				case Kind::Area:
					parts.push_back(fmt::format("area {}x{}{}", x, y, corner));
					break;
				case Kind::Viewport:
					parts.push_back(fmt::format("viewport {}x{}{}", x, y, corner));
					break;
				case Kind::Scissor:
					parts.push_back(fmt::format("scissor {}x{}{}", x, y, corner));
					break;
				case Kind::Copy:
					parts.push_back(fmt::format("copy {}x{}", x, y));
					break;
				case Kind::Dispatch:
					parts.push_back(fmt::format("groups {}x{}x{}", x, y, command.c));
					break;
				case Kind::Indirect:
					{
						x = y = 0;
						const auto counts = CountsOf(a_r, command);
						if (!counts)
							// A block nothing wrote this frame reads as zeros.
							parts.push_back(command.block.empty() ? "counts on the GPU" : fmt::format("gate closed ({})", command.block));
						else if (!(*counts)[0] || !(*counts)[1])
							parts.push_back("gate closed");
						else if (command.draw)
							parts.push_back(fmt::format("gate draws {} vertices", (*counts)[0]));
						else {
							x = (*counts)[0];
							y = (*counts)[1];
							parts.push_back(fmt::format("gate {}x{}x{}", x, y, (*counts)[2]));
						}
						break;
					}
				}
				const auto match = a_sizes.Of(x, y);
				if (!match)
					continue;
				(match.old ? given.old : given.present) = true;
				if (auto text = a_sizes.Describe(match); std::ranges::find(given.fits, text) == given.fits.end()) {
					given.fits.push_back(std::move(text));
					given.matches.push_back(match);
				}
			}
			if (a_note.cut)
				parts.emplace_back("(more)");
			given.text = Join(parts);
			return given;
		}

		/** @brief Whether a recording had work: a command the GPU counts, or one with counts of its own or a frame's that were not zero. */
		bool HasWork(const Recording& a_r, const Sizes::Note& a_note)
		{
			return a_note.commands.empty() || std::ranges::any_of(a_note.commands, [&](const Sizes::Command& a_command) {
				if (a_command.kind != Kind::Indirect)
					// A pass's area, viewport and scissor are work only when nothing else says more.
					return a_command.kind == Kind::Dispatch || a_command.kind == Kind::Copy ||
					       std::ranges::none_of(a_note.commands, [](const Sizes::Command& a_other) { return a_other.kind == Kind::Indirect; });
				if (a_command.block.empty())
					return true;
				const auto counts = CountsOf(a_r, a_command);
				return counts && (*counts)[0] && (*counts)[1];
			});
		}

		/** @brief What the report says of one pass. */
		struct PassRow
		{
			const FramePass* pass = nullptr;
			const Sizes::Note* note = nullptr;  // the newest recording; null when none was seen
			Given given;
			std::string verdict;
			std::vector<Constant> constants;
			std::size_t variants = 0;

			std::string Name() const { return fmt::format("{} ({})", pass->name, pass->stage); }
		};

		std::vector<PassRow> ReadRows(const Recording& a_r, const SizeSet& a_sizes)
		{
			std::map<std::string_view, std::vector<const Sizes::Note*>> notes;
			for (const auto& note : a_r.notes)
				if (note.ran)
					notes[note.pass].push_back(&note);
			std::vector<PassRow> rows;
			for (const auto& pass : a_r.passes) {
				auto& row = rows.emplace_back(PassRow{ .pass = &pass });
				if (!pass.stageRan)
					continue;
				const auto found = notes.find(pass.name);
				if (found == notes.end())
					continue;
				const auto& variants = found->second;
				row.note = variants.front();
				row.variants = variants.size();
				row.given = Read(a_r, a_sizes, *row.note);
				bool old = false, present = false;
				for (const auto* variant : variants) {
					const auto given = Read(a_r, a_sizes, *variant);
					old = old || given.old;
					present = present || given.present;
				}
				// A recording made for one frame ran. A kept one may be another size's, waiting for it to come back.
				if (old)
					row.verdict = !row.note->kept || !present ? "OLD SIZE" : "mixed";
				for (const auto& push : row.note->constants)
					for (auto& constant : FindSizes(push, a_sizes))
						row.constants.push_back(std::move(constant));
			}
			return rows;
		}

		std::string FileName(std::string_view a_text)
		{
			std::string out;
			for (const char c : a_text) {
				const bool plain = std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '@';
				if (plain || (!out.empty() && out.back() != '-'))
					out += plain ? c : '-';
			}
			return out;
		}

		/**
		* @brief Where in the frame a picture is from, empty after the texture's last write: passes also write what a later one finishes.
		* a_set: the pictures it was taken with.
		*/
		std::string At(const std::vector<Taps::Picture>& a_set, const Taps::Picture& a_picture)
		{
			if (a_picture.before)
				return "@" + a_picture.pass;
			const bool again = std::ranges::any_of(a_set, [&](const Taps::Picture& a_other) { return &a_other != &a_picture && !a_other.before && a_other.texture == a_picture.texture; });
			return again && a_picture.pass == kComposite ? fmt::format("@after-{}", a_picture.pass) : std::string{};
		}

		/** @brief One picture, read. */
		struct Shown
		{
			const Taps::Picture* picture = nullptr;
			bool before = false;  // of the before/ set
			std::string file;
			float white = 0.0f;
			std::vector<Edge> edges;

			bool Has(Size a_size) const
			{
				return std::ranges::any_of(edges, [&](const Edge& a_edge) { return a_edge.both && a_edge.size == a_size; });
			}
		};

		/** @brief The frame the session last left the size at. */
		std::uint64_t LastFrameOf(const Recording& a_r, Size a_size)
		{
			const auto left = Text(a_size) + " ->";
			std::uint64_t frame = 0;
			for (const auto& change : a_r.history.changes)
				if (change.variable == "RenderSize" && change.change.starts_with(left))
					frame = change.frame;
			return frame;
		}

		/** @brief The report's working set. */
		struct Report
		{
			const Recording& r;
			SizeSet sizes;
			std::vector<PassRow> rows;
			std::vector<Shown> shown;
			std::map<std::string, const PassRow*> writers;  // each texture's last in the frame
			std::set<std::string> used;                     // what a pass with work reads
			std::vector<std::string> findings;
			std::string constantsCsv = "block,region,byte,form,value,size,earlier\n";
			std::string detailCsv = "picture,buffer,pass,before_or_after,width,height,white_is,left,top,crop_width,crop_height\n";

			explicit Report(const Recording& a_r) :
				r(a_r), sizes(a_r), rows(ReadRows(a_r, sizes))
			{
				const auto working = PassesWithWork(a_r);
				for (const auto& row : rows) {
					if (!row.note || !working.contains(row.pass->name))
						continue;
					for (const auto& name : row.pass->writes)
						writers[name] = &row;
					used.insert(row.pass->reads.begin(), row.pass->reads.end());
				}
			}

			bool Screen(const std::string& a_texture) const
			{
				const auto found = r.textures.find(a_texture);
				return found != r.textures.end() && found->second.known && IsScreenSized(r, found->second.shape);
			}

			std::vector<const Shown*> PicturesOf(const std::string& a_texture) const
			{
				std::vector<const Shown*> out;
				for (const auto& entry : shown)
					if (entry.picture->texture == a_texture)
						out.push_back(&entry);
				return out;
			}

			/** @brief Adds every picture's file. */
			void Show(std::vector<File>& a_files)
			{
				const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
				for (const bool before : { true, false })
					for (const auto& picture : before ? r.before : r.used) {
						Shown entry{ .picture = &picture, .before = before };
						entry.file = fmt::format("{}/{}.jpg", before ? "before" : "used", FileName(picture.texture + At(before ? r.before : r.used, picture)));
						entry.edges = FindEdges(picture, sizes.render, sizes.display, sizes.earlier);
						if (auto bytes = Encode(picture, entry.white, false); !bytes.empty())
							a_files.emplace_back(entry.file, std::move(bytes));
						shown.push_back(std::move(entry));
					}
				// The crops cover part of a texture, so the edge check, which looks across the whole of it, leaves them out.
				for (const auto& picture : r.detail) {
					float white = 0.0f;
					const auto file = fmt::format("detail/{}.png", FileName(picture.texture + At(r.detail, picture)));
					if (auto bytes = Encode(picture, white, true); !bytes.empty())
						a_files.emplace_back(file, std::move(bytes));
					detailCsv += fmt::format("{},{},{},{},{},{},{:.4g},{:.4f},{:.4f},{:.4f},{:.4f}\n", Quoted(file), Quoted(picture.texture), Quoted(picture.pass),
						picture.before ? "before" : "after", picture.shape.width, picture.shape.height, white, picture.region.left, picture.region.top, picture.region.width,
						picture.region.height);
				}
				nlohmann::json surface;
				for (const auto& picture : r.surface) {
					float white = 0.0f;
					const auto file = fmt::format("surface/{}.png", FileName(picture.texture));
					std::size_t nonFinite = 0;
					auto bytes = EncodeValues(picture, white, nonFinite);
					if (bytes.empty())
						continue;
					a_files.emplace_back(file, std::move(bytes));
					surface["pictures"].push_back({ { "file", file }, { "buffer", picture.texture }, { "before", picture.pass }, { "format", picture.shape.format }, { "width", picture.width },
						{ "height", picture.height }, { "whiteIs", white }, { "nonFinite", nonFinite }, { "frame", picture.frame } });
				}
				if (!surface.empty()) {
					for (const auto& camera : r.cameras)
						surface["cameras"].push_back({ { "frame", camera.frame }, { "ns", camera.ns }, { "eye", camera.eye }, { "view", camera.view }, { "viewProjection", camera.viewProjection } });
					a_files.emplace_back("surface/surface.json", surface.dump(1));
				}
				if (SUCCEEDED(com))
					CoUninitialize();
			}

			void PassFindings()
			{
				for (const auto& row : rows) {
					if (row.verdict != "OLD SIZE")
						continue;
					std::vector<std::string> olds, written;
					for (std::size_t i = 0; i < row.given.matches.size(); ++i)
						if (row.given.matches[i].old)
							olds.push_back(fmt::format("{}, in use until frame {}", row.given.fits[i], LastFrameOf(r, row.given.matches[i].size)));
					for (const auto& name : row.pass->writes) {
						if (!Screen(name))
							continue;
						std::vector<std::string> seen;
						for (const auto* entry : PicturesOf(name))
							if (std::ranges::any_of(entry->edges, &Edge::both))
								seen.push_back(entry->file);
						written.push_back(seen.empty() ? name : fmt::format("{} (the edge shows in {})", name, Join(seen, ", ")));
					}
					findings.push_back(fmt::format("PASS {} works at an earlier render size: {}. That is the {}. The frame renders at {}. It writes {}.", row.Name(), row.given.text,
						olds.empty() ? "size of another of its recordings" : Join(olds), Text(sizes.render), written.empty() ? "no screen-sized texture" : Join(written, ", ")));
				}
				for (const auto& row : rows)
					for (const auto& constant : row.constants)
						if (constant.old)
							findings.push_back(fmt::format("CONSTANT {} was given an earlier render size, {}, in push word {} ({} {}).", row.Name(), Text(constant.size), constant.word,
								constant.form, constant.value));
			}

			void BlockFindings()
			{
				constexpr std::size_t kMost = 40;
				std::set<std::string> found;
				for (const auto& [name, regions] : r.blocks)
					for (std::size_t region = 0; region < regions.size(); ++region) {
						std::vector<std::uint32_t> words(regions[region].size() / 4);
						std::memcpy(words.data(), regions[region].data(), words.size() * 4);
						for (const auto& constant : FindSizes(words, sizes)) {
							constantsCsv += fmt::format("{},{},{},{},{},{},{}\n", Quoted(name), region, constant.word * 4, constant.form, Quoted(constant.value), Text(constant.size),
								constant.old ? "EARLIER" : "");
							if (constant.old && found.size() < kMost)
								found.insert(fmt::format("CONSTANT block {} holds an earlier render size, {}, at byte {} ({} {}).", name, Text(constant.size), constant.word * 4,
									constant.form, constant.value));
						}
					}
				findings.insert(findings.end(), found.begin(), found.end());
			}

			/** @brief One finding per texture and size, from its first picture: before/ comes first. */
			void PictureFindings()
			{
				std::set<std::string> told;
				for (const auto& entry : shown)
					for (const auto& edge : entry.edges) {
						const auto& name = entry.picture->texture;
						// What this frame neither writes nor reads keeps its last picture, from whatever size that was.
						if (!writers.contains(name) && !used.contains(name))
							continue;
						if (!edge.both || !told.insert(name + Text(edge.size)).second)
							continue;
						std::string also;
						if (entry.before) {
							bool again = false, still = false;
							for (const auto* other : PicturesOf(name)) {
								again = again || !other->before;
								still = still || (!other->before && other->Has(edge.size));
							}
							if (again)
								also = still ? " It is still there after the stages were built again." :
								               " It was gone once the stages were built again, so a recording or a pass's prepared values held the old size.";
						}
						const auto writer = writers.find(name);
						findings.push_back(fmt::format("BUFFER {} has a straight edge at {}, a render size in use until frame {} ({}). Last written by {}.{}", name, Text(edge.size),
							LastFrameOf(r, edge.size), entry.file, writer == writers.end() ? "no pass of this frame, so it kept an older one's picture" : writer->second->Name(), also));
					}
			}

			std::string Summary() const
			{
				auto text = findings.empty() ? std::string("FINDINGS: none. No pass, constant or picture shows an earlier render size.\n") : fmt::format("FINDINGS: {}\n", findings.size());
				for (const auto& finding : findings)
					text += "- " + finding + '\n';
				std::vector<std::string> all;
				for (const auto size : r.history.renderSizes)
					all.push_back(Text(size));
				text += fmt::format("\nThe frame renders at {} and displays at {}. Render sizes this session, by first use: {}.\n", Text(sizes.render), Text(sizes.display), Join(all, ", "));
				if (sizes.earlier.empty())
					text += "The session had no earlier render size but the display's, so nothing could keep a smaller one.\n";
				else if (!std::ranges::any_of(sizes.earlier, [&](Size a_size) { return a_size.width < sizes.render.width && a_size.height < sizes.render.height; }))
					text += "No earlier render size is smaller than the present one, so the pictures cannot show an old one's edge.\n";
				text += fmt::format("Passes: {} in the frame, {} ran, {} with kept recordings for an earlier size beside the present one's (passes.csv, mixed).\n",
					rows.size(), std::ranges::count_if(rows, [](const PassRow& a_row) { return a_row.note != nullptr; }),
					std::ranges::count(rows, std::string("mixed"), &PassRow::verdict));
				text += fmt::format("Pictures: {} in before/, {} in used/, {} in detail/, {} in surface/. Taken from frame {} on (the sizes at frame {}), in {:.0f} ms over {} presents, {} mode.\n",
					r.before.size(), r.used.size(), r.detail.size(), r.surface.size(), r.firstFrame, r.sizesFrame, r.milliseconds, r.presents, r.mode);
				if (!r.left.empty()) {
					text += "\nNot taken:\n";
					for (const auto& line : r.left)
						text += "- " + line + '\n';
				}
				const auto& changes = r.history.changes;
				constexpr std::size_t kShown = 12;
				text += "\nThe last changes of size (all in size-history.csv):\n";
				for (std::size_t i = changes.size() > kShown ? changes.size() - kShown : 0; i < changes.size(); ++i)
					text += fmt::format("- frame {}, {:.1f} s: {} {}\n", changes[i].frame, changes[i].seconds, changes[i].variable, changes[i].change);
				return text;
			}

			std::string PassesCsv() const
			{
				std::string csv = "pass,stage,recorded,given,fits,verdict,constants,writes\n";
				for (const auto& row : rows) {
					std::vector<std::string> constants, written;
					for (const auto& constant : row.constants)
						constants.push_back(fmt::format("word {}: {} {}{}", constant.word, constant.form, Text(constant.size), constant.old ? " EARLIER" : ""));
					std::ranges::copy_if(row.pass->writes, std::back_inserter(written), [&](const std::string& a_name) { return Screen(a_name); });
					std::string recorded = "did not run";
					if (row.note)
						recorded = !row.note->kept ? "frame" : fmt::format("{} at {}", row.note->frame, Text(row.note->render));
					if (row.variants > 1)
						recorded += fmt::format(" ({} kinds)", row.variants);
					csv += fmt::format("{},{},{},{},{},{},{},{}\n", Quoted(row.pass->name), Quoted(row.pass->stage), recorded, Quoted(row.given.text), Quoted(Join(row.given.fits)),
						row.verdict, Quoted(Join(constants)), Quoted(Join(written)));
				}
				return csv;
			}

			std::string BuffersCsv() const
			{
				std::string csv = "buffer,width,height,format,kept_across_frames,last_writer,stage,writer_given,writer_fits,pictures,white_is,edges,no_picture\n";
				for (const auto& [name, texture] : r.textures) {
					if (!Screen(name))
						continue;
					const auto found = writers.find(name);
					const auto* writer = found == writers.end() ? nullptr : found->second;
					std::vector<std::string> pictures, whites, edges;
					for (const auto* entry : PicturesOf(name)) {
						pictures.push_back(entry->file);
						whites.push_back(fmt::format("{:.4g}", entry->white));
						for (const auto& edge : entry->edges)
							edges.push_back(fmt::format("{}: {} {}", entry->file, Text(edge.size), edge.both ? "BOTH EDGES" : edge.right && edge.bottom ? "right and bottom, in different channels" :
																														  edge.right                    ? "right only" :
																																						  "bottom only"));
					}
					std::string why;
					if (pictures.empty())
						why = !texture.shape.unreadable.empty() ? texture.shape.unreadable : writer ? "no pass a tap can follow uses it" :
						                                                                              "not written this frame";
					csv += fmt::format("{},{},{},{},{},{},{},{},{},{},{},{},{}\n", Quoted(name), texture.shape.width, texture.shape.height, texture.shape.format,
						texture.acrossFrames ? "yes" : "no", Quoted(writer ? writer->pass->name : ""), Quoted(writer ? writer->pass->stage : ""), Quoted(writer ? writer->given.text : ""),
						Quoted(writer ? Join(writer->given.fits) : ""), Quoted(Join(pictures)), Quoted(Join(whites)), Quoted(Join(edges)), Quoted(why));
				}
				return csv;
			}

			std::string HistoryCsv() const
			{
				std::string csv = "frame,seconds,variable,change,writer\n";
				for (const auto& change : r.history.changes)
					csv += fmt::format("{},{:.3f},{},{},{}\n", change.frame, change.seconds, change.variable, Quoted(change.change), Quoted(change.writer));
				if (r.history.dropped)
					csv += fmt::format(",,,\"{} changes after the first ones were let go\",\n", r.history.dropped);
				return csv;
			}
		};
	}

	std::set<std::string, std::less<>> PassesWithWork(const Recording& a_recording)
	{
		std::set<std::string, std::less<>> names;
		for (const auto& note : a_recording.notes)
			if (note.ran && HasWork(a_recording, note))
				names.insert(note.pass);
		return names;
	}

	bool IsScreenSized(const Recording& a_recording, const Taps::Shape& a_shape)
	{
		const auto fits = [&](Size a_size) {
			for (std::uint32_t k = 1; a_size && k <= 8; k *= 2)
				if (std::abs(a_shape.width - double(a_size.width) / k) <= 1.0 && std::abs(a_shape.height - double(a_size.height) / k) <= 1.0)
					return true;
			return false;
		};
		return fits(a_recording.history.display) || std::ranges::any_of(a_recording.history.renderSizes, fits);
	}

	std::vector<File> Files(Recording& a_recording)
	{
		std::vector<File> files;
		Report report(a_recording);
		report.Show(files);
		// The passes first: they name the cause.
		report.PassFindings();
		report.BlockFindings();
		report.PictureFindings();
		files.emplace_back("summary.txt", report.Summary());
		files.emplace_back("README.txt", kReadme);
		files.emplace_back("passes.csv", report.PassesCsv());
		files.emplace_back("buffers.csv", report.BuffersCsv());
		files.emplace_back("constants.csv", report.constantsCsv);
		files.emplace_back("detail.csv", report.detailCsv);
		files.emplace_back("size-history.csv", report.HistoryCsv());
		return files;
	}
}
