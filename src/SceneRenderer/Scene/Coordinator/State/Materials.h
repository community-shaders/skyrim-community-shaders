#pragma once

// The material records: the held material captures, the rewrites' and joins' evaluations, and the signatures' applications.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace SceneRenderer::Scene
{
	struct CoordinatorMaterials
	{
		/** @brief The newest capture per material, held while a mirror property names it (LetGoUnnamedMaterials). */
		struct HeldMaterial
		{
			std::unique_ptr<MaterialPort::HeldSnapshot> held;
			bool listed = false;      // on materialsCaptured since the last RewriteCapturedMaterials (each material once)
		};
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, HeldMaterial> materialSnapshots;
		// Held captures of materials no mirror property names, let go once every event numbered before them is applied.
		ankerl::unordered_dense::set<const RE::BSShaderMaterial*> materialsUnnamed;
		std::uint64_t materialCaptureFloor = 0;                                // every capture numbered below it was taken
		ChangeOrder::LateValues<MaterialWrites::TextureLoaded> textureLoaded;  // kept while a capture taken before the load may still come
		struct MaterialSnapshotStats
		{
			std::uint64_t captured = 0, replaced = 0, stale = 0, aged = 0, made = 0, uncovered = 0, missing = 0;
			std::uint64_t deduped = 0, transformsOnly = 0, relisted = 0;
			std::uint64_t fieldsMoved = 0;
			std::array<std::uint32_t, MaterialPort::kMaxMaterialBytes / 4> wordMoved{};
			const void* fieldsMovedVtable = nullptr;
			std::array<std::pair<const void*, std::uint32_t>, 8> fieldsMovedBy{};  // by vtable, the first eight seen
		} materialSnapshotStats;
		struct MaterialEvaluation
		{
			enum class Outcome : std::uint8_t
			{
				Made,       // record holds it
				Retry,      // an input the frame lacks yet (Advanced Skin's textures): again later
				Uncovered,  // a class the port does not cover
			};
			MaterialRecord record;
			Outcome outcome = Outcome::Made;
			bool same = false;  // a rewrite's: equal to the slot's record
		};
		static constexpr std::uint32_t kNoMaterialSlot = ~0u;
		// The held capture is stable over the pass.
		struct MaterialRewriteItem
		{
			const RE::BSShaderMaterial* material = nullptr;
			const MaterialPort::MaterialSnapshot* snapshot = nullptr;
			std::uint32_t slot = 0;
		};
		std::vector<MaterialRewriteItem> materialRewriteItems;
		std::vector<MaterialEvaluation> materialRewriteResults;
		// Each (material, pass) a join keys that no slot holds, evaluated once before the merges.
		struct JoinMaterialItem
		{
			const RE::BSShaderMaterial* material = nullptr;
			const MaterialPort::MaterialSnapshot* snapshot = nullptr;
			std::uint32_t pass = 0;
		};
		std::vector<JoinMaterialItem> joinMaterialItems;
		std::vector<MaterialEvaluation> joinMaterialResults;
		ankerl::unordered_dense::map<std::pair<const RE::BSShaderMaterial*, std::uint32_t>, std::uint32_t> joinMaterialPrepared;  // -> item
		// Written in place by chunks over disjoint slots, versioned after in order.
		struct MaterialApplyItem
		{
			std::uint32_t slot = 0;
			std::uint32_t signature = 0;  // the signature's (its applied record)
			std::uint8_t changed = 0;     // bit 0: the record (its textures), bit 1: frame floats
		};
		std::vector<MaterialApplyItem> materialApplyItems;
		// A rewrite may fail for an Advanced Skin key not set up yet, and is retried while the capture is held.
		std::vector<const RE::BSShaderMaterial*> materialsCaptured;
		std::vector<const RE::BSShaderMaterial*> materialRewritesPending;
		struct MaterialSignature
		{
			std::vector<std::uint32_t> slots;      // listed when keyed (materialSignatureListed), dropped as the list is walked
			MaterialPort::MaterialSnapshot probe;  // a capture of one of its materials (pure data: no pointer in it is followed)
			std::uint32_t probePass = 0;
			bool probeValid = false;
			bool probeFailed = false;  // its last evaluation failed (an Advanced Skin key not set up): the next slot noted replaces it
			MaterialRecord applied;  // the frame components last written into its slots
			bool appliedValid = false;
		};
		ankerl::unordered_dense::map<std::uint32_t, MaterialSignature> materialSignatures;
		std::vector<std::uint32_t> materialSignatureListed;  // per material slot: its signature + 1, 0 when unlisted
		struct MaterialRecordStats
		{
			std::uint64_t passes = 0, captured = 0, rewritten = 0, retried = 0, uncovered = 0, samples = 0, applications = 0, slotsApplied = 0,
						  transformsWatched = 0, transformsWritten = 0;
			std::uint64_t evaluationsPooled = 0, poolRounds = 0, joinPrepared = 0, joinInline = 0, watchesSkipped = 0, watchesDropped = 0,
						  appliedPooled = 0;
		} materialRecordStats;
		std::uint32_t materialReportWindow = ~0u;  // the report window (sceneFrame / Reports::Interval()) the material lines last printed in
		// Joined materials found with no capture, each counted once as a miss until a capture arrives.
		ankerl::unordered_dense::set<const RE::BSShaderMaterial*> materialMissNoted;
		// Joins whose material the port did not cover, such as a face material still without its tint map, by material. The material's
		// next capture with other fields binds them again.
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::vector<std::uint32_t>> materialUncoveredJoins;
	};
}
