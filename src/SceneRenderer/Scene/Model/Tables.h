#pragma once

// The scene's object, geometry, pipeline and material slots with every column parallel to them, the change logs and the retirement
// list. The coordinator writes its LiveTables on the scene lane. A publication carries an immutable SceneTables for the frame and the builds.

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "SceneRenderer/Api/MainRanges.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/Model/HeldVersion.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include <ORGModuleServices/Async/SlotTable.h>

namespace SceneRenderer
{
	inline constexpr std::uint32_t kNoObjectSlot = ~0u;

	/** @brief Grouped by the columns the consumers read. */
	enum ChangeCause : std::uint32_t
	{
		kChangeBindings = 1u << 0,  // flags, material, pipeline, the fade distance, whether it has a fade node, its entry
		kChangeAncestorValue = 1u << 1,
		kChangeSkin = 1u << 2,  // drawn ranges, palette block (offset and rows)
		kChangeExtras = 1u << 3,
		kChangeShadow = 1u << 4,      // shadow and sky technique, shadow material and diffuse
		kChangeGeometry = 1u << 5,    // geometry slot, the draw's geometry half, face stream, the object's geometry
		kChangeMembership = 1u << 6,  // residency
	};
	// Placement, palette and shading are FrameValues' rows, not columns.
	inline constexpr std::uint32_t kChangeCauseCount = 7;
	// Not placement: a caster's bound and sun entry come from its record.
	inline constexpr std::uint32_t kShadowChangeCauses = kChangeShadow | kChangeBindings | kChangeGeometry | kChangeSkin | kChangeMembership;
	inline constexpr std::uint32_t kChangeAll = (1u << kChangeCauseCount) - 1;

	/** @brief The flags the accumulate patch keeps. It owns the rest. */
	inline constexpr std::uint32_t kSceneKeptFlags = kObjectPaletteBlock | kObjectNoShadow | kObjectShadowOnly | kObjectMapHidden;

	/** @brief What each publication copies whole. */
	struct SceneTablesWhole
	{
		// Moved by every write of the pipeline family, so the publication copies it only then.
		std::uint64_t pipelinesStamp = 0;
		/** @brief The frame's technique inputs that belong to the published scene. */
		struct TechniqueFrame
		{
			std::array<float, 4> highDetailRange{};  // TechniqueInputs::highDetailRange
			std::uint32_t shadowMaskFilter = 0;
			std::uint8_t byte12 = 0, byte7 = 0;  // of SetupTechnique's remap
			std::uint32_t Remap(std::uint32_t a_pass) const { return MaterialPort::TechniqueDescriptor(a_pass, byte12, byte7); }
			bool operator==(const TechniqueFrame&) const = default;
		} techniqueFrame;
		// Moves with every noted write but a move, so whoever only sizes or plans from the records can skip the rest.
		std::uint64_t geometryShapes = 0;
		std::array<std::uint32_t, Api::kFixedMainRanges> rangeCount{};
		std::uint32_t boneCapacity = 0;  // FrameValues' palettes hold twice as many
		std::vector<std::pair<const RE::BSShaderMaterial*, std::uint32_t>> materialSlotKey;
		std::vector<std::uint64_t> usedMaterialBits, usedPipelineBits;
		std::vector<ShadowPipelineKey> shadowKeysUsed;
		// Per view. Occluders use complete techniques, RenderDepth included.
		std::array<std::vector<ShadowPipelineKey>, kOcclusionViews> occlusionKeysUsed;
		// Written in place by the component that follows the stream's entry class.
		std::vector<Api::VertexStreamRow> streamRows;
		// Moves with each such write, which nothing else reports.
		std::uint64_t streamStamp = 0;
		std::uint32_t liveObjects = 0;
		// Publications hold the retirement chain node, not the tables: a reader that keeps only these keeps no slot from reuse.
		::Snapshot::VersionHolds::Record* holds = nullptr;  // set as it is published
		std::uint64_t publishedSequence = 0;                // for the retirement report
	};

	/** @brief What a publication carries. A new member must be in the columns PublishTables brings up to date, or in SceneTablesWhole. */
	struct SceneTables : SceneTablesWhole
	{
		std::vector<ObjectRecord> objects;
		std::vector<RE::BSGeometry*> objectGeometry;  // parallel to objects
		std::vector<GeometryBuffers> geometries;
		struct GeometryImport
		{
			std::uint64_t vertexContents = 0;  // the lease's. The indices' are in the record
			std::shared_ptr<const void> vertexOwner, indexOwner;
		};
		std::vector<GeometryImport> geometryImports;  // parallel to geometries
		std::vector<PipelineKey> pipelines;
		std::vector<MaterialRecord> materials;
		// New whenever the record is evaluated again with another result. Compared instead of the 2.3 KB record.
		std::vector<std::uint32_t> materialVersion;
		// What the slot's material adds to the epochs of its streaming feedback (TextureFeedback::TenancyOf). Written as the slot is given, so the
		// reports of a freed slot's material count until the next one comes.
		std::vector<std::uint32_t> materialTenancy;
		// MainBuild's kept rows and bindings key on it. New for every pipeline a slot is given.
		std::vector<std::uint32_t> pipelineBindingVersion;  // parallel to pipelines
		void NotePipelinesWrite() { ++pipelinesStamp; }
		std::vector<ObjectAncestorValue> ancestorValue;  // parallel to objects
		Extensions::TableFamilies families;
		// kRangeChain and kRangeLod bits, 0 for the whole mesh.
		std::vector<std::uint16_t> drawnRanges;  // parallel to objects
		// The pass descriptor whose technique a pipeline takes. 0, the plain technique without a shadow mask, for a port that has none.
		std::vector<std::uint32_t> pipelineTechniquePass;  // parallel to pipelines
		bool PassShadowMask(std::size_t a_pipeline) const { return PassTakesShadowMask(pipelineTechniquePass[a_pipeline]); }
		std::vector<PipelinePermutation> permutations;  // parallel to pipelines
		std::vector<DrawSequence> draws;                // parallel to objects
		// Each object's fixed slot in its main range, in the order the range's feature gives, or ~0u. The colour epoch writes its draw or a
		// zero-count one there, so overlapping objects keep their order.
		std::vector<std::uint32_t> rangeOrdinal;  // parallel to objects, sized by Features/Decals' OrderDecals
		// Each skinned object's block in FrameValues' palettes, three float4 rows a bone.
		std::vector<std::uint32_t> boneOffset;  // parallel to objects, in rows
		std::vector<std::uint32_t> boneRows;    // parallel to objects
		std::uint32_t BoneCapacity() const { return boneCapacity; }
		// Per-object extras for the extras buffer (t126). A block lives as long as the object's patch holds it.
		std::vector<float> extraRows;
		std::vector<std::uint32_t> extraOffset;  // parallel to objects
		// Every block written, allocated or freed, for the publication's replay.
		SharedEventLog<std::uint32_t> extrasBlockLog;
		// The caster's Utility technique, or 0 with kObjectNoShadow. The scene phase decides it, because the shadow views are drawn before the
		// accumulate phase.
		std::vector<std::uint32_t> shadowTechnique;  // parallel to objects
		// Per view, the Utility technique the map draws each object with, or 0.
		std::array<std::vector<std::uint32_t>, kOcclusionViews> occlusionTechnique;
		// Its entry in the sun's full-frustum cull objectArray, whose root's verdict counts it. Null when never tested, as for actors.
		std::vector<const RE::NiAVObject*> listedRoot;  // parallel to objects
		std::vector<std::uint8_t> hasFadeNode;          // parallel to objects
		// Only with kObjectFadeTest. Positive values scale with the camera's LOD factor.
		std::vector<float> fadeDistance;  // parallel to objects
		// Api::FeatureObjectBit, written by the Lighting join, since the object flags' bits are all taken.
		std::vector<std::uint32_t> featureBits;  // parallel to objects
		std::vector<std::uint8_t> residentSlot;  // parallel to objects
		// Written only by Coordinator::WriteSetPhases, and every build selects by it. kObjectMember is the main phase's copy for the GPU.
		std::vector<std::uint8_t> setPhases;  // parallel to objects
		// One entry per write that changes a slot's columns. A consumer behind the trim, or on a new tables generation, rereads everything.
		struct Change
		{
			std::uint32_t slot = 0;
			std::uint32_t causes = 0;
		};
		SharedEventLog<Change> changeLog;
		SharedEventLog<std::uint32_t> geometryLog;
		void NoteGeometry(std::uint32_t a_slot)
		{
			geometryLog.Push(a_slot);
			++geometryShapes;
		}
		/** @brief Only the place or bytes of the buffers changed. */
		void NoteGeometryMoved(std::uint32_t a_slot) { geometryLog.Push(a_slot); }
		SharedEventLog<std::uint32_t> materialLog;
		void NoteMaterial(std::uint32_t a_slot) { materialLog.Push(a_slot); }
		// Slots whose published columns changed without a change-log note, for the publication's replay.
		SharedEventLog<std::uint32_t> publicationLog;
		void NotePublished(std::uint32_t a_slot) { publicationLog.Push(a_slot); }
		void InvalidateChangeLog()
		{
			changeLog.Invalidate();
			materialLog.Invalidate();
			extrasBlockLog.Invalidate();
			publicationLog.Invalidate();
		}
		std::vector<std::uint32_t> streamRow;  // parallel to objects: its streamRows index, or kNoStreamRow
		// Of an alpha-tested caster. The material is the key of its texcoord records (TexcoordWrites).
		std::vector<ID3D11ShaderResourceView*> shadowDiffuse;     // parallel to objects
		std::vector<const RE::BSShaderMaterial*> shadowMaterial;  // parallel to objects
		std::size_t ShadowKeyCount() const
		{
			std::size_t count = shadowKeysUsed.size();
			for (const auto& used : occlusionKeysUsed)
				count += used.size();
			return count;
		}

		static constexpr std::uint32_t kSlotFree = ~0u;  // also "no slot"
		// Its key is a layer's second index list, not a TriShape.
		std::vector<std::uint8_t> geometryLayerKey;  // parallel to geometries
		static bool BitSet(const std::vector<std::uint64_t>& a_bits, std::size_t a_slot) { return a_slot / 64 < a_bits.size() && ((a_bits[a_slot / 64] >> (a_slot % 64)) & 1); }
		template <class F>
		static void ForEachBit(const std::vector<std::uint64_t>& a_bits, F&& a_function)
		{
			for (std::size_t word = 0; word < a_bits.size(); ++word)
				for (std::uint64_t remaining = a_bits[word]; remaining; remaining &= remaining - 1)
					a_function(static_cast<std::uint32_t>(word * 64 + std::countr_zero(remaining)));
		}
		bool MaterialUsed(std::size_t a_slot) const { return BitSet(usedMaterialBits, a_slot); }
		/** @brief After pipelineSlots.TrimTop: no bit past the table. */
		void TrimPipelineUsed(std::uint32_t a_slots)
		{
			usedPipelineBits.resize(std::min<std::size_t>(usedPipelineBits.size(), (std::size_t(a_slots) + 63) / 64));
			if (a_slots % 64 && a_slots / 64 < usedPipelineBits.size())
				usedPipelineBits[a_slots / 64] &= (1ull << (a_slots % 64)) - 1;
		}
		void ClearUsed()
		{
			std::fill(usedMaterialBits.begin(), usedMaterialBits.end(), 0);
			std::fill(usedPipelineBits.begin(), usedPipelineBits.end(), 0);
		}
		/** @brief Ignores a clear past the end. */
		static void SetBit(std::vector<std::uint64_t>& a_bits, std::uint32_t a_slot, bool a_on)
		{
			if (a_bits.size() <= a_slot / 64) {
				if (!a_on)
					return;
				a_bits.resize(a_slot / 64 + 1, 0);
			}
			const std::uint64_t bit = 1ull << (a_slot % 64);
			a_bits[a_slot / 64] = a_on ? a_bits[a_slot / 64] | bit : a_bits[a_slot / 64] & ~bit;
		}
		void SetMaterialUsed(std::uint32_t a_slot, bool a_used) { SetBit(usedMaterialBits, a_slot, a_used); }
		void SetPipelineUsed(std::uint32_t a_slot, bool a_used) { SetBit(usedPipelineBits, a_slot, a_used); }
		bool PipelineUsed(std::size_t a_slot) const { return BitSet(usedPipelineBits, a_slot); }
		// Runs a_column(vector, initial value...) for every vector parallel to the table.
		template <class F>
		void GeometryColumns(F&& a_column)
		{
			a_column(geometries);
			a_column(geometryImports);
			a_column(geometryLayerKey, std::uint8_t(0));
		}
		template <class F>
		void PipelineColumns(F&& a_column)
		{
			a_column(pipelines);
			a_column(pipelineTechniquePass);
			a_column(permutations);
			a_column(pipelineBindingVersion);
		}
		template <class F>
		void MaterialColumns(F&& a_column)
		{
			a_column(materials);
			a_column(materialVersion);
			a_column(materialTenancy);
			a_column(materialSlotKey);
		}

		// New on every tracked insertion, after a reattach or pointer reuse too.
		std::vector<std::uint64_t> objectIdentity;  // 0 for a free slot
		// As the scene phase wrote them. The delta walk restores each patched slot's scene half from here.
		std::vector<std::uint32_t> sceneFlags;
		// The layer of a multi-index shape is an object of its own. layerBase maps it to its base and layerOf the other way, else
		// kNoObjectSlot. The publication replays both ends when either has a change-log note.
		std::vector<std::uint32_t> layerBase;
		std::vector<std::uint32_t> layerOf;
		bool IsLayer(std::uint32_t a_slot) const { return a_slot < layerBase.size() && layerBase[a_slot] != kNoObjectSlot; }
		/** @brief A layer's base or a base's layer, else kNoObjectSlot. */
		std::uint32_t PartnerOf(std::uint32_t a_slot) const
		{
			return IsLayer(a_slot) ? layerBase[a_slot] : a_slot < layerOf.size() ? layerOf[a_slot] :
			                                                                       kNoObjectSlot;
		}
		void GrowObjects(std::size_t a_count);
	};
	inline ::Snapshot::VersionHolds::Record* HoldsOf(const SceneTables& a_tables) { return a_tables.holds; }

	/** @brief The coordinator's own tables: what a publication carries, and what only the coordinator's writes need. */
	struct LiveTables : SceneTables
	{
		std::uint32_t versionCounter = 0;
		std::uint32_t NextVersion() { return ++versionCounter; }
		// Members of the published entry classes, whose shading fields belong to their owner.
		struct ClassMembers
		{
			// Go onto the publication log for the game half's fields.
			std::vector<Api::ClassMemberChange> changes;
		};
		// Written only by SetClassMembers and ClearClassMembers.
		std::array<ClassMembers, Extensions::kPublishedEntryClasses> classMembers;
		/** @brief Also clears a_slot in every other published class. */
		void SetClassMembers(std::uint32_t a_slot, Api::EntryClass a_class, const RE::TESObjectREFR* a_owner)
		{
			for (const auto c : Extensions::kListedEntryClasses)
				classMembers[static_cast<std::size_t>(c)].changes.push_back({ .slot = a_slot, .owner = c == a_class ? a_owner : nullptr });
		}
		void ClearClassMembers()
		{
			for (const auto c : Extensions::kListedEntryClasses)
				classMembers[static_cast<std::size_t>(c)].changes.assign(1, { .clear = true });
		}
		bool ClassMemberChangesPending() const
		{
			return std::ranges::any_of(classMembers, [](const ClassMembers& a_members) { return !a_members.changes.empty(); });
		}
		/**
		 * @brief The three shared tables keep their slots across frames. A slot lives while objects reference it, and the drain runs before the
		 * loop, so no object of the frame points at a reused one. Only a slot in a used set has engine pointers that are safe to evaluate.
		 */
		org::async::SlotTable geometrySlots, pipelineSlots, materialSlots;
		std::vector<GeometryKey> geometrySlotKey;
		template <class F>
		void GeometryColumns(F&& a_column)
		{
			SceneTables::GeometryColumns(a_column);
			a_column(geometrySlotKey);
		}
		// A walk sweeps the slots it did not write.
		std::vector<std::uint32_t> objectSeen;   // parallel to objects
		std::vector<std::uint64_t> objectGroup;  // parallel to objects, shared by an actor's shapes
		std::vector<std::uint32_t> objectFree;
		/** @brief Freed slots wait until no published version can name them. PublishTables moves them into the retirement chain. */
		enum RetiredKind : std::uint8_t
		{
			kRetiredObject,
			kRetiredFamilyRow,  // extra: the family's index
			kRetiredExtras,     // slot: the block's row offset
			kRetiredBones,      // slot: the block's offset, extra: its rows
			kRetiredStreamRow,
			kRetiredMaterialLookup,  // a material slot's bindings to drop (Coordinator::RetireMaterialBinding)
			kRetiredGeometrySlot,    // a SlotTable's slot, with its generation when freed in extra
			kRetiredMaterialSlot,
			kRetiredPipelineSlot,
			kRetiredComponentRange,  // RetireRange. slot: its first unit, extra: its units
		};
		struct RetiredSlot
		{
			RetiredKind kind = kRetiredObject;
			std::uint8_t owner = 0;  // kRetiredComponentRange's component
			std::uint32_t slot = 0, extra = 0;
			std::uint32_t epoch = 0;  // slotEpoch when retired: a clear since drops it
		};
		std::vector<RetiredSlot> retiring;
		std::uint32_t objectsRetiring = 0;  // neither live nor free
		std::uint32_t slotEpoch = 0;        // moves on when every slot is cleared
		void Retire(RetiredKind a_kind, std::uint32_t a_slot, std::uint32_t a_extra = 0, std::uint8_t a_owner = 0)
		{
			retiring.push_back({ a_kind, a_owner, a_slot, a_extra, slotEpoch });
		}
		/** @brief Call ResetObject first. */
		void RetireObject(std::uint32_t a_slot)
		{
			Retire(kRetiredObject, a_slot);
			++objectsRetiring;
		}
		std::uint32_t CountLive() const { return static_cast<std::uint32_t>(objects.size() - objectFree.size() - objectsRetiring); }
		// Free rows below boneTop, first row -> rows, merged with their neighbours. Skins and particle systems share them.
		std::map<std::uint32_t, std::uint32_t> boneFree;
		/** @brief Lowers boneTop past a free top, and boneCapacity once that is far above it. */
		void ReturnBones(std::uint32_t a_offset, std::uint32_t a_rows);
		std::uint32_t boneTop = 0;  // past the last block in use
		/** @brief Keeps a block of the same size. Returns the first row. */
		std::uint32_t PlaceBones(std::uint32_t a_slot, std::uint32_t a_rows);
		void FreeBones(std::uint32_t a_slot);
		/** @brief a_slot reads a_owner's block, or none. */
		void BorrowBones(std::uint32_t a_slot, std::uint32_t a_owner);
		// Owner generations from ownerSerial, which no Clear resets: a new one for each occupant of a slot and each placed block, 0 for a
		// borrowed block. FrameValues keys row and block continuity on them, so a recycled one never continues its last owner's rows.
		std::vector<std::uint64_t> slotGeneration;  // parallel to objects
		std::vector<std::uint64_t> boneGeneration;  // parallel to objects: its block's, 0 without one
		std::uint64_t ownerSerial = 0;
		std::uint64_t SlotGeneration(std::uint32_t a_slot) const { return a_slot < slotGeneration.size() ? slotGeneration[a_slot] : 0; }
		std::uint64_t BoneGeneration(std::uint32_t a_slot) const { return a_slot < boneGeneration.size() ? boneGeneration[a_slot] : 0; }
		/** @brief A slot (ResetObject) or palette block (FreeBones) that was released. */
		struct ReleasedOwner
		{
			std::uint32_t at = 0;    // the slot, or the block's first row
			std::uint32_t rows = 0;  // 0 for a slot
			std::uint64_t generation = 0;
		};
		// Since the last placement plan, which takes them to FrameValues.
		std::vector<ReleasedOwner> releasedSlots, releasedBlocks;
		std::vector<std::uint32_t> extraFree;  // freed blocks' row offsets
		void NoteExtrasBlock(std::uint32_t a_offset) { extrasBlockLog.Push(a_offset); }
		std::uint32_t AllocateExtras()
		{
			auto offset = static_cast<std::uint32_t>(extraRows.size() / 4);
			if (extraFree.empty()) {
				extraRows.resize(extraRows.size() + std::size_t(kExtraRows) * 4, 0.0f);
			} else {
				offset = extraFree.back();
				extraFree.pop_back();
				std::fill_n(extraRows.begin() + std::ptrdiff_t(offset) * 4, std::size_t(kExtraRows) * 4, 0.0f);
			}
			NoteExtrasBlock(offset);
			return offset;
		}
		void FreeExtras(std::uint32_t a_slot)
		{
			if (a_slot < extraOffset.size() && extraOffset[a_slot] != kNoExtraRows) {
				NoteExtrasBlock(extraOffset[a_slot]);
				Retire(kRetiredExtras, extraOffset[a_slot]);
				extraOffset[a_slot] = kNoExtraRows;
			}
		}
		/** @brief Writes a walked slot's record. A kept member's flags outside kSceneKeptFlags, its material and its pipeline are the accumulate patch's. */
		void WriteObject(std::uint32_t a_slot, ObjectRecord a_object, bool a_kept);

		void NoteChange(std::uint32_t a_slot, std::uint32_t a_causes)
		{
			if (a_causes)
				changeLog.Push({ a_slot, a_causes });
		}
		/** @brief What a persistent consumer builds from, for writers to compare against. */
		struct Columns
		{
			ObjectRecord object{};
			DrawSequence draw{};
			ObjectAncestorValue ancestorValue{};
			std::array<float, kExtraRows * 4> extras{};
			const RE::BSGeometry* geometry = nullptr;
			const RE::NiAVObject* listedRoot = nullptr;
			std::uint64_t identity = 0;
			std::uint64_t groupIdentity = 0;
			ID3D11ShaderResourceView* shadowDiffuse = nullptr;
			const RE::BSShaderMaterial* shadowMaterial = nullptr;
			float fadeDistance = 0.0f;
			std::uint32_t featureBits = 0;
			std::uint32_t boneOffset = 0, boneRows = 0, extraOffset = kNoExtraRows, shadowTechnique = 0, streamRow = kNoStreamRow;
			std::array<std::uint32_t, kOcclusionViews> occlusionTechnique{};
			std::uint32_t sceneFlags = 0;
			std::uint16_t drawnRanges = 0;
			std::uint8_t resident = 0, hasFadeNode = 0;
		};
		Columns ColumnsOf(std::uint32_t a_slot) const;
		static std::uint32_t CausesBetween(const Columns& a_before, const Columns& a_after);
		void NoteWrite(std::uint32_t a_slot, const Columns& a_before) { NoteChange(a_slot, CausesBetween(a_before, ColumnsOf(a_slot))); }
		std::vector<std::uint32_t> streamRowFree;
		void SetStreamRow(std::uint32_t a_slot, Api::VertexStreamRow a_row);
		void ClearStreamRow(std::uint32_t a_slot);
		// The distinct views that came or went, so lookups refresh per view, not per caster.
		std::vector<std::pair<ID3D11ShaderResourceView*, bool>> shadowTextureChanges;
		void TakeShadowTextureChanges(std::vector<std::pair<ID3D11ShaderResourceView*, bool>>& a_out)
		{
			a_out.clear();
			a_out.swap(shadowTextureChanges);
		}
		void GrowObjects(std::size_t a_count);
		/** @brief Not to the free list. Releases its owner and its block's. */
		void ResetObject(std::uint32_t a_slot);

		void Clear();
	};
}
