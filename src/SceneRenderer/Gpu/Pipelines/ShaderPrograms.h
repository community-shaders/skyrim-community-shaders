#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawFamilyLaneSlots.h"
#include "SceneRenderer/Scene/Model/Records.h"

namespace SceneRenderer
{
	static_assert(ProgramFamilySlotOf(Api::ProgramFamily::Effect).keyBit == kRasterEffect &&
					  ProgramFamilySlotOf(Api::ProgramFamily::Effect).spareShift == kRasterLightingSpareShift,
		"the Effect family's slot is not Records.h's kRasterEffect and kRasterLightingSpareShift");
	static_assert(ProgramFamilySlotOf(Api::ProgramFamily::Water).keyBit == kRasterWater, "the Water family's slot is not Records.h's kRasterWater");
	static_assert(ProgramFamilySlotOf(Api::ProgramFamily::ParticleShader).keyBit == kRasterParticleShader,
		"the particle shader family's slot is not Records.h's kRasterParticleShader");
	/** @brief DXC's -fvk-{b,t,s,u}-shift, so the layout maps each register class on its own. */
	inline constexpr std::uint32_t kBindingShiftB = 0;
	inline constexpr std::uint32_t kBindingShiftT = 200;
	inline constexpr std::uint32_t kBindingShiftS = 400;
	inline constexpr std::uint32_t kBindingShiftU = 500;

	/** @brief Which runtime descriptors a pulled stage takes as literals. */
	inline constexpr std::uint8_t kLiteralVertex = 1, kLiteralPixel = 2, kLiteralBoth = kLiteralVertex | kLiteralPixel;

	enum class FoliageStage : std::uint8_t
	{
		None,
		Id,     // the Z-prepass's alpha-tested pair, which also writes the pixel's ID
		Pose,   // compute: the vertex stage for the vertices of a draw
		Light,  // compute: the colour pixel stage for the pixels of the IDs
	};

	struct ShaderStageSpec
	{
		bool pixel = false;
		std::uint32_t descriptor = 0;
		bool depth = false;
		bool pulled = false;
		// The runtime descriptors a pulled stage is compiled for, so the compiler folds the permutation branches. Only those in literals count.
		std::uint8_t literals = 0;
		std::uint32_t runtimeVertex = 0, runtimePixel = 0;
		// For the Z-prepass's alpha test (DCLF_DEPTH_TEX): the vertex stage passes the diffuse texture's and sampler's heap indices as a
		// flat attribute, so the sample does not wait on the material row's loads.
		bool depthTex = false;
		// DCLF_LATE_DEPTH: the pipeline writes depth, which must not happen for a discarded fragment. Other colour builds test depth
		// before shading ([earlydepthstencil]).
		bool lateDepth = false;
		// A depthTex build that carries only what the alpha test reads (DCLF_DEPTH_ALPHA, LightingDepthAlpha). It changes both stages' interface.
		bool depthAlpha = false;
		// The index plus one of the view set whose define the stage has (ViewKeyRule::pixelDefine), or 0.
		std::uint8_t pixelView = 0;
		FoliageStage foliage = FoliageStage::None;
	};

	/** @brief A key's lookup descriptors, and the runtime ones its pulled stages are compiled for. */
	struct ProgramDescriptors
	{
		std::uint32_t vertex = 0, pixel = 0;
		std::uint32_t runtimeVertex = 0, runtimePixel = 0;
		// Bits of ShaderStageSpec, as words so the hash covers no padding.
		std::uint32_t lateDepth = 0;
		std::uint32_t pixelView = 0;

		bool operator==(const ProgramDescriptors&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<ProgramDescriptors>);

	enum class ProgramKind : std::uint32_t
	{
		Lighting,           // a main pipeline's
		Family,             // the same of a program family's shader
		Shadow,             // Utility's, for the shadow and occlusion views and refraction
		Forward,            // Lighting's in the view sets' forward passes
		DrawFamily,         // a draw family's depth and colour
		DrawFamilyForward,  // and its forward pass
	};

	/** @brief Names a program: the stages that some pipelines are built from. */
	struct ProgramId
	{
		ProgramKind kind = ProgramKind::Lighting;
		std::uint32_t family = 0;        // the program family's or the draw family's index
		ProgramDescriptors descriptors;  // none for a draw family. Utility's technique is both lookup descriptors.

		/** @brief A main pipeline's. */
		static ProgramId Of(const PipelineKey& a_key);
		static ProgramId Shadow(std::uint32_t a_technique) { return { ProgramKind::Shadow, 0, { a_technique, a_technique } }; }
		static ProgramId Forward(const ProgramDescriptors& a_descriptors) { return { ProgramKind::Forward, 0, a_descriptors }; }
		static ProgramId DrawFamily(Api::DrawFamily a_family) { return { ProgramKind::DrawFamily, static_cast<std::uint32_t>(a_family), {} }; }
		static ProgramId DrawFamilyForward(Api::DrawFamily a_family) { return { ProgramKind::DrawFamilyForward, static_cast<std::uint32_t>(a_family), {} }; }

		bool operator==(const ProgramId&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<ProgramId>);
	using ProgramIdHash = BytesHash<ProgramId>;

	class StageModule;
	struct SpirvReflection;

	/**
	 * @brief A compiled stage's binary (SPIR-V or DXIL), as programs hold it: its size and where its bytes are. Most stages wait long for
	 * a pipeline or never get one, so the bytes stay in the shader store until a build reads them.
	 *
	 * A build makes its own copy of its program with ForBuild. The bytes of a stage are read when that copy first asks, and freed with
	 * the last copy that has them.
	 */
	class StageBinary
	{
	public:
		StageBinary() = default;
		explicit StageBinary(std::shared_ptr<const StageModule> a_module) :
			module(std::move(a_module)) {}

		std::size_t size() const;
		bool empty() const { return size() == 0; }

		/** @brief A copy that can give the bytes. One thread's, and not the render thread's: the first use reads a file. */
		StageBinary ForBuild() const;
		/** @brief A copy that holds no bytes. */
		StageBinary WithoutBytes() const { return StageBinary(module); }
		/** @brief The bytes, valid while this copy lives. Only a ForBuild copy has them. Throws when they can't be read. */
		std::span<const std::byte> Bytes() const;
		operator std::span<const std::byte>() const { return Bytes(); }
		const std::byte* data() const { return Bytes().data(); }

		/** @brief The module's hash. The stage is not empty. */
		std::uint64_t Hash() const;
		/**
		 * @brief What the module declares: its bindings, its outputs and the rows' block members. Read from the bytes by the first build that asks,
		 * so only a ForBuild copy can ask. Throws when it can't be read.
		 */
		const SpirvReflection& Reflection() const;
		/** @brief Whether the pixel stage discards, or writes depth, sample mask or memory. For a ForBuild copy. */
		bool DefersDepth() const;

	private:
		std::shared_ptr<const StageModule> module;
		bool forBuild = false;
		mutable std::shared_ptr<const std::vector<std::byte>> bytes;
	};

	/** @brief What a stage does in a program. The stages are pulled (ShaderStageSpec::pulled) unless their name says pushed. */
	enum class StageRole : std::uint8_t
	{
		Vertex,
		Pixel,
		DepthVertex,
		DepthPixel,
		// A draw family's second colour program.
		Vertex2,
		Pixel2,
		// The CPU pipeline's pushed draws. A main program has them on D3D12 too, for what they declare.
		PushedVertex,
		PushedPixel,
		PushedDepthPixel,
		DepthTexVertex,  // the depth vertex stage of an alpha test (ShaderStageSpec::depthTex)
		// The foliage visibility path's (FoliageStage).
		FoliageIdVertex,
		FoliageIdPixel,
		FoliagePose,
		FoliageLight,
		Count
	};

	/** @brief The compiled stages of a ProgramId. */
	struct ShaderProgram
	{
		std::array<StageBinary, static_cast<std::size_t>(StageRole::Count)> stages;  // by role, empty for one the program does not have
		std::uint32_t vertexAttributes = 0;                                          // the pushed vertex stage's. A key whose vertex layout lacks one fails.
		std::uint64_t fingerprint = 0;                                               // of its stages
		std::uint64_t sourcesGeneration = 0;                                         // the oldest stage's

		StageBinary& operator[](StageRole a_role) { return stages[static_cast<std::size_t>(a_role)]; }
		const StageBinary& operator[](StageRole a_role) const { return stages[static_cast<std::size_t>(a_role)]; }
		/** @brief A build's own copy, whose stages give their bytes (StageBinary::ForBuild). */
		ShaderProgram ForBuild() const;
	};
	/** @brief The programs a pipeline is built from. */
	using ProgramList = std::vector<std::shared_ptr<const ShaderProgram>>;

	/** @brief Whether a program can never be made from the current sources, and what the compiler said. */
	struct ProgramFailure
	{
		bool failed = false;
		std::string compile;  // the compiler's messages, empty when nothing was compiled
	};

	/** @brief Not a Utility descriptor's bit: builds with INTERIOR_WINDOW_CASTER (Interior Sun's caster clip). Never in a key slot's technique. */
	inline constexpr std::uint32_t kShadowWindowCasterTechnique = 1u << 31;

	/**
	 * @brief The SPIR-V or DXIL programs of the shader permutations DCLF draws.
	 *
	 * Each stage is compiled once, asynchronously, and cached on disk by content. The last stage of a program wakes the pipeline lane, which owns
	 * the program entries. When a shader reload moves the sources generation, the lane drops them all.
	 */
	class ShaderPrograms
	{
	public:
		struct Stats
		{
			std::uint32_t requested = 0;
			std::uint32_t ready = 0;
			std::uint32_t failed = 0;
			std::uint32_t fromCache = 0;  // stages
		};

		static ShaderPrograms& Get();

		bool Enabled() const;

		/** @brief Whether the colour build can discard: Lighting.hlsl does so only under DO_ALPHA_TEST and SPARKLE. */
		static constexpr bool LightingPixelDiscards(std::uint32_t a_pixel)
		{
			constexpr std::uint32_t kDoAlphaTest = 1u << 20, kTechniqueShift = 24, kTechniqueMask = 0x3F, kMultiIndexSparkle = 14;
			return (a_pixel & kDoAlphaTest) || ((a_pixel >> kTechniqueShift) & kTechniqueMask) == kMultiIndexSparkle;
		}
		/**
		 * @brief Whether the pixel's alpha is the diffuse texture's at the mesh's own coordinates, so no parallax, projection or land layers.
		 * Decided here for both stages, because the vertex descriptor drops some techniques (State::ModifyShaderLookup).
		 */
		static constexpr bool LightingDepthAlpha(std::uint32_t a_pixel)
		{
			constexpr std::uint32_t kWorldMap = 1u << 18, kTechniqueShift = 24, kTechniqueMask = 0x3F;
			// Envmap, MTLand, LODLand, MultilayerParallax, MultiIndexSparkle, Eye, LODLandNoise, MTLandLODBlend
			constexpr std::uint32_t kOthers = 1u << 1 | 1u << 8 | 1u << 9 | 1u << 11 | 1u << 14 | 1u << 16 | 1u << 18 | 1u << 19;
			const std::uint32_t technique = (a_pixel >> kTechniqueShift) & kTechniqueMask;
			return !(a_pixel & kWorldMap) && technique < 32 && !(kOthers & (1u << technique));
		}
		/** @brief Whether the colour pipeline may write depth (DrawPipelines::Impl::Build) and may drop fragments, by discard or alpha to coverage. */
		static constexpr bool LateDepthOf(const PipelineKey& a_key)
		{
			const std::uint32_t flags = a_key.rasterFlags;
			const bool writesDepth = RasterDecalGroup(flags) == 3 || RasterTerrainGroup(flags) == 1 || (RasterForward(flags) && (flags & kRasterForwardDepthWrite));
			return writesDepth && (LightingPixelDiscards(a_key.pixelDescriptor) || (flags & kRasterAlphaToCoverage));
		}
		/** @brief The pipeline lane. Requests the program on the first call. Null until it is made. */
		std::shared_ptr<const ShaderProgram> Find(const ProgramId& a_id, const RE::BSShader& a_shader, ProgramFailure& a_failed);

		/** @brief The pipeline lane. Makes the programs whose stages are done, and adds them and the failed ones to a_finished. */
		void UpdateLane(std::vector<ProgramId>& a_finished);

		/** @brief The pipeline lane, before UpdateLane. Drops every entry and returns true when a shader reload moved the sources. */
		bool FollowSources();

		/** @brief Pipeline lane. The sources generation that Find's programs are of, as of the last FollowSources. */
		std::uint64_t FollowedSources() const { return programsGeneration; }

		/** @brief Any thread. */
		static std::uint64_t CurrentSourcesGeneration();
		/** @brief Any thread. Whether a shader hot reload ran in this session, so a shader that doesn't compile may be an edit in progress. */
		static bool SourcesReloaded() { return CurrentSourcesGeneration() != 0; }
		static std::string SourcePathOf(const RE::BSShader& a_shader);

		/**
		 * @brief What Rebuild calls once, on any thread: with the programs in the order asked, or none and why. Once superseded is set, queued compiles
		 * do not run and it may get none.
		 */
		struct Rebuilt
		{
			std::function<void(ProgramList, std::string)> done;
			std::shared_ptr<const std::atomic<bool>> superseded;
		};
		/** @brief Any thread. Compiles the programs from the current files without blocking. */
		void Rebuild(const std::vector<ProgramId>& a_ids, const RE::BSShader& a_shader, Rebuilt a_done);

		/**
		 * @brief Any thread. Asks for the stages of a descriptor before the first world (StartupStages): Lighting, Utility and the families of the
		 * deferred ranges. Other shaders have none. A failed Lighting or Utility stage ends the game.
		 */
		void QueueStartupStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);
		/** @brief Any thread. The same for every technique of the shadow, occlusion and refraction pipelines, which the engine never loads. */
		void QueueDerivedStages(const RE::BSShader& a_utility);
		/** @brief Any thread. The engine shader last handed over for a family whose shader has no known global. Null before the first. */
		static const RE::BSShader* FamilyShader(Api::ProgramFamily a_family);
		/** @brief Any thread. The engine's shader load calls it for every shader. */
		static void NoteFamilyShader(const RE::BSShader& a_shader);
		/** @brief Any thread. Null before NoteFamilyShader had it. */
		static const RE::BSShader* LoadedLightingShader();
		/** @brief Any thread. */
		bool CanPrepareStages();
		/** @brief Any thread. Requests the stages of a main pipeline's program before Find asks for them. */
		void PrepareStages(const ProgramId& a_id, const RE::BSShader& a_shader);
		/** @brief Since the start. */
		struct StageCounts
		{
			std::uint32_t requested = 0, finished = 0;
		};
		/** @brief Any thread. */
		static StageCounts CountStages();

		/** @brief Any thread. */
		Stats GetStats() const
		{
			Stats result;
			result.requested = laneStats.requested.load(std::memory_order_relaxed);
			result.ready = laneStats.ready.load(std::memory_order_relaxed);
			result.failed = laneStats.failed.load(std::memory_order_relaxed);
			result.fromCache = laneStats.fromCache.load(std::memory_order_relaxed);
			return result;
		}

	private:
		ShaderPrograms();
		~ShaderPrograms();

		struct LaneProgram;
		struct StageCache;
		std::unique_ptr<StageCache> stages;
		/** @brief The shader files of one sources generation. Immutable. */
		struct Sources;
		std::shared_ptr<const Sources> sources;  // guarded by StageCache::requestMutex
		/** @brief Rereads the sources if the generation moved. */
		std::shared_ptr<const Sources> SourcesLocked();
		/** @brief Any thread. */
		std::shared_ptr<const Sources> CurrentSources();
		/** @brief The pipeline lane. Makes a program whose stages are all done, or fails it at the first failed one. */
		void FinishProgram(LaneProgram& a_program);

		ankerl::unordered_dense::map<ProgramId, std::unique_ptr<LaneProgram>, ProgramIdHash> programs;
		std::uint64_t programsGeneration = 0;
		struct LaneStats
		{
			std::atomic<std::uint32_t> requested{ 0 }, ready{ 0 }, failed{ 0 }, fromCache{ 0 };
		};
		LaneStats laneStats;
	};
}
