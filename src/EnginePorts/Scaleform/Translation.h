#pragma once

// The translation of GRenderer calls into the graph's display list, which the renderer's vtable slots (Renderer.cpp) drive. For
// Renderer.cpp and Translation.cpp only.

#include "EnginePorts/Scaleform/Display.h"
#include "EnginePorts/Scaleform/GRendererLayout.h"
#include "EnginePorts/Scaleform/UiStream.h"

#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace RenderGraph::Engine::Scaleform::Translation
{
	using Layout::Field;
	using Layout::FillStyle;
	using Layout::FillTexture;

	constexpr std::size_t kSlots = 58;

	// Vtable slots CS takes. CommonLib numbers 0-45 the same way.
	enum Slot : std::size_t
	{
		kDestructor = 0,
		kGetRenderCaps = 1,
		kCreateTexture = 2,
		kCreateTextureYUV = 3,
		kCreateRenderTarget = 6,
		kSetDisplayRenderTarget = 7,
		kPushRenderTarget = 8,
		kPopRenderTarget = 9,
		kPushTempRenderTarget = 10,
		kReleaseTempRenderTargets = 11,
		kBeginDisplay = 12,
		kEndDisplay = 13,
		kSetMatrix = 14,
		kSetUserMatrix = 15,
		kSetCxform = 16,
		kPushBlendMode = 17,
		kPopBlendMode = 18,
		kSetPerspective3D = 21,
		kSetView3D = 22,
		kSetWorld3D = 23,
		kMakeViewAndPersp3D = 24,
		kSetVertexData = 27,
		kSetIndexData = 28,
		kDrawIndexedTriList = 30,
		kDrawLineStrip = 31,
		kLineStyleDisable = 32,
		kLineStyleColor = 33,
		kFillStyleDisable = 34,
		kFillStyleColor = 35,
		kFillStyleBitmap = 36,
		kFillStyleGouraud = 37,
		kDrawBitmaps = 38,
		kBeginSubmitMask = 40,
		kEndSubmitMask = 41,
		kDisableMask = 42,
		kCheckFilterSupport = 43,
		kDrawBlurRect = 44,
		kDrawColorMatrixRect = 45,
		kGetRenderStats = 48,
		kReleaseResources = 50,
		kSetDependentVideoMode = 53,
		kResetVideoMode = 54,
		kGetDisplayStatus = 55,
		kGetDevice = 56,
		kGetContext = 57,
	};

	// The renderer's 1/255 (DAT_141540648), used as it uses it so results match bit for bit.
	constexpr float kByteToUnit = 0.003921568859368563f;
	// GRenderer blend modes 0-14 to the renderer's blend states, from table 0x1417d4468.
	constexpr std::array<std::uint8_t, 15> kBlendStates{ 1, 1, 1, 4, 1, 5, 6, 1, 2, 3, 1, 7, 7, 1, 1 };
	constexpr std::uint32_t kBlendMultiply = 3;
	constexpr std::uint32_t kBlendDarken = 6;
	constexpr std::uint32_t kNoOffset = ~0u;
	constexpr std::uint32_t kViewportRenderTexture = 1;
	constexpr std::uint32_t kViewportScissor = 4;
	constexpr std::uint64_t kReportEvery = 1000;

	/** @brief GRenderer::BitmapDesc. */
	struct BitmapDesc
	{
		float coords[4];     // left, top, right, bottom
		float texCoords[4];  // same order
		std::uint32_t color;
	};
	static_assert(sizeof(BitmapDesc) == 0x24);

	/** @brief GViewport. */
	struct Viewport
	{
		std::int32_t bufferWidth, bufferHeight, left, top, width, height;
		std::int32_t scissorLeft, scissorTop, scissorWidth, scissorHeight;
		float scale, aspectRatio;
		std::uint32_t flags, padding;
	};
	static_assert(sizeof(Viewport) == 0x38);

	/** @brief Set once native mode's vtable owns every D3D1x slot but the destructor. */
	inline std::atomic<bool> g_ownsRenderer{ false };

	/** @brief The D3D11 renderer's own slots. Written once, before the renderer is used. */
	inline std::array<void*, kSlots + 1> g_original{};
	/** @brief CS's vtable. Element 0 is the word before the original's, so the object points at element 1. */
	inline std::array<void*, kSlots + 1> g_vtable{};

	template <class Fn>
	Fn Original(Slot a_slot)
	{
		return reinterpret_cast<Fn>(g_original[a_slot + 1]);
	}

	using SetMatrixFn = void (*)(void*, const float*);
	using SetBlendFn = void (*)(void*, std::uint32_t);
	using VoidFn = void (*)(void*);
	using DrawTrianglesFn = void (*)(void*, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t);
	using DrawLinesFn = void (*)(void*, std::int32_t, std::int32_t);
	using DrawBitmapsFn = void (*)(void*, const BitmapDesc*, std::int32_t, std::int32_t, std::int32_t, RE::GTexture*, const float*, void*);
	using MaskFn = void (*)(void*, std::int32_t);
	using BeginDisplayFn = void (*)(void*, const std::uint32_t*, const Viewport*, float, float, float, float);
	using DisplayTargetFn = void (*)(void*, void*, bool);
	using PushTargetFn = void (*)(void*, const float*, void*);
	using PushTempTargetFn = RE::GTexture* (*)(void*, const float*, std::uint32_t, std::uint32_t, bool);
	using BlurFn = void (*)(void*, RE::GTexture*, const float*, const float*, const void*);
	using ColorMatrixFn = void (*)(void*, RE::GTexture*, const float*, const float*, const float*);

	/**
	 * @brief The census of what became of each display, with left-out draws and segments counted by reason. A refused display goes
	 * to the D3D11 renderer, which draws nothing in native mode or under the flush latch. Any thread.
	 */
	struct Counters
	{
		std::mutex mutex;
		std::uint64_t graph = 0;
		std::uint64_t mixed = 0;
		std::uint64_t lost = 0;
		std::uint64_t segments = 0;
		std::uint64_t scratchSegments = 0;             // into a scratch image, for a GFx render target or a filter pass
		std::map<std::string, std::uint64_t> reasons;  // a whole display counts once
		// Seen counts: translated 3D draws, filter draws, pushed targets and display target switches inside displays.
		std::atomic<std::uint64_t> draws3D{ 0 }, blurs{ 0 }, colorMatrices{ 0 }, pushes{ 0 }, displayTargets{ 0 };
	};

	Counters& Count();

	/** @brief Logs native mode's DrawInterface counts and CS's UI objects with the census (Renderer.cpp). */
	void ReportNativeUi();

	void CountLost(const char* a_reason);

	/** @brief A vertex or index array a segment sets. GFx's memory is valid only while set, so it is copied at its first draw. */
	struct ArrayUse
	{
		const void* source = nullptr;
		std::int32_t count = 0;
		std::uint32_t elementSize = 0;
		std::uint32_t staging = kNoOffset;
	};

	struct Capture
	{
		bool active = false;
		Display display;
		std::vector<ArrayUse> arrays;
		std::int32_t vertexArray = -1;  // the ArrayUse the renderer's vertex fields hold now
		std::int32_t indexArray = -1;   // and its index fields
		std::uint32_t blendMode = 0;
		// The renderer's blend stack at +0x728, holding the mode before each push.
		std::vector<std::uint32_t> blendStack;
		bool inMask = false;
		std::int32_t maskLevel = 0;
		Stencil stencil = Stencil::Off;
		std::uint32_t stencilRef = 0;
		float viewMatrix[6]{};
		float texgen[4][4]{};  // the renderer keeps these between draws and displays
		std::unordered_map<ID3D11ShaderResourceView*, std::int32_t> textureIndex;
		/** @brief A render target GFx pushed inside the display, drawn into a scratch image. Holds what PopRenderTarget restores. */
		struct TargetFrame
		{
			float viewport[4];
			float viewMatrix[6];
			std::int32_t scratch;  // a scratch image, or -1 for the display's target
			bool inMask;
			std::int32_t maskLevel;
			Stencil stencil;
			std::uint32_t stencilRef;
		};
		std::vector<TargetFrame> targets;
		/** @brief A GFx texture drawn into a scratch image. Reads go to the scratch image with coordinates rescaled to its size. */
		struct Redirect
		{
			RE::GTexture* texture;
			std::int32_t scratch;
			float scaleU, scaleV;
			std::uint64_t serial;  // the oldest is reused first
		};
		std::vector<Redirect> redirects;
		std::uint64_t redirectSerial = 0;
		std::uint32_t pinnedScratch = 0;  // one bit per scratch image a filter holds between its passes
		// One bit per scratch image a segment was drawn into since AcquireScratch gave it out. Without it the image holds what an earlier
		// target or frame left, so nothing may read it, and the next segment into it clears it.
		std::uint32_t scratchFilled = 0;
		std::uint32_t leftOut = 0;
		std::uint32_t graphSegments = 0;
		// The pixel stage last bound, for a draw with the fill off, since ApplyFillStyle sets nothing then.
		// pixelKind 0 means none known yet.
		struct BoundFill
		{
			std::uint8_t pixelKind = 0;
			bool nullShader = false;
			RE::GTexture* textures[2] = { nullptr, nullptr };
			std::uint8_t samplers[2] = { 0, 0 };
			float cxmul[4]{};
			float cxadd[4]{};
		} boundFill;
		std::uint8_t boundVertexKind = 1;  // DrawIndexedTriList keeps it for some draws
	};

	/** @brief The display being captured: guest's field path, or native's UI stream replay. */
	Capture& Current();

	bool Capturing();

	std::uint32_t IndexSize(std::uint32_t a_dxgiFormat);

	/** @brief Whether the UI stage holds the displays. Then no D3D11 renderer draws one in the graph's place. */
	bool StageDrawsDisplays();

	/** @brief Draws the segment on the graph, or counts it left out. A refusal not caused by schedule lag is a mismatch in native mode. */
	void Flush();

	/**
	 * @brief A pushed target's frame as CS keeps it in native mode: the D3D1x push saves the target and the 3D matrices (SE 82887),
	 * and the pop sets them back (SE 82882).
	 */
	struct PushedFrame
	{
		void* target = nullptr;
		float view[16]{};
		float perspective[16]{};
		const float* world = nullptr;
	};

	/** @brief GFx's render target stack in native mode, which the D3D1x renderer keeps at +0x740 and +0x748. Any thread GFx renders on. */
	struct NativeTargetStack
	{
		void* current = nullptr;
		std::vector<PushedFrame> pushed;
	};

	NativeTargetStack& NativeTargets();

	/** @brief A GFx render target's views: the RTV at +0x50 and the DSV at +0x58. */
	bool ReadTargetViews(void* a_target, DisplayTargets& a_out);

	/** @brief The renderer's current render target's views. */
	bool ReadRendererTarget(void* a_renderer, DisplayTargets& a_out);

	/** @brief What ReadEngineTargets found. */
	enum class EngineTargets : std::uint8_t
	{
		Read,      // the shadow state's target and depth
		None,      // no renderer, or a target without a texture: the display has no targets
		Renderer,  // the shadow state names no target with a view: GFx's current target stands in
	};

	/**
	 * @brief The targets UI::DrawInterface bound, read from the engine's shadow state because the context's state is stale under
	 * the flush latch. At record time DrawInterface is a game-side producer, so those are capture-point reads. A
	 * record-only stream reads them at its replay instead (a_atReplay), on the render owner. a_target is the colour target when the
	 * caller knows it, and kNONE to read it from the shadow state.
	 */
	EngineTargets ReadEngineTargets(DisplayTargets& a_out, bool a_atReplay, RE::RENDER_TARGET a_target = RE::RENDER_TARGET::kNONE);

	/** @brief A display's targets at record time: the engine's, or GFx's current target for a render texture display. */
	bool ReadTargets(void* a_renderer, DisplayTargets& a_out, bool a_renderTexture);

	void ClearDisplay();

	/** @brief Ends the display in progress. Guest writes the blend mode back, so the D3D11 renderer agrees with GFx. */
	void FinishCapture(RendererState& a_state);

	enum class Begun : std::uint8_t
	{
		Captured,
		Empty,    // no video mode: the D3D11 renderer draws nothing either
		Refused,  // counted; guest's D3D11 renderer draws it unless a stage holds displays
	};

	/**
	 * @brief BeginDisplay (SE 82819 / AE 84942) on the render owner. a_targets is null when no target is bound. Draws the
	 * background, which leaves the identity matrix set.
	 */
	Begun TranslateBeginDisplay(RendererState& a_state, std::uint32_t a_background, const Viewport& a_viewport, float a_x0, float a_x1, float a_y0, float a_y1,
		const DisplayTargets* a_targets);

	/**
	 * @brief Render owner: a texture of other plugins' draws (a UI layer, ForeignDraws::UiLayerView) that the next BeginDisplay draws
	 * first, under its background and movie, as the engine would have shown draws made before that display. It covers the screen:
	 * the display's viewport reads the matching part of it. The texture holds premultiplied colour at the swap chain's size. A null
	 * view, a display that is refused, empty or a render texture's, drops it.
	 */
	void QueueForeignLayer(winrt::com_ptr<ID3D11ShaderResourceView> a_view);

	/** @brief EndDisplay on the render owner: the last segment is drawn. */
	void TranslateEndDisplay(RendererState& a_state);

	/** @brief Whether SetDisplayRenderTarget splits the display: inside a captured display, outside any pushed target. */
	bool TakesDisplayTarget();

	/**
	 * @brief SetDisplayRenderTarget inside a display, after the segment so far was drawn. The rest draws onto the new target,
	 * a_targets, or is left out when it has no view.
	 */
	void TranslateSetDisplayTarget(const DisplayTargets* a_targets);

	/** @brief A pushed render target: its texture and the size its pusher asked for (+0x38, +0x60, +0x64). */
	struct PushedTarget
	{
		RE::GTexture* texture = nullptr;
		std::uint32_t width = 64;
		std::uint32_t height = 64;
	};

	PushedTarget ReadPushedTarget(void* a_target);

	/**
	 * @brief PushRenderTarget (SE 82887 / AE 85004) inside a captured display, after the segment so far was drawn. Draws until
	 * the matching pop go into a cleared scratch image on the graph.
	 */
	void TranslatePushRenderTarget(const RendererState& a_state, const float* a_frame, const PushedTarget& a_target);

	/** @brief Whether PopRenderTarget pops a target the capture pushed. */
	bool TakesPop();

	/** @brief PopRenderTarget (SE 82882 / AE 85001), after the pushed segment was drawn. Resumes the interrupted one. */
	void TranslatePopRenderTarget();

	/** @brief DrawBlurRect inside a captured display. */
	void TranslateBlurRect(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const void* a_params);

	/**
	 * @brief DrawColorMatrixRect as a graph draw with FILTER 23, or 24 for Multiply and Darken. The constants match what the
	 * D3D11 renderer writes at SE 0x140f5e840. A source the graph cannot read is left out.
	 */
	void CaptureColorMatrix(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const float* a_matrix);

	/** @brief GRenderer::BlurFilterParams, 17 dwords. DrawBlurRect (SE 82836) reads them from its fifth argument. */
	struct BlurParams
	{
		std::uint32_t flags;
		float blurX, blurY;
		std::uint32_t passes;
		float offsetX, offsetY;
		std::uint8_t color[4];   // B, G, R, A
		std::uint8_t color2[4];  // B, G, R, A
		float strength;
		float cxform[8];  // rMul, rAdd, gMul, gAdd, bMul, bAdd, aMul, aAdd
	};
	static_assert(sizeof(BlurParams) == 0x44);

	/** @brief PushBlendMode inside a captured display (BlendStackPush). */
	void TranslatePushBlendMode(std::uint32_t a_mode);

	/** @brief PopBlendMode inside a captured display (BlendStackPop). */
	void TranslatePopBlendMode();

	void TranslateDrawIndexedTriList(RendererState& a_state, std::int32_t a_base, std::int32_t a_start, std::int32_t a_triangles);

	void TranslateDrawLineStrip(RendererState& a_state, std::int32_t a_base, std::int32_t a_lines);

	/** @brief DrawBitmaps (SE 82835 / AE 84956). a_bitmaps starts at the first bitmap drawn. */
	void TranslateDrawBitmaps(RendererState& a_state, const BitmapDesc* a_bitmaps, std::int32_t a_count, RE::GTexture* a_texture, const float* a_matrix);

	void TranslateBeginSubmitMask(const RendererState& a_state, std::int32_t a_mode);

	void TranslateEndSubmitMask(const RendererState& a_state);

	void TranslateDisableMask(const RendererState& a_state);
}
