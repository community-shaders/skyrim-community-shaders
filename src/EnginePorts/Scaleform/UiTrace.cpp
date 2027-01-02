#include "EnginePorts/Scaleform/UiTrace.h"

#include "EnginePorts/Scaleform/Display.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Scaleform/UiResources.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_map>

namespace RenderGraph::Engine::Scaleform::UiTrace
{
	namespace
	{
		constexpr std::size_t kMaxDraws = 40000;

		/** @brief A texture the traced draws read. */
		struct TextureRow
		{
			TextureInfo info;  // holds the view, so its address names one texture for the whole trace
			std::string read = "not committed";
			std::string failure;
			std::size_t pendingUploads = 0;  // the most a commit found
		};

		struct Recording
		{
			std::uint32_t presentsLeft = 0;
			std::uint32_t present = 0;
			bool finished = false;
			std::uint32_t display = 0;
			std::uint32_t segment = 0;
			// The segment's rows of draws.csv, without their result.
			std::vector<std::string> pending;
			std::unordered_map<std::int32_t, std::size_t> indices;  // the segment's texture index to its row of textures
			std::string draws;
			std::size_t drawRows = 0, drawsDropped = 0;
			std::vector<TextureRow> textures;
			std::unordered_map<ID3D11ShaderResourceView*, std::size_t> textureOf;
			std::map<std::string, std::uint64_t> results;  // rows by result
		};

		std::mutex g_mutex;
		Recording g_recording;

		/** @brief Counts a_result, and adds a_row with it to draws.csv while there is room. */
		void AddRow(const std::string& a_row, const std::string& a_result)
		{
			auto& rec = g_recording;
			++rec.results[a_result];
			if (rec.drawRows >= kMaxDraws) {
				++rec.drawsDropped;
				return;
			}
			++rec.drawRows;
			rec.draws += a_row + Util::CsvField(a_result) + '\n';
		}

		std::string RowStart()
		{
			return fmt::format("{},{},{},", g_recording.present, g_recording.display, g_recording.segment);
		}

		/** @brief A row without a draw's state. */
		std::string EmptyRow() { return RowStart() + ",,,,,,,,,,,"; }

		std::string TextureName(std::int32_t a_texture)
		{
			if (a_texture == kNoTexture)
				return {};
			if (const auto scratch = ScratchOf(a_texture); scratch >= 0)
				return fmt::format("scratch{}", scratch);
			const auto found = g_recording.indices.find(a_texture);
			return found != g_recording.indices.end() ? std::to_string(found->second) : std::string("foreign layer");
		}

		void EndSegment(const std::string& a_result)
		{
			for (const auto& row : g_recording.pending)
				AddRow(row, a_result);
			g_recording.pending.clear();
			g_recording.indices.clear();
		}

		std::string GlyphFormatSupport()
		{
			auto* host = RenderGraphRuntime::Get().Host();
			rhi::FormatSupport support{};
			if (!host || org::host::Device(*host).QueryFormatSupport(rhi::helpers::ToRHI(DXGI_FORMAT_A8_UNORM), support) != rhi::Result::Ok)
				return "no support reported";
			return fmt::format("usage {:#x}, stored as {} (0: itself), backend format {}, view swizzle {:#x}", support.usage, static_cast<int>(support.storedAs),
				support.backendFormat, static_cast<std::uint32_t>(support.srvSwizzle));
		}

		constexpr std::string_view kGuide = R"(
Files
- draws.csv: every draw and stencil clear of the menus over a few presents, and what became of it ("drawn", "left out: why" or
  "refused: why"). display and segment count from the trace's start; a segment is a run of draws onto one target. vertex_kind and
  pixel_kind are VS_KIND and PS_KIND of Scaleform/FillVS.hlsl and FillPS.hlsl, filter is FILTER of FilterPS.hlsl. blend is 1 for normal
  and 7 for no colour write (masks). texture0 and texture1 name rows of textures.csv, or a scratch image a filter drew into.
- textures.csv: every texture those draws read, as the last draw found it.

A missing element or a white box
1. Find the menu's draws in draws.csv. A "left out" or "refused" row gives the reason. A refused segment loses all its draws; "a surface
   made again" and "a pipeline is still building" are drawn some frames later.
2. For a drawn row look up its textures in textures.csv:
   - failure: the graph could not read the texture.
   - native 0: the texture is another device's, so the graph reads nothing.
   - pending_uploads above 0 on a glyph cache (format 65, A8_UNORM): its glyphs were not written when the draw read it.
   - format 65 with a swizzle other than 0: the device has no alpha-only format and stores it as R8. The swizzle has a byte per channel, alpha
     in the top byte, in VkComponentSwizzle numbers. 0x03010101 is right: (0, 0, 0, red).
3. White also comes from a solid fill: pixel_kind 1.
)";
	}

	void Begin(std::uint32_t a_presents)
	{
		if (a_presents == 0)
			return;
		std::scoped_lock lock(g_mutex);
		g_recording = {};
		g_recording.presentsLeft = a_presents;
		g_recording.draws = "present,display,segment,kind,vertex_kind,pixel_kind,blend,stencil,stencil_ref,filter,lines,vertices,texture0,texture1,result\n";
		Detail::on.store(true, std::memory_order_relaxed);
	}

	bool OnPresent()
	{
		if (!On())
			return false;
		std::scoped_lock lock(g_mutex);
		++g_recording.present;
		if (--g_recording.presentsLeft > 0)
			return false;
		Detail::on.store(false, std::memory_order_relaxed);
		g_recording.finished = true;
		return true;
	}

	bool Finished()
	{
		std::scoped_lock lock(g_mutex);
		return g_recording.finished;
	}

	void Cancel()
	{
		Detail::on.store(false, std::memory_order_relaxed);
		std::scoped_lock lock(g_mutex);
		g_recording = {};
	}

	void BeginDisplay(const char* a_refused)
	{
		std::scoped_lock lock(g_mutex);
		++g_recording.display;
		if (a_refused)
			AddRow(EmptyRow(), fmt::format("refused: {}", a_refused));
	}

	void NewSegment()
	{
		std::scoped_lock lock(g_mutex);
		EndSegment("not submitted");
		++g_recording.segment;
	}

	void Texture(std::int32_t a_index, const TextureInfo& a_info)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = g_recording;
		const auto [found, added] = rec.textureOf.try_emplace(a_info.view.get(), rec.textures.size());
		if (added)
			rec.textures.push_back({ .info = a_info });
		rec.indices[a_index] = found->second;
	}

	void Draw(const Command& a_command)
	{
		std::scoped_lock lock(g_mutex);
		if (a_command.kind == Command::Kind::ClearStencil) {
			g_recording.pending.push_back(RowStart() + "stencil clear,,,,,,,,,,,");
			return;
		}
		const auto& s = a_command.state;
		g_recording.pending.push_back(RowStart() + fmt::format("draw,{},{},{},{},{},{},{},{},{},{},", s.vertexKind, s.pixelKind, s.blend, magic_enum::enum_name(s.stencil),
													   a_command.stencilRef, s.filter, s.lines, a_command.vertexCount, TextureName(a_command.textures[0]), TextureName(a_command.textures[1])));
	}

	void LeftOut(const char* a_reason)
	{
		std::scoped_lock lock(g_mutex);
		AddRow(EmptyRow(), fmt::format("left out: {}", a_reason));
	}

	void Resolved(std::size_t a_index, const char* a_read, std::string a_failure)
	{
		std::scoped_lock lock(g_mutex);
		const auto found = g_recording.indices.find(static_cast<std::int32_t>(a_index));
		if (found == g_recording.indices.end())
			return;  // a foreign layer
		auto& row = g_recording.textures[found->second];
		row.read = a_read;
		row.failure = std::move(a_failure);
		winrt::com_ptr<ID3D11Resource> resource;
		row.info.view->GetResource(resource.put());
		row.pendingUploads = (std::max)(row.pendingUploads, UiResources::PendingUploads(resource.get()));
	}

	void Segment(const char* a_refused)
	{
		std::scoped_lock lock(g_mutex);
		EndSegment(a_refused ? fmt::format("refused: {}", a_refused) : std::string("drawn"));
	}

	std::vector<std::pair<std::string, std::string>> Write(const std::filesystem::path& a_dir)
	{
		Recording rec;
		{
			std::scoped_lock lock(g_mutex);
			Detail::on.store(false, std::memory_order_relaxed);
			EndSegment("not submitted");
			rec = std::exchange(g_recording, {});
		}
		std::string textures = "texture,format,width,height,read,failure,pending_uploads,native,initial_data,written,ownership,stored_format,view_format,swizzle\n";
		for (std::size_t i = 0; i < rec.textures.size(); ++i) {
			const auto& row = rec.textures[i];
			winrt::com_ptr<ID3D11Resource> resource;
			row.info.view->GetResource(resource.put());
			Native::ResourceFacts facts{};
			const bool native = Native::DescribeFacts(resource.get(), facts);
			textures += fmt::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{:#010x}\n", i, row.info.format, row.info.width, row.info.height, Util::CsvField(row.read),
				Util::CsvField(row.failure), row.pendingUploads, native ? 1 : 0, facts.initialData ? 1 : 0, facts.written ? 1 : 0, facts.ownership, facts.storedFormat,
				facts.viewFormat, facts.components);
		}
		std::string summary = fmt::format("UI trace over {} presents{}: {} textures read, {} rows past the cap not kept\n", rec.present,
			rec.finished ? "" : " (the window ended first)", rec.textures.size(), rec.drawsDropped);
		for (const auto& [result, count] : rec.results)
			summary += fmt::format("  {} x {}\n", count, result);
		summary += "the device's support of the glyph caches' format (A8_UNORM): " + GlyphFormatSupport() + '\n';
		summary += "since start:\n" + DescribeCensus();
		summary += kGuide;

		std::error_code error;
		std::filesystem::create_directories(a_dir, error);
		std::vector<std::pair<std::string, std::string>> notes;
		const auto write = [&](std::string_view a_name, std::string_view a_text) {
			const bool written = Util::FileHelpers::WriteFileAtomically(a_dir / a_name, a_text, "capture");
			notes.emplace_back(fmt::format("ui/{}", a_name), written ? "ok" : "failed: could not write the file");
		};
		write("summary.txt", summary);
		write("draws.csv", rec.draws);
		write("textures.csv", textures);
		return notes;
	}
}
