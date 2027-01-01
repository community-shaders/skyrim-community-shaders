#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Simulation/Step.h"
#include "Snapshot/EngineReads.h"

namespace SceneRenderer::MaterialPort
{
	namespace
	{
		// Technique flags (+0x94) that SetupMaterial (AE 107298) tests.
		constexpr std::uint32_t kModelSpaceNormals = 1u << 2;
		constexpr std::uint32_t kSpecular = 1u << 9;
		constexpr std::uint32_t kSoftLighting = 1u << 10;
		constexpr std::uint32_t kRimLighting = 1u << 11;
		constexpr std::uint32_t kBackLighting = 1u << 12;
		constexpr std::uint32_t kWorldMap = 1u << 18;
		constexpr std::uint32_t kCharacterLight = 1u << 22;

		// VS variables go through AE 388906 +0x50 +i, PS through AE 388907 +0x40 +i.
		constexpr std::uint32_t kVSLeftEyeCenter = VSVariable("LeftEyeCenter");
		constexpr std::uint32_t kVSRightEyeCenter = VSVariable("RightEyeCenter");
		constexpr std::uint32_t kPSEnvmapData = PSVariable("EnvmapData");
		constexpr std::uint32_t kPSParallaxOccData = PSVariable("ParallaxOccData");
		constexpr std::uint32_t kPSTintColor = PSVariable("TintColor");
		constexpr std::uint32_t kPSSpecularColor = PSVariable("SpecularColor");
		constexpr std::uint32_t kPSSparkleParams = PSVariable("SparkleParams");
		constexpr std::uint32_t kPSMultiLayerParallaxData = PSVariable("MultiLayerParallaxData");
		constexpr std::uint32_t kPSLightingEffectParams = PSVariable("LightingEffectParams");
		constexpr std::uint32_t kPSLandscape1to4IsSpecPower = PSVariable("LandscapeTexture1to4IsSpecPower");
		constexpr std::uint32_t kPSLandscape5to6IsSpecPower = PSVariable("LandscapeTexture5to6IsSpecPower");
		constexpr std::uint32_t kPSCharacterLightParams = PSVariable("CharacterLightParams");

		// BSLightingShaderMaterialBase fields SetupMaterial reads (AE 107298).
		constexpr std::uint16_t kDiffuse = 0x48;
		constexpr std::uint16_t kDiffuseRenderTarget = 0x50;  // int, -1: the diffuse texture
		constexpr std::uint16_t kNormal = 0x58;
		constexpr std::uint16_t kRimSoftLighting = 0x60;
		constexpr std::uint16_t kSpecularBackLighting = 0x68;
		constexpr std::uint16_t kTextureClampMode = 0x70;

		// For AE 1.6.1170 and SE 1.5.97. VanillaFrame's comments name each by its AE id.
		constexpr Engine::Offset kTechniqueByte12{ { 390937 }, { 513196 } };
		constexpr Engine::Offset kTechniqueByte7{ { 391632 }, { 513692 } };
		constexpr Engine::Offset kTextureTransformBuffer{ { 391006 }, { 513265 } };  // BSShaderManager::State+0x120
		constexpr Engine::Offset kCharacterLightGlobal{ { 391001 }, { 513260 } };    // BSShaderManager::State+0x10c
		constexpr Engine::Offset kFullBright{ { 390964 }, { 513224 } };              // BSShaderManager::State+0x46
		constexpr Engine::Offset kEnvMaskDefault{ { 411503 }, { 525021 } };
		constexpr Engine::Offset kRenderTargetViews{ { 411399 }, { 524913 } };  // the render targets' SRVs, 0x30 apart

		constexpr std::uint32_t kOneBits = 0x3f800000u;  // gFloatOne, AE 186482
		constexpr std::uint32_t kZeroBits = 0u;

		/** @brief A class's vtable, its size from its Create's allocation, and its NiSourceTexture fields. */
		struct VanillaClass
		{
			std::uintptr_t vtable = 0;
			std::uint32_t size = 0;
			std::uint32_t textureCount = 0;
			std::array<std::uint16_t, 16> textures{};

			bool IsTexture(std::uint16_t a_offset) const
			{
				const auto end = textures.begin() + textureCount;
				return std::find(textures.begin(), end, a_offset) != end;
			}
		};

		VanillaClass MakeClass(const REL::VariantID& a_vtable, std::uint32_t a_size, std::initializer_list<std::uint16_t> a_extra)
		{
			VanillaClass c;
			c.vtable = a_vtable.address();
			c.size = a_size;
			for (const auto offset : { kDiffuse, kNormal, kRimSoftLighting, kSpecularBackLighting })
				c.textures[c.textureCount++] = offset;
			for (const auto offset : a_extra)
				c.textures[c.textureCount++] = offset;
			return c;
		}

		const std::array<VanillaClass, 14>& Classes()
		{
			// In Engine::LightingMaterialVtables' order. Landscape's Create (AE 106811) allocates 0x158 and LODLandscape's (AE 106819) 200. CommonLib puts
			// LODLandscape's floats at 0xb4, but SetupMaterial reads them at 0xb8..0xc0, with the noise texture at 0xb0.
			const auto& v = Engine::LightingMaterialVtables();
			static const std::array<VanillaClass, 14> classes{
				MakeClass(v[0], 0xa0, {}),                                                                             // BSLightingShaderMaterial
				MakeClass(v[1], 0xa0, {}),                                                                             // Base
				MakeClass(v[2], 0xb8, { 0xa0, 0xa8 }),                                                                 // Envmap: env, mask
				MakeClass(v[3], 0xd0, { 0xa0, 0xa8 }),                                                                 // Eye: env, mask
				MakeClass(v[4], 0xa8, { 0xa0 }),                                                                       // Glowmap: glow
				MakeClass(v[5], 0xa8, { 0xa0 }),                                                                       // Parallax: height
				MakeClass(v[6], 0xb0, { 0xa0 }),                                                                       // ParallaxOcc: height
				MakeClass(v[7], 0xb8, { 0xa0, 0xa8, 0xb0 }),                                                           // Facegen: tint, detail, subsurface
				MakeClass(v[8], 0xb0, {}),                                                                             // FacegenTint
				MakeClass(v[9], 0xb0, {}),                                                                             // HairTint
				MakeClass(v[10], 0x158, { 0xa8, 0xb0, 0xb8, 0xc0, 0xc8, 0xd0, 0xd8, 0xe0, 0xe8, 0xf0, 0xf8, 0x100 }),  // Landscape: diffuse[5], normal[5], overlay, noise
				MakeClass(v[11], 0xc8, { 0xa0, 0xa8, 0xb0 }),                                                          // LODLandscape: parent diffuse, parent normal, noise
				MakeClass(v[12], 0xb0, {}),                                                                            // Snow
				MakeClass(v[13], 0xd0, { 0xa0, 0xa8, 0xb0 }),                                                          // MultiLayerParallax: layer, env, mask
			};
			return classes;
		}

		const VanillaClass* ClassOf(const void* a_vtable)
		{
			const auto vtable = reinterpret_cast<std::uintptr_t>(a_vtable);
			for (const auto& c : Classes())
				if (c.vtable == vtable)
					return &c;
			return nullptr;
		}

		/**
		 * @brief SetupMaterial's writes against a snapshot, without the constants no Lighting stage reads: LODTexParams, the snow masks,
		 * SnowRimLightParameters and IBLParams. A read the engine would make outside the class, or through a null texture it
		 * dereferences, fails the evaluation.
		 */
		struct Port
		{
			const MaterialSnapshot& m;
			const VanillaClass& c;
			const VanillaFrame& frame;
			MaterialRecord& out;
			const StageLayout& vs = LightingVSLayout();
			const StageLayout& ps = LightingPSLayout();
			bool failed = false;

			Port(const MaterialSnapshot& a_m, const VanillaClass& a_c, const VanillaFrame& a_frame, MaterialRecord& a_out) :
				m(a_m), c(a_c), frame(a_frame), out(a_out) {}

			std::uint32_t Bits(std::size_t a_offset)
			{
				if (a_offset + sizeof(std::uint32_t) > c.size)
					failed = true;
				return m.At<std::uint32_t>(a_offset);
			}
			float Float(std::size_t a_offset) { return std::bit_cast<float>(Bits(a_offset)); }

			// For a texture field the engine tests for null first.
			bool Has(std::uint16_t a_offset)
			{
				if (!c.IsTexture(a_offset)) {
					failed = true;
					return false;
				}
				return m.HasTexture(a_offset);
			}
			// For one it dereferences without a test (AE 107329, AE 107346, the inline binds): rendererTexture +0x48, then +0x10.
			ID3D11ShaderResourceView* Texture(std::uint16_t a_offset)
			{
				if (!Has(a_offset)) {
					failed = true;
					return nullptr;
				}
				return m.View(a_offset);
			}

			void PS(std::uint32_t a_variable, std::uint32_t a_component, std::uint32_t a_bits)
			{
				std::memcpy(&out.ps.floats[ps.offset[a_variable] + a_component], &a_bits, sizeof(a_bits));
			}
			void PSFloat(std::uint32_t a_variable, std::uint32_t a_component, float a_value) { PS(a_variable, a_component, std::bit_cast<std::uint32_t>(a_value)); }
			void PSCopy(std::uint32_t a_variable, std::uint32_t a_component, std::size_t a_offset) { PS(a_variable, a_component, Bits(a_offset)); }
			void VSCopy(std::uint32_t a_variable, std::uint32_t a_component, std::size_t a_offset)
			{
				const std::uint32_t bits = Bits(a_offset);
				std::memcpy(&out.vs.floats[vs.offset[a_variable] + a_component], &bits, sizeof(bits));
			}
			/** @brief The first a_count components, from consecutive fields. */
			void PSCopies(std::uint32_t a_variable, std::uint32_t a_count, std::size_t a_offset)
			{
				for (std::uint32_t i = 0; i < a_count; ++i)
					PSCopy(a_variable, i, a_offset + 4 * i);
			}
			void VSCopies(std::uint32_t a_variable, std::uint32_t a_count, std::size_t a_offset)
			{
				for (std::uint32_t i = 0; i < a_count; ++i)
					VSCopy(a_variable, i, a_offset + 4 * i);
			}

			void SetTexture(std::uint32_t a_slot, ID3D11ShaderResourceView* a_view)
			{
				out.textures[a_slot] = a_view;
				out.textureWritten |= 1u << a_slot;
			}
			void SetAddress(std::uint32_t a_slot, std::uint32_t a_mode) { out.addressModes[a_slot] = a_mode; }
			void SetFilter(std::uint32_t a_slot, std::uint32_t a_mode) { out.filterModes[a_slot] = a_mode; }

			/** @brief AE 107329, with the material's textureClampMode at +0x70. */
			void Bind(std::uint32_t a_slot, std::uint16_t a_offset)
			{
				SetTexture(a_slot, Texture(a_offset));
				SetAddress(a_slot, Bits(kTextureClampMode));
			}
			/** @brief AE 107346: the envmap cube. */
			void BindCube(std::uint16_t a_offset) { Bind(4, a_offset); }
			/** @brief AE 107347: the envmap mask, or the default texture (AE 411503) without one. */
			void BindMask(std::uint16_t a_offset)
			{
				SetTexture(5, Has(a_offset) ? m.View(a_offset) : frame.envMaskDefaultView);
				SetAddress(5, Bits(kTextureClampMode));
			}
			/** @brief An index outside the array fails. */
			ID3D11ShaderResourceView* RenderTarget(std::int32_t a_index)
			{
				if (a_index < 0 || static_cast<std::uint32_t>(a_index) >= VanillaRenderTargets()) {
					failed = true;
					return nullptr;
				}
				return frame.renderTargetViews[static_cast<std::size_t>(a_index)];
			}
		};

		void ResetRecord(MaterialRecord& a_out)
		{
			a_out.vs.Reset();
			a_out.ps.Reset();
			a_out.textures.fill(nullptr);
			a_out.addressModes.fill(0);
			a_out.filterModes.fill(kUnwrittenFilterMode);
			a_out.textureWritten = 0;
			a_out.featureTextures = {};
			a_out.featureFlags = 0;
			a_out.heightSlot = a_out.heightChannel = 0;
		}

		/** @brief Techniques 8 (MTLand) and 0x13 (MTLandLODBlend). False when the engine would read past the layer arrays. */
		bool EvaluateLandscape(Port& p)
		{
			// Bound inline with no address mode, because SetupTechnique (AE 107297) set every slot's to 3 just before.
			p.SetTexture(0, p.Texture(kDiffuse));
			p.SetAddress(0, 3);
			p.SetTexture(7, p.Texture(kNormal));
			p.SetAddress(7, 3);
			// diffuse[i] at +0xa8 to t(i+1) and normal[i] at +0xd0 to t(i+8), clamp mode 3. numLandscapeTextures at +0xa0.
			const std::uint32_t count = p.Bits(0xa0);
			if (count > 5)
				return false;  // diffuse[5] is normal[0]
			for (std::uint32_t i = 0; i < count; ++i) {
				p.SetTexture(i + 1, p.Texture(static_cast<std::uint16_t>(0xa8 + 8 * i)));
				p.SetAddress(i + 1, 3);
				p.SetTexture(i + 8, p.Texture(static_cast<std::uint16_t>(0xd0 + 8 * i)));
				p.SetAddress(i + 8, 3);
			}
			if (p.Has(0xf8)) {  // overlay in t13, clamp mode 0
				p.SetTexture(13, p.m.View(0xf8));
				p.SetAddress(13, 0);
			}
			if (p.Has(0x100))  // noise in t15
				p.Bind(15, 0x100);
			// LandscapeTexture1to4IsSpecPower is +0x130..+0x13c. 5to6 is (+0x140, +0x144, 0, 0).
			p.PSCopies(kPSLandscape1to4IsSpecPower, 4, 0x130);
			p.PSCopies(kPSLandscape5to6IsSpecPower, 2, 0x140);
			p.PS(kPSLandscape5to6IsSpecPower, 2, kZeroBits);
			p.PS(kPSLandscape5to6IsSpecPower, 3, kZeroBits);
			return true;
		}

		/** @brief a_bindBase binds t0/t1 at the end. False when the landscape's layer count is past its arrays. */
		bool EvaluateTechnique(Port& p, std::uint32_t d, bool& a_bindBase)
		{
			const std::uint32_t technique = (d >> 24) & 0x3f;
			switch (technique) {
			case 1:  // Envmap: cube, mask; EnvmapData.xy = (envMapScale +0xb0, the mask exists)
				p.BindCube(0xa0);
				p.BindMask(0xa8);
				p.PS(kPSEnvmapData, 1, p.Has(0xa8) ? kOneBits : kZeroBits);
				p.PSCopy(kPSEnvmapData, 0, 0xb0);
				break;
			case 2:  // Glowmap
				p.Bind(6, 0xa0);
				break;
			case 3:  // Parallax
				p.Bind(3, 0xa0);
				break;
			case 4:  // FaceGen: tint t3, detail t4, subsurface t12
				p.Bind(3, 0xa0);
				p.Bind(4, 0xa8);
				p.Bind(12, 0xb0);
				break;
			case 5:  // FaceGenRGBTint
			case 6:  // Hair: TintColor.xyz = +0xa0..+0xa8 (w unwritten)
				p.PSCopies(kPSTintColor, 3, 0xa0);
				break;
			case 7:  // ParallaxOcc: ParallaxOccData.xy = (+0xac scale, +0xa8 max passes)
				p.Bind(3, 0xa0);
				p.PSCopy(kPSParallaxOccData, 1, 0xa8);
				p.PSCopy(kPSParallaxOccData, 0, 0xac);
				break;
			case 8:     // MTLand
			case 0x13:  // MTLandLODBlend
				if (!EvaluateLandscape(p))
					return false;
				a_bindBase = false;
				break;
			case 9:     // LODLand
			case 0x12:  // LODLandNoise
				if ((d & 0x3f000000u) == 0x12000000u) {
					// The noise texture at +0xb0 if any. t15 gets clamp mode 3 and filter mode 1 either way.
					if (p.Has(0xb0))
						p.Bind(15, 0xb0);
					p.SetAddress(15, 3);
					p.SetFilter(15, 1);
				}
				break;
			case 0xb:  // MultilayerParallax: layer t8; MultiLayerParallaxData = +0xb8..+0xc4; cube, mask; EnvmapData.xy = (+0xc8, mask exists)
				p.Bind(8, 0xa0);
				p.PSCopies(kPSMultiLayerParallaxData, 4, 0xb8);
				p.BindCube(0xa8);
				p.BindMask(0xb0);
				p.PS(kPSEnvmapData, 1, p.Has(0xb0) ? kOneBits : kZeroBits);
				p.PSCopy(kPSEnvmapData, 0, 0xc8);
				break;
			case 0xe:  // MultiIndexSparkle: SparkleParams = +0xa0..+0xac
				// The engine reads these on any class. A plain material under kMultiIndexSnow | kProjectedUV, such as vanilla glaciers and ice, ends at 0xa0,
				// so the engine reads the next heap object and the sparkle is almost always off by accident. DCLF uses the Snow class's constructor
				// default (1, 1, 1, 1; SE 100118).
				if (p.c.size < 0xb0) {
					for (std::uint32_t i = 0; i < 4; ++i)
						p.PSFloat(kPSSparkleParams, i, 1.0f);
					break;
				}
				p.PSCopies(kPSSparkleParams, 4, 0xa0);
				break;
			case 0x10:  // Eye: cube, mask; Left/RightEyeCenter.xyz = +0xb4.., +0xc0..; EnvmapData.xy = (+0xb0, mask exists)
				p.BindCube(0xa0);
				p.BindMask(0xa8);
				p.VSCopies(kVSLeftEyeCenter, 3, 0xb4);
				p.VSCopies(kVSRightEyeCenter, 3, 0xc0);
				p.PS(kPSEnvmapData, 1, p.Has(0xa8) ? kOneBits : kZeroBits);
				p.PSCopy(kPSEnvmapData, 0, 0xb0);
				break;
			default:  // 0, TreeAnim, LODObjects, LODObjectHD, Cloud, and anything above 0x13: nothing
				break;
			}
			return true;
		}

		/**
		 * @brief What follows the technique, in SetupMaterial's order. Without its AmbientSpecular write: the draws read that colour from the
		 * frame's lighting.
		 */
		void EvaluateFeatures(Port& p, std::uint32_t d, const VanillaFrame& a_frame, bool a_bindBase)
		{
			// Offset (+0xc/+0x10) and scale (+0x1c/+0x20) of the buffer the frame reads, 8 bytes per buffer.
			const std::size_t buffer = static_cast<std::size_t>(a_frame.textureTransformBuffer) * 8;
			p.VSCopy(kVSTexcoordOffset, 0, 0xc + buffer);
			p.VSCopy(kVSTexcoordOffset, 1, 0x10 + buffer);
			p.VSCopy(kVSTexcoordOffset, 2, 0x1c + buffer);
			p.VSCopy(kVSTexcoordOffset, 3, 0x20 + buffer);

			if (d & kSpecular) {
				// specularColor (+0x38..+0x40) times specularColorScale (+0x8c), with specularPower (+0x88).
				const float scale = p.Float(0x8c);
				p.PSFloat(kPSSpecularColor, 0, p.Float(0x38) * scale);
				p.PSFloat(kPSSpecularColor, 1, p.Float(0x3c) * scale);
				p.PSFloat(kPSSpecularColor, 2, p.Float(0x40) * scale);
				p.PSCopy(kPSSpecularColor, 3, 0x88);
				if (d & kModelSpaceNormals) {
					// The specular map.
					p.Bind(2, kSpecularBackLighting);
					p.SetFilter(2, 3);
				}
			}
			// The texture in t12, and LightingEffectParams.xy from +0x90 and +0x94.
			for (const auto flag : { kSoftLighting, kRimLighting }) {
				if (!(d & flag))
					continue;
				p.Bind(12, kRimSoftLighting);
				p.PSCopies(kPSLightingEffectParams, 2, 0x90);
			}
			if (d & kBackLighting)
				p.Bind(9, kSpecularBackLighting);
			if (a_bindBase) {
				// t0 is the diffuse texture, or the render target the material names at +0x50. t1 is the normal map.
				const auto target = static_cast<std::int32_t>(p.Bits(kDiffuseRenderTarget));
				if (target == -1) {
					p.Bind(0, kDiffuse);
				} else {
					p.SetTexture(0, p.RenderTarget(target));
					p.SetAddress(0, p.Bits(kTextureClampMode));
				}
				p.Bind(1, kNormal);
			}
			if (d & kCharacterLight) {
				// The adapted luminance, clamp mode 0. The draws read it from the frame's register, so the record has no view.
				p.SetTexture(11, nullptr);
				p.SetAddress(11, 0);
				for (std::uint32_t i = 0; i < 4; ++i)
					p.PSFloat(kPSCharacterLightParams, i, a_frame.fullBright ? a_frame.characterLight[i] : 0.0f);
			}
			// SetupGeometry binds the world map's normals (AE 107300 + 0x1071) after SetupMaterial, so they replace a soft light texture in t12. It sets
			// no filter mode there, so the slots keep the land's or the default, both anisotropic.
			if (d & kWorldMap)
				for (std::uint32_t i = 0; i < 2; ++i) {
					p.SetTexture(12 + i, a_frame.worldMapOverlayViews[i]);
					p.SetAddress(12 + i, 3);
					p.SetFilter(12 + i, 3);
				}
		}
	}

	VanillaFrame SampleVanillaFrame()
	{
		CS_ENGINE_READ_MARK(ShaderManagerState);
		VanillaFrame frame;
		auto raw = [](std::uintptr_t a_offset) { return reinterpret_cast<const std::byte*>(REL::Offset(a_offset).address()); };
		auto readByte = [&](std::uintptr_t a_offset) { return *reinterpret_cast<const std::uint8_t*>(raw(a_offset)); };
		auto readBytes = [&](void* a_out, std::uintptr_t a_offset, std::size_t a_bytes) { std::memcpy(a_out, raw(a_offset), a_bytes); };

		frame.techniqueByte12 = readByte(kTechniqueByte12);
		frame.techniqueByte7 = readByte(kTechniqueByte7);
		readBytes(&frame.textureTransformBuffer, kTextureTransformBuffer, sizeof(std::uint32_t));
		frame.textureFlips = Simulation::TextureFlips();
		readBytes(frame.characterLight.data(), kCharacterLightGlobal, sizeof(float) * 4);
		frame.fullBright = readByte(kFullBright);

		if (const auto* graphicsState = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)) {
			const auto& state = graphicsState->GetRuntimeData();
			frame.defaultBlack = state.defaultTextureBlack.get();
			frame.defaultWhite = state.defaultTextureWhite.get();
			frame.defaultNormalMap = state.defaultTextureNormalMap.get();
			frame.defaultBlackView = ViewOf(frame.defaultBlack);
			frame.defaultWhiteView = ViewOf(frame.defaultWhite);
			frame.defaultNormalMapView = ViewOf(frame.defaultNormalMap);
		}
		frame.envMaskDefaultView = ViewOf(*reinterpret_cast<const void* const*>(raw(kEnvMaskDefault)));
		const auto& shaderState = RE::BSShaderManager::State::GetSingleton();
		frame.worldMapOverlayViews = { ViewOf(shaderState.worldMapOverlayNormal.get()), ViewOf(shaderState.worldMapOverlayNormalSnow.get()) };
		// As SetupMaterial reads them (AE 107298 + 0xab9, AE 107298 + 0xbd8).
		for (std::uint32_t i = 0, count = VanillaRenderTargets(); i < count; ++i)
			frame.renderTargetViews[i] = *reinterpret_cast<ID3D11ShaderResourceView* const*>(raw(kRenderTargetViews + 0x30 * i));
		frame.sampled = true;
		return frame;
	}

	ID3D11ShaderResourceView* ViewOf(const void* a_texture)
	{
		// The renderer texture at +0x48, then its SRV at +0x10, as AE 107329 and the inline binds read them.
		if (!a_texture)
			return nullptr;
		const auto* rendererTexture = *reinterpret_cast<const std::byte* const*>(static_cast<const std::byte*>(a_texture) + 0x48);
		return rendererTexture ? *reinterpret_cast<ID3D11ShaderResourceView* const*>(rendererTexture + 0x10) : nullptr;
	}

	void VanillaTextureFields(const RE::BSShaderMaterial& a_material, std::uint16_t* a_out, std::uint32_t& a_count)
	{
		const auto* c = ClassOf(*reinterpret_cast<const void* const*>(&a_material));
		a_count = c ? c->textureCount : 0;
		if (c)
			std::copy_n(c->textures.begin(), a_count, a_out);
	}

	std::uint32_t VanillaClassSize(const RE::BSShaderMaterial& a_material)
	{
		const auto* c = ClassOf(*reinterpret_cast<const void* const*>(&a_material));
		return c ? c->size : 0;
	}

	bool EvaluateVanilla(const MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const VanillaFrame& a_frame, MaterialRecord& a_out)
	{
		if (!a_frame.sampled)
			return false;
		// A contributor's class gets here when its Replace hands the pass back, as for a PBR material without its textures. Vanilla code runs on a
		// Base-derived object: texture fields from the base, size from the class.
		const bool asBase = Extensions::MaterialClassVanillaAsBase(a_snapshot.materialClass);
		VanillaClass pbrBase = Classes()[1];
		pbrBase.size = a_snapshot.size;
		const auto* c = asBase ? &pbrBase : ClassOf(a_snapshot.vtable);
		if (!c || a_snapshot.size < c->size)
			return false;

		ResetRecord(a_out);

		const std::uint32_t d = TechniqueDescriptor(a_passDescriptor, a_frame);
		Port p(a_snapshot, *c, a_frame, a_out);
		bool bindBase = true;  // every technique but MTLand
		if (!EvaluateTechnique(p, d, bindBase))
			return false;
		EvaluateFeatures(p, d, a_frame, bindBase);

		if (p.failed)
			return false;
		// A record holds an address mode only with a written texture.
		for (std::uint32_t slot = 0; slot < kPixelTextureSlots; ++slot)
			if (!((a_out.textureWritten >> slot) & 1))
				a_out.addressModes[slot] = 0;
		return true;
	}
}
