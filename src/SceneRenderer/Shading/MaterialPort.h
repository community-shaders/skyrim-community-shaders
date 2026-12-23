#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <memory>

#include <d3d11.h>
#include <winrt/base.h>

#include "SceneRenderer/EngineAccess/Capture/PushStack.h"
#include "SceneRenderer/Extensions/MaterialWrites.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/MaterialPortFrame.h"

struct ID3D11ShaderResourceView;

namespace RE
{
	class BSShaderMaterial;
	class BSShaderProperty;
}

namespace SceneRenderer
{
	/**
	 * @brief BSLightingShader::SetupMaterial ported, with Community Shaders' hooks on it as the material contributors.
	 * A pure function of two inputs, so the scene work can make a material record without the engine:
	 * MaterialSnapshot, the material's own fields and texture views captured where it is written or first seen,
	 * and MaterialFrame, the per-frame sources the render thread samples at the frame's start.
	 */
	namespace MaterialPort
	{
		/** @brief Bytes a snapshot keeps: at least the largest class the port reads. */
		inline constexpr std::uint32_t kMaxMaterialBytes = 0x400;
		/** @brief Texture fields a snapshot resolves: every NiSourceTexture field of the largest class. */
		inline constexpr std::uint32_t kMaxTextureFields = 32;

		/** @brief One texture field's byte offset and the view SetupMaterial would bind for it now. */
		struct TextureField
		{
			std::uint16_t offset = 0;
			ID3D11ShaderResourceView* view = nullptr;
		};

		/** @brief A material's fields and texture views at one point. Pure data, so no engine pointer is followed after Capture. */
		struct MaterialSnapshot
		{
			const void* key = nullptr;     // the material
			const void* vtable = nullptr;  // its class
			std::uint32_t feature = 0;     // BSShaderMaterial::GetFeature()
			std::uint8_t materialClass = Extensions::kNoMaterialClass;  // a material contributor's class (Extensions::MaterialClassOf)
			std::uint8_t port = 0;         // its material port's kind, 0 for Lighting
			std::uint32_t size = 0;        // bytes taken
			std::array<std::byte, kMaxMaterialBytes> bytes{};
			std::uint32_t textureCount = 0;
			std::array<TextureField, kMaxTextureFields> textures{};
			// By resolved contributor: the byte offset of the pointers its `textures` callback gave, which follow the material's own
			// bytes and are texture fields like its own. 0 without any.
			std::array<std::uint16_t, Extensions::kMaterialContributorSlots> ownTextures{};

			template <class T>
			T At(std::size_t a_offset) const
			{
				T value{};
				if (a_offset + sizeof(T) <= size)
					std::memcpy(&value, bytes.data() + a_offset, sizeof(T));
				return value;
			}
			/** @brief The view resolved for the texture field at a_offset, or null. */
			ID3D11ShaderResourceView* View(std::uint16_t a_offset) const
			{
				for (std::uint32_t i = 0; i < textureCount; ++i)
					if (textures[i].offset == a_offset)
						return textures[i].view;
				return nullptr;
			}
			/** @brief Whether the field at a_offset held a texture when captured. */
			bool HasTexture(std::uint16_t a_offset) const { return At<const void*>(a_offset) != nullptr; }
		};

		/** @brief The owners of the textures the contributors keep beside a material (Api::MaterialContributor::textures). */
		using TextureOwners = std::array<std::shared_ptr<const void>, Extensions::kMaterialContributorSlots>;

		/** @brief Any thread that may read the material. a_owners takes the contributors' texture owners, for a caller that keeps the snapshot. */
		bool Capture(const RE::BSShaderMaterial& a_material, MaterialSnapshot& a_out, TextureOwners* a_owners = nullptr);

		/**
		 * @brief A snapshot on its way to the scene work, holding a reference on the material taken at capture.
		 * The scene work passes the reference on to a material slot or to the render thread's releases. It is never just dropped.
		 */
		struct HeldSnapshot
		{
			MaterialSnapshot snapshot;
			std::uint64_t sequence = 0;                 // taken before the read, so the newer of two wins
			RE::BSShaderMaterial* reference = nullptr;  // one count, owned by the holder
			// A reference on each view, taken while the material and its textures are alive.
			// A writer may swap a texture out and free it before the scene work asks for its binding, so the snapshot holds them.
			std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kMaxTextureFields> views;
			// The contributors' textures are not the material's, so its reference does not keep them.
			TextureOwners owners;
		};
		/** @brief The captures for the scene work, its only consumer. */
		// No wake of its own. Requests and attaches wake the pass themselves, and writers' captures wait for the frame's pass.
		// A stack, because a pass that takes an attach's or a swap's event must find the captures pushed before it.
		inline PushStack<std::unique_ptr<HeldSnapshot>> captures;
		/**
		 * @brief Any thread where a_material is alive and readable, such as its writer's hook. Pushes its snapshot with a reference onto
		 * captures. A material read off a property another thread may swap goes through TakeMaterial or PushCaptureOf instead.
		 */
		void PushCapture(const RE::BSShaderMaterial* a_material);

		/**
		 * @brief Any thread where a_material is alive, such as its writer's hook. A reference on it, or null when it is freed or still
		 * being built (count 0). Give it back with ReleaseTaken.
		 */
		RE::BSShaderMaterial* TakeReference(const RE::BSShaderMaterial* a_material);

		/** @brief A property's material, and whether a reference on it was taken for the caller. */
		struct TakenMaterial
		{
			RE::BSShaderMaterial* material = nullptr;
			bool referenced = false;
			// The material's vtable lies outside every module, so it was freed: no count was taken and nothing may read it.
			bool freed = false;
		};
		/**
		 * @brief Any thread where a_property is alive. Reads its material and takes a reference under the material database's lock.
		 * SetMaterial stores the new material before it releases the old one, and the release decrements and deletes under that lock,
		 * so a material read there is alive until the reference is taken. Takes none when the material is not a_expected (if given),
		 * its count is zero (still being built) or its vtable shows it freed (checked before the count is touched). A referenced
		 * material goes to PushHeldCapture. Only a referenced material may be read.
		 */
		TakenMaterial TakeMaterial(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_expected = nullptr);
		/** @brief Whether TakeMaterial takes a_property's material, not the property itself (a port whose snapshot is the property's). */
		bool NamesMaterial(const RE::BSShaderProperty& a_property);
		/** @brief Pushes the snapshot of a material referenced by TakeMaterial. The reference moves to the capture. */
		void PushHeldCapture(RE::BSShaderMaterial* a_referenced);
		/**
		 * @brief PushHeldCapture's snapshot, for a caller that pushes it onto captures itself, inside one SequenceHold with the number it has
		 * then. a_sequence was taken before this call, or the
		 * caller numbers the snapshot when it knows that nothing was written since.
		 */
		std::unique_ptr<HeldSnapshot> HoldSnapshot(RE::BSShaderMaterial* a_referenced, std::uint64_t a_sequence);
		/** @brief Any thread. Gives back a reference that TakeMaterial took, without a capture. */
		void ReleaseTaken(RE::BSShaderMaterial* a_referenced);
		/** @brief TakeMaterial, then PushHeldCapture. Returns whether it pushed. */
		bool PushCaptureOf(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_expected = nullptr);

		/** @brief What separates two captures of one material. */
		enum class SnapshotChange : std::uint8_t
		{
			None,        // the same fields and views (the reference count aside)
			Transforms,  // only the bytes a frame patch owns (Extensions::DifferInFrameSpans: the two texture-transform buffers, BSShaderMaterial
			             // +0xc..+0x2c, and the port's declared frame variables' spans)
			Fields,      // anything else
		};
		/**
		 * @brief Pure. How a_new differs from a_held. The reference count at +0x8 is ignored, since every capture moves it.
		 * Transform buffer and frame variable bytes only feed their frame variables, which a feature's frame patch may own.
		 */
		SnapshotChange SnapshotChangeOf(const MaterialSnapshot& a_held, const MaterialSnapshot& a_new);

		/** @brief Render thread, at the frame's start. The frame's sources. */
		MaterialFrame SampleFrame();

		/**
		 * @brief Pure. What SetupMaterial, with CS's hooks, writes for a_snapshot under a_passDescriptor.
		 * Returns false for a material the port does not cover.
		 */
		bool Evaluate(const MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const MaterialFrame& a_frame, MaterialRecord& a_out);

		/** @brief Vanilla BSLightingShader::SetupMaterial (1414dc310) for the vanilla material classes. */
		bool EvaluateVanilla(const MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const VanillaFrame& a_frame, MaterialRecord& a_out);
		/** @brief The vanilla classes' texture field offsets. Sets a_count rather than adding to it. */
		void VanillaTextureFields(const RE::BSShaderMaterial& a_material, std::uint16_t* a_out, std::uint32_t& a_count);
		/** @brief A vanilla class's size from its Create's allocation, or 0. */
		std::uint32_t VanillaClassSize(const RE::BSShaderMaterial& a_material);
		/** @brief The view SetupMaterial binds for a texture object, or null. */
		ID3D11ShaderResourceView* ViewOf(const void* a_texture);
	}
}
