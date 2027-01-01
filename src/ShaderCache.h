#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "ShaderTools/EngineShaderDefines.h"

namespace SIE
{
	namespace SShaderCache
	{
		/** @brief Extracts the technique field (bits 24-29) from a shader descriptor. */
		constexpr uint32_t GetTechnique(uint32_t a_descriptor)
		{
			return 0x3F & (a_descriptor >> 24);
		}
	}

	/** @brief The shader options and what a user does to all shaders: reload, clear the store, watch the files. The scene renderer and the render graph build the shaders. */
	class ShaderCache
	{
	public:
		static ShaderCache& Instance()
		{
			static ShaderCache instance;
			return instance;
		}

		/** @brief Whether stages of the start are still to compile. */
		bool IsCompiling() const;
		/** @brief The game closes: drops the stages not asked for yet. */
		void StopCompilation();
		/** @brief Requests and stages of the start, done and in all. */
		uint64_t GetCompletedTasks() const;
		uint64_t GetTotalTasks() const;
		/** @brief How long the start's compilation took, or takes so far. */
		std::string GetCompileTime() const;

		/** @brief Whether the compiled shaders are written as raw blobs. */
		bool IsDump() const { return isDump; }
		void SetDump(bool a_value) { isDump = a_value; }

		/** @brief Whether compiled shaders are kept on disk. */
		bool IsDiskCache() const { return isDiskCache; }
		void SetDiskCache(bool a_value) { isDiskCache = a_value; }
		/** @brief Deletes the shader store. */
		void DeleteDiskCache();
		/** @brief Deletes the drivers' pipeline caches. */
		void DeletePipelineCaches();
		struct ShaderStoreUsage
		{
			std::string path;  // absolute, UTF-8
			uint64_t artifacts = 0;
			uint64_t bytes = 0;
			uint64_t maxBytes = 0;
			uint64_t pipelineFiles = 0;  // the drivers' caches, of every device configuration
			uint64_t pipelineBytes = 0;
		};
		/** @brief Walks the folder on disk, so call it away from the frame. */
		ShaderStoreUsage GetShaderStoreUsage();
		/** @brief True after a user action cleared every shader, until the menu banner is dismissed. */
		bool IsRecachePending() const { return recachePending; }
		void SetRecachePending(bool a_value) { recachePending = a_value; }

		/** @brief Whether an edited shader file reloads the shaders built from it. */
		bool UseFileWatcher() const { return fileWatcher != nullptr; }
		void SetFileWatcher(bool a_value);

		/** @brief Builds every shader again from the files on disk, and tells the features. Render owner. */
		void Clear();
		/** @brief Clears at the end of the frame. Any thread. */
		void RequestClear() { clearRequested.store(true, std::memory_order_release); }
		/**
		 * @brief Calls a_activate to change what shaders compile with, then clears. Render owner. While a request of the start's stages runs,
		 * that waits for a later frame's end, and calls until then are ignored, so call it each frame until a_activate ran.
		 */
		void Reload(const std::function<void()>& a_activate);
		/** @brief Does a requested clear, and a reload that had to wait. Render owner, after each present. */
		void ServiceFrameEnd();

		bool IsHideErrors() const { return hideError; }
		void ToggleErrorMessages() { hideError = !hideError; }

		/** @brief The user, or a change of the defines, let the game go on while shaders still compile. */
		std::atomic_bool backgroundCompilation{ false };
		bool menuLoaded = false;

		enum class LightingShaderTechniques
		{
			None = 0,
			Envmap = 1,
			Glowmap = 2,
			Parallax = 3,
			Facegen = 4,
			FacegenRGBTint = 5,
			Hair = 6,
			ParallaxOcc = 7,
			MTLand = 8,
			LODLand = 9,
			Snow = 10,  // unused
			MultilayerParallax = 11,
			TreeAnim = 12,
			LODObjects = 13,
			MultiIndexSparkle = 14,
			LODObjectHD = 15,
			Eye = 16,
			Cloud = 17,  // unused
			LODLandNoise = 18,
			MTLandLODBlend = 19,
		};

		/** @brief Decodes the lighting technique from a Lighting shader descriptor. */
		static constexpr LightingShaderTechniques GetLightingTechnique(uint32_t a_descriptor)
		{
			return static_cast<LightingShaderTechniques>(SShaderCache::GetTechnique(a_descriptor));
		}

		enum class LightingShaderFlags
		{
			VC = 1 << 0,
			Skinned = 1 << 1,
			ModelSpaceNormals = 1 << 2,
			// Bits 3-8 hold light counts in raw techniques and are free in vanilla shader descriptors.
			// Community Shaders start
			TruePbr = 1 << 3,
			Deferred = 1 << 4,
			LandscapeSeams = 1 << 5,  // Runtime pixel bit: stripped from lookups, read by Lighting.hlsl
			PbrMato = 1 << 6,         // Pixel descriptor only; raw techniques carry a shadow light count here.
			// Community Shaders end
			Specular = 1 << 9,
			SoftLighting = 1 << 10,
			RimLighting = 1 << 11,
			BackLighting = 1 << 12,
			ShadowDir = 1 << 13,
			DefShadow = 1 << 14,
			ProjectedUV = 1 << 15,
			AnisoLighting = 1 << 16,  // Reused for glint with PBR
			AmbientSpecular = 1 << 17,
			WorldMap = 1 << 18,
			BaseObjectIsSnow = 1 << 19,
			DoAlphaTest = 1 << 20,
			Snow = 1 << 21,
			CharacterLight = 1 << 22,
			AdditionalAlphaMask = 1 << 23
		};

		enum class BloodSplatterShaderTechniques
		{
			Splatter = 0,
			Flare = 1,
		};

		enum class DistantTreeShaderTechniques
		{
			DistantTreeBlock = 0,
			Depth = 1,
		};

		enum class DistantTreeShaderFlags
		{
			Deferred = 1 << 8,
			AlphaTest = 1 << 16,
		};

		enum class SkyShaderTechniques
		{
			SunOcclude = 0,
			SunGlare = 1,
			MoonAndStarsMask = 2,
			Stars = 3,
			Clouds = 4,
			CloudsLerp = 5,
			CloudsFade = 6,
			Texture = 7,
			Sky = 8,
		};

		enum class GrassShaderTechniques
		{
			RenderDepthStencil = 7,
			RenderDepth = 8,
			TruePbr = 9,
		};

		enum class GrassShaderFlags
		{
			AlphaTest = 0x10000,
		};

		enum class ParticleShaderTechniques
		{
			Particles = 0,
			ParticlesGryColor = 1,
			ParticlesGryAlpha = 2,
			ParticlesGryColorAlpha = 3,
			EnvCubeSnow = 4,
			EnvCubeRain = 5,
		};

		enum class WaterShaderTechniques
		{
			Underwater = 8,  // 0x8
			Lod = 9,         // 0x9
			Stencil = 10,    // 0xA
			Simple = 11,     // 0xB
		};

		enum class WaterShaderFlags
		{
			Vc = 1 << 0,                // 0x1
			NormalTexCoord = 1 << 1,    // 0x2
			Reflections = 1 << 2,       // 0x4
			Refractions = 1 << 3,       // 0x8
			Depth = 1 << 4,             // 0x10
			Interior = 1 << 5,          // 0x20
			Wading = 1 << 6,            // 0x40
			VertexAlphaDepth = 1 << 7,  // 0x80
			Cubemap = 1 << 8,           // 0x100
			Flowmap = 1 << 9,           // 0x200
			BlendNormals = 1 << 10,     // 0x400
		};

		enum class EffectShaderFlags
		{
			Vc = 1 << 0,
			TexCoord = 1 << 1,
			TexCoordIndex = 1 << 2,
			Skinned = 1 << 3,
			Normals = 1 << 4,
			BinormalTangent = 1 << 5,
			Texture = 1 << 6,
			IndexedTexture = 1 << 7,
			Falloff = 1 << 8,
			AddBlend = 1 << 10,
			MultBlend = 1 << 11,
			Particles = 1 << 12,
			StripParticles = 1 << 13,
			Blood = 1 << 14,
			Membrane = 1 << 15,
			Lighting = 1 << 16,
			ProjectedUv = 1 << 17,
			Soft = 1 << 18,
			GrayscaleToColor = 1 << 19,
			GrayscaleToAlpha = 1 << 20,
			IgnoreTexAlpha = 1 << 21,
			MultBlendDecal = 1 << 22,
			AlphaTest = 1 << 23,
			SkyObject = 1 << 24,
			MsnSpuSkinned = 1 << 25,
			MotionVectorsNormals = 1 << 26,
			Deferred = 1 << 27
		};

		enum class UtilityShaderFlags : uint64_t
		{
			Vc = 1 << 0,
			Texture = 1 << 1,
			Skinned = 1 << 2,
			Normals = 1 << 3,
			BinormalTangent = 1 << 4,
			AlphaTest = 1 << 7,
			LodLandscape = 1 << 8,
			RenderNormal = 1 << 9,
			RenderNormalFalloff = 1 << 10,
			RenderNormalClamp = 1 << 11,
			RenderNormalClear = 1 << 12,
			RenderDepth = 1 << 13,
			RenderShadowmap = 1 << 14,
			RenderShadowmapClamped = 1 << 15,
			GrayscaleToAlpha = 1 << 15,
			RenderShadowmapPb = 1 << 16,
			AdditionalAlphaMask = 1 << 16,
			DepthWriteDecals = 1 << 17,
			DebugShadowSplit = 1 << 18,
			DebugColor = 1 << 19,
			GrayscaleMask = 1 << 20,
			RenderShadowmask = 1 << 21,
			RenderShadowmaskSpot = 1 << 22,
			RenderShadowmaskPb = 1 << 23,
			RenderShadowmaskDpb = 1 << 24,
			RenderBaseTexture = 1 << 25,
			TreeAnim = 1 << 26,
			LodObject = 1 << 27,
			LocalMapFogOfWar = 1 << 28,
			OpaqueEffect = 1 << 29,
			TruePbr = 1 << 30,
		};

	private:
		struct FileWatcher;

		ShaderCache();
		~ShaderCache();
		/** @brief Runs pendingReload once no request reads what it changes. */
		void FinishReload();

		bool isDiskCache = true;
		bool isDump = false;
		bool hideError = false;
		bool recachePending = false;
		std::function<void()> pendingReload;  // until it ran; render owner
		std::atomic<bool> clearRequested{ false };
		std::unique_ptr<FileWatcher> fileWatcher;
	};
}
