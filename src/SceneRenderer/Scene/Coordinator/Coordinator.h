#pragma once

// The scene coordinator: the tracked set, the scene mirror, the slot tables and the publications the frame installs.
// It runs on the scene lane, one pass at a time, woken by producers through SceneWake. The frame reaches it only through
// Scene::Channels and the publications. AE numbers in this folder's comments are Address Library ids.

// Later headers use names from earlier ones, so the order is kept by hand.
// clang-format off
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "SceneRenderer/Api/Reports.h"
#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Scene/Coordinator/MaterialBindings.h"
#include "SceneRenderer/Scene/Model/Eligibility.h"
#include "SceneRenderer/Scene/Coordinator/SharedBindings.h"
#include "SceneRenderer/Scene/Coordinator/State/BufferSlots.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialSources.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Api/EntryRanges.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/Model/SceneIdentity.h"
#include <ORGModuleServices/Async/ReplayPool.h>
#include <ORGModuleServices/Async/SlotTable.h>
#include <ORGModuleServices/RetirementChain.h>
#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include <ORGModuleServices/Async/PublicationLog.h>
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Scene/Channels.h"
// clang-format on

namespace DCLF
{
	namespace Diagnostics
	{
		struct SceneView;
	}
}

namespace SceneRenderer
{
	struct FrameGlobals;
	struct EntryRoots;
	struct PipelineCatalog;
}

// clang-format off
#include "SceneRenderer/Scene/Coordinator/State/Defects.h"
#include "SceneRenderer/Scene/Coordinator/State/DependentIndex.h"
#include "SceneRenderer/Scene/Coordinator/State/Tracked.h"
#include "SceneRenderer/Scene/Coordinator/State/Mirror.h"
#include "SceneRenderer/Scene/Coordinator/State/Dependents.h"
#include "SceneRenderer/Scene/Coordinator/State/Categories.h"
#include "SceneRenderer/Scene/Coordinator/State/Attach.h"
#include "SceneRenderer/Scene/Coordinator/State/EntryRoots.h"
#include "SceneRenderer/Scene/Coordinator/State/Placements.h"
#include "SceneRenderer/Scene/Coordinator/State/Hidden.h"
#include "SceneRenderer/Scene/Coordinator/State/Events.h"
#include "SceneRenderer/Scene/Coordinator/State/Shading.h"
#include "SceneRenderer/Scene/Coordinator/State/Frame.h"
#include "SceneRenderer/Scene/Coordinator/State/Slots.h"
#include "SceneRenderer/Scene/Coordinator/State/Materials.h"
#include "SceneRenderer/Scene/Coordinator/State/Bindings.h"
#include "SceneRenderer/Scene/Coordinator/State/Walk.h"
#include "SceneRenderer/Scene/Coordinator/State/Joins.h"
#include "SceneRenderer/Scene/Coordinator/State/Residents.h"
#include "SceneRenderer/Scene/Coordinator/State/Components.h"
#include "SceneRenderer/Scene/Coordinator/State/ShadowSets.h"
#include "SceneRenderer/Scene/Coordinator/State/Set.h"
#include "SceneRenderer/Scene/Coordinator/State/Publication.h"
#include "SceneRenderer/Scene/Coordinator/State/Pump.h"
// clang-format on

namespace SceneRenderer
{
	namespace Scene
	{
		class Coordinator;

	}

	/**
	 * @brief Tracks what the scene capture reports under the attached cells, terrain included.
	 * Engine references it lets go of go through the retirement chain to the retire queue, released on the main thread, never on its threads.
	 * The private bases hold its state, one per header in State/. Their functions are declared here.
	 */
	class Scene::Coordinator :
	    private CoordinatorDefects,
	    private CoordinatorTracked,
	    private CoordinatorMirror,
	    private CoordinatorDependents,
	    private CoordinatorCategories,
	    private CoordinatorAttach,
	    private CoordinatorEntryRoots,
	    private CoordinatorPlacements,
	    private CoordinatorHidden,
	    private CoordinatorEvents,
	    private CoordinatorShading,
	    private CoordinatorFrame,
	    private CoordinatorSlots,
	    private CoordinatorMaterials,
	    private CoordinatorBindings,
	    private CoordinatorWalk,
	    private CoordinatorJoins,
	    private CoordinatorResidents,
	    private CoordinatorComponents,
	    private CoordinatorShadowSets,
	    private CoordinatorSet,
	    private CoordinatorPublication,
	    private CoordinatorPump
	{
		friend struct DCLF::Diagnostics::SceneView;
		friend class Api::CoordinatorComponentContext;

	public:
		using Tables = LiveTables;

		struct Stats
		{
			std::uint32_t tracked = 0;
			std::uint32_t objects = 0;
			std::uint32_t geometries = 0;
			std::uint32_t pipelines = 0;
			std::uint32_t materials = 0;
			std::uint32_t categoryNodes = 0;
			std::array<std::uint32_t, static_cast<std::size_t>(Ineligible::Count)> ineligible{};
		};

		static Coordinator& Get();

		void StartScenePump();
		/** @brief Without a_full a pass applies events only. */
		void SetScenePassMode(bool a_full);
		/**
		 * @brief Any thread: the world ended and its game-side ends ran. No frame takes a publication until the next world, so a pass closes
		 * the retirement batch that the unload filled.
		 */
		static bool LeftWorld();
		/** @brief Any thread, once the frame side let go of the world. A pass drops the publications it returned. */
		void WakeLeftWorld();
		struct ScenePumpState
		{
			std::uint32_t passThread = 0;
			std::string text;
		};
		/** @brief For a stall report. Any thread, read racily. */
		ScenePumpState DescribeScenePump() const;
		/** @brief Scene lane only. The tracked shapes DCLF does not draw, a tab separated line each with the reason. */
		std::string LeftOutText() const;

		using ScenePublication = SceneRenderer::ScenePublication;
		const Stats& GetStats() const { return stats; }
		static bool RegisterHolders();
		/** @brief DCLF's scene step (FrameView::SceneStep). On a scene thread this is sceneFrame, which lags the render thread. */
		std::uint32_t SceneStep() const;
		/** @brief The pass as a 32-bit stamp. Never 0, which means never, nor Tables::kSlotFree. */
		std::uint32_t PassStamp() const { return static_cast<std::uint32_t>(passSerial % 0xFFFFFFFEull) + 1u; }

		/** @brief The object slot in this walk's tables, or -1. */
		std::int32_t FindObject(const RE::BSGeometry* a_geometry) const;
		/** @brief Decides the DCLF set after the joins. An object joins only once everything its phases draw with is ready. */
		void CommitSet();

		/** @brief One scene pass: applies the events since the last one, classifies and binds what changed, decides the set, and publishes. */
		void RunSceneWork();
		/** @brief For a log line. Reads the mirror, not the object. */
		const char* NameOf(const void* a_key) const;

		using TrackSource = CoordinatorTracked::TrackSource;

		using PlacementPlan = SceneRenderer::PlacementPlan;
		using ShadingItem = SceneRenderer::ShadingItem;
		using FadeSeedItem = SceneRenderer::FadeSeedItem;

		/** @brief True on the lane and its fan-out chunks. */
		static inline thread_local bool sceneWorkThread = false;

	private:
		struct EventBatch;
		struct BatchUnwindGuard;  // Internal.h
		struct BatchIndex;
		struct ShardScope;

		Stats stats;
		/**
		 * @brief Taken and dropped the engine's way: equal properties share one material from the database (manager AE 403555), and its release
		 * (AE 107720) removes it there at zero. A BSTSmartPointer would only delete it.
		 */
		class MaterialReference
		{
		public:
			MaterialReference() = default;
			MaterialReference(const MaterialReference&) = delete;
			MaterialReference& operator=(const MaterialReference&) = delete;
			MaterialReference(MaterialReference&& a_other) noexcept :
				material(std::exchange(a_other.material, nullptr)) {}
			MaterialReference& operator=(MaterialReference&& a_other) noexcept
			{
				if (this != &a_other) {
					reset();
					material = std::exchange(a_other.material, nullptr);
				}
				return *this;
			}
			~MaterialReference() { reset(); }
			void reset(RE::BSShaderMaterial* a_material = nullptr);
			void Adopt(RE::BSShaderMaterial* a_material) { material = a_material; }
			explicit operator bool() const { return material != nullptr; }

		private:
			RE::BSShaderMaterial* material = nullptr;
		};
		// Keeps each material slot's pointer from being reused while a publication may name it.
		std::vector<MaterialReference> materialOwners;
		/**
		 * @brief What was let go of that a publication may still name. Each publication holds the chain node it was published with, so a batch
		 * is freed after the last frame that could read it.
		 */
		struct RetiredBatch
		{
			std::vector<Tables::RetiredSlot> slots;
			std::vector<std::shared_ptr<const void>> imports;
			std::vector<RE::NiPointer<RE::NiRefObject>> references;
			std::vector<std::shared_ptr<void>> owners;  // their last release runs the engine's destructors
			std::vector<std::shared_ptr<void>> plain;   // no engine references inside
			bool Empty() const { return slots.empty() && imports.empty() && references.empty() && owners.empty() && plain.empty(); }
		};
		// Wakes a pass to recycle a returned batch. Out of the world the last holder can go after the lane's last pass.
		static void RetiredReturned();
		org::services::RetirementChain<RetiredBatch> retirement{ &RetiredReturned };
		void ReleaseMaterial(MaterialReference&& a_material)
		{
			if (a_material)
				retirement.Open().owners.push_back(std::make_shared<MaterialReference>(std::move(a_material)));
		}
		/**
		 * @brief Keeps alive the views a material slot's record names, since the engine can release a texture on any thread. Never AddRef a
		 * pointer read from the record: it may already be dead.
		 */
		struct MaterialViewPins
		{
			std::vector<ID3D11ShaderResourceView*> named;                 // in record order
			std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> views;  // the capture's references
			std::shared_ptr<const MaterialPort::FrameViewHold> frame;     // for a view the capture does not have
		};
		std::vector<std::shared_ptr<MaterialViewPins>> materialViewPins;
		/** @brief After a_slot's record was stored from a_held, while both are alive. */
		void PinMaterialViews(std::uint32_t a_slot, const MaterialPort::HeldSnapshot& a_held, const MaterialPort::MaterialFrame& a_frame);
		void ReleaseMaterialViews(std::uint32_t a_slot);

		/** @brief Returns whether the mirror lacks a record below the root, which is on its way. */
		bool MirrorSubtree(const void* a_root, Ineligible a_reason, std::vector<std::pair<RE::BSGeometry*, Ineligible>>& a_out) const;
		RE::NiNode* MirrorCategoryNode(const void* a_object, Ineligible& a_reason, bool& a_unmirrored) const;
		void PrepareMirrorCaptures(const std::vector<const SceneCapture::Records*>& a_captures, std::size_t a_records);
		template <class T>
		RE::NiPointer<T> Pinned(const T* a_key)
		{
			if (auto* pin = PinOf(a_key))
				return RE::NiPointer<T>(static_cast<T*>(pin));
			return nullptr;
		}
		/** @brief A pure lookup, for a prepare. FromPin makes the reference. */
		RE::NiRefObject* PinOf(const void* a_key) const
		{
			if (!a_key)
				return nullptr;
			if (const auto it = batchPins.find(a_key); it != batchPins.end())
				return it->second;
			if (!categoryWalkOpen)
				return nullptr;
			const auto kept = recordPins.find(a_key);
			return kept != recordPins.end() ? kept->second.get() : nullptr;
		}
		template <class T>
		RE::NiPointer<T> FromPin(RE::NiRefObject* a_pin)
		{
			if (!a_pin)
				return nullptr;
			return RE::NiPointer<T>(static_cast<T*>(a_pin));
		}
		/** @brief The nearest ancestor of the ancestor value's classes, or null. */
		const void* AncestorKeyOf(const void* a_object) const;
		void ApplyMirrorEvents(const EventBatch& a_batch, BatchIndex& a_index);
		/** @brief Also names what the walk must look at for it. */
		void ApplyMirrorUpdate(SceneCapture::Update& a_update);
		/** @brief Hands back the pins of the records let go, then keeps the batch's pins of the records the mirror holds. */
		void PinRecords(const EventBatch& a_batch, std::span<const void* const> a_letGo);
		/** @brief The main thread compares the mesh of each geometry whose record names one a plugin released. */
		void CheckReleasedMeshes();
		void ListSwitchCatchUps(const EventBatch& a_batch, std::span<const void* const> a_letGo, std::span<const void* const> a_selected);
		/**
		 * @brief Settles the attaches whose parent has no mirror record. If it is still missing once every older capture is in, no hook saw it,
		 * and the game half captures from there.
		 */
		void ResolveUnparented(const EventBatch& a_batch);
		void PinMirrorBatch(const EventBatch& a_batch, std::vector<const SceneCapture::Records*>& a_captures, std::size_t& a_records);

		void ListDependents(RE::BSGeometry* a_geometry, Tracked& a_tracked);
		void ListEffectData(RE::BSGeometry* a_geometry, bool a_has);
		/** @brief The game half's list, if it changed. */
		void PublishEffectData();
		void UnlistDependents(RE::BSGeometry* a_geometry, Tracked& a_tracked, bool a_root);
		void UnlistCategoryMember(RE::BSGeometry* a_geometry, Tracked& a_tracked);
		/** @brief False when a_root has no pin. */
		bool OwnRoot(const RE::NiAVObject* a_root);
		void ReleaseRootOwner(const RE::NiAVObject* a_root);
		RE::NiPointer<RE::NiAVObject> OwnedRoot(const RE::NiAVObject* a_root);

		void RefreshCategoryNodes(bool a_force);
		void DropRemovedCategories(const CategoryCapture& a_capture, bool a_removedRoot);
		void TrackAppearedCategories(const std::vector<RE::NiNode*>& a_added,
			const std::vector<RE::NiAVObject*>& a_addedRoots);
		void TakeCategoryCapture();
		/** @brief From the mirror's chain, as a key only. */
		RE::NiNode* FindCategoryNode(RE::NiAVObject* a_object, Ineligible* a_parentReason, bool* a_unmirrored = nullptr) const;
		/** @brief The object must be alive. */
		RE::NiNode* FindCategoryNodeLive(RE::NiAVObject* a_object) const;
		Api::ViewSetId ViewRootOf(const void* a_node) const
		{
			for (std::size_t v = 0; v < viewRoots.size(); ++v)
				if (a_node && a_node == viewRoots[v])
					return Api::ViewSetAt(v);
			return Api::kNoViewSet;
		}
		bool ViewRoot(const void* a_node) const { return ViewRootOf(a_node) != Api::kNoViewSet; }
		const RE::NiNode* FirstViewRoot() const
		{
			for (const auto* root : viewRoots)
				if (root)
					return root;
			return nullptr;
		}

		/** @brief For the log: a_key and what is above it in the mirror, to a_top or the last record. */
		std::string DescribeChain(const void* a_key, const void* a_top = nullptr) const;
		/** @brief For the log: the reference that a_key or the nearest record above it names, or 0. */
		std::uint32_t OwnerFormOf(const void* a_key) const;
		/** @brief For the log. */
		std::string DescribeUnpinned(const void* a_geometry, const void* a_categoryNode) const;
		/** @brief Without a pin the geometry is left out and counted. */
		void AddGeometry(RE::BSGeometry* a_geometry, RE::NiNode* a_categoryNode, Ineligible a_parentReason, GeometryPrep& a_prep);
		HeldKeys HeldKeysOf(const void* a_geometry) const;
		void PrepareSubtreeWalk(RE::NiAVObject* a_root, SubtreeSource a_source, SubtreePrep& a_out) const;
		void PrepareGeometry(RE::BSGeometry* a_geometry, Ineligible a_reason, const RE::NiNode* a_category, GeometryPrep& a_out) const;
		void MergeSubtree(SubtreePrep& a_prep);
		/** @brief The caller merges in order and writes no mirror record, category node or portal root before that. */
		void PrepareSubtrees(const std::vector<std::pair<RE::NiAVObject*, SubtreeSource>>& a_roots, bool a_parallel, std::vector<SubtreePrep>& a_out);
		void AddSubtrees(const std::vector<std::pair<RE::NiAVObject*, SubtreeSource>>& a_roots);
		void HoldProperties(Tracked& a_entry) { HoldProperties(a_entry, HeldKeysOf(a_entry.geometry.get())); }
		void HoldProperties(Tracked& a_entry, const HeldKeys& a_keys);
		void EraseTracked(RE::BSGeometry* a_geometry);

		/**
		 * @brief The object array entry the cascade cull (AE 76773) reaches a geometry by, of those the full-frustum cull (AE 108492) passed:
		 * a static's reference root, an actor's cell container, a terrain block's nearest BSMultiBoundNode.
		 */
		const void* MirrorSunEntry(const void* a_geometry) const;

		/** @brief Judges the entries whose dependents changed, for their roots' verdicts. */
		void UpdateEntryRoots(bool a_full);
		static Eligibility::EntryVerdict VerdictOf(const Tracked& a_tracked) { return { a_tracked.slot != kNoObjectSlot, a_tracked.candidateFrame != 0, a_tracked.candidateReason }; }
		void MarkListedRootDirty(const RE::NiAVObject* a_entry)
		{
			if (a_entry)
				entriesDirty.push_back(a_entry);
		}

		void TouchPlacedDependent(const RE::NiAVObject* a_root, const void* a_geometry)
		{
			if (a_root && plannedRoots.contains(a_root))
				placementDependentsTouched.emplace_back(a_root, a_geometry);
		}
		/** @brief One of its slots changed or is about to be freed: the next plan compares its keys. */
		void TouchPlaced(RE::BSGeometry* a_geometry);
		/** @brief Drops a stale member. */
		std::optional<PlannedKey> PlannedMoverNow(RE::BSGeometry* a_geometry);
		bool PlannedRootNow(const RE::NiAVObject* a_root);
		std::optional<PlannedKey> PlannedDependentNow(const RE::NiAVObject* a_root, const void* a_geometry) const;
		void DiffPlacementSet(PlacementPlan& a_plan, bool a_reset);
		void ApplyMotionUpdate(const void* a_node);
		/** @brief Movers are listed in every plan and sampled every frame. */
		bool IsPlacedMover(const Tracked& a_tracked) const;
		/** @brief After an entry was written: the next plan compares its key. */
		void NoteMover(RE::BSGeometry* a_geometry, const Tracked& a_tracked);
		void SyncPlacementSet();
		void QueueRoots();
		PlacementPlan::Item PlanItemOf(RE::BSGeometry* a_geometry, Tracked& a_tracked);
		PlannedKey PlacedKeyOf(RE::BSGeometry* a_geometry, Tracked& a_tracked);
		PlacementPlan& WalkPlan();
		void PublishPlacementPlan();
		void DrainMoveEvents();
		/** @brief Whether anything under a reference root moves, so its sun entry's bound is not fixed. */
		bool RootMoves(const RE::NiAVObject* a_root, const bool* a_now = nullptr);
		bool RootMovesNow(const RE::NiAVObject* a_root) const;
		static bool PlacementMatters(const Tracked& a_tracked);
		/** @brief The root is only a key. Without a_whole only a changed motion verdict reclassifies the dependents. */
		void ScheduleRoot(const RE::NiAVObject* a_root, bool a_whole = true);
		void ApplyNodeEvent(RE::NiAVObject* a_node);
		/** @brief The innermost reference on its chain, or the category node without one. */
		const void* MoveKeyOf(const RE::BSGeometry& a_geometry, const RE::NiNode* a_categoryNode) const;

		void ListHiddenChain(RE::BSGeometry* a_geometry, Tracked& a_tracked);
		void UnlistHiddenChain(RE::BSGeometry* a_geometry, Tracked& a_tracked);
		void DrainHiddenEvents();

		static bool SwitchSelects(const SceneCapture::NodeRecord& a_switch, const void* a_child)
		{
			return (a_switch.kind & SceneCapture::kKindSwitch) && a_switch.switchChild && a_switch.switchChild == a_child && a_switch.switchCurrent;
		}
		/** @brief a_visit(RE::BSGeometry*, Tracked&) for a_node and all below it in the mirror. */
		template <class Visit>
		void ForEachTrackedUnder(const void* a_node, Visit&& a_visit);
		void ApplySwitchesSelected(bool a_full);
		/** @brief Takes each engine queue only up to where it stood when the pass began. */
		std::shared_ptr<EventBatch> CollectEvents();
		void ApplyEvents(std::shared_ptr<EventBatch> a_batch);
		void ApplyAttachDetach(const BatchIndex& a_index);
		void ApplyDetaches(const std::vector<RE::BSGeometry*>& a_detached);
		void HoldLeafProperties(const BatchIndex& a_index);
		/** @brief Classifies entries again by the record field that changed, and names their shading rows. */
		void FollowRecordChanges();
		/** @brief During a load, requests the batch's diffuse textures early, which shortens the hold after it. */
		void PrewarmLoadTextures(const BatchIndex& a_index);

		void NameShading(std::uint32_t a_slot, bool a_member);
		EmissiveUnits EmissiveUnitsOfSlot(std::uint32_t a_slot) const;
		void NameShadingEvents(std::vector<std::uint32_t>* a_slots = nullptr);
		void NameShadingKeys(const std::vector<const void*>& a_keys, std::vector<std::uint32_t>* a_slots);

		void TakeAccumulateInputs();
		/**
		 * @brief Looks up every object's ancestor value again for a new map. Joins do it only on evaluation, so an object bound before the map
		 * filled would keep the empty value.
		 */
		void RefreshAncestorValues();
		/** @brief For an actor that changes rooms: no join writes its resident slots again. */
		void RefreshAncestorValue(Tracked& a_entry);
		void TakeFrameInputs();
		void RefreshTechniqueFrame();

		std::uint32_t AcquireObjectSlot(Tracked& a_tracked, RE::BSGeometry* a_geometry);
		void SweepObjectSlots();
		void ReleaseObjectSlot(Tracked& a_entry);
		/** @brief The caller has checked that nothing else owns the slot. */
		void FreeObjectSlot(std::uint32_t a_slot);
		std::uint32_t AcquireLayerSlot(Tracked& a_tracked, RE::BSGeometry* a_geometry, std::uint32_t a_base);
		std::uint32_t TakeObjectSlot(const Tracked& a_tracked, RE::BSGeometry* a_geometry);
		void ReleaseLayerSlot(Tracked& a_entry);
		RE::BSShaderProperty* SlotProperty(std::uint32_t a_slot) const;
		void ListMaterialDependent(const RE::BSShaderMaterial* a_material, std::uint32_t a_slot);
		void UnlistMaterialDependent(const RE::BSShaderMaterial* a_material, std::uint32_t a_slot);
		void UpdateSlotReferences();
		void ClearGeometrySlot(std::uint32_t a_slot);
		void FreeGeometrySlot(std::uint32_t a_slot);
		void ClearMaterialSlot(std::uint32_t a_slot);
		void IndexObjectHead(std::uint32_t a_object, std::uint32_t a_head);
		void IndexLink(std::uint32_t a_from, std::uint32_t a_to);
		/** @brief a_chains also takes every head whose chain reaches one of a_slots. */
		void ObjectsUnder(const std::vector<std::uint32_t>& a_slots, bool a_chains, std::vector<std::uint32_t>& a_out) const;
		std::uint32_t AllocateGeometrySlot();
		std::uint32_t AllocatePipelineSlot();
		std::uint32_t AllocateMaterialSlot();
		/** @brief Logs once per shape. */
		void NoteClampedIndices(const GeometrySource& a_source, std::uint32_t a_drawn, std::uint64_t a_indexBytes);
		/** @brief Tables::kSlotFree when the buffers cannot be made stable for the graph. */
		std::uint32_t ResolveGeometrySource(const GeometrySource& a_source);
		std::uint32_t ResolveLayerGeometrySlot(const SceneCapture::GeometryRecord& a_geometry);
		std::uint32_t ResolveGeometrySlot(const SceneCapture::GeometryRecord& a_geometry);
		/** @brief The drawn ranges' slots, linked by nextRange, or Tables::kSlotFree if any fails. */
		std::uint32_t ResolveEntryRangeSlots(const SceneCapture::GeometryRecord& a_geometry, const std::vector<Api::EntryRange>& a_ranges);

		void SweepSlots();
		/** @brief Development builds: checks the indices and slot counts against the entries. */
		void AuditRelations() const;
		void ResetSlotTables();
		void CheckObjectSlots();

		void DrainMaterialCaptures();
		void LetGoUnnamedMaterials(std::uint64_t a_floor);
		void HandBackHeld(std::unique_ptr<MaterialPort::HeldSnapshot>&& a_held);
		/** @brief From the frame's sources, with no engine read. The frame values patch TexcoordOffset, which the record lacks. */
		void RefreshMaterialRecords();
		void RewriteCapturedMaterials();
		/** @brief Pure. A rewrite keeps the slot's texture transform, and `same` reports an unchanged record. */
		void EvaluateMaterial(const MaterialPort::MaterialSnapshot& a_snapshot, std::uint32_t a_pass, const MaterialPort::MaterialFrame& a_sources, std::uint32_t a_slot,
			MaterialEvaluation& a_out) const;
		/** @brief a_body must be pure. */
		void PrepareMaterials(std::string_view a_zone, std::size_t a_count, const std::function<void(std::size_t, std::size_t)>& a_body);
		void PrepareJoinMaterials();

		void UpdateMaterialBindings();
		void ResolveMaterialBinding(std::uint32_t a_slot, bool a_force = false);
		/** @brief What GpuTextures::RelocatedViews named since the last pass. Read before the replies, which may hold a rejection it reopens. */
		struct RelocatedTextures
		{
			std::vector<ID3D11ShaderResourceView*> views;
			bool complete = true;  // false: the log overran, so any view may have moved
		};
		static RelocatedTextures TakeRelocated(std::uint64_t& a_cursor);
		/** @brief A binding that a texture move superseded is never cached, only held until the new one is answered. */
		void FollowRelocatedTextures(const RelocatedTextures& a_relocated);
		struct MaterialTextureBinder;
		/** @brief A block another slot of a_material sealed for the same owners, or null. */
		std::shared_ptr<const Lookups::MaterialOwners> SealMaterialOwners(const RE::BSShaderMaterial* a_material, const Lookups::MaterialOwners* a_held,
			Lookups::MaterialOwners& a_next, std::uint32_t a_texturesMoved, std::uint32_t a_featuresMoved);
		/**
		 * @brief The height map bounds for a slot's new binding, from a_next's owner where a_texturesMoved says so, else a_held's. While they
		 * are built the slot waits with those it has for the same view, or none.
		 */
		std::shared_ptr<const DCLF::HeightBounds::Pyramid> MaterialHeightBounds(std::uint32_t a_slot, const MaterialRecord& a_material, const Lookups::Material& a_entry,
			const Lookups::MaterialOwners* a_held, const Lookups::MaterialOwners& a_next, std::uint32_t a_texturesMoved);
		/** @brief Resolves the slots whose bounds were built, and every slot when their switch moved. */
		void UpdateHeightBounds();
		void VersionMaterialBindings();
		DCLF::GpuTextures::Binding MaterialViewBinding(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::uint32_t a_slot);
		void RetireMaterialBinding(std::uint32_t a_slot);
		void ResetMaterialBindings();
		void UpdateSharedBindings();
		void FollowRelocatedSharedTextures();
		std::uint32_t DrainSharedReplies();
		/** @brief The null and sampler bindings. Both binding updates call it after their answers. */
		void TakeFixedBindings();
		void ResolveShadowMask();
		void ApplyShadowTextureChanges(const std::vector<std::pair<ID3D11ShaderResourceView*, bool>>& a_changes);
		void SealSharedBindingBlock();
		DCLF::GpuTextures::Binding SharedViewBinding(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, SharedBindings::Kind a_kind);
		void ResolveProjectedBindings(std::uint32_t a_textures);
		void ResolveShadowTextureBinding(ID3D11ShaderResourceView* a_view);
		/** @brief Keeps the posted capture. */
		void ResetSharedBindings();
		void ResolveLookups();
		void PublishLookups();
		/** @brief Generations and versions keep counting. */
		void ResetLookups();

		/** @brief -1 when the mirror has none or did not read it. */
		std::int32_t NearestFadeNodeBsx(const SceneCapture::LeafView& a_leaf) const;
		Ineligible ClassifyFrame(const Tracked& a_tracked) const;
		/**
		 * @brief Whether the object hangs under its type's category root (Api::GeometryTypeContribution::categoryRoot). The engine's shadow and occlusion culls never reach that root, so it never casts.
		 */
		bool RootAdmitted(const Tracked& a_tracked, std::uint8_t a_type) const;
		/** @brief Focus shadows register the target's whole subtree, so a hidden actor part still casts there and nowhere else. */
		bool HiddenFocusCaster(const Tracked& a_tracked, Ineligible a_reason, const SceneCapture::LeafView& a_leaf) const;
		/** @brief Draws a first-person decal after the view's opaque buckets, as the engine does. Only depth modes 3 and 1 write depth. */
		void ViewDecalForward(const Tracked& a_tracked, LightingDescriptors& a_descriptors) const;
		/**
		 * @brief The engine flips kHidden around its views, so those bits come from the frame-start capture (FrameGlobals::cullHidden). Live
		 * ones would drop the player's face on cube-map reflection frames.
		 */
		bool HiddenForWalk(const void* a_object, const SceneCapture::NodeRecord& a_record) const;
		/** @brief Whether the world map hides a node up to the entry's category node. */
		bool UnderMapNode(const Tracked& a_tracked) const;
		bool WriteObjectExtras(std::uint32_t a_object);
		void ClassifyObjects();

		/** @brief Evaluates only entries whose inputs can have changed. */
		void DeltaWalk();
		void ScheduleFullEvaluation();
		void ScheduleEventEntries();
		/** @brief Releases the slot without a_member or a layer. */
		void WriteLayer(RE::BSGeometry* a_geometry, const SceneCapture::LeafView& a_leaf, Tracked& a_tracked, std::uint32_t a_base, bool a_member, bool a_keepMember);
		std::uint32_t MoverTraitsOf(bool a_entryClassTrait, bool a_actorOwned, const RE::NiNode* a_categoryNode, const RE::BSGeometry& a_geometry) const;
		void Schedule(Tracked& a_tracked);
		void Reclassify(Tracked& a_tracked);
		void MoveBucket(Tracked& a_tracked, Ineligible a_bucket);
		void FinishDeltaWalk();
		void ScheduleStaleGeometry();
		/** @brief Updates the leases and addresses of slots whose buffers moved, without evaluating their objects. */
		void FollowMovedGeometry();
		void ScheduleRefreshedGeometry();
		/** @brief Evaluations are pure and merge in index order. A large round merges the pool's chunks as they finish. */
		void EvaluateRound(std::size_t a_first);
		void EvaluateStreamed(std::size_t a_first);
		void EvaluateEntry(std::size_t a_index, RootMotion& a_rootMotion, EvalResult& a_out) const;
		void EvaluateWrite(RE::BSGeometry* a_geometry, const Tracked& a_tracked, EvalResult& a_out) const;
		/** @brief False when rejected with no record. */
		bool FinishVerdict(const Tracked& a_tracked, const SceneCapture::LeafView& a_leaf, Ineligible a_reason, EvalResult& a_out) const;
		bool EvaluateStaticVerdict(const Tracked& a_tracked, const SceneCapture::LeafView& a_leaf, EvalResult& a_out) const;
		void EvaluateRecordInputs(const SceneCapture::LeafView& a_leaf, EvalResult& a_out) const;
		void EvaluateShadowInputs(const SceneCapture::LeafView& a_leaf, bool a_rootAdmitted, EvalResult& a_out) const;
		void EvaluateClassified(RE::BSGeometry* a_geometry, const Tracked& a_tracked, RootMotion& a_rootMotion, EvalResult& a_out) const;
		/** @brief Tracked::moverTraits for a classified entry. */
		std::uint32_t MoverTraitsMerged(const Tracked& a_tracked, const EvalResult& a_result);
		void MergeEntry(std::size_t a_index, EvalResult& a_result);
		Placement MergeWrite(RE::BSGeometry* a_geometry, Tracked& a_tracked, EvalResult& a_result, Ineligible& a_bucket);
		/** @brief For an object the main passes never take, or one no family claims. a_cause, a fixed phrase, replaces the reason's name. */
		Placement Refuse(RE::BSGeometry* a_geometry, Ineligible a_reason, bool a_shadowOnly, const char* a_cause = nullptr);
		/** @brief Names it in the log (NoteDropped). a_reason is a fixed phrase. */
		Placement LeaveOut(const RE::BSGeometry* a_geometry, std::string_view a_reason, bool a_shadowOnly = false);
		bool HiddenInMirror(const RE::BSGeometry* a_geometry) const;
		/** @brief Whether no family's geometry claim takes its shader property. */
		bool UnclaimedShader(RE::BSGeometry* a_geometry, const SceneCapture::LeafView& a_leaf) const;
		/** @brief Tables::kSlotFree when the buffers are unstable and the entry was rebucketed. */
		std::uint32_t ResolveWriteGeometry(const SceneCapture::GeometryRecord& a_record, const EvalResult& a_result, Ineligible& a_bucket);
		ObjectRecord RecordOfWrite(const SceneCapture::LeafView& a_leaf, const EvalResult& a_result, std::uint32_t a_geometrySlot);
		void MergeShadowColumns(std::uint32_t a_slot, const EvalResult& a_result, ObjectRecord& a_object);
		void MergeRecordRow(RE::BSGeometry* a_geometry, Tracked& a_tracked, const EvalResult& a_result, Api::EntryWrite& a_face, std::uint32_t a_slot,
			std::uint32_t a_geometrySlot, bool a_keepHalf, ObjectRecord& a_object, Ineligible a_bucket);
		/** @brief Only a scene pass may ask, since ParallelFor waits. */
		static bool UsePool(std::size_t a_count, std::size_t a_least = kFanoutMinEntries) { return a_count >= a_least; }
		/** @brief Verdicts follow events, not the switches they read, so a live toggle drops them all. */
		void InvalidateVerdicts();

		void BindObjects();
		void RunJoins();
		void CountJoins();
		void MergeJoin(JoinEntry& a_entry, JoinResult& a_result);
		std::uint32_t BindJoinPipeline(const JoinResult& a_result, bool a_layer);
		std::uint32_t MakeJoinPipeline(const JoinResult& a_result, bool a_layer);
		/** @brief Fills in a_result's material slot. */
		Placement BindJoinMaterial(const RE::BSGeometry* a_geometry, std::uint32_t a_slot, JoinResult& a_result);
		/** @brief For the log line of a join that found no capture of its material. */
		std::string DescribeUncaptured(const RE::BSGeometry* a_geometry, const JoinResult& a_result) const;
		/** @brief Writes the binding into the slot's record, which becomes a resident. */
		void PatchJoin(const JoinEntry& a_entry, const Tracked::Derived& a_derived);
		void SettleJoinResidency();
		void LeaveMainForRebind(std::uint32_t a_slot);
		bool RebindKeepsDrawing(std::uint32_t a_slot) const;
		bool RefractionGroupWaits(std::uint32_t a_slot, const void* a_group, std::uint32_t a_pipeline) const;
		/** @brief Whether a build or a load will settle what the staged binding waits for. */
		bool StagedWaitSettles(std::uint32_t a_slot, std::uint32_t a_pipeline, WaitReason a_why) const;
		void StageBinding(std::uint32_t a_slot, std::uint32_t a_pipeline, std::uint32_t a_material);
		void UnstageBinding(std::uint32_t a_slot);
		void RequestSettledPipeline(const JoinEntry& a_entry, const JoinResult& a_result);
		/** @brief Binds the queued records as residents until they are rewritten. */
		void BindByMembership();
		void EvaluateJoinPre(std::uint32_t a_slot, JoinPre& a_out) const;
		void EvaluateJoin(const JoinEntry& a_entry, bool a_classify, JoinResult& a_out) const;
		void KeyJoin(bool a_layer, const SceneCapture::PropertyRecord& a_property, JoinResult& a_out) const;
		template <class Result, class Evaluate>
		void EvaluateJoins(std::size_t a_count, std::vector<Result>& a_results, Evaluate&& a_evaluate);
		/** @brief The witness but for its pass, which the caller fills in. */
		Tracked::JoinWitness WitnessOf(const SceneCapture::LeafView& a_leaf, bool a_layer, std::uint32_t a_geometrySlot) const;
		bool MemberBindingStands(std::uint32_t a_slot, const Tracked& a_entry) const;
		bool IsResidentSlot(std::uint32_t a_slot) const { return a_slot < residentPos.size() && residentPos[a_slot] != kNotResident; }
		void MarkResidentSlot(std::uint32_t a_slot, bool a_fading);
		/** @brief Keeps a_slot's pipeline while its geometry is hidden but attached. Call before the slot is released. */
		void HoldHiddenPipeline(const RE::BSGeometry* a_geometry, std::uint32_t a_slot);
		void ReleaseHiddenHold(const RE::BSGeometry* a_geometry);
		/** @brief a_restore resets the accumulated half now. */
		void DropResidentSlot(std::uint32_t a_slot, bool a_restore);
		void ResetAccumulatedHalf(std::uint32_t a_slot);
		void KeepResidentsAlive();
		void NoteResidentTouched(std::uint32_t a_slot) { residentsTouched.push_back(a_slot); }

		void TakeCoordinatorInputs();
		/** @brief Null if the slot's fade node is another one. */
		RE::NiPointer<RE::NiAVObject> HeldFadeNode(std::uint32_t a_slot, const void* a_node);
		/** @brief From the mirror's pins, else from the root's owner. True when held now. */
		bool AcquireFadeNode(Tracked& a_entry, const void* a_node, const char* a_path);

		// Each runs every registered component's hook, in registration order.
		void ComponentsResident(std::uint32_t a_slot);
		void ComponentsLeft(std::uint32_t a_slot);
		void ComponentsSlotWritten(std::uint32_t a_slot);
		/** @brief Before the slot's object is reset. */
		void ComponentsSlotReleased(std::uint32_t a_slot);
		template <class Hooks, class Component, class Hook, class... Args>
		void ForEachComponent(Hooks Component::* a_group, Hook Hooks::* a_hook, const Args&... a_args);
		/** @brief Before the entries under the switch are scheduled. */
		void ComponentsSwitched(const void* a_switch);
		/** @brief Before the tables are cleared. */
		void ComponentsReset();
		void ComponentsAccumulated(std::uint32_t a_slot, std::uint64_t a_chain);
		void ComponentsRewritten(std::uint32_t a_slot, bool a_written);
		void ComponentsJoinsDone();
		void ComponentsWalkBegun();
		void ComponentsScheduling(bool a_full);
		void ComponentsWalkEnded();
		/** @brief After the entry's slot is released. */
		void ComponentsForgot(const RE::BSGeometry* a_geometry);
		void ComponentRecycled(std::uint32_t a_component, std::uint32_t a_first, std::uint32_t a_count);
		void ComponentsListed(RE::BSGeometry& a_geometry, const Tracked& a_tracked, Api::EntryClass a_class);
		Api::CoordinatorComponent::Resolution ComponentsResolve(Api::EntryWrite& a_write, Api::EntryClass a_class);
		void ComponentsStreamed(std::uint32_t a_slot, Api::EntryWrite& a_write, Api::EntryClass a_class);
		void ComponentsChannelKeys(const EventBatch& a_batch);
		void ComponentsBatchApplied();
		/** @brief Whether a root's kHidden bit is a component's own, so that it hides nothing. */
		void SetOwnHide(const void* a_key, bool a_own);
		/** @brief Api::kVetoHold, kVetoObserve or 0. */
		void SetEntryVeto(const void* a_entry, std::uint8_t a_veto);
		Api::ObservedState ObservedSlotOf(std::uint32_t a_slot) const;
		Api::TrackedState TrackedStateOf(const void* a_entry) const;
		/** @brief Whether a component asked for it or an entry is vetoed. */
		bool CommitLive() const;
		/** @brief Scene lane only, for lines at one of its two report points. */
		std::string ReportTextOf(const Api::ReportLines& a_lines);
		/** @brief Scene lane only. */
		const std::shared_ptr<void>& ComponentState(std::uint32_t a_component);
		void ComponentsStacked(Api::EngineChannelId a_channel, const Api::Stacked& a_event);
		void ComponentsDetached(const void* a_key, const Api::Mark& a_mark);
		/** @brief Before the mirror's records for the detach go. */
		void UnmarkDetached(const void* a_root, std::span<const void* const> a_nodes, std::uint64_t a_sequence);
		void DetachFromMirror(const void* a_root, std::uint64_t a_sequence);
		/** @brief Applies each read of the hidden sweep that differs from the mirror as a hidden event of its number. */
		void ApplyHiddenSamples(std::uint64_t a_floor);
		void ComponentsUnderMark(const RE::BSGeometry* a_geometry, const Api::Mark& a_mark);
		void ComponentsSettle(bool a_live);
		void ComponentsTake();
		void ComponentsPublished();

		ShadowInputs ShadowInputsOf(std::uint32_t a_slot) const;
		void RefreshShadowSets();
		void ResetShadowIndex(std::vector<std::uint32_t>& a_changed);
		void ApplyShadowInputs(const ShadowInputs& a_inputs, bool a_add);

		/** @brief Counts claimed phases the publication does not draw. Must be 0. */
		void CheckClaimsDrawable();
		static constexpr std::uint8_t WaitCauseOf(WaitReason a_why)
		{
			switch (a_why) {
			case WaitReason::Pipeline:
			case WaitReason::Material:
			case WaitReason::ShadowMask:
			case WaitReason::SharedLookups:
				return kWaitLookups;
			case WaitReason::ShadowPipelines:
			case WaitReason::ShadowDiffuse:
				return kWaitShadow;
			case WaitReason::BufferGrowth:
			case WaitReason::PastShadowBuffers:
				return kWaitFit;
			case WaitReason::Geometry:
			case WaitReason::DecalSlot:
			case WaitReason::LayerPartner:
			case WaitReason::ReflectionPipeline:
			case WaitReason::RefractionPipeline:
			case WaitReason::Count:
				break;
			}
			return kWaitOther;
		}
		/** @brief False when the last publication's claims stand. */
		bool PublishClaims();
		void RefreshPending();
		void QueueSet(std::uint32_t a_slot);
		/** @brief The one place that writes a slot's phases and what the claims name for it. */
		void WriteSetPhases(std::uint32_t a_slot, std::uint8_t a_phases);
		/** @brief Takes a slot that has any of the phases out of the set, with its layer or base, and queues it for the next commit. */
		void LeaveSet(std::uint32_t a_slot, std::uint8_t a_lost, bool a_partner = true);
		/** @brief Changes only on a toggle, load, failure or setup, so the views the engine asks for never change the set. */
		static std::uint32_t SetCapability();
		std::uint8_t SetParticipation(std::uint32_t a_slot) const;
		/** @brief Notes a first-person slot its view cannot draw, once per geometry. Any pool thread. */
		void NoteRootViewLeftOut(std::uint32_t a_slot, std::string_view a_reason) const;
		mutable std::mutex rootViewLeftOutLock;
		mutable ankerl::unordered_dense::set<const void*> rootViewLeftOut;
		/** @brief Pure. */
		SlotDecision DecideSlot(std::uint32_t a_slot) const;
		void CommitMembershipEvents();
		void CommitReadinessSources();
		void QueueMembersOfLostPipelines(const PipelineCatalog& a_last);
		void CommitShadowModeRequeues();
		void CommitApplySlot(std::uint32_t a_slot, std::uint8_t a_phases, bool a_wait);
		void CommitQueuedSlots(bool a_gatesLive);
		void CommitComponentsSettle();
		/** @brief Hold applies nothing. Observe also records what it would have applied. */
		std::uint8_t VetoedPhases(std::uint32_t a_slot, std::uint8_t a_phases, bool a_wait);
		/** @brief Why the main view can't draw the slot yet. */
		std::optional<WaitReason> MainWait(std::uint32_t a_slot) const;
		/** @brief MainWait for a rebind, before the slot is bound. */
		std::optional<WaitReason> MainWaitWith(std::uint32_t a_slot, std::uint32_t a_pipeline, std::uint32_t a_material) const;
		Api::ViewSetId ViewRootOfSlot(std::uint32_t a_slot) const;

		void PublishTables();
		// A kept publication may still name them, so they go through the retirement chain.
		template <class T>
		void HandBack(RE::NiPointer<T>&& a_reference)
		{
			if (a_reference)
				retirement.Open().references.emplace_back(std::move(a_reference));
		}
		template <class T>
		void HandBack(std::vector<RE::NiPointer<T>>& a_references)
		{
			for (auto& reference : a_references)
				HandBack(std::move(reference));
			a_references.clear();
		}
		/** @brief The deltas go onto the log first, so whoever adopts the publication finds its node. */
		void PublishScene();
		void TakeDeltas(PublicationDeltas& a_deltas);
		/** @brief Once the world ends. The pooled tables' geometry imports hold leases. */
		void ReleaseWorldTables();
		void RetireIntoChain();
		void RecycleRetired();
		/**
		 * @brief Out of the world: closes the open retirement batch, which no publication takes there, and recycles what came back. Runs at the
		 * start and end of the world-left pass, since its later stages retire into the open batch too.
		 */
		void CloseLeftWorldRetirement();
		/** @brief The World rows' end (Holders::EndOrder::SceneTables). */
		void EndWorldTables();
		/** @brief Out of the world no publication takes them, so they go to the open batch. */
		void DropLeftWorldPlans();
		/**
		 * @brief Out of the world: lets go of the shading items and seeds the next publication would carry, whose references would keep the
		 * world's objects through a menu. a_all: every one, since they name slots of the tables that were reset. Otherwise those whose object left.
		 */
		void DropLeftWorldNames(bool a_all);
		void RefreshIdleTables();

		PublishKey CurrentPublishKey() const;
		bool DeltasPending() const;
		bool PublicationNeeded();
		void NotePublished();
		/** @brief When false the pass defers. */
		bool PublicationDue() const;
		void PublishIfDue();
		void ScenePass();
	};
}
