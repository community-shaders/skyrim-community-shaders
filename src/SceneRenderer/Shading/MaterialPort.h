#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <memory>

#include <d3d11.h>
#include <winrt/base.h>

#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/PushStack.h"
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
	 * @brief BSLightingShader::SetupMaterial ported, with Community Shaders' hooks on it as the material contributors: a pure function of the
	 * material's own fields and views (MaterialSnapshot) and the per-frame sources the game half samples (MaterialFrame).
	 */
	namespace MaterialPort
	{
		/** @brief At least the largest class the port reads. */
		inline constexpr std::uint32_t kMaxMaterialBytes = 0x400;
		/** @brief Every NiSourceTexture field of the largest class. */
		inline constexpr std::uint32_t kMaxTextureFields = 32;

		/** @brief A texture field's byte offset and the view SetupMaterial would bind for it now. */
		struct TextureField
		{
			std::uint16_t offset = 0;
			ID3D11ShaderResourceView* view = nullptr;
		};

		/** @brief A material's fields and texture views at one point. */
		struct MaterialSnapshot
		{
			const void* key = nullptr;  // the material
			const void* vtable = nullptr;
			std::uint32_t feature = 0;
			std::uint8_t materialClass = Extensions::kNoMaterialClass;     // a material contributor's class (Extensions::MaterialClassOf)
			std::uint8_t port = 0;                                         // its material port's kind, 0 for Lighting
			bool emptyOverlay = false;                                     // a Lighting material's SceneCapture::ShowsEmptyOverlay
			std::uint32_t size = 0;                                        // bytes taken
			alignas(16) std::array<std::byte, kMaxMaterialBytes> bytes{};  // so a contributor can read them as its class
			std::uint32_t textureCount = 0;
			std::array<TextureField, kMaxTextureFields> textures{};
			// By resolved contributor: where the pointers of its `textures` callback lie, after the material's own bytes. 0 without any.
			std::array<std::uint16_t, Extensions::kMaterialContributorSlots> ownTextures{};

			template <class T>
			T At(std::size_t a_offset) const
			{
				T value{};
				if (a_offset + sizeof(T) <= size)
					std::memcpy(&value, bytes.data() + a_offset, sizeof(T));
				return value;
			}
			/** @brief The texture field at a_offset's view, or null. */
			ID3D11ShaderResourceView* View(std::uint16_t a_offset) const
			{
				for (std::uint32_t i = 0; i < textureCount; ++i)
					if (textures[i].offset == a_offset)
						return textures[i].view;
				return nullptr;
			}
			bool HasTexture(std::uint16_t a_offset) const { return At<const void*>(a_offset) != nullptr; }
		};

		/** @brief The owners of the contributors' textures (Api::MaterialContributor::textures). */
		using TextureOwners = std::array<std::shared_ptr<const void>, Extensions::kMaterialContributorSlots>;

		/** @brief Any thread that may read the material. a_owners is for a caller that keeps the snapshot. */
		bool Capture(const RE::BSShaderMaterial& a_material, MaterialSnapshot& a_out, TextureOwners* a_owners = nullptr);

		/** @brief A snapshot on its way to the scene work, which passes the material reference on to a material slot or the engine lane. */
		struct HeldSnapshot
		{
			MaterialSnapshot snapshot;
			std::uint64_t sequence = 0;                 // taken before the read: the newer of two wins
			RE::BSShaderMaterial* reference = nullptr;  // one count, owned
			// A writer may swap a texture out and free it before the scene work asks for its binding, so each view is referenced.
			std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kMaxTextureFields> views;
			// The material's reference doesn't keep the contributors' textures.
			TextureOwners owners;
		};
		// For the scene work alone. It wakes nothing: requests and attaches wake the pass, and writers' captures wait for the frame's.
		// A stack, because a pass that takes an attach's or a swap's event must find the captures pushed before it.
		inline PushStack<std::unique_ptr<HeldSnapshot>> captures;
		/**
		 * @brief Any thread where a_material is alive and readable, such as its writer's hook. A material read off a property that another
		 * thread may swap goes through TakeMaterial or PushCaptureOf.
		 */
		void PushCapture(const RE::BSShaderMaterial* a_material);

		/** @brief The same threads. A reference for ReleaseTaken, or null when the material is freed or still being built (count 0). */
		RE::BSShaderMaterial* TakeReference(const RE::BSShaderMaterial* a_material);

		struct TakenMaterial
		{
			RE::BSShaderMaterial* material = nullptr;
			bool referenced = false;
			// Its vtable lies outside every module. No count was taken and nothing may read it.
			bool freed = false;
		};
		/**
		 * @brief Any thread where a_property is alive. References its material under the material database's lock: SetMaterial stores the new
		 * material before it releases the old one, and the release decrements and deletes under that lock, so a material read there is alive.
		 * Takes none when it isn't a_expected (if given), is still being built (count 0) or is freed. Only a referenced material may be read.
		 */
		TakenMaterial TakeMaterial(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_expected = nullptr);
		/** @brief Whether a_property's snapshot is its material's, not its own (a port that reads the property). */
		bool NamesMaterial(const RE::BSShaderProperty& a_property);
		/** @brief Pushes the snapshot of TakeMaterial's material, whose reference it takes over. */
		void PushHeldCapture(RE::BSShaderMaterial* a_referenced);
		/**
		 * @brief PushHeldCapture's snapshot, for a caller that pushes it itself, inside one SequenceHold with the number it has then.
		 * a_sequence was taken before this call, or the caller sets it when it knows that nothing was written since.
		 */
		std::unique_ptr<HeldSnapshot> HoldSnapshot(RE::BSShaderMaterial* a_referenced, std::uint64_t a_sequence);
		/** @brief Any thread. */
		void ReleaseTaken(RE::BSShaderMaterial* a_referenced);
		/**
		 * @brief Any thread where the property is alive: its material, held for a short read. Null without one, and while another thread frees
		 * or builds it: the hook of that swap brings the material that stays.
		 */
		class ScopedMaterial
		{
		public:
			explicit ScopedMaterial(const RE::BSShaderProperty& a_property);
			~ScopedMaterial();
			ScopedMaterial(const ScopedMaterial&) = delete;
			ScopedMaterial& operator=(const ScopedMaterial&) = delete;
			const RE::BSShaderMaterial* Get() const { return material; }

		private:
			RE::BSShaderMaterial* material = nullptr;
		};
		/** @brief TakeMaterial, then PushHeldCapture. Returns whether it pushed. */
		bool PushCaptureOf(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_expected = nullptr);

		/** @brief Pure. Whether more moved than the reference count at +0x8 and the bytes a frame patch owns (Extensions::DifferOutsideFrameSpans). */
		bool FieldsChanged(const MaterialSnapshot& a_held, const MaterialSnapshot& a_new);

		/** @brief Game thread, in the game half. */
		MaterialFrame SampleFrame();

		/** @brief Pure. What SetupMaterial with CS's hooks writes. False for a material the port does not cover. */
		bool Evaluate(const MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const MaterialFrame& a_frame, MaterialRecord& a_out);

		/** @brief Vanilla BSLightingShader::SetupMaterial (AE 107298) for the vanilla material classes. */
		bool EvaluateVanilla(const MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const VanillaFrame& a_frame, MaterialRecord& a_out);
		/** @brief The vanilla classes' texture field offsets. Sets a_count. */
		void VanillaTextureFields(const RE::BSShaderMaterial& a_material, std::uint16_t* a_out, std::uint32_t& a_count);
		/** @brief A vanilla class's size from its Create's allocation, or 0. */
		std::uint32_t VanillaClassSize(const RE::BSShaderMaterial& a_material);
		/** @brief The view SetupMaterial binds for a texture object, or null. */
		ID3D11ShaderResourceView* ViewOf(const void* a_texture);
	}
}
