#pragma once

#include "EnginePorts/Scaleform/GRendererLayout.h"
#include "EnginePorts/Scaleform/UiCommand.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace RE
{
	class GTexture;
}

/**
 * @brief The UI command stream: GFx's calls on the renderer in call order, with what they point at copied. Renderer.cpp records and replays
 * it. A stream is immutable once its DrawInterface ended, and starts with the renderer state the streams before it left, so it replays
 * the same alone, again or after skipped streams.
 */
namespace RenderGraph::Engine::Scaleform
{
	class UiStream;

	/** @brief What the replay needs of a GFx texture, read when a command first used it. */
	struct TextureInfo
	{
		winrt::com_ptr<ID3D11ShaderResourceView> view;  // the raw view, null when the texture has none or it can't be unwrapped
		std::uint32_t format = 0;                       // DXGI_FORMAT
		std::uint32_t width = 0;
		std::uint32_t height = 0;

		bool operator==(const TextureInfo&) const = default;
	};

	TextureInfo ReadTextureInfo(const RE::GTexture* a_texture);

	struct DisplayTargets
	{
		winrt::com_ptr<ID3D11Texture2D> target;
		DXGI_FORMAT targetFormat = DXGI_FORMAT_UNKNOWN;  // its RTV's format
		winrt::com_ptr<ID3D11Texture2D> depth;
		DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
	};

	/**
	 * @brief The renderer state that draws read, as GRendererD3D1x keeps it. The setters give the same bits as the D3D1x renderer's
	 * (SE 82916-82935, 82843-82846, 82874-82875).
	 */
	struct RendererState
	{
		bool videoModeSet = false;
		float userMatrix[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
		float matrix[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
		float cxform[8] = { 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f };
		float view3D[16] = {};
		float perspective3D[16] = {};
		float viewPerspective[16] = {};  // user matrix * view * perspective, stale while dirty
		bool viewPerspectiveDirty = false;
		bool world3D = false;
		float worldMatrix[16] = {};
		const void* vertexData = nullptr;
		std::int32_t vertexCount = 0;
		std::int32_t vertexFormat = 0;  // Layout::VertexFormat
		std::uint32_t vertexStride = 0;
		const void* indexData = nullptr;
		std::int32_t indexCount = 0;
		std::uint32_t indexFormat = 0;  // DXGI_FORMAT_R16_UINT, R32_UINT or 0
		Layout::FillStyle fill{};
		Layout::FillStyle line{};
		// The replay's stream, and the index in it that each texture was last named with. Null in the recorder's mirror.
		const UiStream* stream = nullptr;
		const std::unordered_map<const RE::GTexture*, std::uint32_t>* textures = nullptr;

		/** @brief Applies a_list's setter command. Other commands change nothing here. */
		void Apply(const UiCommandList& a_list, const UiCommand& a_command);
		void SetVertexData(const void* a_data, std::int32_t a_count, std::int32_t a_format);
		void SetIndexData(const void* a_data, std::int32_t a_count, std::int32_t a_format);
		void SetPerspective3D(const float (&a_matrix)[16]);
		void SetView3D(const float (&a_matrix)[16]);
		void LineStyleDisable();
		void LineStyleColor(std::uint32_t a_color);
		void FillStyleDisable();
		void FillStyleColor(std::uint32_t a_color);
		void FillStyleBitmap(const Layout::FillTexture& a_texture);
		void FillStyleGouraud(std::int32_t a_type, const Layout::FillTexture* a_texture0, const Layout::FillTexture* a_texture1, bool a_texture2);
	};

	/** @brief GRenderer::Cxform::TransformColor (SE 82378): a BGRA colour through a colour transform, clamped to bytes. */
	std::uint32_t TransformColor(const float (&a_cxform)[8], std::uint32_t a_color);

	/** @brief The D3D1x renderer's ApplyMatrix in 3D (SE 82817 / AE 84940): the vertex constants' mvp rows. */
	void ApplyMatrix3D(RendererState& a_state, const float (&a_matrix)[6], float (&a_mvp)[4][4]);

	/** @brief Brings the cached viewPerspective up to date. */
	void RefreshViewPerspective(RendererState& a_state);

	/** @brief The identity GMatrix2D. */
	inline constexpr float kIdentityMatrix[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };

	/** @brief PushBlendMode as the renderer does it: Normal and Layer keep the parent's mode. */
	void BlendStackPush(std::uint32_t& a_mode, std::vector<std::uint32_t>& a_stack, std::uint32_t a_push);
	/** @brief PopBlendMode as the renderer does it: the mode is the topmost one on the stack above Layer, or None. */
	void BlendStackPop(std::uint32_t& a_mode, std::vector<std::uint32_t>& a_stack);

	/**
	 * @brief The renderer state a stream starts with. Its array pointers are null, since each stream copies the arrays it draws. The texgen
	 * rows start at zero, because a draw writes the rows of every stage it binds.
	 */
	struct StreamHeader
	{
		RendererState state;
		std::uint32_t blendMode = 0;
		std::vector<std::uint32_t> blendStack;
	};

	struct BeginDisplayArgs
	{
		std::uint32_t background;
		std::int32_t viewport[14];  // GViewport, 0x38 bytes
		float x0, x1, y0, y1;
	};

	/** @brief One frame's UI commands, with references to the textures and targets they name. */
	class UiStream : public UiCommandList
	{
	public:
		std::uint64_t sequence = 0;  // one more per stream. Uploads are applied by it (UiResources)
		StreamHeader header;
		std::vector<TextureInfo> textures;
		std::vector<DisplayTargets> targets;
		std::unordered_map<const RE::GTexture*, std::uint32_t> named;  // the recorder's: the index each texture was last named with

		/** @brief Names the texture's info with a Texture command, when it changed since this stream last named it. */
		void NoteTexture(const RE::GTexture* a_texture);

		/** @brief The header the next stream starts with: the state the replay will have after this one. */
		StreamHeader EndState() const;
	};

	/** @brief Whether a command of the stream being recorded reads what a_texture holds now. False on a thread that records no UI. */
	bool OpenStreamReads(const RE::GTexture* a_texture);

	/**
	 * @brief Whether the stream being recorded has drawn bitmaps from the a_uv part (left, top, right, bottom) of what a_texture holds now.
	 * False on a thread that records no UI.
	 */
	bool OpenStreamDrew(const RE::GTexture* a_texture, const float (&a_uv)[4]);
}
