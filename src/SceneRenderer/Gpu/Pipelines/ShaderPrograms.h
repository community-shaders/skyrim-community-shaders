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
	// The Effect family's slot must match Records.h's effect key bits.
	static_assert(ProgramFamilySlotOf(Api::ProgramFamily::Effect).keyBit == kRasterEffect &&
	                  ProgramFamilySlotOf(Api::ProgramFamily::Effect).spareShift == kRasterLightingSpareShift,
		"the Effect family's slot is not Records.h's kRasterEffect and kRasterLightingSpareShift");
	static_assert(ProgramFamilySlotOf(Api::ProgramFamily::Water).keyBit == kRasterWater, "the Water family's slot is not Records.h's kRasterWater");
	static_assert(ProgramFamilySlotOf(Api::ProgramFamily::ParticleShader).keyBit == kRasterParticleShader,
		"the particle shader family's slot is not Records.h's kRasterParticleShader");
	/** @brief Register classes shifted onto separate binding ranges in set 0 (DXC -fvk-{b,t,s,u}-shift), so the layout maps each on its own. */
	inline constexpr std::uint32_t kBindingShiftB = 0;
	inline constexpr std::uint32_t kBindingShiftT = 200;
	inline constexpr std::uint32_t kBindingShiftS = 400;
	inline constexpr std::uint32_t kBindingShiftU = 500;

	/** @brief ShaderStageSpec::literals bits: which runtime descriptors a pulled stage takes as literals. */
	inline constexpr std::uint8_t kLiteralVertex = 1, kLiteralPixel = 2, kLiteralBoth = kLiteralVertex | kLiteralPixel;

	/** @brief One stage of a program and its depth-only and pulled builds. */
	struct ShaderStageSpec
	{
		bool pixel = false;
		std::uint32_t descriptor = 0;
		bool depth = false;
		bool pulled = false;
		// A pulled stage compiled for its key's runtime descriptors (DCLF_RUNTIME_VS_DESCRIPTOR, DCLF_RUNTIME_PS_DESCRIPTOR), so the
		// compiler folds the permutation branches. The words count only for the literals bits set.
		std::uint8_t literals = 0;
		std::uint32_t runtimeVertex = 0, runtimePixel = 0;
		// A pulled Lighting build for the Z-prepass's alpha test (DCLF_DEPTH_TEX): the vertex stage passes the diffuse texture's and
		// sampler's heap indices to the pixel stage as a flat attribute, so its sample does not wait on the material row's loads.
		bool depthTex = false;
		// A colour pixel stage whose pipeline writes depth and may drop fragments (DCLF_LATE_DEPTH): it keeps the late depth test,
		// so no depth is written for a fragment it discards. Other colour builds test depth before shading ([earlydepthstencil]).
		bool lateDepth = false;
		// A depthTex build whose two stages carry only what the alpha test reads (DCLF_DEPTH_ALPHA, ShaderPrograms::LightingDepthAlpha).
		// It changes their interface, and one vertex descriptor draws with pixel descriptors of both kinds, so each has its own build.
		bool depthAlpha = false;
		// A pixel stage with its view set's own define (ViewKeyRule::pixelDefine): the set's index plus one, or 0.
		std::uint8_t pixelView = 0;
	};

	/**
	 * @brief A Lighting or program family program's descriptors: the key's lookup pair, and the runtime pair its pulled stages
	 * are compiled for. Draws whose runtime descriptors differ draw with different programs.
	 */
	struct ProgramDescriptors
	{
		std::uint32_t vertex = 0, pixel = 0;
		std::uint32_t runtimeVertex = 0, runtimePixel = 0;
		// 1 when the colour pixel stages are DCLF_LATE_DEPTH builds (ShaderStageSpec::lateDepth, ShaderPrograms::LateDepthOf).
		std::uint32_t lateDepth = 0;
		// Forward programs: ShaderStageSpec::pixelView.
		std::uint32_t pixelView = 0;

		bool operator==(const ProgramDescriptors&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<ProgramDescriptors>);
	struct ProgramDescriptorsHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const ProgramDescriptors& a_key) const noexcept { return ankerl::unordered_dense::detail::wyhash::hash(&a_key, sizeof(a_key)); }
	};

	/**
	 * @brief A compiled stage's binary (SPIR-V or DXIL): immutable bytes shared with the stage cache's artifact, which owns the one copy.
	 * Programs, and the pipeline builds made from them, hold a reference, so the bytes live while any of them can still build a pipeline.
	 */
	class StageBinary
	{
	public:
		StageBinary() = default;
		/** @brief a_bytes may alias the object that owns them (an aliasing shared_ptr), which it then keeps alive. */
		explicit StageBinary(std::shared_ptr<const std::vector<std::byte>> a_bytes) :
			bytes(std::move(a_bytes)) {}

		std::span<const std::byte> Bytes() const { return bytes ? std::span<const std::byte>(*bytes) : std::span<const std::byte>(); }
		operator std::span<const std::byte>() const { return Bytes(); }
		const std::byte* data() const { return Bytes().data(); }
		std::size_t size() const { return bytes ? bytes->size() : 0; }
		bool empty() const { return size() == 0; }

	private:
		std::shared_ptr<const std::vector<std::byte>> bytes;
	};

	// DCLF_BINDLESS builds read the per-object values from the record table at t127 instead of the draw's constant buffers.
	// That makes the binding record identical for every draw of a (material, pipeline) pair, so it is deduplicated.

	/**
	 * @brief SPIR-V builds of the shader permutations DCLF draws.
	 *
	 * Each stage is compiled once, asynchronously, from the same source and defines as the D3D11 build plus DCLF_ORG. Results are
	 * content-addressed and cached on disk. Every vertex stage pulls its own attributes.
	 *
	 * Completions push to a lock-free queue and wake the pipeline lane, which owns every program entry. Nothing polls a compile.
	 * For hot reload, every stage, entry and program belongs to one sources generation. When it moves, the lane drops its entries.
	 */
	/** @brief Whether a program can never be made from the current sources, and what the compiler said. */
	struct ProgramFailure
	{
		bool failed = false;
		std::string compile;  // the stage's messages; empty when a source is missing, so nothing was compiled
	};

	/**
	 * @brief A shadow program's technique bit that no Utility descriptor uses: the sun cascades' window casters, built with
	 * INTERIOR_WINDOW_CASTER (Interior Sun's caster clip). Only program requests carry it, never a key slot's technique.
	 */
	inline constexpr std::uint32_t kShadowWindowCasterTechnique = 1u << 31;

	class ShaderPrograms
	{
	public:
		struct Program
		{
			// Pulls its attributes from the buffers in the draw's push data. Both variants draw with it.
			StageBinary vertex;
			StageBinary pixel;
			StageBinary depthPixel;  // built with DCLF_DEPTH_ONLY
			// The Z-prepass plain draws' stages, which fetch their vertices and rows themselves.
			StageBinary pulledVertex;
			StageBinary pulledDepthPixel;
			// The plain colour draws' pixel stage.
			StageBinary pulledPixel;
			// For a depth pipeline without a pixel stage. Empty for a program family's.
			StageBinary pulledDepthVertex;
			// For an alpha-tested depth pipeline: pulledVertex's build that also passes pulledDepthPixel its texture indices
			// (DCLF_DEPTH_TEX). Empty for a program family's.
			StageBinary pulledDepthTexVertex;
			// The vertex attributes the stages read. A key whose vertex layout lacks one fails, as the input assembler's layout did.
			std::uint32_t vertexAttributes = 0;
			// The sources generation is the oldest the stages were compiled for.
			std::uint64_t fingerprint = 0, sourcesGeneration = 0;
		};

		struct Stats
		{
			std::uint32_t requested = 0;
			std::uint32_t ready = 0;
			std::uint32_t failed = 0;
			std::uint32_t fromCache = 0;
			std::uint32_t shadowRequested = 0;
			std::uint32_t shadowReady = 0;
			std::uint32_t shadowFailed = 0;
			// Lighting programs by lookup pair: pairs seen, how many draw with several runtime pairs, and the most for one pair.
			std::uint32_t lookupPairs = 0, severalRuntime = 0, mostRuntime = 0;
		};

		static ShaderPrograms& Get();

		/** @brief Whether SPIR-V compilation is available. */
		bool Enabled() const;

		/** @brief Stages a runtime request needed that no precompile had asked for, so they compiled on demand. */
		static constexpr std::uint8_t kOnDemandVertex = 1, kOnDemandPixel = 2, kOnDemandDepthPixel = 4, kOnDemandPulledVertex = 8,
									  kOnDemandPulledDepthPixel = 16, kOnDemandPulledPixel = 32, kOnDemandPulledDepthVertex = 64,
									  kOnDemandPulledDepthTexVertex = 128;
		static std::string OnDemandStages(std::uint8_t a_stages);

		/**
		 * @brief The pipeline lane. The key's program once its stages compiled, requesting them on the first call. Null otherwise.
		 * a_failed tells whether the program can never be made, and why.
		 */
		std::shared_ptr<const Program> Find(const PipelineKey& a_key, RE::BSShader& a_lighting, std::uint8_t* a_onDemand = nullptr, ProgramFailure* a_failed = nullptr);
		/**
		 * @brief Whether a Lighting pixel descriptor's colour build can drop fragments: Lighting.hlsl discards only under DO_ALPHA_TEST
		 * (alpha test, AdditionalAlphaMask) and SPARKLE (the MultiIndexSparkle technique).
		 */
		static constexpr bool LightingPixelDiscards(std::uint32_t a_pixel)
		{
			constexpr std::uint32_t kDoAlphaTest = 1u << 20, kTechniqueShift = 24, kTechniqueMask = 0x3F, kMultiIndexSparkle = 14;
			return (a_pixel & kDoAlphaTest) || ((a_pixel >> kTechniqueShift) & kTechniqueMask) == kMultiIndexSparkle;
		}
		/**
		 * @brief Whether a Lighting pixel descriptor's alpha is the diffuse texture's at the mesh's own coordinates. The other techniques'
		 * depends on more: parallax by an environment mask, a projected texture, land layers. Decided here for both stages, because the
		 * vertex descriptor drops some techniques (State::ModifyShaderLookup), so that stage cannot tell.
		 */
		static constexpr bool LightingDepthAlpha(std::uint32_t a_pixel)
		{
			constexpr std::uint32_t kWorldMap = 1u << 18, kTechniqueShift = 24, kTechniqueMask = 0x3F;
			// Envmap, MTLand, LODLand, MultilayerParallax, MultiIndexSparkle, Eye, LODLandNoise, MTLandLODBlend
			constexpr std::uint32_t kOthers = 1u << 1 | 1u << 8 | 1u << 9 | 1u << 11 | 1u << 14 | 1u << 16 | 1u << 18 | 1u << 19;
			const std::uint32_t technique = (a_pixel >> kTechniqueShift) & kTechniqueMask;
			return !(a_pixel & kWorldMap) && technique < 32 && !(kOthers & (1u << technique));
		}
		/**
		 * @brief Whether a key's colour pipeline keeps the late depth test: it may write depth (DrawPipelines' BuildLighting: sparkle
		 * decals, blended terrain and depth-writing forward draws) and may drop fragments, by discard or alpha to coverage.
		 */
		static constexpr bool LateDepthOf(const PipelineKey& a_key)
		{
			const std::uint32_t flags = a_key.rasterFlags;
			const bool writesDepth = RasterDecalGroup(flags) == 3 || RasterTerrainGroup(flags) == 1 || (RasterForward(flags) && (flags & kRasterForwardDepthWrite));
			return writesDepth && (LightingPixelDiscards(a_key.pixelDescriptor) || (flags & kRasterAlphaToCoverage));
		}
		/** @brief A key's program descriptors. */
		static ProgramDescriptors ProgramDescriptorsOf(const PipelineKey& a_key)
		{
			return { a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.runtimeVertex, a_key.runtimePixel, LateDepthOf(a_key) ? 1u : 0u };
		}
		/** @brief The pipeline lane. Which Lighting program a key draws with. Below every family's program id bit. */
		std::uint64_t LightingProgramId(const PipelineKey& a_key) { return ProgramId(ProgramDescriptorsOf(a_key)); }
		/**
		 * @brief A Lighting key's stages: vertex, pixel, depth pixel, pulled vertex, pulled depth pixel, pulled pixel, pulled depth vertex,
		 * pulled depth texture vertex.
		 */
		static std::array<ShaderStageSpec, 8> LightingStages(const PipelineKey& a_key);

		/**
		 * @brief SPIR-V builds of one Utility technique, for shadow views. Per-object values come from the record table, because one
		 * pipeline draws every object of a view.
		 */
		struct ShadowProgram
		{
			StageBinary vertex;
			StageBinary pixel;
			std::uint64_t fingerprint = 0, sourcesGeneration = 0;
		};
		/**
		 * @brief The pipeline lane. The Utility technique's programs, or null while they build. A pipeline build holds what it uses.
		 * a_allowRequest false returns null for an unseen technique without starting builds.
		 */
		std::shared_ptr<const ShadowProgram> FindShadow(std::uint32_t a_technique, RE::BSShader& a_utility, bool a_allowRequest = true, bool* a_requested = nullptr,
			std::uint8_t* a_onDemand = nullptr, ProgramFailure* a_failed = nullptr);

		/** @brief A draw family's programs: colour and depth, each a pulled vertex and pixel stage, plus an optional second colour program. */
		struct DrawProgram
		{
			StageBinary vertex, pixel;            // colour
			StageBinary depthVertex, depthPixel;  // depth
			StageBinary vertex2, pixel2;          // empty with one colour program
			std::uint64_t fingerprint = 0, sourcesGeneration = 0;
		};
		std::shared_ptr<const DrawProgram> FindDrawFamily(Api::DrawFamily a_family, RE::BSShader& a_shader, ProgramFailure* a_failed = nullptr);

		/** @brief A forward view's program. One forward pass draws colour and depth together with plain draws, so both stages are pulled builds. */
		struct ForwardProgram
		{
			StageBinary vertex, pixel;
			std::uint64_t fingerprint = 0, sourcesGeneration = 0;
		};
		/** @brief The Lighting forward program of these descriptors, requesting it. Null until both stages are compiled. */
		std::shared_ptr<const ForwardProgram> FindForward(const ProgramDescriptors& a_descriptors, RE::BSShader& a_lighting, ProgramFailure* a_failed = nullptr);
		/** @brief The pipeline lane. Which forward program these descriptors draw with. Below every draw family's forward program id. */
		std::uint64_t ForwardProgramId(const ProgramDescriptors& a_descriptors) { return ProgramId(a_descriptors); }
		/**
		 * @brief A program family key's program, vertex and pixel stages only. A forward object is no depth segment input, so it has no
		 * Z-prepass pipeline. Null until both are compiled.
		 */
		std::shared_ptr<const Program> FindFamily(Api::ProgramFamily a_family, const PipelineKey& a_key, const RE::BSShader& a_shader, ProgramFailure* a_failed = nullptr);
		/** @brief The pipeline lane. Which family program a key draws with. Distinct from every LightingProgramId. */
		std::uint64_t FamilyProgramId(Api::ProgramFamily a_family, const PipelineKey& a_key) { return LightingProgramId(a_key) | ProgramFamilySlotOf(a_family).programIdBit; }
		/** @brief A draw family's forward program. */
		std::shared_ptr<const ForwardProgram> FindDrawFamilyForward(Api::DrawFamily a_family, RE::BSShader& a_shader, ProgramFailure* a_failed = nullptr);

		/** @brief The programs one UpdateLane made or failed, so the lane retries the keys that waited on them. */
		struct Finished
		{
			std::vector<std::uint64_t> lighting;
			std::vector<std::uint32_t> shadow;
			std::vector<std::uint64_t> forward;
			std::array<std::vector<std::uint64_t>, Extensions::kProgramFamilies> families;
			std::array<bool, kDrawFamilyLanes> drawFamily{}, drawFamilyForward{};

			bool Empty() const
			{
				for (const auto& ids : families)
					if (!ids.empty())
						return false;
				for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
					if (drawFamily[f] || drawFamilyForward[f])
						return false;
				return lighting.empty() && shadow.empty() && forward.empty();
			}
			void Clear()
			{
				lighting.clear();
				shadow.clear();
				forward.clear();
				for (auto& ids : families)
					ids.clear();
				drawFamily.fill(false);
				drawFamilyForward.fill(false);
			}
		};
		/** @brief The pipeline lane. Admits compilations completed since the last call. */
		void UpdateLane(Finished& a_finished);

		/**
		 * @brief The pipeline lane, before UpdateLane. True when a shader reload moved the sources generation. Every entry is then dropped,
		 * so the next Find* rebuilds from the current files.
		 */
		bool FollowSources();

		/** @brief Any thread. The sources generation the next stage is compiled for. */
		static std::uint64_t CurrentSourcesGeneration();
		/** @brief The shader file a shader's programs are compiled from. */
		static std::string SourcePathOf(const RE::BSShader& a_shader);

		/**
		 * @brief Any thread. A program compiled from the current files with the same requests as the lane's Find*, so caches serve both.
		 * Never blocks. a_done runs once with the program, or null and why.
		 */
		template <class P>
		using Rebuilt = std::function<void(std::shared_ptr<const P>, std::string)>;
		void RebuildLighting(const PipelineKey& a_key, const RE::BSShader& a_lighting, Rebuilt<Program> a_done);
		void RebuildFamily(Api::ProgramFamily a_family, const PipelineKey& a_key, const RE::BSShader& a_shader, Rebuilt<Program> a_done);
		void RebuildShadow(std::uint32_t a_technique, const RE::BSShader& a_utility, Rebuilt<ShadowProgram> a_done);
		void RebuildDrawFamily(Api::DrawFamily a_family, const RE::BSShader& a_shader, Rebuilt<DrawProgram> a_done);
		void RebuildForward(const ProgramDescriptors& a_descriptors, const RE::BSShader& a_lighting, Rebuilt<ForwardProgram> a_done);
		void RebuildDrawFamilyForward(Api::DrawFamily a_family, const RE::BSShader& a_shader, Rebuilt<ForwardProgram> a_done);

		// CS compilation workers request the same stages the runtime uses. Requests before ORG initialization wait for StartPrecompile.
		void Precompile(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);
		/**
		 * @brief Any thread. The engine shader of a program family's shader type, as the engine's shader load (NoteFamilyShader) or
		 * Community Shaders' compile workers (Precompile) last handed it over. Null before the first. For a family whose engine shader
		 * has no known global (ProgramFamilyContribution::programSource).
		 */
		static const RE::BSShader* FamilyShader(Api::ProgramFamily a_family);
		/**
		 * @brief Any thread. Records a_shader as its program family's engine shader, if its type is a family's. The engine's shader load
		 * calls it for every shader, so a family's pipelines do not wait for a compile task that a warm cache never makes.
		 */
		static void NoteFamilyShader(const RE::BSShader& a_shader);
		/** @brief Any thread. The engine's Lighting shader, once the engine's shader load handed it over (NoteFamilyShader). Null before. */
		static const RE::BSShader* LoadedLightingShader();
		/** @brief Any thread. Whether PrepareStages can request: the render graph compiles stages and the Utility shader is loaded. */
		bool CanPrepareStages();
		/**
		 * @brief Any thread. Requests the stages of a_key's program, as the lane's Find or FindFamily will, and waits for none. Count
		 * as a_family for a Lighting key.
		 */
		void PrepareStages(const PipelineKey& a_key, Api::ProgramFamily a_family, const RE::BSShader& a_shader);
		/** @brief Stages requested and finished since the start. */
		struct StageCounts
		{
			std::uint32_t requested = 0, finished = 0;
		};
		/** @brief Any thread. */
		static StageCounts CountStages();
		void StartPrecompile();
		/**
		 * @brief Any thread. Precompile as Community Shaders' compile jobs, for a descriptor no Community Shaders compile task will hand
		 * to Precompile (background compilation on, or no disk cache). Waits for StartPrecompile like Precompile.
		 */
		void QueuePrecompile(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);
		/**
		 * @brief Any thread. DCLF's own Utility stage batch: every technique the shadow, occlusion and refraction pipelines can compose
		 * (Draws::EnumerateDerivedUtilityTechniques). Runs as Community Shaders' compile jobs, so it holds the startup gate until done.
		 * Waits for StartPrecompile. a_utility is the engine's Utility shader.
		 */
		void PrecompileDerivedStages(const RE::BSShader& a_utility);

		/** @brief Any thread. The pipeline lane's counters, read relaxed. */
		Stats GetStats() const
		{
			Stats result;
			result.requested = laneStats.requested.load(std::memory_order_relaxed);
			result.ready = laneStats.ready.load(std::memory_order_relaxed);
			result.failed = laneStats.failed.load(std::memory_order_relaxed);
			result.fromCache = laneStats.fromCache.load(std::memory_order_relaxed);
			result.shadowRequested = laneStats.shadowRequested.load(std::memory_order_relaxed);
			result.shadowReady = laneStats.shadowReady.load(std::memory_order_relaxed);
			result.shadowFailed = laneStats.shadowFailed.load(std::memory_order_relaxed);
			result.lookupPairs = laneStats.lookupPairs.load(std::memory_order_relaxed);
			result.severalRuntime = laneStats.severalRuntime.load(std::memory_order_relaxed);
			result.mostRuntime = laneStats.mostRuntime.load(std::memory_order_relaxed);
			return result;
		}

	private:
		ShaderPrograms();
		~ShaderPrograms();

		template <class P, std::size_t N>
		struct ProgramEntry;
		// vertex, pixel, depth pixel, pulled vertex, pulled depth pixel, pulled pixel, pulled depth vertex
		using Entry = ProgramEntry<Program, 8>;
		using ShadowEntry = ProgramEntry<ShadowProgram, 2>;
		// Vertex, pixel, depth vertex, depth pixel, then the second colour pair. With one colour program that pair repeats the first.
		using DrawFamilyEntry = ProgramEntry<DrawProgram, 6>;
		using ForwardEntry = ProgramEntry<ForwardProgram, 2>;
		// Vertex and pixel, then the pulled pair. Program's depth slots repeat the pixel stages and are unread.
		using FamilyEntry = ProgramEntry<Program, 6>;
		struct StageCache;
		std::unique_ptr<StageCache> stages;
		/** @brief The shader files as read for one sources generation. Immutable. */
		struct Sources;
		std::shared_ptr<const Sources> sources;  // guarded by StageCache::requestMutex
		/** @brief Call with StageCache::requestMutex held. Rereads the sources if the generation moved. */
		std::shared_ptr<const Sources> SourcesLocked();
		/** @brief Any thread. SourcesLocked under the lock. */
		std::shared_ptr<const Sources> CurrentSources();
		/** @brief A compile job. Requests the derived Utility stages, waits for them and logs the batch's summary. */
		void RunDerivedStages(const RE::BSShader& a_utility);
		/** @brief Any thread. Runs the derived stage batch as Community Shaders' compile jobs. */
		void DetachDerivedStages(const RE::BSShader& a_utility);
		/** @brief Any thread. Compiles a_stages from the current sources into a program. */
		template <class P, std::size_t N>
		void CompileProgram(const RE::BSShader& a_shader, const std::array<ShaderStageSpec, N>& a_stages, Rebuilt<P> a_done);
		/** @brief The pipeline lane. Makes a program's entry on its first request. */
		template <class E, class MakeStages>
		E& MakeEntry(std::unique_ptr<E>& a_slot, std::uint8_t a_user, std::uint64_t a_id, std::atomic<std::uint32_t>* a_requested, std::atomic<std::uint32_t>& a_failed,
			MakeStages&& a_makeStages);
		/** @brief The pipeline lane. Gives an entry whose stages all completed its program, or fails it at its first failed stage. */
		template <class E, class Describe>
		void FinishEntry(E& a_entry, std::atomic<std::uint32_t>* a_ready, std::atomic<std::uint32_t>& a_failed, Describe&& a_describe);
		void FinishDrawFamily(std::uint8_t a_user, Finished& a_finished);

		/** @brief The pipeline lane. A small id per descriptors, made on first use and kept for the process. */
		std::uint64_t ProgramId(const ProgramDescriptors& a_descriptors);
		/** @brief The pipeline lane. The descriptors an id was made for. */
		const ProgramDescriptors& DescriptorsOfId(std::uint64_t a_id) const { return programDescriptors[static_cast<std::uint32_t>(a_id)]; }
		/** @brief The pipeline lane. Counts a new Lighting program's runtime pair against its lookup pair. */
		void NoteRuntimePair(const ProgramDescriptors& a_descriptors);
		ankerl::unordered_dense::map<ProgramDescriptors, std::uint32_t, ProgramDescriptorsHash> programIds;
		std::vector<ProgramDescriptors> programDescriptors;  // by id
		ankerl::unordered_dense::map<std::uint64_t, std::uint32_t> runtimePairs;  // Lighting programs per lookup pair, this sources generation

		ankerl::unordered_dense::map<std::uint64_t, std::unique_ptr<Entry>> entries;
		ankerl::unordered_dense::map<std::uint32_t, std::unique_ptr<ShadowEntry>> shadowEntries;
		ankerl::unordered_dense::map<std::uint64_t, std::unique_ptr<ForwardEntry>> forwardEntries;
		std::array<std::unique_ptr<DrawFamilyEntry>, kDrawFamilyLanes> drawFamilyEntries;
		std::array<std::unique_ptr<ForwardEntry>, kDrawFamilyLanes> drawFamilyForwardEntries;
		std::array<ankerl::unordered_dense::map<std::uint64_t, std::unique_ptr<FamilyEntry>>, Extensions::kProgramFamilies> familyEntries;
		std::atomic<bool> sourcesMissing{ false };  // Lighting.hlsl could not be read
		std::atomic<std::uint32_t> loggedFailures{ 0 };
		std::uint64_t entriesGeneration = 0;
		// Utility programs count apart. Read by GetStats on any thread.
		struct LaneStats
		{
			std::atomic<std::uint32_t> requested{ 0 }, ready{ 0 }, failed{ 0 }, fromCache{ 0 };
			std::atomic<std::uint32_t> shadowRequested{ 0 }, shadowReady{ 0 }, shadowFailed{ 0 };
			std::atomic<std::uint32_t> lookupPairs{ 0 }, severalRuntime{ 0 }, mostRuntime{ 0 };
		};
		LaneStats laneStats;
	};
}
