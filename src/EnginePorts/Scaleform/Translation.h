#pragma once

// Turns the UI stream's GRenderer calls into the graph's display list on the render owner. For Renderer.cpp and Translation.cpp only.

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

	// The renderer's 1/255 (SE 231895), used as it uses it so results match bit for bit.
	constexpr float kByteToUnit = 0.003921568859368563f;
	// GRenderer blend modes 0-14 to the renderer's blend states, from the table at SE 292132.
	constexpr std::array<std::uint8_t, 15> kBlendStates{ 1, 1, 1, 4, 1, 5, 6, 1, 2, 3, 1, 7, 7, 1, 1 };
	constexpr std::uint32_t kBlendMultiply = 3;
	constexpr std::uint32_t kBlendDarken = 6;
	constexpr std::uint32_t kNoOffset = ~0u;
	constexpr std::uint32_t kViewportRenderTexture = 1;
	constexpr std::uint32_t kViewportScissor = 4;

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

	/** @brief The D3D1x renderer's own slots. Written once, before the renderer is used. */
	inline std::array<void*, kSlots + 1> g_original{};
	/** @brief CS's vtable. Element 0 is the word before the original's, so the object points at element 1. */
	inline std::array<void*, kSlots + 1> g_vtable{};

	template <class Fn>
	Fn Original(Slot a_slot)
	{
		return reinterpret_cast<Fn>(g_original[a_slot + 1]);
	}

	/** @brief What became of the displays since start. Any thread. */
	struct Counters
	{
		std::atomic<std::uint64_t> graph{ 0 }, mixed{ 0 }, lost{ 0 }, segments{ 0 };  // mixed: with draws left out
		std::atomic<std::uint64_t> scratchSegments{ 0 };                              // into a scratch image
		std::mutex mutex;                                                             // guards reasons
		std::map<std::string, std::uint64_t> reasons;                                 // a whole display counts once
		std::atomic<std::uint64_t> draws3D{ 0 }, blurs{ 0 }, colorMatrices{ 0 }, pushes{ 0 };
		std::atomic<std::uint64_t> heldBack{ 0 };  // segments and ImageSpace effects that wait for something to be built or loaded
	};

	Counters& Count();

	/** @brief A vertex or index array a segment sets. It is staged at its first draw. */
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
		std::int32_t vertexArray = -1;  // indices into arrays
		std::int32_t indexArray = -1;
		std::uint32_t blendMode = 0;
		std::vector<std::uint32_t> blendStack;  // the mode before each push
		bool inMask = false;
		std::int32_t maskLevel = 0;
		Stencil stencil = Stencil::Off;
		std::uint32_t stencilRef = 0;
		float viewMatrix[6]{};
		float texgen[4][4]{};  // the renderer keeps these between draws and displays
		std::unordered_map<ID3D11ShaderResourceView*, std::int32_t> textureIndex;
		/** @brief What PopRenderTarget restores. */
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
		// One bit per scratch image a segment was drawn into since AcquireScratch gave it out. The others hold what an earlier target left, so
		// nothing may read them, and the next segment into one clears it.
		std::uint32_t scratchFilled = 0;
		std::uint32_t leftOut = 0;
		// The pixel stage last bound, which a draw with the fill off uses again. pixelKind 0: none yet.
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

	Capture& Current();

	bool Capturing();

	std::uint32_t IndexSize(std::uint32_t a_dxgiFormat);

	/** @brief Draws the segment on the graph, or counts it left out. */
	void Flush();

	/**
	 * @brief The target and depth UI::DrawInterface bound, from the engine's shadow state: at record time, a capture point, or at the replay
	 * of a record-only stream (a_atReplay), on the render owner. a_target is the colour target when the caller knows it. False without one.
	 */
	bool ReadEngineTargets(DisplayTargets& a_out, bool a_atReplay, RE::RENDER_TARGET a_target = RE::RENDER_TARGET::kNONE);

	void ClearDisplay();

	/** @brief Draws the last segment and ends the display in progress. */
	void FinishCapture();

	/**
	 * @brief BeginDisplay (SE 82819 / AE 84942). a_targets is null when no target is bound, and the display is then counted lost. Draws
	 * the background, which leaves the identity matrix set.
	 */
	void TranslateBeginDisplay(RendererState& a_state, std::uint32_t a_background, const Viewport& a_viewport, float a_x0, float a_x1, float a_y0, float a_y1,
		const DisplayTargets* a_targets);

	/**
	 * @brief Other plugins' draws made before the next display (ForeignDraws::UiLayerView), which draws them under its background. The
	 * texture covers the screen and holds premultiplied colour. A display that is refused drops it.
	 */
	void QueueForeignLayer(winrt::com_ptr<ID3D11ShaderResourceView> a_view);

	void TranslateEndDisplay();

	/** @brief A pushed render target: its texture and the size its pusher asked for. */
	struct PushedTarget
	{
		RE::GTexture* texture = nullptr;
		std::uint32_t width = 64;
		std::uint32_t height = 64;
	};

	PushedTarget ReadPushedTarget(void* a_target);

	/** @brief PushRenderTarget (SE 82887 / AE 85004), after Flush. Draws until the matching pop go into a cleared scratch image. */
	void TranslatePushRenderTarget(const RendererState& a_state, const float* a_frame, const PushedTarget& a_target);

	/** @brief Whether PopRenderTarget pops a target the capture pushed. */
	bool TakesPop();

	/** @brief PopRenderTarget (SE 82882 / AE 85001), after Flush. */
	void TranslatePopRenderTarget();

	void TranslateBlurRect(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const void* a_params);

	/** @brief DrawColorMatrixRect (SE 82837). */
	void CaptureColorMatrix(RendererState& a_state, RE::GTexture* a_source, const float* a_sourceRect, const float* a_destRect, const float* a_matrix);

	/** @brief GRenderer::BlurFilterParams. */
	struct BlurParams
	{
		std::uint32_t flags;
		float blurX, blurY;
		std::uint32_t passes;
		float offsetX, offsetY;
		std::uint8_t color[4];   // B, G, R, A
		std::uint8_t color2[4];  // B, G, R, A
		float strength;          // the game's renderer never reads it, so neither do the filters
		float cxform[8];         // rMul, rAdd, gMul, gAdd, bMul, bAdd, aMul, aAdd
	};
	static_assert(sizeof(BlurParams) == 0x44);

	void TranslateDrawIndexedTriList(RendererState& a_state, std::int32_t a_base, std::int32_t a_start, std::int32_t a_triangles);

	void TranslateDrawLineStrip(RendererState& a_state, std::int32_t a_base, std::int32_t a_lines);

	/** @brief DrawBitmaps (SE 82835 / AE 84956). a_bitmaps starts at the first bitmap drawn. */
	void TranslateDrawBitmaps(RendererState& a_state, const BitmapDesc* a_bitmaps, std::int32_t a_count, RE::GTexture* a_texture, const float* a_matrix);

	void TranslateBeginSubmitMask(const RendererState& a_state, std::int32_t a_mode);

	void TranslateEndSubmitMask(const RendererState& a_state);

	void TranslateDisableMask(const RendererState& a_state);
}
