#pragma once

// The scene lane writes the lookups, and each publication carries a copy-on-write snapshot.

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "EnginePorts/Textures/HeightBounds.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"

struct ID3D11ShaderResourceView;

namespace RE
{
	class BSShaderMaterial;
}

namespace SceneRenderer
{
	struct PipelineReflection;

	/**
	 * @brief 64 entries a chunk, shared copy-on-write with published copies. Sharing is decided by a stamp that Snapshot moves, never by a
	 * reference count a releasing thread moves, and a replaced chunk goes with its last holder.
	 */
	template <class T>
	using LookupChunks = KeptChunkStore<T, 64, KeptSharing::kByStamp>;

	/**
	 * @brief The descriptor, sampler and pipeline indices a build reads, since it may not call the engine, D3D11 or ORG. Each entry keeps the
	 * key it was resolved for, so a reused slot never serves a previous tenant's indices.
	 *
	 * `generation` moves whenever an entry a main build may have read changes, and a payload built against an older one is not committed.
	 * `shadowGeneration` does the same for shadow builds, so main-pass churn does not stale shadow jobs.
	 */
	struct Lookups
	{
		static constexpr std::uint32_t kNone = ~0u;
		static constexpr std::uint32_t kTextureSlots = 16;

		struct Pipeline
		{
			PipelineKey key{};
			std::uint32_t setIndex = kNone;                        // in the published PipelineCatalog; kNone while compiling or unused
			std::shared_ptr<const PipelineReflection> reflection;  // the catalog entry's, null while setIndex is kNone
			std::uint32_t version = 0;                             // new whenever any of the above changes (NextVersion)
		};

		/** @brief Sealed together and never written after. The lease's last release runs on the cleanup queue. */
		struct MaterialOwners
		{
			std::array<std::shared_ptr<const void>, kTextureSlots> textures{};
			std::array<std::shared_ptr<const void>, Extensions::kFeatureTextureSlots> features{};
			// Of MaterialRecord::heightSlot. Null while they are built, and without a height map.
			std::shared_ptr<const DCLF::HeightBounds::Pyramid> height;
			std::shared_ptr<const void> lease;
		};

		/** @brief Plain values and one owner, so a publication's chunk copy moves one reference count per entry. */
		struct Material
		{
			std::pair<const RE::BSShaderMaterial*, std::uint32_t> key{};
			std::array<std::uint32_t, kTextureSlots> textureIndex{};  // descriptor heap indices; kNone where unresolvable
			// Pins every import named here. A new block whenever an owner changes, so its identity names the owner set.
			std::shared_ptr<const MaterialOwners> bindingBlock;
			bool resolved = false;
			std::array<ID3D11ShaderResourceView*, kTextureSlots> views{};
			std::array<std::uint32_t, Extensions::kFeatureTextureSlots> featureIndex{};
			std::array<ID3D11ShaderResourceView*, Extensions::kFeatureTextureSlots> featureViews{};
			RenderGraph::BufferRef heightBounds;  // MaterialOwners::height's
			std::uint32_t written = 0;
			std::uint64_t recordVersion = 0;  // last material record inspected for texture bindings
			std::uint32_t version = 0;        // new whenever key, resolved, textureIndex, featureIndex or heightBounds changes (NextVersion)
		};

		// A publication copies only the chunks written since the last one.
		LookupChunks<Pipeline> pipelines;
		LookupChunks<Material> materials;
		std::vector<std::uint32_t> materialVersions;
		// Copies keep logGeneration, so a reader continues across publications. A reader on another instance or behind the trim starts again.
		EventLog<std::uint32_t> materialLog;
		std::uint32_t logGeneration = NextLogGeneration();
		static std::uint32_t NextLogGeneration()
		{
			static std::atomic<std::uint32_t> counter{ 0 };
			return counter.fetch_add(1, std::memory_order_relaxed) + 1;
		}
		// Heap index per (address mode, filter mode) of the engine's sampler table, then the shadow alpha test's, as GpuTextures::FixedBindings
		// orders them. kNone where the engine has no state.
		std::array<std::uint32_t, 4 * 5 + 1> samplers;
		std::shared_ptr<const void> sharedBindingBlock;  // null, fixed samplers, projected textures and the shadow mask
		bool samplersResolved = false;
		std::uint32_t nullTexture = kNone;
		std::array<std::uint32_t, 4> projectedTextures{ kNone, kNone, kNone, kNone };
		std::array<std::shared_ptr<const void>, 4> projectedOwners{};
		// The frame's shadow mask (t14), for every technique that reads one. kNone until its first answer.
		std::uint32_t shadowMask = kNone;
		std::shared_ptr<const void> shadowMaskOwner;
		// The projected diffuse view (slot 3) is sRGB, so sampling decodes it and Lighting.hlsl skips its own decode.
		bool projectedDiffuseSRGB = false;
		// A shadow input names its caster's key slot, not a pipeline, so one slot serves every mode. Append-only.
		// shadowMapRows[mode][state][slot] is that slot's pipeline, or kNone while missing.
		ankerl::unordered_dense::map<ShadowPipelineKey, std::uint32_t, ShadowPipelineKeyHash> shadowSlots;
		std::vector<ShadowPipelineKey> shadowSlotKeys;
		std::array<std::vector<std::vector<std::uint32_t>>, 5> shadowMapRows;  // by mode (kShadowModeCount)
		std::span<const std::uint32_t> ShadowMapRow(std::uint32_t a_mode, std::uint32_t a_state) const
		{
			if (a_mode >= shadowMapRows.size() || a_state >= shadowMapRows[a_mode].size())
				return {};
			return shadowMapRows[a_mode][a_state];
		}
		std::uint32_t ShadowMapPipeline(std::uint32_t a_mode, std::uint32_t a_state, std::uint32_t a_slot) const
		{
			const auto row = ShadowMapRow(a_mode, a_state);
			return a_slot < row.size() ? row[a_slot] : kNone;
		}
		// kNone means rejected. A texture still pending is absent, so its casters wait.
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, std::uint32_t> shadowTextures;
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, std::shared_ptr<const void>> shadowTextureOwners;
		// Moving shadowInputsSerial makes CommitSet retake members and waiting slots. It is unique across instances.
		std::shared_ptr<const void> shadowInputs;
		std::uint64_t shadowInputsSerial = 0;
		// Unique across Pipeline::version and Material::version.
		std::uint32_t sharedVersion = 0;
		std::uint32_t versionCounter = 0;
		std::uint32_t NextVersion() { return ++versionCounter; }
		std::uint32_t generation = 0;
		std::uint32_t shadowGeneration = 0;
		// A reset makes a new instance whose generations restart, so state kept against a generation must key on this too.
		std::uint64_t instance = NextInstance();
		// Writes outside the chunks that nothing versions. Part of ChangeKey.
		std::uint64_t changes = 0;

		Lookups() { samplers.fill(kNone); }
		static std::uint64_t NextInstance()
		{
			static std::atomic<std::uint64_t> next{ 0 };
			return next.fetch_add(1, std::memory_order_relaxed) + 1;
		}

		static std::uint32_t SamplerIndex(std::uint32_t a_addressMode, std::uint32_t a_filterMode)
		{
			return a_addressMode < 4 && a_filterMode < 5 ? a_addressMode * 5 + a_filterMode : kNone;
		}
		std::uint32_t Sampler(std::uint32_t a_addressMode, std::uint32_t a_filterMode) const
		{
			const auto i = SamplerIndex(a_addressMode, a_filterMode);
			return i == kNone ? kNone : samplers[i];
		}
		std::uint32_t ShadowAlphaSampler() const { return samplers.back(); }

		using Key = std::array<std::uint64_t, 6>;
		Key ChangeKey() const
		{
			return { instance, (std::uint64_t(versionCounter) << 32) | generation, (std::uint64_t(shadowGeneration) << 32) | sharedVersion, materialLog.End(),
				changes, pipelines.Writes() + materials.Writes() };
		}
		/** @brief Scene lane. Shares every chunk, and copies maps and small tables whole. */
		std::shared_ptr<const Lookups> Snapshot()
		{
			auto copy = std::make_shared<const Lookups>(*this);
			pipelines.Freeze();
			materials.Freeze();
			return copy;
		}
	};

	/** @brief Unpublished, so unchanged resolutions are skipped. */
	struct LookupsResolveState
	{
		std::vector<std::uint64_t> shadowPipelinesResolvedFor;
		// The catalog of that resolution when it held a failed key, else 0. A later one may hold the key built, after a shader reload.
		std::uint64_t shadowFailedAtRevision = 0;
		// A slot whose witness stands resolves to what it holds: a key changes only with a new binding version, and a catalog is immutable.
		const void* pipelineCatalog = nullptr;
		std::uint64_t pipelineCatalogRevision = 0;
		std::uint64_t pipelineInstance = 0;
		std::vector<std::uint64_t> pipelineWitness;
		// DrawPipelines::PostUsedKeys and PostUsedShadowKeys.
		std::vector<PipelineKey> postedUsedKeys;
		ankerl::unordered_dense::set<ShadowPipelineKey, ShadowPipelineKeyHash> postedShadowKeys;
		std::vector<std::uint64_t> shadowResolvedScratch;
	};
}
