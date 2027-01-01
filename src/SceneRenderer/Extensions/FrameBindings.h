#pragma once

#include "SceneRenderer/Api/FrameBindings.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct ID3D11ShaderResourceView;

namespace org
{
	class RenderPassBuilder;
	class VersionedBuffer;
	namespace services
	{
		class NamedVersions;
	}
}

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}

namespace SceneRenderer::Api
{
	// The binding answers with buffer, or with index when called on the render thread.
	class FrameBindingSelect
	{
	public:
		const Draws::SceneBuffers& scene;
		std::uint32_t frame;
		bool renderThread = false;                                      // only then may index answer
		const std::shared_ptr<org::VersionedBuffer>* buffer = nullptr;  // null means no answer
		std::uint32_t index = ~0u;                                      // a descriptor index instead, render thread only
		const org::services::NamedVersions* adopted = nullptr;          // the versions the frame names
	};
}

namespace SceneRenderer::Extensions
{
	// Grow this before registering more. A build embeds the bindings' values.
	inline constexpr std::size_t kFrameBindingSlots = 13;
	// Select gave nothing, so the register keeps what the record set.
	inline constexpr std::uint32_t kNoFrameBinding = ~0u;
	// One frame's, in registration order.
	using FrameBindingValues = std::array<std::uint32_t, kFrameBindingSlots>;

	// Whether Core keeps a_register for the material rows' pixel textures or the frame record's own resources. Nothing else may take one.
	inline constexpr bool CoreFrameRegister(std::uint32_t a_register)
	{
		return a_register < kPixelTextureSlots || a_register == kObjectBufferRegister || a_register == kExtrasBufferRegister ||
		       a_register == kCharacterLightRegister || a_register == kPlacementBufferRegister || a_register == kPaletteBufferRegister ||
		       a_register == kShadingBufferRegister;
	}

	// Index answers are only taken on the render thread.
	void FrameBindingValuesOf(const org::services::NamedVersions& a_sealed, const Draws::SceneBuffers& a_scene, std::uint32_t a_frame, FrameBindingValues& a_out,
		bool a_renderThread);
	void WriteFrameBindings(const FrameBindingValues& a_values, std::span<std::uint32_t> a_textures);
	// A build counts a binding's register as a buffer, not a frame texture.
	bool FrameBindingRegister(std::uint32_t a_register);
	// Whether the frame record's own textures give a_register, not a draw's rows or a buffer.
	bool FrameTextureRegister(std::uint32_t a_register);
	// The same for a depth commit's frame record, which has only the textures the depth stages may read.
	bool DepthFrameTextureRegister(std::uint32_t a_register);

	// One per frame register from t16 to t127, since no two share a register.
	inline constexpr std::size_t kFrameTextureSlots = kTextureRegisters - kPixelTextureSlots;
	inline constexpr std::uint8_t kNoFrameTexture = 0xFF;
	static_assert(kFrameTextureSlots < kNoFrameTexture, "a frame texture's index (FrameTextureIndices) would reach kNoFrameTexture");
	// Each texture register's frame texture index, or kNoFrameTexture.
	std::span<const std::uint8_t> FrameTextureIndices();
	// The null descriptor a_register reads when it has nothing: of the dimension its registration declares.
	org::runtime::NullViewKind FrameNullKind(std::uint32_t a_register);

	// Every frame texture's graph ids, once each, for the colour passes to declare.
	std::span<const std::string_view> ColourGraphTextureIds();
	// Of the frame textures the Z-prepass reads (Api::FrameTexture::depth).
	std::span<const std::string_view> DepthGraphTextureIds();
	// Whether the main layouts' vertex stages map a_register for a registered texture (Api::FrameTexture::depth).
	bool VertexFrameTexture(std::uint32_t a_register);
	// Each frame texture's own faces ids if it has them (per-epoch views), else its graph ids if Api::FrameTexture::faces is set.
	std::span<const std::string_view> FacesGraphTextureIds();

	// Graph build. Declares a read of a_id through the view whose index a commit latches. Check PublishedResources::IsRegistered first.
	void DeclarePublishedRead(org::RenderPassBuilder& a_builder, std::string_view a_id);

	// Graph build. Declares a read of every declarable id in a_ids. Ids stay registered once published, and the set only grows on a first
	// Publish, which rebuilds every graph anyway.
	void DeclareGraphTextures(org::RenderPassBuilder& a_builder, std::span<const std::string_view> a_ids);

	// Render thread. The one rule for reading a published texture: if a_view is the export of a declared id, writes its bindless index and
	// returns true. Otherwise the caller imports a_view.
	bool GraphTextureIndex(const ID3D11ShaderResourceView* a_view, std::span<const std::string_view> a_ids, std::uint32_t& a_index);

	// Render thread. The id a_texture's main view reads, or its standingGraphId when that is empty.
	std::string_view MainGraphIdOf(const Api::FrameTexture& a_texture);
	// Render thread. The index of the id that a_texture reads this frame, if a graph build declared it and it is published.
	// a_faces: for the reflection faces, which do not read a standing id.
	bool FrameTextureIndex(const Api::FrameTexture& a_texture, std::uint32_t& a_index, bool a_faces = false);

	// Render thread. For a per-epoch view (Api::FrameTexture::facesGraphResources): the index of the first of a_ids a graph build declared
	// and that is published. False when none is, and the reader reads the null texture.
	bool DeclaredTextureIndex(std::span<const std::string_view> a_ids, std::uint32_t& a_index);

	// Render thread, for a reader that declares the id itself. False when it is not published.
	bool PublishedIndex(std::string_view a_id, std::uint32_t& a_index);

	// What the character light's noise can read: the post chain's adapted luminance pair, which it writes in turn.
	std::span<const std::string_view> CharacterLightGraphTextureIds();

	// Render thread. The adapted luminance the post chain wrote last. False before the first one, and while no graph build declared it.
	bool AdaptedLuminanceTextureIndex(std::uint32_t& a_index);

	// The engine's shadow mask, which grass reads from its draw row.
	std::span<const std::string_view> ShadowMaskGraphTextureIds();

	// GraphTextureIndex for a view of an engine render target. The view may be a tripwire handle, so it is matched as the wrapped D3D11 view.
	bool EngineTargetTextureIndex(ID3D11ShaderResourceView* a_view, std::span<const std::string_view> a_ids, std::uint32_t& a_index);

	// Whether a feature registered a frame texture or frame data at a_register, or it is the character light's.
	bool FrameRegisterProvided(std::uint32_t a_register);
	// Render thread. Stops the game: a_reader reads a_register and nothing registers it.
	[[noreturn]] void UnprovidedFrameRegister(std::string_view a_reader, std::uint32_t a_register);

	// Constant buffers Core treats as bound per draw.
	inline constexpr std::uint32_t kCorePerDrawVS = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 9) | (1u << 10);
	inline constexpr std::uint32_t kCorePerDrawPS = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 11);
	inline constexpr std::uint32_t CorePerDrawMask(Api::ShaderStage a_stage) { return a_stage == Api::ShaderStage::Vertex ? kCorePerDrawVS : kCorePerDrawPS; }
}
