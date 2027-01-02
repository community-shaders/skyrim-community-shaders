#include "EnginePorts/Scaleform/Scaleform.h"

#include "Snapshot/EngineReads.h"

#include "EnginePorts/Scaleform/Display.h"
#include "EnginePorts/Scaleform/GRendererLayout.h"
#include "EnginePorts/Scaleform/Passes.h"
#include "EnginePorts/Scaleform/UiResources.h"
#include "EnginePorts/Scaleform/UiStream.h"
#include "EnginePorts/Scaleform/UiTrace.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "EnginePorts/Scaleform/Translation.h"

namespace RenderGraph::Engine::Scaleform::Translation
{
	Counters& Count()
	{
		static Counters s_counters;
		return s_counters;
	}

	Capture& Current()
	{
		static Capture s_capture;
		return s_capture;
	}

	bool Capturing()
	{
		return Current().active && FrameAnchors::IsRenderOwner();
	}

	std::uint32_t IndexSize(std::uint32_t a_dxgiFormat)
	{
		return a_dxgiFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
	}

	namespace
	{
		void NoteLost(const char* a_reason)
		{
			auto& counters = Count();
			std::scoped_lock lock(counters.mutex);
			if (counters.reasons[a_reason]++ == 0)
				logger::warn("[ORG] Scaleform: not drawn on the graph: {}", a_reason);
		}

		/** @brief Starts a new segment. The texgen rows carry over, as in D3D11. */
		void ClearSegment()
		{
			auto& capture = Current();
			capture.arrays.clear();
			capture.vertexArray = capture.indexArray = -1;
			capture.display.ResetCommands();
			capture.textureIndex.clear();
			if (UiTrace::On())
				UiTrace::NewSegment();
		}

		void NoteLeftOut(const char* a_reason)
		{
			++Current().leftOut;
			NoteLost(a_reason);
			if (UiTrace::On())
				UiTrace::LeftOut(a_reason);
		}

		/** @brief Fatal in development builds. */
		void NoteRefused(const char* a_reason)
		{
			Frame::Driver::NoteTapError(Frame::Driver::TapError::Refused, Frame::SegmentId::Count, fmt::format("a Scaleform display: {}", a_reason));
		}

		/** @brief Counts a whole display that is not drawn. */
		void RefuseDisplay(const char* a_lost, const char* a_reason)
		{
			NoteLost(a_lost);
			Count().lost.fetch_add(1, std::memory_order_relaxed);
			NoteRefused(a_reason);
			if (UiTrace::On())
				UiTrace::BeginDisplay(a_reason);
		}
	}

	void Flush()
	{
		auto& capture = Current();
		if (capture.display.commands.empty() && !capture.display.clearTarget)
			return;
		const std::uint32_t scratchBit = capture.display.scratch >= 0 ? 1u << capture.display.scratch : 0u;
		// The segment that was to clear the image may have been left out.
		if (scratchBit & ~capture.scratchFilled)
			capture.display.clearTarget = true;
		const char* reason = nullptr;
		bool lagged = false;
		const bool drawn = Passes::Submit(capture.display, reason, lagged);
		if (UiTrace::On())
			UiTrace::Segment(drawn ? nullptr : (reason ? reason : "the graph did not draw a segment"));
		if (lagged)
			Count().heldBack.fetch_add(1, std::memory_order_relaxed);
		if (drawn) {
			capture.scratchFilled |= scratchBit;
			if (reason)
				NoteLeftOut(reason);
			auto& counters = Count();
			counters.segments.fetch_add(1, std::memory_order_relaxed);
			if (capture.display.scratch >= 0)
				counters.scratchSegments.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		reason = reason ? reason : "the graph did not draw a segment";
		NoteLeftOut(reason);
		if (!lagged)
			NoteRefused(reason);
	}

	namespace
	{
		std::uint8_t BlendState()
		{
			const auto& capture = Current();
			return capture.inMask ? 7 : kBlendStates[capture.blendMode > 14 ? 0 : capture.blendMode];
		}

		bool Multiply()
		{
			const auto mode = Current().blendMode;
			return mode == kBlendMultiply || mode == kBlendDarken;
		}

		/** @brief ApplyColor's constant as RGBA floats. Multiply and Darken move towards white by alpha. */
		void ColorConstant(std::uint32_t a_color, float (&a_out)[4])
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(&a_color);
			a_out[3] = static_cast<float>(bytes[3]) * kByteToUnit;
			a_out[0] = static_cast<float>(bytes[2]) * kByteToUnit;
			a_out[1] = static_cast<float>(bytes[1]) * kByteToUnit;
			a_out[2] = static_cast<float>(bytes[0]) * kByteToUnit;
			if (Multiply())
				for (int i = 0; i < 3; ++i)
					a_out[i] = (a_out[i] - 1.0f) * a_out[3] + 1.0f;
		}

		void CxformConstants(const float (&a_cxform)[8], DrawRecord& a_record)
		{
			for (int i = 0; i < 4; ++i) {
				a_record.cxmul[i] = a_cxform[i * 2];
				a_record.cxadd[i] = static_cast<float>(a_cxform[i * 2 + 1]) * kByteToUnit;
			}
		}

		/** @brief ApplyMatrix in 2D, computed as GMatrix2D's Prepend does. */
		void MatrixConstants(const float (&a_matrix)[6], float (&a_mvp)[4][4])
		{
			const float* a = Current().viewMatrix;
			const float* b = a_matrix;
			const float m0 = a[0] * b[0] + a[1] * b[3];
			const float m3 = a[3] * b[0] + a[4] * b[3];
			const float m1 = a[1] * b[4] + a[0] * b[1];
			const float m4 = a[4] * b[4] + a[3] * b[1];
			const float m2 = a[1] * b[5] + a[0] * b[2] + a[2];
			const float m5 = a[4] * b[5] + a[3] * b[2] + a[5];
			const float rows[4][4] = { { m0, m1, 0.0f, m2 }, { m3, m4, 0.0f, m5 }, { 0.0f, 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } };
			std::memcpy(a_mvp, rows, sizeof(rows));
		}

		/** @brief A texture's info, from the UI stream's texture table. */
		TextureInfo InfoOf(const RendererState& a_state, const RE::GTexture* a_texture)
		{
			if (!a_texture)
				return {};
			if (const auto found = a_state.textures->find(a_texture); found != a_state.textures->end())
				return a_state.stream->textures[found->second];
			NoteLost("a texture the UI stream did not name");
			return {};
		}

		const Capture::Redirect* FindRedirect(const RE::GTexture* a_texture)
		{
			for (const auto& redirect : Current().redirects)
				if (redirect.texture == a_texture)
					return &redirect;
			return nullptr;
		}

		/** @brief The display's index for a view, and whether that is new. */
		std::pair<std::int32_t, bool> AddTexture(ID3D11ShaderResourceView* a_view)
		{
			auto& capture = Current();
			const auto [found, added] = capture.textureIndex.try_emplace(a_view, static_cast<std::int32_t>(capture.display.textures.size()));
			if (added) {
				a_view->AddRef();
				capture.display.textures.push_back(a_view);
			}
			return { found->second, added };
		}

		/** @brief The display's index for a texture, or for its scratch image. kNoTexture leaves the draw out. */
		std::int32_t TextureIndex(const RendererState& a_state, RE::GTexture* a_texture)
		{
			auto& capture = Current();
			if (const auto* redirect = FindRedirect(a_texture)) {
				if (!(capture.scratchFilled >> redirect->scratch & 1u)) {
					NoteLeftOut("a draw of a GFx render target whose contents were not drawn");
					return kNoTexture;
				}
				return ScratchTexture(redirect->scratch);
			}
			const TextureInfo info = InfoOf(a_state, a_texture);
			auto* raw = info.view.get();
			if (!raw) {
				NoteLeftOut("a draw of a texture without a view the graph can read");
				return kNoTexture;
			}
			const auto [index, added] = AddTexture(raw);
			if (added && UiTrace::On())
				UiTrace::Texture(index, info);
			return index;
		}

		/** @brief ApplyFillTexture for one stage. False when the graph can't read the texture. */
		bool BindTexture(const RendererState& a_state, const FillTexture& a_fill, std::uint32_t a_stage, Command& a_command)
		{
			const auto index = TextureIndex(a_state, a_fill.texture);
			if (index == kNoTexture)
				return false;
			a_command.textures[a_stage] = index;
			a_command.samplers[a_stage] = static_cast<std::uint8_t>((a_fill.wrapMode * 2 + a_fill.sampleMode) & 3);
			const auto* redirect = FindRedirect(a_fill.texture);
			const float scaleU = redirect ? redirect->scaleU : 1.0f;
			const float scaleV = redirect ? redirect->scaleV : 1.0f;
			auto& texgen = Current().texgen;
			texgen[a_stage * 2][0] = a_fill.matrix[0] * scaleU;
			texgen[a_stage * 2][1] = a_fill.matrix[1] * scaleU;
			texgen[a_stage * 2][3] = a_fill.matrix[2] * scaleU;
			texgen[a_stage * 2 + 1][0] = a_fill.matrix[3] * scaleV;
			texgen[a_stage * 2 + 1][1] = a_fill.matrix[4] * scaleV;
			texgen[a_stage * 2 + 1][3] = a_fill.matrix[5] * scaleV;
			return true;
		}

		/** @brief A two-texture gouraud fill without its second texture keeps what stage 1 held last, or uses stage 0's. */
		bool BindStaleSecond(const RendererState& a_state, Command& a_command)
		{
			const auto& bound = Current().boundFill;
			RE::GTexture* texture = bound.textures[1];
			std::uint8_t sampler = bound.samplers[1];
			if (!texture) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::info("[ORG] Scaleform: a two-texture gouraud fill without its second texture, before any second texture of its display; stage 0's is read there");
				a_command.textures[1] = a_command.textures[0];
				a_command.samplers[1] = a_command.samplers[0];
				return true;
			}
			const auto index = TextureIndex(a_state, texture);
			if (index == kNoTexture)
				return false;
			a_command.textures[1] = index;
			a_command.samplers[1] = sampler;
			return true;
		}

		void NoteBoundFill(const FillStyle& a_fill, const Command& a_command, const DrawRecord& a_record)
		{
			auto& bound = Current().boundFill;
			bound.pixelKind = a_command.state.pixelKind;
			bound.nullShader = a_command.noColour;
			for (std::uint32_t stage = 0; stage < 2; ++stage) {
				// A stage read from the stale binding keeps that binding.
				if (a_command.textures[stage] != kNoTexture && !a_fill.textures[stage].texture)
					continue;
				bound.textures[stage] = a_command.textures[stage] != kNoTexture ? a_fill.textures[stage].texture : nullptr;
				bound.samplers[stage] = a_command.samplers[stage];
			}
			std::memcpy(bound.cxmul, a_record.cxmul, sizeof(bound.cxmul));
			std::memcpy(bound.cxadd, a_record.cxadd, sizeof(bound.cxadd));
		}

		/** @brief A fill-off draw reuses the pixel stage this display last bound. False when there is none. */
		bool ReuseBoundFill(const RendererState& a_state, Command& a_command, DrawRecord& a_record)
		{
			const auto bound = Current().boundFill;
			if (bound.pixelKind == 0) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::warn("[ORG] Scaleform: a draw with the fill off before any fill of its display; it draws nothing");
				return false;
			}
			a_command.state.pixelKind = bound.pixelKind;
			a_command.noColour = bound.nullShader;
			for (std::uint32_t stage = 0; stage < 2; ++stage) {
				if (!bound.textures[stage])
					continue;
				const auto index = TextureIndex(a_state, bound.textures[stage]);
				if (index == kNoTexture)
					return false;
				a_command.textures[stage] = index;
				a_command.samplers[stage] = bound.samplers[stage];
			}
			std::memcpy(a_record.cxmul, bound.cxmul, sizeof(a_record.cxmul));
			std::memcpy(a_record.cxadd, bound.cxadd, sizeof(a_record.cxadd));
			return true;
		}

		/** @brief ApplyFillStyle. False when nothing is drawn. */
		bool ApplyFill(const RendererState& a_state, const FillStyle& a_fill, std::int32_t a_vertexFormat, Command& a_command, DrawRecord& a_record)
		{
			switch (a_fill.mode) {
			case 1:
				a_command.state.pixelKind = 1;
				ColorConstant(a_fill.color, a_record.cxmul);
				break;
			case 2:
				if (!a_fill.textures[0].texture) {
					// ApplyFillStyle binds a null pixel shader here, so only the draw's stencil applies.
					a_command.state.pixelKind = 1;
					a_command.noColour = true;
					break;
				}
				if (!BindTexture(a_state, a_fill.textures[0], 0, a_command))
					return false;
				a_command.state.pixelKind = Multiply() ? 3 : 2;
				CxformConstants(a_fill.cxform, a_record);
				break;
			case 3:
				{
					std::uint8_t kind = a_vertexFormat == Layout::kVertexXY16iC32 ? 12 : 11;
					if (a_fill.textures[0].texture) {
						if (!BindTexture(a_state, a_fill.textures[0], 0, a_command))
							return false;
						if (static_cast<std::uint32_t>(a_fill.gouraudType) - 1u < 2u) {
							kind = 13;
						} else {
							kind = 14;
							if (a_fill.textures[1].texture) {
								if (!BindTexture(a_state, a_fill.textures[1], 1, a_command))
									return false;
							} else if (!BindStaleSecond(a_state, a_command)) {
								return false;
							}
						}
					}
					a_command.state.pixelKind = Multiply() ? kind + 4 : kind;
					CxformConstants(a_fill.cxform, a_record);
					break;
				}
			default:
				return ReuseBoundFill(a_state, a_command, a_record);
			}
			NoteBoundFill(a_fill, a_command, a_record);
			return true;
		}

		/** @brief Notes the vertex shader and picks its 3D twin, the renderer's index + 6, for a 3D draw. */
		void FinishVertexKind(const RendererState& a_state, Command& a_command)
		{
			Current().boundVertexKind = a_command.state.vertexKind;
			if (a_state.world3D)
				a_command.state.vertexKind = static_cast<std::uint8_t>(a_command.state.vertexKind + 6);
		}

		/** @brief ApplyMatrix (SE 82817, AE 84940). */
		void DrawMatrix(RendererState& a_state, const float* a_matrix, float (&a_mvp)[4][4])
		{
			const auto& matrix = *reinterpret_cast<const float (*)[6]>(a_matrix);
			if (!a_state.world3D) {
				MatrixConstants(matrix, a_mvp);
				return;
			}
			Count().draws3D.fetch_add(1, std::memory_order_relaxed);
			ApplyMatrix3D(a_state, matrix, a_mvp);
		}

		/** @brief Copies the array into the segment's staging bytes at its first draw, and returns its offset. */
		std::uint32_t StageArray(std::int32_t& a_use, const void* a_source, std::int32_t a_count, std::uint32_t a_elementSize)
		{
			auto& capture = Current();
			if (a_use < 0 || capture.arrays[a_use].source != a_source || capture.arrays[a_use].count != a_count || capture.arrays[a_use].elementSize != a_elementSize) {
				// GFx set another array since the last draw.
				a_use = static_cast<std::int32_t>(capture.arrays.size());
				capture.arrays.push_back({ a_source, a_count, a_elementSize, kNoOffset });
			}
			auto& use = capture.arrays[a_use];
			if (use.staging == kNoOffset)
				use.staging = capture.display.Append(a_source, static_cast<std::size_t>(std::max(a_count, 0)) * a_elementSize, 4);
			return use.staging;
		}

		std::uint32_t StageVertices(const RendererState& a_state)
		{
			return StageArray(Current().vertexArray, a_state.vertexData, a_state.vertexCount, a_state.vertexStride);
		}

		std::uint32_t StageIndices(const RendererState& a_state)
		{
			return StageArray(Current().indexArray, a_state.indexData, a_state.indexCount, IndexSize(a_state.indexFormat));
		}

		void PushCommand(const Command& a_command)
		{
			Current().display.commands.push_back(a_command);
			if (UiTrace::On())
				UiTrace::Draw(a_command);
		}

		void Emit(Command& a_command, DrawRecord& a_record)
		{
			auto& capture = Current();
			a_command.kind = Command::Kind::Draw;
			a_command.state.blend = a_command.noColour ? 7 : BlendState();
			a_command.state.stencil = capture.stencil;
			a_command.stencilRef = capture.stencilRef;
			std::memcpy(a_record.texgen, capture.texgen, sizeof(a_record.texgen));
			a_command.record = capture.display.Append(&a_record, sizeof(a_record), 16);
			PushCommand(a_command);
		}

		/** @brief BeginDisplay's viewport clipped to the buffer, and the matrix mapping it to clip space, times the user matrix. */
		void ComputeView(const RendererState& a_state, const Viewport& a_viewport, float a_x0, float a_x1, float a_y0, float a_y1)
		{
			auto& capture = Current();
			float dx = a_x1 - a_x0;
			float dy = a_y1 - a_y0;
			if (dx < 1.0f)
				dx = 1.0f;
			if (dy < 1.0f)
				dy = 1.0f;
			std::int32_t vx = a_viewport.left, vw = a_viewport.width;
			float fx0 = a_x0, fx1 = a_x1;
			if (a_viewport.left < 0) {
				vw = a_viewport.left + a_viewport.width;
				vx = 0;
				if (a_viewport.width <= -a_viewport.left)
					vw = 0;
				fx0 = a_x0 - (static_cast<float>(a_viewport.left) * dx) / static_cast<float>(a_viewport.width);
			}
			if (a_viewport.bufferWidth < a_viewport.width + a_viewport.left) {
				vw = a_viewport.bufferWidth - vx;
				fx1 = (static_cast<float>(a_viewport.bufferWidth - a_viewport.left) * dx) / static_cast<float>(a_viewport.width) + a_x0;
			}
			std::int32_t vy = a_viewport.top, vh = a_viewport.height;
			float fy0 = a_y0, fy1 = a_y1;
			if (a_viewport.top < 0) {
				vh = a_viewport.top + a_viewport.height;
				vy = 0;
				if (a_viewport.height <= -a_viewport.top)
					vh = 0;
				fy0 = a_y0 - (static_cast<float>(a_viewport.top) * dy) / static_cast<float>(a_viewport.height);
			}
			if (a_viewport.bufferHeight < a_viewport.height + a_viewport.top) {
				vh = a_viewport.bufferHeight - vy;
				fy1 = (static_cast<float>(a_viewport.bufferHeight - a_viewport.top) * dy) / static_cast<float>(a_viewport.height) + a_y0;
			}
			float fw = fx1 - fx0;
			float fh = fy1 - fy0;
			float x = static_cast<float>(vx), y = static_cast<float>(vy), w = static_cast<float>(vw), h = static_cast<float>(vh);
			if (a_viewport.flags & kViewportScissor) {
				const std::int32_t sx = std::max(a_viewport.scissorLeft, vx);
				const std::int32_t sy = std::max(a_viewport.scissorTop, vy);
				std::int32_t sw = a_viewport.scissorWidth + (a_viewport.scissorLeft - sx);
				std::int32_t sh = a_viewport.scissorHeight + (a_viewport.scissorTop - sy);
				if (vw + vx < sw + sx)
					sw = (vw - sx) + vx;
				if (vh + vy < sh + sy)
					sh = (vh - sy) + vy;
				w = static_cast<float>(sw);
				h = static_cast<float>(sh);
				fx0 = fx0 + static_cast<float>(sx - vx) * (fw / static_cast<float>(vw));
				fw = (fw / static_cast<float>(vw)) * w;
				fy0 = fy0 + static_cast<float>(sy - vy) * (fh / static_cast<float>(vh));
				fh = (fh / static_cast<float>(vh)) * h;
				x = static_cast<float>(sx);
				y = static_cast<float>(sy);
			}
			capture.display.viewport[0] = x;
			capture.display.viewport[1] = y;
			capture.display.viewport[2] = w;
			capture.display.viewport[3] = h;
			capture.display.layout[0] = static_cast<float>(a_viewport.bufferWidth);
			capture.display.layout[1] = static_cast<float>(a_viewport.bufferHeight);

			float m[6] = { 2.0f / fw, 0.0f, 0.0f, 0.0f, -2.0f / fh, 0.0f };
			m[2] = -1.0f - m[0] * fx0;
			m[5] = 1.0f - m[4] * fy0;
			const auto& u = a_state.userMatrix;
			const float m0 = m[0], m1 = m[1], m2 = m[2];
			auto& out = capture.viewMatrix;
			out[0] = m0 * u[0] + m[3] * u[1];
			out[3] = m[3] * u[4] + m0 * u[3];
			out[1] = m1 * u[0] + m[4] * u[1];
			out[4] = m[4] * u[4] + m1 * u[3];
			out[2] = m2 * u[0] + m[5] * u[1] + u[2];
			out[5] = m[5] * u[4] + m2 * u[3] + u[5];
		}
	}

	bool ReadEngineTargets(DisplayTargets& a_out, bool a_atReplay, RE::RENDER_TARGET a_target)
	{
		auto* renderer = a_atReplay ? CS_ENGINE_READ(Renderer, globals::game::renderer) : CS_ENGINE_READ(Renderer, globals::game::renderer);
		auto* shadow = a_atReplay ? CS_ENGINE_READ(ShadowState, globals::game::shadowState) : CS_ENGINE_READ(ShadowState, globals::game::shadowState);
		if (!renderer || !shadow)
			return false;
		const auto& rss = shadow->GetRuntimeData();
		const auto index = static_cast<std::uint32_t>(a_target != RE::RENDER_TARGET::kNONE ? a_target : rss.renderTargets[0]);
		if (index >= static_cast<std::uint32_t>(RE::RENDER_TARGET::kTOTAL))
			return false;
		auto* rtv = REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[index].RTV);
		if (!rtv)
			return false;
		rtv = Tripwire::Unwrap(rtv);
		winrt::com_ptr<ID3D11Resource> resource;
		rtv->GetResource(resource.put());
		a_out.target = resource.try_as<ID3D11Texture2D>();
		if (!a_out.target)
			return false;
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtv->GetDesc(&rtvDesc);
		a_out.targetFormat = rtvDesc.Format;
		// DrawInterface keeps the depth-stencil the frame left bound, which is kMAIN's. At a replay the shadow state's is another thread's.
		const auto depthIndex = a_atReplay ? static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) : static_cast<std::uint32_t>(rss.depthStencil);
		if (depthIndex < static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL)) {
			const auto& depth = renderer->GetDepthStencilData().depthStencils[depthIndex];
			if (depth.texture) {
				a_out.depth.copy_from(Tripwire::Unwrap(depth.texture));
				D3D11_TEXTURE2D_DESC desc{};
				a_out.depth->GetDesc(&desc);
				a_out.depthFormat = desc.Format;
			}
		}
		return true;
	}

	namespace
	{
		void SetDisplayTargets(Display& a_display, const DisplayTargets& a_targets)
		{
			a_display.target = a_targets.target.get();
			a_display.target->AddRef();
			a_display.targetFormat = a_targets.targetFormat;
			if (a_targets.depth) {
				a_display.depth = a_targets.depth.get();
				a_display.depth->AddRef();
				a_display.depthFormat = a_targets.depthFormat;
			}
		}
	}

	void ClearDisplay()
	{
		auto& capture = Current();
		ClearSegment();
		capture.display.Reset();
		capture.targets.clear();
		capture.redirects.clear();
		capture.pinnedScratch = 0;
		capture.scratchFilled = 0;
	}

	void FinishCapture()
	{
		auto& capture = Current();
		Flush();
		capture.active = false;
		(capture.leftOut == 0 ? Count().graph : Count().mixed).fetch_add(1, std::memory_order_relaxed);
	}

	namespace
	{
		/** @brief A filter draw's two triangles over a_dest (left, top, right, bottom). */
		void FilterQuad(float (&a_vertices)[6][6], const float* a_dest, float a_u0, float a_v0, float a_u1, float a_v1)
		{
			const float corners[4][6] = {
				{ a_dest[0], a_dest[1], 0.0f, 1.0f, a_u0, a_v0 },
				{ a_dest[2], a_dest[1], 0.0f, 1.0f, a_u1, a_v0 },
				{ a_dest[0], a_dest[3], 0.0f, 1.0f, a_u0, a_v1 },
				{ a_dest[2], a_dest[3], 0.0f, 1.0f, a_u1, a_v1 },
			};
			constexpr int kOrder[6] = { 0, 1, 2, 2, 1, 3 };
			for (int i = 0; i < 6; ++i)
				std::memcpy(a_vertices[i], corners[kOrder[i]], sizeof(a_vertices[i]));
		}

		/** @brief Adds a filter draw with FilterPS.hlsl's a_filter, sampled clamped and linear. */
		template <class Record>
		void PushFilter(const Record& a_record, std::uint8_t a_filter, std::uint8_t a_blend, std::int32_t a_texture0, std::int32_t a_texture1 = kNoTexture)
		{
			Command command{};
			command.state = { .vertexKind = 0, .pixelKind = 0, .blend = a_blend, .stencil = Current().stencil, .filter = a_filter };
			command.stencilRef = Current().stencilRef;
			command.textures[0] = a_texture0;
			command.textures[1] = a_texture1;
			command.samplers[0] = command.samplers[1] = 3;
			command.record = Current().display.Append(&a_record, sizeof(a_record), 16);
			command.vertexCount = 6;
			PushCommand(command);
		}

		winrt::com_ptr<ID3D11ShaderResourceView> g_foreignLayer;

		/**
		 * @brief Draws a UI layer over the display's whole viewport with the colour matrix filter at the identity. The layer covers the
		 * screen, so the viewport reads its own part of it.
		 */
		void EmitForeignLayer(ID3D11ShaderResourceView* a_view)
		{
			auto& capture = Current();
			const float layoutWidth = capture.display.layout[0], layoutHeight = capture.display.layout[1];
			if (!a_view || layoutWidth <= 0.0f || layoutHeight <= 0.0f)
				return;
			const float* viewport = capture.display.viewport;
			const float u0 = viewport[0] / layoutWidth, v0 = viewport[1] / layoutHeight;
			const float u1 = (viewport[0] + viewport[2]) / layoutWidth, v1 = (viewport[1] + viewport[3]) / layoutHeight;
			// Clip space directly: the identity matrix, corners at the viewport's edges.
			FilterRecord record{};
			constexpr float kViewport[4] = { -1.0f, 1.0f, 1.0f, -1.0f };
			FilterQuad(record.vertices, kViewport, u0, v0, u1, v1);
			for (int i = 0; i < 4; ++i) {
				record.mvp[i][i] = 1.0f;
				record.cxmul[i][i] = 1.0f;
			}

			// Blend 9: normal, source factor One.
			PushFilter(record, 23, 9, AddTexture(a_view).first);
		}
	}

	void QueueForeignLayer(winrt::com_ptr<ID3D11ShaderResourceView> a_view)
	{
		g_foreignLayer = std::move(a_view);
	}

	void TranslateBeginDisplay(RendererState& a_state, std::uint32_t a_background, const Viewport& a_viewport, float a_x0, float a_x1, float a_y0, float a_y1,
		const DisplayTargets* a_targets)
	{
		auto& capture = Current();
		const auto foreignLayer = std::exchange(g_foreignLayer, nullptr);
		if (capture.active) {
			// A display without EndDisplay: its last segment is drawn now.
			FinishCapture();
			ClearDisplay();
		}
		// The engine's BeginDisplay resets the world matrix whenever a video mode is set.
		if (a_state.videoModeSet)
			a_state.world3D = false;
		if (!Passes::Ready()) {
			RefuseDisplay("a whole display while the graph path is not set up", "the graph path is not set up");
			return;
		}
		if (!a_state.videoModeSet) {
			Count().graph.fetch_add(1, std::memory_order_relaxed);
			if (UiTrace::On())
				UiTrace::BeginDisplay("no video mode set (the engine's renderer draws nothing either)");
			return;
		}

		ClearDisplay();
		if (!a_targets) {
			RefuseDisplay("a whole display with no render target bound", "no render target bound");
			return;
		}
		SetDisplayTargets(capture.display, *a_targets);
		capture.active = true;
		capture.leftOut = 0;

		// The engine's BeginDisplay clears the blend stack but keeps the mode.
		capture.blendStack.clear();
		capture.inMask = false;
		capture.maskLevel = 0;
		capture.stencil = Stencil::Off;
		capture.stencilRef = 0;
		// A fill-off draw reuses only what this display bound, since an older display's textures may be gone.
		capture.boundFill = {};
		capture.boundVertexKind = 1;
		ComputeView(a_state, a_viewport, a_x0, a_x1, a_y0, a_y1);
		if (UiTrace::On())
			UiTrace::BeginDisplay();
		if (foreignLayer)
			EmitForeignLayer(foreignLayer.get());

		// The background is the frame rectangle in its colour, with the identity matrix left set.
		if (reinterpret_cast<const std::uint8_t*>(&a_background)[3] != 0) {
			std::memcpy(a_state.matrix, kIdentityMatrix, sizeof(kIdentityMatrix));
			const std::int16_t x0 = static_cast<std::int16_t>(static_cast<std::int32_t>(a_x0));
			const std::int16_t x1 = static_cast<std::int16_t>(static_cast<std::int32_t>(a_x1));
			const std::int16_t y0 = static_cast<std::int16_t>(static_cast<std::int32_t>(a_y0));
			const std::int16_t y1 = static_cast<std::int16_t>(static_cast<std::int32_t>(a_y1));
			const std::int16_t corners[8] = { x0, y0, x1, y0, x0, y1, x1, y1 };
			const std::uint16_t strip[6] = { 0, 1, 2, 1, 3, 2 };
			DrawRecord record{};
			MatrixConstants(kIdentityMatrix, record.mvp);
			ColorConstant(a_background, record.cxmul);
			record.vertexOffset = capture.display.Append(corners, sizeof(corners), 4);
			record.vertexStride = 4;
			record.indexOffset = capture.display.Append(strip, sizeof(strip), 4);
			record.indexSize = 2;
			Command command{};
			command.state.vertexKind = 1;
			command.state.pixelKind = 1;
			command.vertexCount = 6;
			capture.boundFill.pixelKind = 1;
			std::memcpy(capture.boundFill.cxmul, record.cxmul, sizeof(record.cxmul));
			Emit(command, record);
		}
	}

	void TranslateEndDisplay()
	{
		if (Current().active)
			FinishCapture();
		ClearDisplay();
	}

	namespace
	{
		/** @brief Notes the target draws go to, for ResumeTarget. */
		Capture::TargetFrame CurrentTarget()
		{
			const auto& capture = Current();
			Capture::TargetFrame frame{};
			std::memcpy(frame.viewport, capture.display.viewport, sizeof(frame.viewport));
			std::memcpy(frame.viewMatrix, capture.viewMatrix, sizeof(frame.viewMatrix));
			frame.scratch = capture.display.scratch;
			frame.inMask = capture.inMask;
			frame.maskLevel = capture.maskLevel;
			frame.stencil = capture.stencil;
			frame.stencilRef = capture.stencilRef;
			return frame;
		}

		/** @brief Starts a new segment onto a_frame's target. */
		void ResumeTarget(const Capture::TargetFrame& a_frame)
		{
			auto& capture = Current();
			ClearSegment();
			capture.display.scratch = a_frame.scratch;
			std::memcpy(capture.display.viewport, a_frame.viewport, sizeof(a_frame.viewport));
			std::memcpy(capture.viewMatrix, a_frame.viewMatrix, sizeof(a_frame.viewMatrix));
			capture.inMask = a_frame.inMask;
			capture.maskLevel = a_frame.maskLevel;
			capture.stencil = a_frame.stencil;
			capture.stencilRef = a_frame.stencilRef;
		}

		/** @brief Starts a new segment that clears a_scratch and draws into it. */
		void DrawIntoScratch(std::int32_t a_scratch, std::uint32_t a_width, std::uint32_t a_height, const float (&a_viewMatrix)[6])
		{
			auto& capture = Current();
			ClearSegment();
			capture.display.scratch = a_scratch;
			capture.display.viewport[0] = capture.display.viewport[1] = 0.0f;
			capture.display.viewport[2] = static_cast<float>(a_width);
			capture.display.viewport[3] = static_cast<float>(a_height);
			std::memcpy(capture.viewMatrix, a_viewMatrix, sizeof(a_viewMatrix));
			capture.stencil = Stencil::Off;
			capture.stencilRef = 0;
			capture.display.clearTarget = true;
		}

		/** @brief The scratch images that are drawn into or held, one bit each. */
		std::uint32_t DrawnScratch()
		{
			const auto& capture = Current();
			std::uint32_t drawn = capture.pinnedScratch;
			const auto mark = [&](std::int32_t a_scratch) {
				if (a_scratch >= 0)
					drawn |= 1u << a_scratch;
			};
			mark(capture.display.scratch);
			for (const auto& frame : capture.targets)
				mark(frame.scratch);
			return drawn;
		}

		/**
		 * @brief A scratch image for a pushed GFx render target: a free one or the oldest redirect's. kLostScratch when the target is too
		 * large or every image is being drawn into.
		 */
		std::int32_t AcquireScratch(const RendererState& a_state, RE::GTexture* a_texture, std::uint32_t a_width, std::uint32_t a_height)
		{
			auto& capture = Current();
			std::uint32_t width = 0, height = 0;
			const auto count = Passes::ScratchCount();
			if (!Passes::ScratchSize(width, height) || !count || a_width > width || a_height > height)
				return Display::kLostScratch;
			std::erase_if(capture.redirects, [&](const Capture::Redirect& a_redirect) { return a_texture && a_redirect.texture == a_texture; });
			const std::uint32_t drawn = DrawnScratch();
			std::uint32_t busy = drawn;
			for (const auto& redirect : capture.redirects)
				busy |= 1u << redirect.scratch;
			std::int32_t scratch = -1;
			for (std::uint32_t i = 0; i < count && scratch < 0; ++i)
				if (!(busy >> i & 1u))
					scratch = static_cast<std::int32_t>(i);
			if (scratch < 0) {
				const Capture::Redirect* oldest = nullptr;
				for (const auto& redirect : capture.redirects)
					if (!(drawn >> redirect.scratch & 1u) && (!oldest || redirect.serial < oldest->serial))
						oldest = &redirect;
				if (!oldest)
					return Display::kLostScratch;
				scratch = oldest->scratch;
				std::erase_if(capture.redirects, [&](const Capture::Redirect& a_redirect) { return a_redirect.scratch == scratch; });
			}
			capture.scratchFilled &= ~(1u << scratch);
			if (a_texture) {
				const TextureInfo info = InfoOf(a_state, a_texture);
				const float textureWidth = static_cast<float>((std::max)(info.width, 1u));
				const float textureHeight = static_cast<float>((std::max)(info.height, 1u));
				capture.redirects.push_back(
					{ a_texture, scratch, textureWidth / static_cast<float>(width), textureHeight / static_cast<float>(height), ++capture.redirectSerial });
			}
			return scratch;
		}
	}

	PushedTarget ReadPushedTarget(void* a_target)
	{
		const auto* target = static_cast<const UiResources::RenderTarget*>(a_target);
		PushedTarget pushed{ .texture = target->target };
		if (pushed.texture) {
			pushed.width = target->width;
			pushed.height = target->height;
		}
		return pushed;
	}

	void TranslatePushRenderTarget(const RendererState& a_state, const float* a_frame, const PushedTarget& a_target)
	{
		Count().pushes.fetch_add(1, std::memory_order_relaxed);
		auto& capture = Current();
		capture.targets.push_back(CurrentTarget());

		const std::int32_t scratch = AcquireScratch(a_state, a_target.texture, a_target.width, a_target.height);
		if (scratch == Display::kLostScratch)
			NoteLeftOut("a render target of GFx's that no scratch image could take (its draws are left out)");

		const float scaleX = 2.0f / (std::max)(a_frame[2] - a_frame[0], 1.0f);
		const float scaleY = -2.0f / (std::max)(a_frame[3] - a_frame[1], 1.0f);
		DrawIntoScratch(scratch, a_target.width, a_target.height, { scaleX, 0.0f, -1.0f - scaleX * a_frame[0], 0.0f, scaleY, 1.0f - scaleY * a_frame[1] });
	}

	bool TakesPop()
	{
		return Capturing() && !Current().targets.empty();
	}

	void TranslatePopRenderTarget()
	{
		auto& capture = Current();
		const auto frame = capture.targets.back();
		capture.targets.pop_back();
		ResumeTarget(frame);
	}

	void CaptureColorMatrix(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const float* a_matrix)
	{
		Count().colorMatrices.fetch_add(1, std::memory_order_relaxed);
		auto& capture = Current();
		const auto index = TextureIndex(a_state, a_source);
		if (index == kNoTexture)
			return;
		const TextureInfo info = InfoOf(a_state, a_source);

		FilterRecord record{};
		const auto* redirect = FindRedirect(a_source);
		const float width = static_cast<float>((std::max)(info.width, 1u)) / (redirect ? redirect->scaleU : 1.0f);
		const float height = static_cast<float>((std::max)(info.height, 1u)) / (redirect ? redirect->scaleV : 1.0f);
		const float u0 = a_sourceRect[0] / width, v0 = a_sourceRect[1] / height, u1 = a_sourceRect[2] / width, v1 = a_sourceRect[3] / height;
		FilterQuad(record.vertices, a_destRect, u0, v0, u1, v1);
		DrawMatrix(a_state, a_state.matrix, record.mvp);
		std::memcpy(record.cxmul, a_matrix, sizeof(record.cxmul));
		std::memcpy(record.cxadd, a_matrix + 16, sizeof(record.cxadd));

		const auto blend = capture.inMask ? std::uint8_t{ 7 } : static_cast<std::uint8_t>(8 + kBlendStates[capture.blendMode > 14 ? 0 : capture.blendMode]);
		PushFilter(record, Multiply() ? 24 : 23, blend, index);
	}

	namespace
	{
		// The filter pixel shader table's slot to FilterPS.hlsl's FILTER.
		constexpr std::array<std::uint8_t, 27> kFilterOfSlot{ 0, 1, 2, 4, 5, 3, 2, 6, 5, 7, 8, 11, 12, 10, 9, 14, 13, 15, 15, 17, 17, 19, 21, 20, 22, 23, 24 };

		/** @brief One pass's constants as DrawBlurRect writes them. The sizes are those of what the draws sample. */
		BlurConstants MakeBlurConstants(const BlurParams& a_params, std::uint32_t a_slot, bool a_last, float a_width, float a_height, float a_originalWidth,
			float a_originalHeight)
		{
			const float* cx = a_params.cxform;
			const float alpha = cx[6];
			const float sx = static_cast<float>(static_cast<std::uint32_t>((std::max)(a_params.blurX - 1.0f, 0.0f))) * 0.5f;
			const float sy = static_cast<float>(static_cast<std::uint32_t>((std::max)(a_params.blurY - 1.0f, 0.0f))) * 0.5f;
			BlurConstants out{
				.cxmul = { 1.0f, 1.0f, 1.0f, 1.0f },
				.halfSize = { sx, sy },
				.weight = 1.0f / ((2.0f * sy + 1.0f) * (2.0f * sx + 1.0f)),
				.offset = { -a_params.offsetX, -a_params.offsetY },
				.texelSize = { 1.0f / a_width, 1.0f / a_height },
				.sourceScale = { a_width / a_originalWidth, a_height / a_originalHeight },
			};
			if (a_last) {
				for (int i = 0; i < 3; ++i) {
					out.cxmul[i] = cx[i * 2] * alpha;
					out.cxadd[i] = cx[i * 2 + 1] * alpha * kByteToUnit;
				}
				out.cxmul[3] = alpha;
				out.cxadd[3] = cx[7] * kByteToUnit;
			}
			// The one-axis shaders walk halfSize.x along texelSize, which is zero across the axis.
			if (a_slot == 21 || a_slot == 23) {
				if (!(a_params.blurX > 1.0f)) {
					out.halfSize[0] = sy;
					out.texelSize[0] = 0.0f;
				}
				if (!(a_params.blurY > 1.0f))
					out.texelSize[1] = 0.0f;
			}
			// The game's renderer writes the height ratio over the red add for the shadow-only shaders, which shows on screen.
			if (a_slot >= 17 && a_slot <= 20)
				out.cxadd[0] = out.sourceScale[1];
			const auto colour = [](const std::uint8_t (&a_bgra)[4], float (&a_out)[4]) {
				a_out[0] = static_cast<float>(a_bgra[2]) * kByteToUnit;
				a_out[1] = static_cast<float>(a_bgra[1]) * kByteToUnit;
				a_out[2] = static_cast<float>(a_bgra[0]) * kByteToUnit;
				a_out[3] = static_cast<float>(a_bgra[3]) * kByteToUnit;
			};
			colour(a_params.color, out.color);
			colour(a_params.color2, out.color2);
			return out;
		}

		void EmitBlurPass(RendererState& a_state, const float* a_matrix, const float* a_dest, const float* a_rect, float a_width, float a_height, std::uint32_t a_slot,
			const BlurConstants& a_constants, std::int32_t a_srctex, std::int32_t a_tex, std::uint8_t a_blend)
		{
			BlurRecord record{ .constants = a_constants };
			const float u0 = a_rect[0] / a_width, v0 = a_rect[1] / a_height, u1 = a_rect[2] / a_width, v1 = a_rect[3] / a_height;
			FilterQuad(record.vertices, a_dest, u0, v0, u1, v1);
			DrawMatrix(a_state, a_matrix, record.mvp);

			// Slots up to 16 read the source texture first, the others only the filtered one.
			const bool readsSource = a_slot <= 16;
			PushFilter(record, kFilterOfSlot[a_slot], a_blend, readsSource ? a_srctex : a_tex, readsSource ? a_tex : kNoTexture);
		}

		/** @brief DrawBlurRect (SE 82836 / AE 84957). The passes before the last draw into cleared scratch images. */
		void CaptureBlur(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const void* a_params)
		{
			auto& capture = Current();
			std::int32_t original = TextureIndex(a_state, a_source);
			if (original == kNoTexture)
				return;
			const auto* redirect = FindRedirect(a_source);
			const TextureInfo info = InfoOf(a_state, a_source);
			std::uint32_t scratchWidth = 0, scratchHeight = 0;
			Passes::ScratchSize(scratchWidth, scratchHeight);
			const auto& params = *static_cast<const BlurParams*>(a_params);
			const float originalWidth = static_cast<float>((std::max)(info.width, 1u)) / (redirect ? redirect->scaleU : 1.0f);
			const float originalHeight = static_cast<float>((std::max)(info.height, 1u)) / (redirect ? redirect->scaleV : 1.0f);

			// Passes alternate the first two parameter sets and the last uses the third.
			// A blur of more than 32 taps does one axis per pass, in twice the passes.
			const bool split = params.blurX * params.blurY > 32.0f;
			BlurParams sets[3] = { params, params, params };
			if (split) {
				sets[0].blurY = 1.0f;
				sets[1].blurX = 1.0f;
				sets[2].blurX = 1.0f;
			}
			const std::uint32_t passes = (std::max)(params.passes, 1u) * (split ? 2u : 1u);
			const bool multiply = Multiply();
			std::uint32_t lastSlot = split ? (multiply ? 23 : 21) : (multiply ? 24 : 22);
			if (params.flags & 0x2) {
				if (!(params.flags & 0x400))
					lastSlot = ((~(params.flags >> 6) & 8) | 1) + ((params.flags & 0x100) ? 4 : 0) + ((params.flags & 0x4) ? 1 : 0);
				else
					lastSlot = (params.flags & 0x4) ? 18 : 17;
				if (multiply)
					lastSlot += 2;
			}

			static constexpr float kUnitRect[4] = { -1.0f, -1.0f, 1.0f, 1.0f };
			// No pass may take the source's scratch image for itself.
			struct Pins
			{
				std::uint32_t& pinned;
				std::uint32_t before;
				~Pins() { pinned = before; }
			} pins{ capture.pinnedScratch, capture.pinnedScratch };
			if (redirect)
				capture.pinnedScratch |= 1u << redirect->scratch;
			std::int32_t source = original;
			float sourceWidth = originalWidth, sourceHeight = originalHeight;
			std::int32_t held = -1;  // the scratch image the last intermediate pass drew into
			const std::uint32_t first = (params.flags & 0x20000) ? passes - 1 : 0;
			for (std::uint32_t pass = first; pass + 1 < passes; ++pass) {
				const auto& set = sets[pass & 1];
				const std::uint32_t slot = split ? 21 : 22;
				const auto width = (std::max)(static_cast<std::uint32_t>(std::ceil(a_sourceRect[2] - a_sourceRect[0])), 1u);
				const auto height = (std::max)(static_cast<std::uint32_t>(std::ceil(a_sourceRect[3] - a_sourceRect[1])), 1u);
				const std::int32_t scratch = AcquireScratch(a_state, nullptr, width, height);
				if (scratch == Display::kLostScratch) {
					// The last pass still draws the filter from what there is.
					NoteLost("a filter pass that no scratch image could take (the filter blurs less)");
					break;
				}
				const auto constants = MakeBlurConstants(set, slot, false, sourceWidth, sourceHeight, originalWidth, originalHeight);
				Flush();
				const auto interrupted = CurrentTarget();
				DrawIntoScratch(scratch, width, height, { 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f });
				// A new segment has no textures yet, so the source is named again.
				original = TextureIndex(a_state, a_source);
				if (held < 0)
					source = original;
				EmitBlurPass(a_state, kIdentityMatrix, kUnitRect, a_sourceRect, sourceWidth, sourceHeight, slot, constants, original, source,
					capture.inMask ? 7 : 9);
				Flush();
				ResumeTarget(interrupted);
				// The pass was not drawn, which Flush counted, so the next one has nothing to read.
				if (!(capture.scratchFilled >> scratch & 1u))
					return;
				if (held >= 0)
					capture.pinnedScratch &= ~(1u << held);
				held = scratch;
				capture.pinnedScratch |= 1u << scratch;
				source = ScratchTexture(scratch);
				sourceWidth = static_cast<float>(scratchWidth);
				sourceHeight = static_cast<float>(scratchHeight);
			}
			original = TextureIndex(a_state, a_source);
			if (held < 0)
				source = original;
			// The game's renderer samples a_sourceRect in every pass, also where the source is the last pass's target with its picture at 0, 0.
			const auto constants = MakeBlurConstants(sets[2], lastSlot, true, sourceWidth, sourceHeight, originalWidth, originalHeight);
			const std::uint8_t blend = capture.inMask ? 7 : static_cast<std::uint8_t>(8 + kBlendStates[capture.blendMode > 14 ? 0 : capture.blendMode]);
			EmitBlurPass(a_state, a_state.matrix, a_destRect, a_sourceRect, sourceWidth, sourceHeight, lastSlot, constants, original,
				source, blend);
		}
	}

	void TranslateBlurRect(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const void* a_params)
	{
		Count().blurs.fetch_add(1, std::memory_order_relaxed);
		if (a_source && a_sourceRect && a_destRect && a_params)
			CaptureBlur(a_state, a_source, a_sourceRect, a_destRect, a_params);
		else
			NoteLeftOut("a blur, shadow, glow or bevel filter without a source or its parameters");
	}

	void TranslateDrawIndexedTriList(RendererState& a_state, std::int32_t a_base, std::int32_t a_start, std::int32_t a_triangles)
	{
		// The renderer's own early outs.
		if (!a_state.videoModeSet || !a_state.vertexData || !a_state.indexData || !a_state.indexFormat || a_triangles <= 0)
			return;
		const auto& fill = a_state.fill;
		const std::int32_t format = a_state.vertexFormat;
		auto& capture = Current();
		Command command{};
		// The renderer (SE 82838) picks the vertex shader by fill. A gouraud fill of an unexpected format keeps the one bound before.
		if (fill.mode == 3) {
			if (format == Layout::kVertexXY16iC32)
				command.state.vertexKind = 3;
			else if (format == Layout::kVertexXY16iCF32)
				command.state.vertexKind = fill.gouraudType == 3 ? 5 : 4;
			else
				command.state.vertexKind = capture.boundVertexKind;
		} else {
			command.state.vertexKind = 1;
		}
		DrawRecord record{};
		if (!ApplyFill(a_state, fill, format, command, record))
			return;
		FinishVertexKind(a_state, command);
		DrawMatrix(a_state, a_state.matrix, record.mvp);
		const std::uint32_t indexSize = IndexSize(a_state.indexFormat);
		record.vertexOffset = StageVertices(a_state);
		record.vertexStride = a_state.vertexStride;
		record.indexOffset = StageIndices(a_state) + static_cast<std::uint32_t>(a_start) * indexSize;
		record.indexSize = indexSize;
		record.baseVertex = a_base;
		command.vertexCount = static_cast<std::uint32_t>(a_triangles) * 3;
		Emit(command, record);
	}

	void TranslateDrawLineStrip(RendererState& a_state, std::int32_t a_base, std::int32_t a_lines)
	{
		if (!a_state.videoModeSet || !a_state.vertexData || a_lines <= 0)
			return;
		// SE 82839.
		Command command{};
		command.state.vertexKind = 1;
		command.state.lines = 1;
		DrawRecord record{};
		if (!ApplyFill(a_state, a_state.line, a_state.vertexFormat, command, record))
			return;
		FinishVertexKind(a_state, command);
		DrawMatrix(a_state, a_state.matrix, record.mvp);
		record.vertexOffset = StageVertices(a_state);
		record.vertexStride = a_state.vertexStride;
		record.indexSize = 0;
		record.baseVertex = a_base;
		command.vertexCount = static_cast<std::uint32_t>(a_lines) + 1;
		Emit(command, record);
	}

	void TranslateDrawBitmaps(RendererState& a_state, const BitmapDesc* a_bitmaps, std::int32_t a_count, RE::GTexture* a_texture, const float* a_matrix)
	{
		if (!a_state.videoModeSet || !a_bitmaps || !a_texture || a_count <= 0)
			return;
		const auto index = TextureIndex(a_state, a_texture);
		if (index == kNoTexture)
			return;
		Command command{};
		command.state.vertexKind = 2;
		FinishVertexKind(a_state, command);
		command.state.pixelKind = InfoOf(a_state, a_texture).format == DXGI_FORMAT_A8_UNORM ? 4 : (Multiply() ? 6 : 5);
		command.textures[0] = index;
		command.samplers[0] = 3;  // clamp, linear
		const auto* redirect = FindRedirect(a_texture);
		const float scaleU = redirect ? redirect->scaleU : 1.0f;
		const float scaleV = redirect ? redirect->scaleV : 1.0f;

		auto& capture = Current();
		DrawRecord record{};
		DrawMatrix(a_state, a_matrix, record.mvp);
		CxformConstants(a_state.cxform, record);
		struct GlyphVertex
		{
			float x, y, u, v;
			std::uint32_t color;
		};
		static_assert(sizeof(GlyphVertex) == 20);
		// Static for its capacity.
		thread_local std::vector<GlyphVertex> vertices;
		vertices.clear();
		vertices.reserve(static_cast<std::size_t>(a_count) * 6);
		for (std::int32_t i = 0; i < a_count; ++i) {
			const BitmapDesc& b = a_bitmaps[i];
			const float u0 = b.texCoords[0] * scaleU, v0 = b.texCoords[1] * scaleV, u1 = b.texCoords[2] * scaleU, v1 = b.texCoords[3] * scaleV;
			const GlyphVertex lt{ b.coords[0], b.coords[1], u0, v0, b.color };
			const GlyphVertex rt{ b.coords[2], b.coords[1], u1, v0, b.color };
			const GlyphVertex lb{ b.coords[0], b.coords[3], u0, v1, b.color };
			const GlyphVertex rb{ b.coords[2], b.coords[3], u1, v1, b.color };
			vertices.insert(vertices.end(), { lt, rt, lb, lb, rt, rb });
		}
		record.vertexOffset = capture.display.Append(vertices.data(), vertices.size() * sizeof(GlyphVertex), 4);
		record.vertexStride = sizeof(GlyphVertex);
		record.indexSize = 0;
		command.vertexCount = static_cast<std::uint32_t>(vertices.size());
		Emit(command, record);
	}

	void TranslateBeginSubmitMask(const RendererState& a_state, std::int32_t a_mode)
	{
		if (!a_state.videoModeSet)
			return;
		auto& capture = Current();
		capture.inMask = true;
		switch (a_mode) {
		case 0:
			if (capture.display.scratch != -1)
				NoteLeftOut("a mask inside a render target of GFx's (what it clips is drawn whole)");
			PushCommand({ .kind = Command::Kind::ClearStencil });
			capture.stencil = Stencil::Clear;
			capture.stencilRef = 1;
			capture.maskLevel = 1;
			break;
		case 1:
			capture.stencil = Stencil::Increment;
			capture.stencilRef = static_cast<std::uint32_t>(capture.maskLevel++);
			break;
		case 2:
			capture.stencil = Stencil::Decrement;
			capture.stencilRef = static_cast<std::uint32_t>(capture.maskLevel--);
			break;
		default:
			break;
		}
	}

	void TranslateEndSubmitMask(const RendererState& a_state)
	{
		if (!a_state.videoModeSet)
			return;
		auto& capture = Current();
		capture.inMask = false;
		capture.stencil = Stencil::Test;
		capture.stencilRef = static_cast<std::uint32_t>(capture.maskLevel);
	}

	void TranslateDisableMask(const RendererState& a_state)
	{
		if (!a_state.videoModeSet)
			return;
		auto& capture = Current();
		capture.inMask = false;
		capture.maskLevel = 0;
		capture.stencil = Stencil::Off;
		capture.stencilRef = 0;
	}
}
