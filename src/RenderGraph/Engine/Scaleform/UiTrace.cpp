#include "RenderGraph/Engine/Scaleform/UiTrace.h"

#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Scaleform/Display.h"
#include "RenderGraph/Engine/Scaleform/Scaleform.h"
#include "RenderGraph/Engine/Scaleform/UiResources.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/FileSystem.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <rhi_helpers.h>

#include <DirectXTex.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_map>

namespace RenderGraph::Engine::Scaleform::UiTrace
{
	namespace
	{
		// Bounds: rows past these are counted, not kept; dumps past these are listed, not written.
		constexpr std::size_t kMaxDraws = 40000;
		constexpr std::size_t kMaxDumps = 32;
		constexpr std::uint32_t kMaxDumpEdge = 4096;
		constexpr std::uint64_t kMaxDumpBytes = 128ull << 20;

		const char* OpName(UiOp a_op)
		{
			static constexpr const char* kNames[] = { "BeginDisplay", "EndDisplay", "SetMatrix", "SetUserMatrix", "SetCxform", "PushBlendMode", "PopBlendMode",
				"SetPerspective3D", "SetView3D", "SetWorld3D", "SetVertexData", "SetIndexData", "DrawIndexedTriList", "DrawLineStrip", "LineStyleDisable",
				"LineStyleColor", "FillStyleDisable", "FillStyleColor", "FillStyleBitmap", "FillStyleGouraud", "DrawBitmaps", "BeginSubmitMask", "EndSubmitMask",
				"DisableMask", "DrawBlurRect", "DrawColorMatrixRect", "PushRenderTarget", "PopRenderTarget", "SetDisplayRenderTarget", "Texture" };
			const auto index = static_cast<std::size_t>(a_op);
			return index < std::size(kNames) ? kNames[index] : "?";
		}

		const char* StencilName(Stencil a_stencil)
		{
			switch (a_stencil) {
			case Stencil::Off:
				return "off";
			case Stencil::Clear:
				return "clear";
			case Stencil::Increment:
				return "increment";
			case Stencil::Decrement:
				return "decrement";
			case Stencil::Test:
				return "test";
			}
			return "?";
		}

		std::string Csv(std::string_view a_text)
		{
			std::string out = "\"";
			for (const char c : a_text)
				out += c == '"' ? std::string("\"\"") : std::string(1, c);
			return out + '"';
		}

		std::string TextureSlot(std::int32_t a_texture)
		{
			if (a_texture == kNoTexture)
				return {};
			if (const auto scratch = ScratchOf(a_texture); scratch >= 0)
				return fmt::format("scratch{}", scratch);
			return std::to_string(a_texture);
		}

		/** @brief One display texture of a segment, filled in by Texture and Resolved, written at Segment. */
		struct TextureRow
		{
			std::int32_t index = 0;
			const RE::GTexture* key = nullptr;
			TextureInfo info;
			bool resolvedSeen = false;
			std::string read;
			std::uint32_t binding = ~0u;
			std::string failure;
		};

		/** @brief A view the traced draws read, kept for its image dump. */
		struct Viewed
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			const RE::GTexture* key = nullptr;
			TextureInfo info;
			std::uint32_t draws = 0;
			bool unresolved = false;  // its binding failed or its draws were left out
		};

		struct Recording
		{
			std::uint32_t presentsLeft = 0;
			std::uint32_t present = 0;
			bool finished = false;
			// Where the replay is.
			std::uint64_t stream = 0;
			std::uint32_t display = 0;  // one more per BeginDisplay in the recording
			std::uint32_t segment = 0;  // one more per NewSegment
			std::size_t command = 0;
			UiOp op = UiOp::BeginDisplay;
			// The segment being built.
			std::vector<TextureRow> textures;
			std::uint32_t segmentDraws = 0;
			std::uint32_t segmentLeftOut = 0;
			std::string surface;
			std::vector<std::size_t> noProgram;
			// The tables.
			std::string streams, displays, draws, textureRows, segments;
			std::size_t drawRows = 0, drawsDropped = 0;
			// Totals for summary.txt.
			std::uint64_t drawn = 0, leftOut = 0, segmentsDrawn = 0, segmentsRefused = 0, segmentsLagged = 0, unresolved = 0, displaysRefused = 0;
			std::map<std::string, std::uint64_t> leftOutReasons, refusedReasons, unresolvedReasons, displayReasons;
			std::unordered_map<ID3D11ShaderResourceView*, Viewed> viewed;
		};

		std::mutex g_mutex;
		Recording g_recording;

		Recording& Rec() { return g_recording; }

		void ResetRecording()
		{
			g_recording = Recording{};
		}

		std::string Facts(ID3D11ShaderResourceView* a_view, winrt::com_ptr<ID3D11Texture2D>* a_texture = nullptr)
		{
			Native::ResourceFacts facts{};
			winrt::com_ptr<ID3D11Resource> resource;
			if (a_view)
				a_view->GetResource(resource.put());
			const bool native = resource && Native::DescribeFacts(resource.get(), facts);
			// A native handle wraps nothing; a handle that wraps an object hands out another device's texture.
			const bool wraps = resource && Tripwire::WrappedOf(resource.get());
			if (a_texture && resource)
				*a_texture = resource.try_as<ID3D11Texture2D>();
			return fmt::format("{:#x},{},{},{},{:#x},{},{},{},{},{},{},{},{:#010x}", reinterpret_cast<std::uintptr_t>(resource.get()), wraps ? 1 : 0, native ? 1 : 0,
				facts.serial, facts.bindFlags, facts.usage, facts.initialData ? 1 : 0, facts.written ? 1 : 0, facts.ownership, facts.promoted ? 1 : 0,
				facts.storedFormat, facts.viewFormat, facts.components);
		}

		constexpr const char* kTextureHeader =
			"present,stream,display,segment,index,gtexture,cs_texture,cs_serial,made,init_failure,plain,has_view,has_data,format,width,height,view,"
			"updates,unmaps,last_upload_stream,upload_after_stream,pending_uploads,read,binding,resolve_failure,"
			"resource,tripwire_wraps,native,native_serial,native_bind,native_usage,native_initial_data,native_written,native_ownership,native_promoted,"
			"native_stored_format,native_view_format,native_swizzle\n";

		void FlushTextures(Recording& a_rec)
		{
			for (const auto& row : a_rec.textures) {
				UiResources::TextureState state{};
				const bool live = UiResources::ReadTextureState(row.key, state);
				winrt::com_ptr<ID3D11Texture2D> texture;
				const auto facts = Facts(row.info.view.get(), &texture);
				const std::size_t pending = texture ? UiResources::PendingUploads(texture.get()) : 0;
				const bool unresolved = row.resolvedSeen && row.binding == ~0u && row.read != "engine target";
				if (unresolved) {
					++a_rec.unresolved;
					++a_rec.unresolvedReasons[row.failure.empty() ? std::string("no binding") : row.failure];
				}
				if (auto found = a_rec.viewed.find(row.info.view.get()); found != a_rec.viewed.end() && unresolved)
					found->second.unresolved = true;
				a_rec.textureRows += fmt::format("{},{},{},{},{},{:#x},{},{},{},{},{},{},{},{},{},{},{:#x},{},{},{},{},{},{},{},{},{}\n", a_rec.present, a_rec.stream,
					a_rec.display, a_rec.segment, row.index, reinterpret_cast<std::uintptr_t>(row.key), live ? 1 : 0, state.serial, live ? state.made : 0,
					Csv(live ? UiResources::FailureName(state.failed) : ""), row.info.plain ? 1 : 0, row.info.hasView ? 1 : 0, row.info.hasData ? 1 : 0,
					row.info.format, row.info.width, row.info.height, reinterpret_cast<std::uintptr_t>(row.info.view.get()), state.updates, state.unmaps,
					state.lastUploadSequence, state.lastUploadSequence > a_rec.stream ? 1 : 0, pending, Csv(row.resolvedSeen ? row.read : "not committed"),
					row.binding == ~0u ? std::string() : std::to_string(row.binding), Csv(row.failure), facts);
			}
			a_rec.textures.clear();
		}

		/** @brief The device's support of the formats GFx textures use, for summary.txt. */
		std::string FormatSupportLines()
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return "  no graph host\n";
			std::string out;
			const std::pair<const char*, DXGI_FORMAT> formats[] = { { "A8_UNORM (glyph caches)", DXGI_FORMAT_A8_UNORM }, { "R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM },
				{ "BC1_UNORM", DXGI_FORMAT_BC1_UNORM }, { "BC2_UNORM", DXGI_FORMAT_BC2_UNORM }, { "BC3_UNORM", DXGI_FORMAT_BC3_UNORM } };
			for (const auto& [name, format] : formats) {
				rhi::FormatSupport support{};
				if (org::host::Device(*host).QueryFormatSupport(rhi::helpers::ToRHI(format), support) != rhi::Result::Ok) {
					out += fmt::format("  {}: no support reported\n", name);
					continue;
				}
				out += fmt::format("  {}: usage {:#x}, stored as {} (0: itself), backend format {}, view swizzle {:#x}\n", name, support.usage,
					static_cast<int>(support.storedAs), support.backendFormat, static_cast<std::uint32_t>(support.srvSwizzle));
			}
			return out;
		}

		/** @brief The top level of a_texture as an 8-bit PNG: A8 as grey from its alpha, BC decompressed. Empty on success, else why not. */
		std::string DumpTexture(ID3D11Texture2D* a_texture, const std::filesystem::path& a_path, std::uint64_t& a_bytes)
		{
			D3D11_TEXTURE2D_DESC desc{};
			a_texture->GetDesc(&desc);
			if (desc.Width > kMaxDumpEdge || desc.Height > kMaxDumpEdge)
				return fmt::format("larger than {} px", kMaxDumpEdge);
			if (desc.SampleDesc.Count > 1 || (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL))
				return "a multisampled or depth texture";
			const std::uint64_t bytes = std::uint64_t(desc.Width) * desc.Height * 4;
			if (a_bytes + bytes > kMaxDumpBytes)
				return "past the dumps' size cap";
			auto* device = UiResources::Device();
			auto* context = UiResources::Context();
			if (!device || !context)
				return "no UI device";
			DirectX::ScratchImage captured;
			if (const auto hr = DirectX::CaptureTexture(device, context, a_texture, captured); FAILED(hr))
				return fmt::format("read back failed ({:#x})", static_cast<std::uint32_t>(hr));
			const DirectX::Image* top = captured.GetImage(0, 0, 0);
			if (!top)
				return "no image read back";
			DirectX::ScratchImage converted;
			const DirectX::Image* out = top;
			if (top->format == DXGI_FORMAT_A8_UNORM) {
				// PNG has no alpha-only format: the alpha is written as grey.
				if (FAILED(converted.Initialize2D(DXGI_FORMAT_R8_UNORM, top->width, top->height, 1, 1)))
					return "out of memory";
				const auto* grey = converted.GetImage(0, 0, 0);
				for (std::size_t y = 0; y < top->height; ++y)
					std::memcpy(grey->pixels + y * grey->rowPitch, top->pixels + y * top->rowPitch, top->width);
				out = grey;
			} else if (DirectX::IsCompressed(top->format)) {
				if (FAILED(DirectX::Decompress(*top, DXGI_FORMAT_R8G8B8A8_UNORM, converted)))
					return "decompression failed";
				out = converted.GetImage(0, 0, 0);
			} else if (top->format != DXGI_FORMAT_R8G8B8A8_UNORM && top->format != DXGI_FORMAT_B8G8R8A8_UNORM) {
				if (FAILED(DirectX::Convert(*top, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)))
					return fmt::format("format {} not converted", static_cast<int>(top->format));
				out = converted.GetImage(0, 0, 0);
			}
			if (FAILED(DirectX::SaveToWICFile(*out, DirectX::WIC_FLAGS_FORCE_SRGB, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), a_path.c_str())))
				return "the PNG could not be written";
			a_bytes += bytes;
			return {};
		}

		constexpr std::string_view kReadme = R"(The UI trace: what became of every menu and HUD draw over a few presents (native modes only)

The capture recorded the UI replays of its first presents. Each table names the present (0, 1, ...), the UI stream
(stream sequence), the display (one more per BeginDisplay), the segment (a run of draws onto one target; the display
texture indices start again in each) and the stream command the replay was at.

Files
- summary.txt: totals, left-out and refused reasons, unresolved textures, the device's support of the formats GFx uses
  (A8_UNORM is the glyph caches' format; "stored as" another with a swizzle means the device lacks it), and the census
  since start.
- streams.csv: each stream replayed: its commands, draw commands, texture names, the uploads applied before it and the
  upload sequences (an upload belongs to the stream open when GFx made it, or the next).
- displays.csv: each display: its target, depth, viewport, the buffer size GFx laid it out for, or why it was refused.
- draws.csv: every draw the replay turned into a graph draw ("drawn"), and every one it left out with the reason. State:
  vertex and pixel kind (Scaleform/FillVS.hlsl VS_KIND, FillPS.hlsl PS_KIND), blend (1 normal ... 7 no colour write: masks),
  stencil mode and reference, the display texture index per stage (scratchN: a GFx render target drawn into scratch image N).
- textures.csv: per segment, each display texture: the GFx texture (gtexture, cs_serial: its line in resources.csv), what
  the stream named (format, size, view), its uploads (updates: glyph cache rectangles; last_upload_stream against the
  stream: 1 in upload_after_stream means its last write belongs to a later stream; pending_uploads: queued, not applied),
  how the commit read it (read: tracked, promoted, engine target, untracked) with its descriptor index or the resolve
  failure (untracked is normal for a texture made with its data and never written since: it is read by its own index), and what native mode knows of the D3D11 texture behind it (native=0: native mode did not make it, a texture of
  another device; ownership 0 host-made, 1 tracked, 2 exempt; stored/view format and swizzle as the backend sees them).
- segments.csv: each segment: draws, textures, the surface it drew onto, whether the graph drew it or why not (lagged=1
  is schedule lag, drawn a later frame), and draws whose pipeline had no draw signature.
- resources.csv: every live CS UI texture (GFx's textures are CS objects in native mode): how it was made, why its last
  init failed, size, format, usage, references, uploads, and native mode's facts.
- textures/: PNGs of the textures the traced draws read, top level only (A8 written as grey from its alpha). Named
  <cs_serial>-<width>x<height>-f<format>.png; dumps.csv lists every candidate and why one was not written.

Tracing a missing element or a white box
1. Find the menu's draws in draws.csv (the present with the menu on screen; the largest stream).
2. A "left out" row gives the reason: the draw never reached the GPU.
3. A drawn row: look up its texture index in textures.csv for the same present, stream, display and segment.
   - resolve_failure or no binding: the segment was refused (segments.csv) and nothing of it drew.
   - native=0 or tripwire_wraps=1: the texture is not native mode's (a plain object, or a handle wrapping another device's
     texture), so the graph reads nothing.
   - pending_uploads > 0 or upload_after_stream=1 on a glyph cache (format 65, A8_UNORM, updates > 0): its glyphs were
     not written when the draw read it. Open its PNG: missing glyphs are empty or the 0x40 fill (dark grey).
   - format 65 with a native_swizzle other than 0 and white boxes: the alpha-only format is stored as R8 on this device;
     check that the view's swizzle gives alpha from red. native_swizzle is a byte per channel, a in the top byte, in
     VkComponentSwizzle numbers (0 identity, 1 zero, 2 one, 3 r, 4 g, 5 b, 6 a): 0x03010101 is (0, 0, 0, r). The summary's
     "view swizzle" is D3D12's shader component mapping (3 bits per channel from bit 0, 4 = zero, 5 = one, 0-3 = r-a, bit
     12 set): 0x1124 is (0, 0, 0, r).
4. segments.csv: a refused segment drops all its draws; "a surface made again" and "pipeline still building" are lag.
5. White = a texture read as opaque white or a solid fill: check pixel_kind (1 is a solid colour) and blend.
)";
	}

	void Begin(std::uint32_t a_presents)
	{
		if (!Native::Active() || a_presents == 0)
			return;
		std::scoped_lock lock(g_mutex);
		ResetRecording();
		auto& rec = Rec();
		rec.presentsLeft = a_presents;
		rec.streams = "present,stream,commands,draw_commands,texture_commands,targets,uploads_applied_now,upload_sequence_now,applied_through\n";
		rec.displays = "present,stream,display,command,result,target,target_format,depth,depth_format,viewport_x,viewport_y,viewport_w,viewport_h,layout_w,layout_h,video_mode\n";
		rec.draws = "present,stream,display,segment,command,op,result,reason,vertex_kind,pixel_kind,blend,stencil,stencil_ref,filter,lines,no_colour,vertices,tex0,sampler0,tex1,sampler1\n";
		rec.textureRows = kTextureHeader;
		rec.segments = "present,stream,display,segment,draws,left_out,textures,target,scratch,surface,result,reason,lagged,no_signature_draws\n";
		Detail::on.store(true, std::memory_order_relaxed);
	}

	bool OnPresent()
	{
		if (!On())
			return false;
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		++rec.present;
		if (--rec.presentsLeft > 0)
			return false;
		Detail::on.store(false, std::memory_order_relaxed);
		FlushTextures(rec);
		rec.finished = true;
		return true;
	}

	bool Finished()
	{
		std::scoped_lock lock(g_mutex);
		return Rec().finished;
	}

	void Cancel()
	{
		Detail::on.store(false, std::memory_order_relaxed);
		std::scoped_lock lock(g_mutex);
		ResetRecording();
	}

	void Stream(const UiStream& a_stream, std::size_t a_applied)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		rec.stream = a_stream.sequence;
		std::size_t draws = 0, textures = 0;
		for (const auto& command : a_stream.commands) {
			switch (command.op) {
			case UiOp::DrawIndexedTriList:
			case UiOp::DrawLineStrip:
			case UiOp::DrawBitmaps:
			case UiOp::DrawBlurRect:
			case UiOp::DrawColorMatrixRect:
				++draws;
				break;
			case UiOp::Texture:
				++textures;
				break;
			default:
				break;
			}
		}
		rec.streams += fmt::format("{},{},{},{},{},{},{},{},{}\n", rec.present, a_stream.sequence, a_stream.commands.size(), draws, textures, a_stream.targets.size(),
			a_applied, UiResources::UploadSequence(), UiResources::AppliedSequence());
	}

	void At(std::size_t a_index, UiOp a_op)
	{
		auto& rec = Rec();
		rec.command = a_index;
		rec.op = a_op;
	}

	void BeginDisplay(const Display& a_display, bool a_videoMode)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		++rec.display;
		D3D11_TEXTURE2D_DESC target{};
		if (a_display.target)
			a_display.target->GetDesc(&target);
		rec.displays += fmt::format("{},{},{},{},captured,{:#x} {}x{},{},{:#x},{},{},{},{},{},{},{},{}\n", rec.present, rec.stream, rec.display, rec.command,
			reinterpret_cast<std::uintptr_t>(a_display.target), target.Width, target.Height, static_cast<int>(a_display.targetFormat),
			reinterpret_cast<std::uintptr_t>(a_display.depth), static_cast<int>(a_display.depthFormat), a_display.viewport[0], a_display.viewport[1], a_display.viewport[2],
			a_display.viewport[3], a_display.layout[0], a_display.layout[1], a_videoMode ? 1 : 0);
	}

	void RefusedDisplay(const char* a_reason)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		++rec.display;
		++rec.displaysRefused;
		++rec.displayReasons[a_reason];
		rec.displays += fmt::format("{},{},{},{},{},,,,,,,,,,,\n", rec.present, rec.stream, rec.display, rec.command, Csv(fmt::format("refused: {}", a_reason)));
	}

	void Texture(std::int32_t a_index, const RE::GTexture* a_key, const TextureInfo& a_info)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		rec.textures.push_back({ .index = a_index, .key = a_key, .info = a_info });
		auto& viewed = rec.viewed[a_info.view.get()];
		if (!viewed.view) {
			viewed.view = a_info.view;
			viewed.key = a_key;
			viewed.info = a_info;
		}
	}

	void Draw(const Command& a_command)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		++rec.drawn;
		++rec.segmentDraws;
		if (rec.drawRows >= kMaxDraws) {
			++rec.drawsDropped;
			return;
		}
		++rec.drawRows;
		if (a_command.kind == Command::Kind::ClearStencil) {
			rec.draws += fmt::format("{},{},{},{},{},{},stencil clear,,,,,,,,,,,,,,\n", rec.present, rec.stream, rec.display, rec.segment, rec.command, OpName(rec.op));
			return;
		}
		const auto& s = a_command.state;
		for (const auto texture : a_command.textures)
			if (texture >= 0)
				for (auto& row : rec.textures)
					if (row.index == texture)
						if (auto found = rec.viewed.find(row.info.view.get()); found != rec.viewed.end())
							++found->second.draws;
		rec.draws += fmt::format("{},{},{},{},{},{},drawn,,{},{},{},{},{},{},{},{},{},{},{},{},{}\n", rec.present, rec.stream, rec.display, rec.segment, rec.command,
			OpName(rec.op), s.vertexKind, s.pixelKind, s.blend, StencilName(s.stencil), a_command.stencilRef, s.filter, s.lines, a_command.noColour ? 1 : 0,
			a_command.vertexCount, TextureSlot(a_command.textures[0]), a_command.samplers[0], TextureSlot(a_command.textures[1]), a_command.samplers[1]);
	}

	void LeftOut(const char* a_reason)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		++rec.leftOut;
		++rec.segmentLeftOut;
		++rec.leftOutReasons[a_reason];
		if (rec.drawRows >= kMaxDraws) {
			++rec.drawsDropped;
			return;
		}
		++rec.drawRows;
		rec.draws += fmt::format("{},{},{},{},{},{},left out,{},,,,,,,,,,,,,\n", rec.present, rec.stream, rec.display, rec.segment, rec.command, OpName(rec.op), Csv(a_reason));
	}

	void Surface(const char* a_name, std::int32_t a_scratch, std::uint32_t a_colourFormat, std::uint32_t a_depthFormat, std::uint32_t a_width, std::uint32_t a_height,
		bool a_masks)
	{
		std::scoped_lock lock(g_mutex);
		Rec().surface = fmt::format("{} {}x{} colour {} depth {}{}", a_scratch >= 0 ? fmt::format("scratch {}", a_scratch) : std::string(a_name), a_width, a_height,
			a_colourFormat, a_depthFormat, a_masks ? " (mask pass)" : "");
	}

	void Resolved(std::size_t a_index, const char* a_read, std::uint32_t a_binding, std::string a_failure)
	{
		std::scoped_lock lock(g_mutex);
		for (auto& row : Rec().textures)
			if (row.index == static_cast<std::int32_t>(a_index)) {
				row.resolvedSeen = true;
				row.read = a_read;
				row.binding = a_binding;
				row.failure = std::move(a_failure);
			}
	}

	void NoProgram(std::size_t a_command)
	{
		std::scoped_lock lock(g_mutex);
		Rec().noProgram.push_back(a_command);
	}

	void Segment(const Display& a_display, bool a_drawn, const char* a_reason, bool a_lagged)
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		if (a_drawn)
			++rec.segmentsDrawn;
		else {
			++rec.segmentsRefused;
			if (a_lagged)
				++rec.segmentsLagged;
			++rec.refusedReasons[a_reason ? a_reason : "?"];
		}
		std::string noProgram;
		for (const auto command : rec.noProgram)
			noProgram += (noProgram.empty() ? "" : " ") + std::to_string(command);
		rec.segments += fmt::format("{},{},{},{},{},{},{},{:#x},{},{},{},{},{},{}\n", rec.present, rec.stream, rec.display, rec.segment, rec.segmentDraws,
			rec.segmentLeftOut, a_display.textures.size(), reinterpret_cast<std::uintptr_t>(a_display.target), a_display.scratch, Csv(rec.surface),
			a_drawn ? "drawn" : "refused", Csv(a_reason ? a_reason : ""), a_lagged ? 1 : 0, Csv(noProgram));
		if (!a_drawn)
			for (const auto& row : rec.textures)
				if (auto found = rec.viewed.find(row.info.view.get()); found != rec.viewed.end())
					found->second.unresolved = true;
		FlushTextures(rec);
		rec.noProgram.clear();
		rec.surface.clear();
		rec.segmentDraws = rec.segmentLeftOut = 0;
	}

	void NewSegment()
	{
		std::scoped_lock lock(g_mutex);
		auto& rec = Rec();
		// Textures named in a segment that never reached Segment (nothing to draw) are written as such.
		FlushTextures(rec);
		rec.noProgram.clear();
		rec.surface.clear();
		rec.segmentDraws = rec.segmentLeftOut = 0;
		++rec.segment;
	}

	std::vector<std::pair<std::string, std::string>> Write(const std::filesystem::path& a_dir)
	{
		std::vector<std::pair<std::string, std::string>> notes;
		Recording rec;
		{
			std::scoped_lock lock(g_mutex);
			Detail::on.store(false, std::memory_order_relaxed);
			FlushTextures(Rec());
			rec = std::move(Rec());
			ResetRecording();
		}
		// WIC writes the PNGs and needs COM on this thread. Already initialised in another mode is fine too.
		const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		std::error_code error;
		std::filesystem::create_directories(a_dir / "textures", error);
		const auto write = [&](std::string_view a_name, std::string_view a_text) {
			const bool written = Util::FileHelpers::WriteFileAtomically(a_dir / a_name, a_text, "DCLF capture");
			notes.emplace_back(fmt::format("ui/{}", a_name), written ? "ok" : "failed: could not write the file");
		};
		write("README.txt", kReadme);
		write("streams.csv", rec.streams);
		write("displays.csv", rec.displays);
		write("draws.csv", rec.draws);
		write("textures.csv", rec.textureRows);
		write("segments.csv", rec.segments);
		write("resources.csv", UiResources::CensusCsv());

		// The dumps: glyph caches (A8) first, then textures with unresolved reads, then by draws.
		std::vector<Viewed*> order;
		for (auto& [view, viewed] : rec.viewed)
			if (viewed.view)
				order.push_back(&viewed);
		std::ranges::sort(order, [](const Viewed* a, const Viewed* b) {
			const bool glyphA = a->info.format == DXGI_FORMAT_A8_UNORM, glyphB = b->info.format == DXGI_FORMAT_A8_UNORM;
			if (glyphA != glyphB)
				return glyphA;
			if (a->unresolved != b->unresolved)
				return a->unresolved;
			return a->draws > b->draws;
		});
		std::string dumps = "file,gtexture,cs_serial,format,width,height,draws,unresolved,result\n";
		std::uint64_t bytes = 0;
		std::size_t written = 0;
		const bool owner = FrameAnchors::IsRenderOwner();
		for (const auto* viewed : order) {
			UiResources::TextureState state{};
			const bool live = UiResources::ReadTextureState(viewed->key, state);
			const auto name = fmt::format("{}-{}x{}-f{}.png", live ? state.serial : 0, viewed->info.width, viewed->info.height, viewed->info.format);
			std::string result;
			if (!owner)
				result = "skipped: not on the render owner";
			else if (written >= kMaxDumps)
				result = fmt::format("skipped: past {} dumps", kMaxDumps);
			else {
				winrt::com_ptr<ID3D11Resource> resource;
				viewed->view->GetResource(resource.put());
				const auto texture = resource.try_as<ID3D11Texture2D>();
				result = texture ? DumpTexture(texture.get(), a_dir / "textures" / name, bytes) : "not a 2D texture";
				if (result.empty()) {
					result = "ok";
					++written;
				}
			}
			dumps += fmt::format("{},{:#x},{},{},{},{},{},{},{}\n", name, reinterpret_cast<std::uintptr_t>(viewed->key), live ? state.serial : 0, viewed->info.format,
				viewed->info.width, viewed->info.height, viewed->draws, viewed->unresolved ? 1 : 0, Csv(result));
		}
		write("textures/dumps.csv", dumps);

		const auto reasons = [](const std::map<std::string, std::uint64_t>& a_map) {
			std::string out;
			for (const auto& [reason, count] : a_map)
				out += fmt::format("  {} x {}\n", count, reason);
			return out.empty() ? std::string("  none\n") : out;
		};
		std::string summary = fmt::format("UI trace over {} presents{}\n\n", rec.present, rec.finished ? "" : " (the window ended first)");
		summary += fmt::format("draws: {} drawn, {} left out; {} rows past the cap not kept\n", rec.drawn, rec.leftOut, rec.drawsDropped);
		summary += "left out, by reason:\n" + reasons(rec.leftOutReasons);
		summary += fmt::format("displays refused at BeginDisplay: {}\n", rec.displaysRefused) + reasons(rec.displayReasons);
		summary += fmt::format("segments: {} drawn, {} refused ({} of them schedule lag)\n", rec.segmentsDrawn, rec.segmentsRefused, rec.segmentsLagged);
		summary += "refused, by reason:\n" + reasons(rec.refusedReasons);
		summary += fmt::format("display textures without a binding at the commit: {}\n", rec.unresolved) + reasons(rec.unresolvedReasons);
		summary += fmt::format("texture dumps: {} written of {} textures read ({} KiB)\n\n", written, order.size(), bytes / 1024);
		summary += "the device's format support (rhi::FormatSupport):\n" + FormatSupportLines() + '\n';
		summary += "since start:\n" + DescribeCensus() + '\n';
		write("summary.txt", summary);
		if (SUCCEEDED(com))
			CoUninitialize();
		return notes;
	}
}
