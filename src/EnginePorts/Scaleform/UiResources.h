#pragma once

#include <d3d11.h>

#include <cstddef>
#include <cstdint>

namespace RE
{
	class GTexture;
}

/**
 * @brief CS's own GTexture and GRenderTarget objects, the video mode and the texture uploads.
 *
 * GFx gets objects with the D3D1x classes' field layout, reference count and base functions, and CS's ports of the D3D1x functions.
 *
 * A texture made from an image gets its contents at once. Later writes (the glyph cache's Update, Unmap) are queued as uploads of the UI
 * stream being recorded, and the render owner applies them in call order before it replays that stream, or a later one if that is skipped.
 * A write over glyphs the stream has drawn already gives the texture new memory first, so those draws keep the old contents.
 */
namespace RenderGraph::Engine::Scaleform::UiResources
{
	/** @brief Builds the vtables. Call it before the renderer makes its first texture. */
	void Install();

	/** @brief GTextureD3D1x's layout, which CS's texture keeps. */
	struct Texture
	{
		void** vtable;                   // 0x00
		volatile long refCount;          // 0x08
		std::uint32_t pad0C;             // 0x0C
		void* node[2];                   // 0x10: the D3D1x renderer's texture list, unused
		void* userData;                  // 0x20
		std::uint8_t multipleHandlers;   // 0x28
		std::uint8_t pad29[7];           // 0x29
		void* handlers;                  // 0x30: one ChangeHandler, or a GArray of them
		D3D11_TEXTURE2D_DESC desc;       // 0x38
		std::uint32_t pad64;             // 0x64
		void* renderer;                  // 0x68
		ID3D11Texture2D* texture;        // 0x70, one reference
		ID3D11ShaderResourceView* view;  // 0x78, one reference
		// CS's own, past the D3D1x layout.
		std::uint8_t* mapped;  // Map's CPU copy of every level, null when not mapped
		std::uint32_t mappedSize;
		std::uint64_t sideWatch;  // ForeignDraws' watch of the side texture a SideCopy texture follows, 0 for none
	};
	static_assert(offsetof(Texture, desc) == 0x38 && offsetof(Texture, renderer) == 0x68 && offsetof(Texture, view) == 0x78);

	/** @brief GRenderTargetD3D1x's layout, which CS's target keeps. */
	struct RenderTarget
	{
		void** vtable;                  // 0x00
		volatile long refCount;         // 0x08
		std::uint32_t pad0C;            // 0x0C
		void* node[2];                  // 0x10
		void* userData;                 // 0x20
		std::uint8_t multipleHandlers;  // 0x28
		std::uint8_t pad29[7];          // 0x29
		void* handlers;                 // 0x30
		RE::GTexture* target;           // 0x38, one GFx reference
		RE::GTexture* depth;            // 0x40, one GFx reference
		void* renderer;                 // 0x48
		ID3D11RenderTargetView* rtv;    // 0x50, borrowed from the engine (InitRenderTarget with views)
		ID3D11DepthStencilView* dsv;    // 0x58, borrowed
		std::uint32_t width;            // 0x60: the size the pusher asked for
		std::uint32_t height;           // 0x64
	};
	static_assert(offsetof(RenderTarget, target) == 0x38 && offsetof(RenderTarget, rtv) == 0x50 && offsetof(RenderTarget, height) == 0x64);

	// Renderer slots 2 (SE 82832 / AE 84953) and 6 (SE 82830 / AE 84951): a CS object with one reference. Any thread.
	RE::GTexture* CreateTexture(void* a_renderer);
	RenderTarget* CreateRenderTarget(void* a_renderer);

	/** @brief Whether the texture is one of CS's. */
	bool IsTexture(const RE::GTexture* a_texture);

	/** @brief GFx's AddRef and Release on a refcounted object (+0x08, slot 0 with 1 deletes). Null is ignored. */
	void AddRef(void* a_object);
	void Release(void* a_object);

	// The engine's device and context, which textures are made and written through.
	void SetVideoMode(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
	void ResetVideoMode();
	bool VideoModeSet();
	ID3D11Device* Device();
	ID3D11DeviceContext* Context();

	/**
	 * @brief PushTempRenderTarget's target (SE 82888 / AE 85005): one GFx no longer holds the texture of, or a new one. It has a size and no
	 * data, since the replay draws a pushed target into a scratch image. UI producer.
	 */
	RenderTarget* AcquireTempTarget(void* a_renderer, std::uint32_t a_width, std::uint32_t a_height);

	/** @brief The recorder finished stream a_sequence: uploads from now on belong to the next one. UI producer. */
	void CloseStream(std::uint64_t a_sequence);
	/** @brief Applies every queued upload of streams up to a_sequence, in call order. Render owner. */
	void ApplyUploads(std::uint64_t a_sequence);

	// Diagnostics for the capture's ui/ folder. Any thread.

	/** @brief The uploads queued for a_texture and not applied yet. */
	std::size_t PendingUploads(ID3D11Resource* a_texture);

	/** @brief The highest stream sequence ApplyUploads has run for. */
	std::uint64_t AppliedSequence();

	/** @brief The stream an upload made now would belong to. */
	std::uint64_t UploadSequence();

	/** @brief How often a texture got new memory because a draw of the open stream had read it. */
	std::uint64_t NewVersions();
}
