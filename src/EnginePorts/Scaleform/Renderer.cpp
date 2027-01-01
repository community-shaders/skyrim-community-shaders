#include "EnginePorts/Scaleform/Scaleform.h"

#include "Snapshot/EngineReads.h"

#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/Scaleform/Display.h"
#include "EnginePorts/Scaleform/DueMenu.h"
#include "EnginePorts/Scaleform/GRendererLayout.h"
#include "EnginePorts/Scaleform/Passes.h"
#include "EnginePorts/Scaleform/UiResources.h"
#include "EnginePorts/Scaleform/UiStream.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderThread.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/Publication.h"
#include "Snapshot/UiCommandStream.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/Hash.h"
#include "Utils/MenuState.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "EnginePorts/Scaleform/Translation.h"

namespace RenderGraph::Engine::Scaleform
{
	namespace
	{
		using namespace Translation;

		// For DescribeCensus. The last are GFx calls dropped on a thread that produces no UI.
		std::atomic<std::uint64_t> g_streamsFinished{ 0 }, g_streamsReplayed{ 0 }, g_offProducerCalls{ 0 };

		struct Replay
		{
			RendererState state;
			std::unordered_map<const RE::GTexture*, std::uint32_t> textures;
			std::shared_ptr<const UiStream> stream;
			std::size_t cursor = 0;
			std::optional<std::size_t> vertexAt, indexAt;  // where state's arrays are in the stream's payload
			// ReplaySnapshotUi's a_target.
			RE::RENDER_TARGET target = RE::RENDER_TARGET::kNONE;
		};

		Replay& Replayer()
		{
			static Replay s_replay;
			return s_replay;
		}

		template <class T>
		const T& PayloadAs(const UiStream& a_stream, const UiCommand& a_command, std::size_t a_offset = 0)
		{
			return *reinterpret_cast<const T*>(a_stream.At(a_command) + a_offset);
		}

		void ReplayCommand(Replay& a_replay, const UiStream& a_stream, const UiCommand& a_command)
		{
			auto& state = a_replay.state;
			const auto& c = a_command;
			switch (c.op) {
			case UiOp::Texture:
				a_replay.textures[c.key] = c.Get<UiOp::Texture>().info;
				break;
			case UiOp::BeginDisplay:
				{
					const auto display = c.Get<UiOp::BeginDisplay>();
					const auto& args = PayloadAs<BeginDisplayArgs>(a_stream, c);
					Viewport viewport;
					std::memcpy(&viewport, args.viewport, sizeof(viewport));
					state.videoModeSet = display.videoModeSet;
					const DisplayTargets* targets = display.targets >= 0 ? &a_stream.targets[display.targets] : nullptr;
					DisplayTargets engine;
					if (display.readsEngineTargets && ReadEngineTargets(engine, true, a_replay.target))
						targets = &engine;
					TranslateBeginDisplay(state, args.background, viewport, args.x0, args.x1, args.y0, args.y1, targets);
					break;
				}
			case UiOp::EndDisplay:
				TranslateEndDisplay();
				break;
			case UiOp::PushBlendMode:
				BlendStackPush(Current().blendMode, Current().blendStack, static_cast<std::uint32_t>(c.Get<UiOp::PushBlendMode>().mode));
				break;
			case UiOp::PopBlendMode:
				BlendStackPop(Current().blendMode, Current().blendStack);
				break;
			case UiOp::SetVertexData:
				state.Apply(a_stream, c);
				a_replay.vertexAt = c.Get<UiOp::SetVertexData>().present ? std::optional<std::size_t>(c.payload) : std::nullopt;
				break;
			case UiOp::SetIndexData:
				state.Apply(a_stream, c);
				a_replay.indexAt = c.Get<UiOp::SetIndexData>().present ? std::optional<std::size_t>(c.payload) : std::nullopt;
				break;
			case UiOp::DrawIndexedTriList:
				if (Capturing()) {
					const auto draw = c.Get<UiOp::DrawIndexedTriList>();
					TranslateDrawIndexedTriList(state, draw.base, draw.start, draw.triangles);
				}
				break;
			case UiOp::DrawLineStrip:
				if (Capturing()) {
					const auto draw = c.Get<UiOp::DrawLineStrip>();
					TranslateDrawLineStrip(state, draw.base, draw.lines);
				}
				break;
			case UiOp::DrawBitmaps:
				if (Capturing()) {
					const auto count = c.Get<UiOp::DrawBitmaps>().count;
					const auto* bitmaps = count > 0 ? &PayloadAs<BitmapDesc>(a_stream, c) : nullptr;
					const auto* matrix = &PayloadAs<float>(a_stream, c, sizeof(BitmapDesc) * static_cast<std::size_t>((std::max)(count, 0)));
					TranslateDrawBitmaps(state, bitmaps, count, const_cast<RE::GTexture*>(c.key), matrix);
				}
				break;
			case UiOp::BeginSubmitMask:
				if (Capturing())
					TranslateBeginSubmitMask(state, c.Get<UiOp::BeginSubmitMask>().mode);
				break;
			case UiOp::EndSubmitMask:
				if (Capturing())
					TranslateEndSubmitMask(state);
				break;
			case UiOp::DisableMask:
				if (Capturing())
					TranslateDisableMask(state);
				break;
			case UiOp::DrawBlurRect:
				if (Capturing()) {
					const auto* rects = c.size ? &PayloadAs<float>(a_stream, c) : nullptr;
					TranslateBlurRect(state, const_cast<RE::GTexture*>(c.key), rects, rects ? rects + 4 : nullptr, rects ? rects + 8 : nullptr);
				}
				break;
			case UiOp::DrawColorMatrixRect:
				if (Capturing() && c.size && c.key) {
					const auto* floats = &PayloadAs<float>(a_stream, c);
					CaptureColorMatrix(state, const_cast<RE::GTexture*>(c.key), floats, floats + 4, floats + 8);
				}
				break;
			case UiOp::PushRenderTarget:
				if (Capturing() && c.size) {
					Flush();
					const auto target = c.Get<UiOp::PushRenderTarget>();
					TranslatePushRenderTarget(state, &PayloadAs<float>(a_stream, c),
						PushedTarget{ const_cast<RE::GTexture*>(c.key), target.width, target.height });
				}
				break;
			case UiOp::PopRenderTarget:
				if (TakesPop()) {
					Flush();
					TranslatePopRenderTarget();
				}
				break;
			case UiOp::ForeignLayer:
				QueueForeignLayer(Tripwire::ForeignDraws::UiLayerView(c.Get<UiOp::ForeignLayer>().layer));
				break;
			default:
				state.Apply(a_stream, c);
				break;
			}
		}

		/** @brief Starts replaying a_stream from its header. A display the stream before left open is drawn first. */
		void StartReplay(Replay& a_replay, const std::shared_ptr<const UiStream>& a_stream)
		{
			auto& capture = Current();
			if (capture.active) {
				FinishCapture();
				ClearDisplay();
			}
			// The GPU may still read the views the stream before holds.
			RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::exchange(a_replay.stream, a_stream));
			g_streamsReplayed.fetch_add(1, std::memory_order_relaxed);
			a_replay.cursor = 0;
			a_replay.vertexAt = a_replay.indexAt = std::nullopt;
			a_replay.textures.clear();
			a_replay.state = a_stream->header.state;
			capture.blendMode = a_stream->header.blendMode;
			capture.blendStack = a_stream->header.blendStack;
			std::memset(capture.texgen, 0, sizeof(capture.texgen));
		}

		/** @brief Replays a_stream's commands not replayed yet, through the next EndDisplay when a_oneDisplay. Render owner. */
		void RunReplay(const std::shared_ptr<const UiStream>& a_stream, bool a_oneDisplay = false)
		{
			auto& replay = Replayer();
			if (replay.stream != a_stream)
				StartReplay(replay, a_stream);
			UiResources::ApplyUploads(a_stream->sequence);
			replay.state.stream = a_stream.get();
			replay.state.textures = &replay.textures;
			// A stream drawn display by display is still being recorded, so its payload may have moved since the arrays were set.
			if (replay.vertexAt)
				replay.state.vertexData = a_stream->payload.data() + *replay.vertexAt;
			if (replay.indexAt)
				replay.state.indexData = a_stream->payload.data() + *replay.indexAt;
			while (replay.cursor < a_stream->commands.size()) {
				const auto& command = a_stream->commands[replay.cursor++];
				ReplayCommand(replay, *a_stream, command);
				if (a_oneDisplay && command.op == UiOp::EndDisplay)
					break;
			}
		}

		/**
		 * @brief Turns the UI producer's GRenderer calls into the UI stream. Arrays and the world matrix are copied at the first draw that reads
		 * them, since GFx may write them until then.
		 */
		struct Recorder
		{
			std::shared_ptr<UiStream> stream;
			StreamHeader next;  // the header the next stream starts with
			std::uint64_t sequence = 0;
			RendererState mirror;  // what GFx set: arrays, styles, matrices, the colour transform
			bool vertexPending = false;
			bool indexPending = false;
			const float* world = nullptr;
			bool worldPending = false;
			float worldValues[16]{};
			// For a repeated render: GFx's calls are not recorded, and this stream is replayed in their place.
			std::shared_ptr<const UiStream> repeat;
			/** @brief What PushRenderTarget (SE 82887) saves and PopRenderTarget (SE 82882) sets back. */
			struct PushedFrame
			{
				float view[16];
				float perspective[16];
				const float* world;
			};
			std::vector<PushedFrame> pushed;
			// The last finished stream's sizes, which a new one reserves.
			std::size_t commands = 0, payload = 0, textures = 0;
		};

		Recorder& Rec()
		{
			static Recorder s_recorder;
			return s_recorder;
		}

		/** @brief How the DrawInterface this thread runs is drawn. */
		enum class UiMode : std::uint8_t
		{
			None,        // this thread produces no UI: GFx's calls are dropped
			PerDisplay,  // the render owner records and replays each display at its EndDisplay
			RecordOnly,  // recorded only: the UI point replays the whole stream (ReplaySnapshotUi)
		};

		thread_local UiMode t_uiMode = UiMode::None;

		/** @brief The UI mode for a DrawInterface, which is also the scope of other plugins' UI layers. */
		struct UiModeScope
		{
			explicit UiModeScope(UiMode a_mode) :
				previous(std::exchange(t_uiMode, a_mode)) {}
			~UiModeScope() { t_uiMode = previous; }
			UiModeScope(const UiModeScope&) = delete;
			UiModeScope& operator=(const UiModeScope&) = delete;
			UiMode previous;
			Tripwire::ForeignDraws::UiLayerScope layers;
		};

		std::atomic<std::uint64_t> g_strayCalls{ 0 };  // GFx calls on the render owner outside DrawInterface
		std::atomic<std::uint64_t> g_otherWork{ 0 };   // engine render work inside a record-only DrawInterface
		std::atomic<std::uint64_t> g_recordOnly{ 0 }, g_perDisplay{ 0 };

		/** @brief Whether GFx's setter calls update the recorder's mirror: inside a DrawInterface this thread produces. */
		bool Mirroring()
		{
			if (t_uiMode != UiMode::None)
				return true;
			// The render owner's GFx calls all come through DrawInterface. One outside it would be lost.
			if (!FrameAnchors::IsRenderOwner())
				g_offProducerCalls.fetch_add(1, std::memory_order_relaxed);
			else if (g_strayCalls.fetch_add(1, std::memory_order_relaxed) == 0)
				logger::warn("[ORG] Scaleform: GFx called the renderer on the render owner outside DrawInterface; the call is not drawn (counted in a capture's UI trace)");
			return false;
		}

		bool Recording()
		{
			return Mirroring() && !Rec().repeat;
		}

		/** @brief The open stream, opened if there is none. UI producer. */
		UiStream& Stream()
		{
			auto& recorder = Rec();
			if (!recorder.stream) {
				recorder.stream = std::make_shared<UiStream>();
				recorder.stream->commands.reserve(recorder.commands);
				recorder.stream->payload.reserve(recorder.payload);
				recorder.stream->textures.reserve(recorder.textures);
				recorder.stream->sequence = ++recorder.sequence;
				recorder.stream->header = recorder.next;
				// The new stream carries its own copies.
				recorder.vertexPending = recorder.mirror.vertexData != nullptr;
				recorder.indexPending = recorder.mirror.indexData != nullptr;
				recorder.worldPending = recorder.world != nullptr;
			}
			return *recorder.stream;
		}

		/** @brief Finishes the open stream. Null when none is open. UI producer. */
		std::shared_ptr<const UiStream> FinishStream()
		{
			auto& recorder = Rec();
			if (!recorder.stream)
				return nullptr;
			recorder.stream->named.clear();
			recorder.commands = recorder.stream->commands.size();
			recorder.payload = recorder.stream->payload.size();
			recorder.textures = recorder.stream->textures.size();
			recorder.next = recorder.stream->EndState();
			UiResources::CloseStream(recorder.stream->sequence);
			g_streamsFinished.fetch_add(1, std::memory_order_relaxed);
			std::shared_ptr<const UiStream> finished = std::move(recorder.stream);
			recorder.stream.reset();
			return finished;
		}

		void RecordArrays(UiStream& a_stream, bool a_indices)
		{
			auto& recorder = Rec();
			const auto& mirror = recorder.mirror;
			if (recorder.vertexPending) {
				recorder.vertexPending = false;
				const std::size_t size = mirror.vertexData ? static_cast<std::size_t>((std::max)(mirror.vertexCount, 0)) * mirror.vertexStride : 0;
				a_stream.Add<UiOp::SetVertexData>({ .count = mirror.vertexCount, .format = mirror.vertexFormat, .present = mirror.vertexData != nullptr },
					mirror.vertexData, size);
			}
			if (a_indices && recorder.indexPending) {
				recorder.indexPending = false;
				const std::size_t size = mirror.indexData ? static_cast<std::size_t>((std::max)(mirror.indexCount, 0)) * IndexSize(mirror.indexFormat) : 0;
				const std::int32_t format = mirror.indexFormat == DXGI_FORMAT_R16_UINT ? 1 : mirror.indexFormat == DXGI_FORMAT_R32_UINT ? 2 :
				                                                                                                                          0;
				a_stream.Add<UiOp::SetIndexData>({ .count = mirror.indexCount, .format = format, .present = mirror.indexData != nullptr }, mirror.indexData, size);
			}
		}

		/** @brief The world matrix GFx points at, when it changed since the stream last held it. */
		void RecordWorld(UiStream& a_stream)
		{
			auto& recorder = Rec();
			if (!recorder.world || (!recorder.worldPending && std::memcmp(recorder.worldValues, recorder.world, sizeof(recorder.worldValues)) == 0))
				return;
			recorder.worldPending = false;
			std::memcpy(recorder.worldValues, recorder.world, sizeof(recorder.worldValues));
			a_stream.Add(UiOp::SetWorld3D, recorder.worldValues, sizeof(recorder.worldValues));
		}

		/** @brief Names the textures a draw with a_style reads, by ApplyFillStyle's rules. */
		void RecordStyleTextures(UiStream& a_stream, const FillStyle& a_style)
		{
			if (a_style.mode == 2 || a_style.mode == 3)
				a_stream.NoteTexture(a_style.textures[0].texture);
			if (a_style.mode == 3 && a_style.textures[0].texture && static_cast<std::uint32_t>(a_style.gouraudType) - 1u >= 2u)
				a_stream.NoteTexture(a_style.textures[1].texture);
		}

		// The vtable slots. Those of GFx's base class (frame and user-data no-ops, event handlers, MakeViewAndPersp3D) stay GFx's.

		void BeginDisplay(void*, const std::uint32_t* a_background, const Viewport* a_viewport, float a_x0, float a_x1, float a_y0, float a_y1)
		{
			const bool renderTexture = (a_viewport->flags & kViewportRenderTexture) != 0;
			if (!Mirroring())
				return;
			// Other plugins' draws made since the last display go under this one. A repeated render cuts them too, but its stream has the layers.
			const int foreignLayer = renderTexture ? -1 : Tripwire::ForeignDraws::CutUiLayer();
			const bool videoMode = UiResources::VideoModeSet();
			if (videoMode)
				Rec().world = nullptr;  // BeginDisplay resets the world matrix
			if (!Recording())
				return;
			auto& stream = Stream();
			if (foreignLayer >= 0)
				stream.Add<UiOp::ForeignLayer>({ .layer = foreignLayer });
			DisplayTargets targets;
			std::int32_t targetIndex = -1;
			// A display into a render texture of GFx's gets no target, and the replay refuses it.
			const bool targetsAtReplay = !renderTexture && t_uiMode == UiMode::RecordOnly;
			if (!renderTexture && !targetsAtReplay && ReadEngineTargets(targets, false)) {
				targetIndex = static_cast<std::int32_t>(stream.targets.size());
				stream.targets.push_back(std::move(targets));
			}
			BeginDisplayArgs args{ *a_background, {}, a_x0, a_x1, a_y0, a_y1 };
			std::memcpy(args.viewport, a_viewport, sizeof(args.viewport));
			stream.Add<UiOp::BeginDisplay>({ .targets = targetIndex, .videoModeSet = videoMode, .readsEngineTargets = targetsAtReplay }, &args, sizeof(args));
		}

		void EndDisplay(void*)
		{
			if (!Mirroring())
				return;
			auto& recorder = Rec();
			const bool perDisplay = t_uiMode == UiMode::PerDisplay;
			if (recorder.repeat) {
				if (perDisplay)
					RunReplay(recorder.repeat, true);
				return;
			}
			Stream().Add(UiOp::EndDisplay);
			if (perDisplay)
				RunReplay(recorder.stream);
		}

		void SetDisplayRenderTarget(void*, void* a_target, bool)
		{
			static std::atomic_flag logged;
			if (a_target && !logged.test_and_set())
				logger::warn("[ORG] Scaleform: GFx was given a display target of its own, which CS does not draw onto: menus go to the target the engine bound");
		}

		void DrawBlurRect(void*, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const void* a_params)
		{
			if (!Recording())
				return;
			auto& stream = Stream();
			RecordWorld(stream);
			stream.NoteTexture(a_source);
			const bool valid = a_sourceRect && a_destRect && a_params;
			std::array<std::byte, sizeof(float) * 8 + sizeof(BlurParams)> bytes{};
			if (valid) {
				std::memcpy(bytes.data(), a_sourceRect, sizeof(float) * 4);
				std::memcpy(bytes.data() + sizeof(float) * 4, a_destRect, sizeof(float) * 4);
				std::memcpy(bytes.data() + sizeof(float) * 8, a_params, sizeof(BlurParams));
			}
			stream.Add(UiOp::DrawBlurRect, bytes.data(), valid ? bytes.size() : 0).key = a_source;
		}

		void DrawColorMatrixRect(void*, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const float* a_matrix)
		{
			const bool valid = a_source && a_sourceRect && a_destRect && a_matrix;
			if (!Recording())
				return;
			auto& stream = Stream();
			RecordWorld(stream);
			stream.NoteTexture(a_source);
			std::array<float, 28> floats{};
			if (valid) {
				std::memcpy(floats.data(), a_sourceRect, sizeof(float) * 4);
				std::memcpy(floats.data() + 4, a_destRect, sizeof(float) * 4);
				std::memcpy(floats.data() + 8, a_matrix, sizeof(float) * 20);
			}
			stream.Add(UiOp::DrawColorMatrixRect, floats.data(), valid ? sizeof(floats) : 0).key = a_source;
		}

		void PushBlendMode(void*, std::uint32_t a_mode)
		{
			if (Recording())
				Stream().Add<UiOp::PushBlendMode>({ .mode = static_cast<std::int32_t>(a_mode) });
		}

		void PopBlendMode(void*)
		{
			if (Recording())
				Stream().Add(UiOp::PopBlendMode);
		}

		void DrawIndexedTriList(void*, std::int32_t a_base, std::int32_t, std::int32_t, std::int32_t a_start, std::int32_t a_triangles)
		{
			if (!Recording())
				return;
			auto& stream = Stream();
			RecordArrays(stream, true);
			RecordWorld(stream);
			RecordStyleTextures(stream, Rec().mirror.fill);
			stream.Add<UiOp::DrawIndexedTriList>({ .base = a_base, .start = a_start, .triangles = a_triangles });
		}

		void DrawLineStrip(void*, std::int32_t a_base, std::int32_t a_lines)
		{
			if (!Recording())
				return;
			auto& stream = Stream();
			RecordArrays(stream, false);
			RecordWorld(stream);
			RecordStyleTextures(stream, Rec().mirror.line);
			stream.Add<UiOp::DrawLineStrip>({ .base = a_base, .lines = a_lines });
		}

		void DrawBitmaps(void*, const BitmapDesc* a_bitmaps, std::int32_t, std::int32_t a_start, std::int32_t a_count, RE::GTexture* a_texture,
			const float* a_matrix, void*)
		{
			if (!Recording())
				return;
			auto& stream = Stream();
			RecordWorld(stream);
			stream.NoteTexture(a_texture);
			const std::int32_t count = a_bitmaps && a_matrix ? (std::max)(a_count, 0) : 0;
			std::vector<std::byte> bytes(sizeof(BitmapDesc) * static_cast<std::size_t>(count) + sizeof(float) * 6);
			if (count)
				std::memcpy(bytes.data(), a_bitmaps + a_start, sizeof(BitmapDesc) * static_cast<std::size_t>(count));
			if (a_matrix)
				std::memcpy(bytes.data() + sizeof(BitmapDesc) * static_cast<std::size_t>(count), a_matrix, sizeof(float) * 6);
			stream.Add<UiOp::DrawBitmaps>({ .count = count }, bytes.data(), bytes.size()).key = a_texture;
		}

		void BeginSubmitMask(void*, std::int32_t a_mode)
		{
			if (Recording())
				Stream().Add<UiOp::BeginSubmitMask>({ .mode = a_mode });
		}

		void EndSubmitMask(void*)
		{
			if (Recording())
				Stream().Add(UiOp::EndSubmitMask);
		}

		void DisableMask(void*)
		{
			if (Recording())
				Stream().Add(UiOp::DisableMask);
		}

		// The setters. The recorder's mirror follows GFx in repeated renders too.

		template <UiOp Op, std::size_t Floats>
		void SetFloats(void*, const float* a_values)
		{
			if (!Mirroring())
				return;
			auto& mirror = Rec().mirror;
			if constexpr (Op == UiOp::SetMatrix)
				std::memcpy(mirror.matrix, a_values, sizeof(mirror.matrix));
			else if constexpr (Op == UiOp::SetUserMatrix)
				std::memcpy(mirror.userMatrix, a_values, sizeof(mirror.userMatrix));
			else if constexpr (Op == UiOp::SetPerspective3D)
				mirror.SetPerspective3D(*reinterpret_cast<const float (*)[16]>(a_values));
			else if constexpr (Op == UiOp::SetView3D)
				mirror.SetView3D(*reinterpret_cast<const float (*)[16]>(a_values));
			if (Recording())
				Stream().Add(Op, a_values, sizeof(float) * Floats);
		}

		void SetCxform(void*, const float* a_cxform)
		{
			if (!Mirroring())
				return;
			std::memcpy(Rec().mirror.cxform, a_cxform, sizeof(Rec().mirror.cxform));
			if (Recording())
				Stream().Add(UiOp::SetCxform, a_cxform, sizeof(float) * 8);
		}

		void SetWorld3D(void*, const float* a_world)
		{
			if (!Mirroring())
				return;
			auto& recorder = Rec();
			recorder.world = a_world;
			if (a_world)
				recorder.worldPending = true;
			else if (Recording())
				Stream().Add(UiOp::SetWorld3D);
		}

		void SetVertexData(void*, const void* a_data, std::int32_t a_count, std::int32_t a_format, void*)
		{
			if (!Mirroring())
				return;
			Rec().mirror.SetVertexData(a_data, a_count, a_format);
			Rec().vertexPending = true;
		}

		void SetIndexData(void*, const void* a_data, std::int32_t a_count, std::int32_t a_format, void*)
		{
			if (!Mirroring())
				return;
			Rec().mirror.SetIndexData(a_data, a_count, a_format);
			Rec().indexPending = true;
		}

		void LineStyleDisable(void*)
		{
			if (!Mirroring())
				return;
			Rec().mirror.LineStyleDisable();
			if (Recording())
				Stream().Add(UiOp::LineStyleDisable);
		}

		void LineStyleColor(void*, const std::uint32_t* a_color)
		{
			if (!Mirroring())
				return;
			Rec().mirror.LineStyleColor(*a_color);
			if (Recording())
				Stream().Add<UiOp::LineStyleColor>({ .colour = *a_color });
		}

		void FillStyleDisable(void*)
		{
			if (!Mirroring())
				return;
			Rec().mirror.FillStyleDisable();
			if (Recording())
				Stream().Add(UiOp::FillStyleDisable);
		}

		void FillStyleColor(void*, const std::uint32_t* a_color)
		{
			if (!Mirroring())
				return;
			Rec().mirror.FillStyleColor(*a_color);
			if (Recording())
				Stream().Add<UiOp::FillStyleColor>({ .colour = *a_color });
		}

		void FillStyleBitmap(void*, const FillTexture* a_texture)
		{
			if (!Mirroring())
				return;
			Rec().mirror.FillStyleBitmap(*a_texture);
			if (Recording())
				Stream().Add(UiOp::FillStyleBitmap, a_texture, sizeof(FillTexture));
		}

		void FillStyleGouraud(void*, std::int32_t a_type, const FillTexture* a_texture0, const FillTexture* a_texture1, const FillTexture* a_texture2)
		{
			if (!Mirroring())
				return;
			Rec().mirror.FillStyleGouraud(a_type, a_texture0, a_texture1, a_texture2 != nullptr);
			if (!Recording())
				return;
			FillTexture textures[2]{};
			if (a_texture0)
				textures[0] = *a_texture0;
			if (a_texture1)
				textures[1] = *a_texture1;
			Stream().Add<UiOp::FillStyleGouraud>(
				{ .type = a_type, .texture0 = a_texture0 != nullptr, .texture1 = a_texture1 != nullptr, .texture2 = a_texture2 != nullptr }, textures, sizeof(textures));
		}

		/** @brief CreateTextureYUV (SE 82833 / AE 84954): only GFx's video player asks, and Skyrim does not link it. */
		RE::GTexture* CreateTextureYUV(void*)
		{
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::warn("[ORG] Scaleform: GFx asked for a YUV texture, which CS does not make (the D3D1x renderer's is for GFx's video player)");
			return nullptr;
		}

		/** @brief ReleaseTempRenderTargets (SE 82895 / AE 85012). CS's temp targets have no memory of their own to give back. */
		void ReleaseTempRenderTargets(void*, std::uint32_t) {}

		/** @brief GetRenderCaps (SE 82852 / AE 84973). */
		bool GetRenderCaps(void*, std::uint32_t* a_caps)
		{
			if (!UiResources::VideoModeSet())
				return false;
			a_caps[0] = 0xC8F384;  // cap bits
			a_caps[1] = 0x1B;      // blend modes
			a_caps[2] = 0x36B;     // vertex formats
			a_caps[3] = 0x800;     // max texture size
			return true;
		}

		/** @brief CheckFilterSupport (SE 82825 / AE 84948): multi-pass (3) for large or multi-pass blurs, else one pass (1). */
		std::uint32_t CheckFilterSupport(void*, const std::uint8_t* a_params)
		{
			constexpr float kOnePassArea = 32.0f;  // SE 237628
			float blurX = 0.0f, blurY = 0.0f;
			std::uint32_t passes = 0;
			std::memcpy(&blurX, a_params + 4, sizeof(blurX));
			std::memcpy(&blurY, a_params + 8, sizeof(blurY));
			std::memcpy(&passes, a_params + 0xC, sizeof(passes));
			return (passes > 1 || kOnePassArea < blurY * blurX) ? 3u : 1u;
		}

		/** @brief GetRenderStats (SE 82853). CS keeps none. */
		void GetRenderStats(void*, std::uint8_t* a_stats, bool)
		{
			if (a_stats)
				std::memset(a_stats, 0, 0x14);
		}

		/** @brief ReleaseResources (SE 82893), for a device reset, which CS never has. */
		void ReleaseResources(void*)
		{
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::info("[ORG] Scaleform: GFx asked the renderer to release its resources; CS's UI objects stay valid (the device is never reset)");
		}

		/** @brief SetDependentVideoMode (SE 82918 / AE 85033). */
		void SetDependentVideoMode(void*, ID3D11Device* a_device, ID3D11DeviceContext* a_context, std::uint32_t)
		{
			UiResources::SetVideoMode(a_device, a_context);
		}

		/** @brief ResetVideoMode (SE 82908). */
		bool ResetVideoMode(void*)
		{
			UiResources::ResetVideoMode();
			return true;
		}

		/** @brief GetDisplayStatus (SE 82824): 1 until a video mode is set. */
		std::uint32_t GetDisplayStatus(void*)
		{
			return UiResources::VideoModeSet() ? 0u : 1u;
		}

		/** @brief PushRenderTarget (SE 82887): draws go into the target, with a camera for its frame and no world matrix. */
		void PushRenderTarget(void* a_renderer, const float* a_frame, void* a_target)
		{
			if (!a_frame || !a_target)
				RenderGraph::Fatal("Scaleform", "GFx pushed a render target without a frame or a target");
			const PushedTarget pushed = ReadPushedTarget(a_target);
			auto& recorder = Rec();
			auto& frame = recorder.pushed.emplace_back();
			std::memcpy(frame.view, recorder.mirror.view3D, sizeof(frame.view));
			std::memcpy(frame.perspective, recorder.mirror.perspective3D, sizeof(frame.perspective));
			frame.world = recorder.world;
			if (Recording()) {
				auto& stream = Stream();
				stream.NoteTexture(pushed.texture);
				stream.Add<UiOp::PushRenderTarget>({ .width = pushed.width, .height = pushed.height }, a_frame,
						  sizeof(float) * 4)
					.key = pushed.texture;
			}
			// The D3D1x push's field of view and Y flip (SE 291823 holds 55).
			constexpr float kPushFov = 55.0f;
			float view[16]{}, perspective[16]{};
			for (int i = 0; i < 4; ++i)
				view[i * 5] = perspective[i * 5] = 1.0f;
			using MakeViewAndPerspFn = void (*)(void*, const float*, float*, float*, float, bool);
			Original<MakeViewAndPerspFn>(kMakeViewAndPersp3D)(a_renderer, a_frame, view, perspective, kPushFov, true);
			SetFloats<UiOp::SetView3D, 16>(a_renderer, view);
			SetFloats<UiOp::SetPerspective3D, 16>(a_renderer, perspective);
			SetWorld3D(a_renderer, nullptr);
		}

		RE::GTexture* PushTempRenderTarget(void* a_renderer, const float* a_frame, std::uint32_t a_width, std::uint32_t a_height, bool)
		{
			auto* target = UiResources::AcquireTempTarget(a_renderer, a_width, a_height);
			PushRenderTarget(a_renderer, a_frame, target);
			return target->target;
		}

		/** @brief PopRenderTarget (SE 82882). */
		void PopRenderTarget(void* a_renderer)
		{
			auto& pushed = Rec().pushed;
			if (pushed.empty())
				RenderGraph::Fatal("Scaleform", "GFx popped a render target it never pushed");
			const auto frame = pushed.back();
			pushed.pop_back();
			if (Recording())
				Stream().Add(UiOp::PopRenderTarget);
			SetFloats<UiOp::SetView3D, 16>(a_renderer, frame.view);
			SetFloats<UiOp::SetPerspective3D, 16>(a_renderer, frame.perspective);
			SetWorld3D(a_renderer, frame.world);
		}

		/** @brief Holds the lock the engine draws its movies under (BSScaleformManager's renderer). */
		class MovieLock
		{
		public:
			MovieLock() :
				renderer(RE::BSScaleformManager::GetSingleton()->renderer)
			{
				static const REL::Relocation<void (*)(void*)> lock{ RELOCATION_ID(80605, 82732) };
				lock(renderer);
			}
			~MovieLock()
			{
				static const REL::Relocation<void (*)(void*)> unlock{ RELOCATION_ID(80606, 82733) };
				unlock(renderer);
			}
			MovieLock(const MovieLock&) = delete;
			MovieLock& operator=(const MovieLock&) = delete;

		private:
			void* renderer;
		};

		/**
		 * @brief An offscreen menu's PreDisplay. The engine calls it before the world, through the offscreen menus' loop (SE 79948 / AE 82085).
		 * It runs at DrawInterface's start instead, inside the UI stage. Nothing in the world reads what it draws.
		 * - BookMenu::PreDisplay (SE 50121 / AE 51052): the book's pages into kBOOK_TEXT_n.
		 * - MapMenu::PreDisplay (SE 52216 / AE 53103, vtable slot 7): the local map into kLOCAL_MAP, while it shows.
		 *
		 * The targets have memory only while their menu is open (MemoryDemand). Every call draws everything again, so one before the memory is
		 * there can be left out.
		 */
		template <Frame::MemoryDemand::Use Memory, Util::MenuState::Menu Menu>
		struct OffscreenPreDisplay
		{
			static void thunk(void* a_menu)
			{
				if (running || (!FrameAnchors::IsRenderOwner() && !Native::RenderThread::InPreDisplay()))
					return func(a_menu);
				Frame::MemoryDemand::Want(Memory);
				due.Set(a_menu);
			}

			/** @brief Makes the call the loop left, at DrawInterface's start. a_repeat: a repeated render, whose displays come from a stream. */
			static void RunDue(bool a_repeat = false)
			{
				// The UI job is joined and this is the thread that would handle messages, so the stack stays as it is through the call.
				auto* menu = due.Take(CS_ENGINE_READ(UI, RE::UI::GetSingleton())->menuStack);
				// The targets keep their memory a while after the menu closes, and with it what the menu drew before this opening. Menus
				// open on this thread, so none does between here and the scene.
				const auto openings = Util::MenuState::Openings(Menu);
				if (std::exchange(opening, openings) != openings || !Frame::MemoryDemand::Held(Memory)) {
					called = false;
					drawn.store(false, std::memory_order_relaxed);
				}
				// A repeat's stream has no displays of a call that was left out.
				if (!menu || !Frame::MemoryDemand::Held(Memory) || (a_repeat && !called))
					return;
				// DrawInterface keeps the bound target and depth when one is set, so the pages' targets must not stay bound.
				auto& shadow = CS_ENGINE_READ(ShadowState, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
				const auto target = shadow.renderTargets[0];
				const auto depth = shadow.depthStencil;
				const auto slice = shadow.depthStencilSlice;
				const auto heldBack = Count().heldBack.load(std::memory_order_relaxed);
				running = true;
				{
					const MovieLock movies;
					func(menu);
				}
				running = false;
				called = true;
				// Each display is replayed at its end, inside the call. One that had to wait is drawn by a later call.
				if (Count().heldBack.load(std::memory_order_relaxed) == heldBack)
					drawn.store(true, std::memory_order_relaxed);
				if (shadow.renderTargets[0] != target || shadow.depthStencil != depth || shadow.depthStencilSlice != slice) {
					shadow.renderTargets[0] = target;
					shadow.setRenderTargetMode[0] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
					shadow.depthStencil = depth;
					shadow.depthStencilSlice = slice;
					shadow.setDepthStencilMode = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
					shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
				}
			}

			static inline DueMenu due;
			static inline bool running = false;
			/** @brief The menu's opening that called and drawn are about (MenuState::Openings). */
			static inline std::uint32_t opening = 0;
			/** @brief Whether the menu was called since it opened and its targets have their memory. */
			static inline bool called = false;
			/** @brief Whether a call since then drew everything into that memory. */
			static inline std::atomic<bool> drawn{ false };
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using BookPreDisplay = OffscreenPreDisplay<Frame::MemoryDemand::Use::Book, Util::MenuState::Menu::Book>;
		using MapPreDisplay = OffscreenPreDisplay<Frame::MemoryDemand::Use::LocalMap, Util::MenuState::Menu::Map>;

		/** @brief Marks the thread's allocations as the UI's, as DrawInterface does. */
		class UiMemoryContext
		{
		public:
			UiMemoryContext() :
				saved(std::exchange(RE::GetStaticTLSData()->taskFlag, 0x46))
			{}
			~UiMemoryContext() { RE::GetStaticTLSData()->taskFlag = saved; }
			UiMemoryContext(const UiMemoryContext&) = delete;
			UiMemoryContext& operator=(const UiMemoryContext&) = delete;

		private:
			std::uint32_t saved;
		};

		/**
		 * @brief MenuManager::DrawInterface's display loop (SE 79947 / AE 82084) without its render state: the binds, ApplyState, the viewports
		 * and the closing ISCopy. ReplaySnapshotUi applies the binds' rule. It ends with the returns of the render pass free list.
		 */
		void DisplayMenus(void* a_ui)
		{
			auto* ui = static_cast<RE::UI*>(a_ui);
			if (!ui->GetRuntimeData().menuSystemVisible)
				return;
			const UiMemoryContext context;
			static const REL::Relocation<RE::BSSpinLock*> stackLock{ RELOCATION_ID(525557, 412033) };
			{
				const MovieLock movies;
				const RE::BSSpinLockGuard guard(*stackLock.get());
				auto& stack = ui->menuStack;
				if (!stack.empty()) {
					std::uint32_t first = stack.size() - 1;
					while (first > 0 && !stack[first]->TopmostRenderedMenu())
						--first;
					for (std::uint32_t i = first; i < stack.size(); ++i)
						if (const auto& menu = stack[i]) {
							// A plugin's PostDisplay hook may also draw from its Present hook, which can run on another thread.
							constexpr std::size_t kPostDisplay = 6;
							const auto* postDisplay = (*reinterpret_cast<void* const* const*>(menu.get()))[kPostDisplay];
							const auto serial = Tripwire::ForeignDraws::SerializeForeignHook(postDisplay);
							menu->PostDisplay();
						}
				}
			}
			static const REL::Relocation<void (*)()> returnPasses{ RELOCATION_ID(100722, 107502) };
			returnPasses();
		}

		/** @brief The UI point's scope: Upscaling's PostDisplay (the full resolution viewport and camera), and temporal off. Render owner. */
		struct UiPoint
		{
			UiPoint()
			{
				auto& upscaling = globals::features::upscaling;
				if (upscaling.loaded)
					upscaling.PostDisplay();
				globals::state->UpdateSharedData(false);
				temporal = Util::GetTemporal();
				Util::SetTemporal(false);
			}
			~UiPoint() { Util::SetTemporal(temporal); }
			UiPoint(const UiPoint&) = delete;
			UiPoint& operator=(const UiPoint&) = delete;
			bool temporal = false;
		};

		void (*g_offscreenDraw)(bool) = nullptr;

		/**
		 * @brief The menus' 3D scenes the engine lists (UI3DSceneManager's light schemes) and the menus on the stack, as one number. 0
		 * without a current scheme and for a loading screen's.
		 */
		std::uint64_t MenuScenesKey()
		{
			const auto* manager = CS_ENGINE_READ(UI, RE::UI3DSceneManager::GetSingleton());
			const auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
			if (!manager || !ui)
				return 0;
			const auto& schemes = manager->GetSchemeData();
			if (schemes.currentlightScheme == RE::INTERFACE_LIGHT_SCHEME::kJournal || schemes.currentlightScheme == RE::INTERFACE_LIGHT_SCHEME::kLoading)
				return 0;
			Util::Fnv1a key;
			key.Mix(static_cast<std::uint64_t>(schemes.currentlightScheme));
			key.Mix(static_cast<std::uint64_t>(schemes.lightSchemes.size()));
			for (const auto scheme : schemes.lightSchemes)
				key.Mix(static_cast<std::uint64_t>(scheme));
			for (const auto& menu : ui->menuStack)
				key.Mix(menu.get());
			return key.Value() ? key.Value() : 1;
		}

		/**
		 * @brief Which listed menu scenes are really drawn. When a plugin starts a second scene inside a menu, the engine can leave a scheme
		 * current that nothing draws. Every menu with a scene calls UI3DSceneManager::Render from each DrawInterface, so an inline one without
		 * a call says the list is a leftover, until the list or the menus change. Game thread, in game updates.
		 */
		struct MenuSceneUse
		{
			std::uint64_t leftover = 0;  // MenuScenesKey's value that drew no scene. 0: none
			std::uint64_t drawn = 0;     // the last value that drew one, which is never a leftover
			bool asked = false;          // a scene was asked for in the DrawInterface that runs
		};
		MenuSceneUse g_menuSceneUse;

		/**
		 * @brief Whether a menu's 3D scene can draw in this DrawInterface. A menu's light scheme is current while the menu exists, but the
		 * loading menu never takes the Mist Menu's back, so there the Mist Menu itself answers. It can be open some updates before a load
		 * pauses the game.
		 */
		bool MenuSceneUp()
		{
			const auto* manager = CS_ENGINE_READ(UI, RE::UI3DSceneManager::GetSingleton());
			if (!manager)
				return false;
			const auto scheme = manager->GetSchemeData().currentlightScheme;
			if (scheme == RE::INTERFACE_LIGHT_SCHEME::kLoading)
				return RE::MistMenu::GetSingleton() != nullptr;
			return scheme != RE::INTERFACE_LIGHT_SCHEME::kJournal && MenuScenesKey() != g_menuSceneUse.leftover;
		}

		struct DrawInterface
		{
			/** @brief MenuManager::DrawInterface (SE 79947 / AE 82084). */
			static void thunk(void* a_manager)
			{
				// Another plugin's redirect of DrawFrame's interface call, called by CS's game frame after the interface's record.
				if (Native::RenderThread::InInterfaceRedirect())
					return;
				if (!FrameAnchors::IsRenderOwner())
					return func(a_manager);
				const auto snapshot = Snapshot::InGameUpdate() ? Snapshot::Building() : Snapshot::Current();
				if (snapshot && RecordsUiOnly(*snapshot)) {
					RecordOnly(a_manager, *snapshot);
					ReplaySnapshotUi(*snapshot);
					return;
				}
				PerDisplay(a_manager, snapshot.get());
			}

			/** @brief Records GFx's calls into a_snapshot's holder. When that has a stream this is a repeated render, and nothing is recorded. */
			static void RecordOnly(void* a_manager, const Snapshot::FrameSnapshot& a_snapshot, void (*a_body)(void*) = nullptr)
			{
				const auto body = a_body ? a_body : func.get();
				const auto& holder = a_snapshot.ui;
				if (!holder)
					RenderGraph::Fatal("Scaleform", "a record-only DrawInterface for a snapshot without a UI stream holder");
				if (g_recordOnly.fetch_add(1, std::memory_order_relaxed) == 0)
					logger::info("[ORG] Scaleform: first record-only DrawInterface (snapshot {}): GFx's calls are recorded, the UI point replays them after it",
						a_snapshot.id);
				auto& recorder = Rec();
				const UiModeScope mode(UiMode::RecordOnly);
				if (auto repeat = holder->Get()) {
					recorder.repeat = std::move(repeat);
					body(a_manager);
					recorder.repeat.reset();
					return;
				}
				body(a_manager);
				if (auto finished = FinishStream())
					holder->Set(std::move(finished));
			}

			/**
			 * @brief The render owner records and replays each display at its EndDisplay, so menu scenes and ImageSpace effects draw between them.
			 * A repeated render draws each display from the snapshot's stream instead.
			 */
			static void PerDisplay(void* a_manager, const Snapshot::FrameSnapshot* a_snapshot)
			{
				g_perDisplay.fetch_add(1, std::memory_order_relaxed);
				const UiPoint point;
				auto& recorder = Rec();
				auto& replay = Replayer();
				const Snapshot::UiCommandStream* holder = a_snapshot ? a_snapshot->ui.get() : nullptr;
				const auto repeat = holder ? holder->Get() : nullptr;
				if (repeat) {
					recorder.repeat = repeat;
					RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::exchange(replay.stream, nullptr));
				}
				{
					const UiModeScope mode(UiMode::PerDisplay);
					if (g_offscreenDraw)
						g_offscreenDraw(static_cast<bool>(MapPreDisplay::due) || (a_snapshot && a_snapshot->menus.map));
					BookPreDisplay::RunDue(repeat != nullptr);
					MapPreDisplay::RunDue(repeat != nullptr);
					const bool update = Snapshot::InGameUpdate();
					const std::uint64_t scenes = update ? MenuScenesKey() : 0;
					if (update)
						g_menuSceneUse.asked = false;
					func(a_manager);
					if (scenes && !g_menuSceneUse.asked && scenes != g_menuSceneUse.drawn && std::exchange(g_menuSceneUse.leftover, scenes) != scenes)
						logger::info("[ORG] Scaleform: a menu's 3D scene is still listed, but no menu draws it: the interface is recorded alone again");
				}
				if (repeat) {
					RunReplay(repeat);
					recorder.repeat.reset();
					return;
				}
				if (recorder.stream)
					RunReplay(recorder.stream);
				auto finished = FinishStream();
				if (finished && holder)
					holder->Set(std::exchange(finished, nullptr));
				// A stream no snapshot took still went to the GPU through its replay.
				RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::move(finished));
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Fatal when a slot holds another function of the game. A plugin's hook passes. */
		void CheckRenderer(void* const* a_vtable)
		{
			const std::pair<Slot, REL::RelocationID> checks[] = {
				{ kBeginDisplay, REL::RelocationID(82819, 84942) },
				{ kEndDisplay, REL::RelocationID(82841, 84962) },
				{ kDrawIndexedTriList, REL::RelocationID(82838, 84959) },
				{ kDrawBitmaps, REL::RelocationID(82835, 84956) },
				{ kBeginSubmitMask, REL::RelocationID(82820, 84943) },
			};
			for (const auto& [slot, id] : checks)
				if (const auto held = reinterpret_cast<std::uintptr_t>(a_vtable[slot]); held != id.address() && !CodeCheck::IsHook(held))
					RenderGraph::Fatal("Scaleform", fmt::format("the renderer is not the GRendererD3D1x CS knows: its {} is another function", magic_enum::enum_name(slot)));
		}

		/** @brief Puts CS's vtable on the renderer. */
		void Wrap(void* a_renderer)
		{
			auto** vtable = *static_cast<void***>(a_renderer);
			CheckRenderer(vtable);
			std::memcpy(g_original.data(), vtable - 1, sizeof(g_original));
			g_vtable = g_original;
			auto set = [](Slot a_slot, auto a_function) {
				auto& entry = g_vtable[a_slot + 1];
				if (const auto held = reinterpret_cast<std::uintptr_t>(entry); CodeCheck::IsHook(held))
					logger::warn("[ORG] Scaleform: {} has a hook on the renderer's {}; Community Shaders draws the menus itself, so that hook does not run",
						CodeCheck::ModuleName(held), magic_enum::enum_name(a_slot));
				entry = reinterpret_cast<void*>(a_function);
			};
			set(kSetDisplayRenderTarget, &SetDisplayRenderTarget);
			set(kPushRenderTarget, &PushRenderTarget);
			set(kPopRenderTarget, &PopRenderTarget);
			set(kPushTempRenderTarget, &PushTempRenderTarget);
			set(kBeginDisplay, &BeginDisplay);
			set(kEndDisplay, &EndDisplay);
			set(kPushBlendMode, &PushBlendMode);
			set(kPopBlendMode, &PopBlendMode);
			set(kDrawIndexedTriList, &DrawIndexedTriList);
			set(kDrawLineStrip, &DrawLineStrip);
			set(kDrawBitmaps, &DrawBitmaps);
			set(kBeginSubmitMask, &BeginSubmitMask);
			set(kEndSubmitMask, &EndSubmitMask);
			set(kDisableMask, &DisableMask);
			set(kDrawBlurRect, &DrawBlurRect);
			set(kDrawColorMatrixRect, &DrawColorMatrixRect);
			set(kSetMatrix, &SetFloats<UiOp::SetMatrix, 6>);
			set(kSetUserMatrix, &SetFloats<UiOp::SetUserMatrix, 6>);
			set(kSetCxform, &SetCxform);
			set(kSetPerspective3D, &SetFloats<UiOp::SetPerspective3D, 16>);
			set(kSetView3D, &SetFloats<UiOp::SetView3D, 16>);
			set(kSetWorld3D, &SetWorld3D);
			set(kSetVertexData, &SetVertexData);
			set(kSetIndexData, &SetIndexData);
			set(kLineStyleDisable, &LineStyleDisable);
			set(kLineStyleColor, &LineStyleColor);
			set(kFillStyleDisable, &FillStyleDisable);
			set(kFillStyleColor, &FillStyleColor);
			set(kFillStyleBitmap, &FillStyleBitmap);
			set(kFillStyleGouraud, &FillStyleGouraud);
			UiResources::Install();
			set(kGetRenderCaps, &GetRenderCaps);
			set(kCreateTexture, &UiResources::CreateTexture);
			set(kCreateTextureYUV, &CreateTextureYUV);
			set(kCreateRenderTarget, &UiResources::CreateRenderTarget);
			set(kReleaseTempRenderTargets, &ReleaseTempRenderTargets);
			set(kCheckFilterSupport, &CheckFilterSupport);
			set(kGetRenderStats, &GetRenderStats);
			set(kReleaseResources, &ReleaseResources);
			set(kSetDependentVideoMode, &SetDependentVideoMode);
			set(kResetVideoMode, &ResetVideoMode);
			set(kGetDisplayStatus, &GetDisplayStatus);
			set(kGetDevice, +[](void*) { return UiResources::Device(); });
			set(kGetContext, +[](void*) { return UiResources::Context(); });
			*static_cast<void***>(a_renderer) = g_vtable.data() + 1;
			logger::info("[ORG] Scaleform: the renderer has CS's vtable; it records the UI stream, whose replay is drawn on the render graph");
		}

		/** @brief The renderer's factory, SE 82831 / AE 84952, called by BSScaleformManager::InitRenderer (SE 80603 / AE 82730). */
		struct CreateRenderer
		{
			static void* thunk()
			{
				void* renderer = func();
				if (renderer)
					Wrap(renderer);
				return renderer;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool OpenStreamReads(const RE::GTexture* a_texture)
	{
		// Only the thread that records the UI may look at its stream.
		if (t_uiMode == UiMode::None || !Rec().stream)
			return false;
		const auto& stream = *Rec().stream;
		const auto named = stream.named.find(a_texture);
		if (named == stream.named.end())
			return false;
		return stream.textures[named->second].view == ReadTextureInfo(a_texture).view;
	}

	bool OpenStreamDrew(const RE::GTexture* a_texture, const float (&a_uv)[4])
	{
		if (!OpenStreamReads(a_texture))
			return false;
		const auto& stream = *Rec().stream;
		const auto& view = stream.textures[stream.named.find(a_texture)->second].view;
		// Back to where the stream first named the texture with this view.
		for (auto it = stream.commands.rbegin(); it != stream.commands.rend(); ++it) {
			if (it->key != a_texture)
				continue;
			if (it->op == UiOp::Texture && stream.textures[it->Get<UiOp::Texture>().info].view != view)
				return false;
			if (it->op != UiOp::DrawBitmaps)
				continue;
			const auto count = it->Get<UiOp::DrawBitmaps>().count;
			const auto* bitmaps = count > 0 ? &PayloadAs<BitmapDesc>(stream, *it) : nullptr;
			for (std::int32_t i = 0; i < count; ++i) {
				const auto& uv = bitmaps[i].texCoords;
				if (uv[0] < a_uv[2] && uv[2] > a_uv[0] && uv[1] < a_uv[3] && uv[3] > a_uv[1])
					return true;
			}
		}
		return false;
	}

	void Install()
	{
		logger::info("[ORG] Scaleform: hooking the renderer's factory");
		stl::detour_thunk<CreateRenderer>(REL::RelocationID(82831, 84952));
		stl::detour_thunk<DrawInterface>(REL::RelocationID(79947, 82084));
		stl::detour_thunk<BookPreDisplay>(REL::RelocationID(50121, 51052));
		// MapMenu::PreDisplay is a jump into its local map menu's, so the vtable slot is replaced.
		REL::Relocation<std::uintptr_t> mapMenu{ RE::VTABLE_MapMenu[0] };
		MapPreDisplay::func = mapMenu.write_vfunc(7, MapPreDisplay::thunk);
		if (!DrawInterface::func.address() || !BookPreDisplay::func.address())
			RenderGraph::Fatal("Scaleform", "DrawInterface or BookMenu::PreDisplay could not be hooked");
	}

	bool BookPagesDrawn()
	{
		return !BookPreDisplay::func.address() || BookPreDisplay::drawn.load(std::memory_order_relaxed);
	}

	std::string DescribeCensus()
	{
		auto& counters = Count();
		std::string out;
		{
			std::scoped_lock lock(counters.mutex);
			out += fmt::format("  displays: {} on the graph, {} with draws left out, {} not on the graph; {} graph segments ({} into scratch images)\n",
				counters.graph.load(), counters.mixed.load(), counters.lost.load(), counters.segments.load(), counters.scratchSegments.load());
			for (const auto& [reason, count] : counters.reasons)
				out += fmt::format("  left out or lost: {} x {}\n", count, reason);
		}
		out += fmt::format("  seen: {} 3D draws, {} blur filters, {} colour matrices, {} pushed targets\n", counters.draws3D.load(),
			counters.blurs.load(), counters.colorMatrices.load(), counters.pushes.load());
		out += fmt::format(
			"  streams: {} finished, {} replays started; DrawInterface {} record-only, {} per display; {} GFx calls on the render owner outside DrawInterface, "
			"{} on other threads outside a UI producer (dropped); {} engine render calls inside a record-only DrawInterface\n",
			g_streamsFinished.load(), g_streamsReplayed.load(), g_recordOnly.load(), g_perDisplay.load(), g_strayCalls.load(), g_offProducerCalls.load(), g_otherWork.load());
		out += fmt::format("  {}\n", Passes::DescribeInstances());
		out += fmt::format("  uploads: next stream {}, applied through stream {}; {} textures given new memory after a draw read them\n", UiResources::UploadSequence(),
			UiResources::AppliedSequence(), UiResources::NewVersions());
		return out;
	}

	void ProduceUi(RE::UI* a_ui)
	{
		const auto& snapshot = Snapshot::Building();
		if (!snapshot)
			RenderGraph::Fatal("Scaleform", "a game-side UI producer before the first game update's snapshot");
		DrawInterface::RecordOnly(a_ui, *snapshot, &DisplayMenus);
	}

	bool RecordsUiOnly(const Snapshot::FrameSnapshot& a_snapshot)
	{
		if (!Snapshot::InGameUpdate() || a_snapshot.kind != Snapshot::FrameKind::World || a_snapshot.menus.paused || a_snapshot.menus.map ||
			BookPreDisplay::due || MapPreDisplay::due)
			return false;
		// A menu the update's UI jobs opened after the capture draws in this DrawInterface already (its first frame), so the menus
		// are asked again here. The UI is game state and DrawInterface's start is a capture point.
		auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
		return ui && !ui->GameIsPaused() && !ui->IsMenuOpen(RE::MapMenu::MENU_NAME) && !MenuSceneUp();
	}

	void ReplaySnapshotUi(const Snapshot::FrameSnapshot& a_snapshot, RE::RENDER_TARGET a_target)
	{
		if (!FrameAnchors::IsRenderOwner())
			RenderGraph::Fatal("Scaleform", "the UI point's replay off the render owner");
		const UiPoint point;
		// As DrawInterface binds: no bound target means kMAIN.
		if (auto* shadow = globals::game::shadowState; shadow && a_target == RE::RENDER_TARGET::kNONE) {
			auto& rss = shadow->GetRuntimeData();
			if (static_cast<std::int32_t>(rss.renderTargets[0]) == -1) {
				rss.renderTargets[0] = static_cast<std::remove_cvref_t<decltype(rss.renderTargets[0])>>(RE::RENDER_TARGET::kMAIN);
				rss.setRenderTargetMode[0] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
				rss.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
			}
		}
		// The map menu's frames are never recorded alone.
		if (g_offscreenDraw)
			g_offscreenDraw(false);
		const auto stream = a_snapshot.ui ? a_snapshot.ui->Get() : nullptr;
		if (!stream)
			return;
		auto& replay = Replayer();
		// So that a repeated render's replay starts from the header again.
		RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::exchange(replay.stream, nullptr));
		replay.target = a_target;
		RunReplay(stream);
	}

	bool InMapPreDisplay()
	{
		return MapPreDisplay::running;
	}

	void SetOffscreenDraw(void (*a_draw)(bool a_mapMenu))
	{
		g_offscreenDraw = a_draw;
	}

	bool BeginMenuScene()
	{
		if (t_uiMode != UiMode::None && Snapshot::InGameUpdate()) {
			g_menuSceneUse.asked = true;
			g_menuSceneUse.drawn = MenuScenesKey();
			g_menuSceneUse.leftover = 0;
		}
		NoteOtherUiWork("a menu scene");
		return t_uiMode != UiMode::RecordOnly;
	}

	void NoteEffectHeldBack()
	{
		Count().heldBack.fetch_add(1, std::memory_order_relaxed);
	}

	void NoteOtherUiWork(const char* a_what)
	{
		if (t_uiMode != UiMode::RecordOnly)
			return;
		if (g_otherWork.fetch_add(1, std::memory_order_relaxed) == 0)
			logger::warn("[ORG] Scaleform: {} inside a record-only DrawInterface: it draws before the UI point's displays instead of between them (counted in a capture's UI trace)", a_what);
	}
}
