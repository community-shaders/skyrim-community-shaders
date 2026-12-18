// The render thread's Kick and the frame value producers it dispatches onto the preparation pool, one at a time.

#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/MeshDetail.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "RenderGraph/BufferRefs.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameRowSets.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PaletteRows.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ShadingFields.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Registry.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Views.h"
#include "Features/DrawcallLimitFix/Core/LatePoses/LatePoseOverrides.h"
#include <Render/PassBuilders.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Tracy/TracyC.h>

#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/SkinPalettes.h"

#include "Features/DrawcallLimitFix/Core/Gpu/PlacementRows/BillboardRow.h"
#include "Features/DrawcallLimitFix/Core/Handoff/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Render/Direct/Cull.h"
#include "Features/DrawcallLimitFix/Core/Render/Direct/Direct.h"
#include "Features/DrawcallLimitFix/Core/Render/Direct/Recorder.h"
#include "Features/DrawcallLimitFix/Core/Runtime/KeptState.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "RenderGraph/Async/LatestSlot.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/MotionTrace.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"

#include <bit>
#include <deque>
#include <cmath>
#include <optional>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <unordered_map>

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneEvents.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SkinPartitionWatch.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialWrites.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValueMoves.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValuesScatter.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Render/LoadHold.h"
#include "Features/DrawcallLimitFix/Core/Runtime/SceneScheduler.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/Upscaling.h"
#include "PoseWatch.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "Utils/Switches.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Snapshot/CopyGroup.h"
#include <ORGModuleServices/ElasticCapacity.h>
#include <ORGModuleServices/GrowthPolicy.h>
#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/LatchBlock.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>
#include <rhi_interop.h>

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <chrono>

namespace DCLF
{
	namespace
	{
		Api::PaletteRowsFirstPerson firstPersonPalette;

		// Row-major 3x4, as the shaders read a transform.
		void StoreTransform(const RE::NiTransform& a_transform, float (&a_out)[12])
		{
			const auto& r = a_transform.rotate.entry;
			const float s = a_transform.scale;
			for (int row = 0; row < 3; ++row) {
				a_out[row * 4 + 0] = r[row][0] * s;
				a_out[row * 4 + 1] = r[row][1] * s;
				a_out[row * 4 + 2] = r[row][2] * s;
			}
			a_out[3] = a_transform.translate.x;
			a_out[7] = a_transform.translate.y;
			a_out[11] = a_transform.translate.z;
		}

		// A listed root's bound for the sun entry test, or an unbounded sphere.
		void StoreListedRoot(const RE::NiAVObject* a_node, float (&a_out)[4])
		{
			if (a_node && a_node->worldBound.radius >= 0.0f) {
				const auto& bound = a_node->worldBound;
				a_out[0] = bound.center.x;
				a_out[1] = bound.center.y;
				a_out[2] = bound.center.z;
				a_out[3] = bound.radius;
			} else {
				a_out[0] = a_out[1] = a_out[2] = 0.0f;
				a_out[3] = std::numeric_limits<float>::max();
			}
		}

		void StoreFadeNode(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property, float (&a_out)[4])
		{
			const auto node = LodFadeNodeOf(a_geometry, a_property);
			std::memcpy(a_out, node.data(), sizeof(a_out));
		}

		/** @brief a_geometry's depth-first index among a_node's geometries (null slots skipped); false if not found. */
		bool OrdinalUnder(const RE::NiNode& a_node, const RE::BSGeometry& a_geometry, std::uint32_t& a_index)
		{
			for (const auto& child : Engine::Children(a_node)) {
				auto* object = child.get();
				if (!object)
					continue;
				if (object == &a_geometry)
					return true;
				if (object->AsGeometry())
					++a_index;
				else if (const auto* node = object->AsNode(); node && OrdinalUnder(*node, a_geometry, a_index))
					return true;
			}
			return false;
		}

		// What an object's parent chain holds: its nearest BSOrderedNode and whether a given fade node is an ancestor.
		// A property's fade node is a plain pointer that may be gone, so only a node on the live chain is read. Call inside a copy group member.
		struct Ancestors
		{
			const RE::NiNode* ordered = nullptr;
			const RE::NiNode* fadeNode = nullptr;
		};
		Ancestors AncestorsOf(const RE::NiAVObject& a_object, const void* a_fadeNode)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			Ancestors out;
			for (auto* node = a_object.parent; node; node = node->parent) {
				if (!out.ordered && node->GetRTTI() == orderedRtti.get())
					out.ordered = node;
				if (node == a_fadeNode)
					out.fadeNode = node;
			}
			return out;
		}

		void StoreForwardSort(const RE::BSGeometry& a_geometry, float (&a_out)[4])
		{
			a_out[0] = a_out[1] = a_out[2] = a_out[3] = 0.0f;
			const auto& data = a_geometry.GetGeometryRuntimeData();
			const auto* alpha = data.alphaProperty.get();
			bool blended = alpha && (alpha->alphaFlags & 1);
			if (!blended)
				if (const auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(data.shaderProperty.get()); lighting && lighting->material)
					blended = static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material)->materialAlpha < 1.0f;
			// A fading part (hint 9) draws with its root's parts as one group at the fade node's centre, last child first.
			// This matches the engine (FUN_1414b2330). Sorting by each part's own bound drew a faded head as a dark mask over the hair.
			const auto* property = data.shaderProperty.get();
			const auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, property);
			const auto ancestors = AncestorsOf(a_geometry, fadeNode);
			const RE::NiNode* fading = nullptr;
			if (ancestors.fadeNode && const_cast<RE::BSFadeNode*>(fadeNode)->GetRuntimeData().currentFade < 1.0f)
				fading = ancestors.fadeNode;
			if (!blended && !fading)
				return;
			const RE::NiNode* ordered = ancestors.ordered;
			if (!ordered)
				ordered = fading;
			std::uint32_t index = 0;
			if (!ordered || !OrdinalUnder(*ordered, a_geometry, index))
				return;
			if (ordered == fading)
				index = 0xFFFFu - (std::min)(index, 0xFFFEu);
			const auto& bound = ordered->worldBound;
			a_out[0] = bound.center.x;
			a_out[1] = bound.center.y;
			a_out[2] = bound.center.z;
			a_out[3] = std::bit_cast<float>(index + 1);
		}
	}

	FrameValues::FirstPersonPaletteStats FrameValues::TakeFirstPersonPaletteStats()
	{
		FirstPersonPaletteStats out;
		out.writes = firstPersonPalette.writes.exchange(0, std::memory_order_relaxed);
		out.units = firstPersonPalette.units.exchange(0, std::memory_order_relaxed);
		out.farthest = std::bit_cast<float>(firstPersonPalette.farthest.exchange(0, std::memory_order_relaxed));
		return out;
	}

	namespace
	{
		/** @brief SampleRow's transform half: world, previousWorld and bound. Returns the turn of a geometry under billboards. */
		PlacementRows::Turn SampleTransformHalf(const RE::BSGeometry& a_geometry, BindlessPlacement& a_out)
		{
			StoreTransform(a_geometry.world, a_out.world);
			// Render flag 0x10 means the previous transform is the current one (SetupGeometry).
			if (GeometryPort::kMainPassRenderFlags & 0x10)
				std::memcpy(a_out.previousWorld, a_out.world, sizeof(a_out.world));
			else
				StoreTransform(DrawnPreviousWorld(a_geometry), a_out.previousWorld);
			a_out.bound[0] = a_geometry.worldBound.center.x;
			a_out.bound[1] = a_geometry.worldBound.center.y;
			a_out.bound[2] = a_geometry.worldBound.center.z;
			a_out.bound[3] = a_geometry.worldBound.radius;
			return PlacementRows::SampleTurn(a_geometry, a_out);
		}

		/** @brief SampleRow's other half: the sun entry, the fade node and the forward sort. */
		void SampleOtherHalf(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty, BindlessPlacement& a_out)
		{
			StoreListedRoot(a_listedRoot, a_out.sunEntry);
			StoreFadeNode(a_geometry, a_fadeProperty, a_out.lodFadeNode);
			StoreForwardSort(a_geometry, a_out.forwardSort);
		}

		/** @brief WriterPublish's transform half sampler for the actor family's publishes, on the writer's thread. */
		PlacementRows::Turn SampleTransformPublished(const RE::BSGeometry& a_geometry, BindlessPlacement& a_row, bool& a_moving, bool& a_drawnIsWorld)
		{
			auto turn = SampleTransformHalf(a_geometry, a_row);
			const auto& previous = DrawnPreviousWorld(a_geometry);
			a_drawnIsWorld = &previous == &a_geometry.world;
			// The engine's culls write the worlds below a billboard, so they say nothing of its motion.
			a_moving = !turn && std::memcmp(&a_geometry.world, &previous, sizeof(RE::NiTransform)) != 0;
			return turn;
		}
	}

	PlacementRows::Turn FrameValues::SampleRow(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty,
		BindlessPlacement& a_out)
	{
		auto turn = SampleTransformHalf(a_geometry, a_out);
		SampleOtherHalf(a_geometry, a_listedRoot, a_fadeProperty, a_out);
		return turn;
	}

	bool FrameValues::SampleSlot(const SceneTables& a_tables, std::uint32_t a_slot, BindlessPlacement& a_out)
	{
		const auto* geometry = a_slot < a_tables.objectGeometry.size() ? a_tables.objectGeometry[a_slot] : nullptr;
		if (!geometry)
			return false;
		const RE::BSShaderProperty* fadeProperty = a_tables.IsLayer(a_slot) ? LayerPropertyOf(*geometry) : geometry->GetGeometryRuntimeData().shaderProperty.get();
		// The engine holds no row to compare with under a billboard: its worlds there are the last cull's.
		return !SampleRow(*geometry, a_slot < a_tables.listedRoot.size() ? a_tables.listedRoot[a_slot] : nullptr, fadeProperty, a_out);
	}

	namespace
	{
		using Plan = PlacementPlan;
		using PaletteRow = FrameValues::PaletteRow;

		/** @brief Whether a_node is on a_object's parent chain, from the scene tree. A miss is counted and answers no. a_node is never dereferenced. */
		bool Under(const RE::NiAVObject& a_object, const void* a_node)
		{
			bool under = false;
			if (ScenePublish::OnChainOf(&a_object, a_node, under) == ScenePublish::ChainState::Unknown)
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::OnChain, &a_object, [&] { return Engine::LiveReads::Describe(&a_object, "hidden body test"); });
			return under;
		}

		/**
		 * @brief The other half a row keeps when the scene family has no record of it: its last values (a_last, a_lastLayer), or for a new
		 * row neutral ones: an unbounded sun entry, no fade node and no forward sort.
		 */
		void KeptOtherHalf(const BindlessPlacement* a_last, const BindlessPlacement* a_lastLayer, ScenePublish::OtherHalf& a_out)
		{
			if (a_last)
				std::memcpy(a_out.half, a_last->sunEntry, sizeof(a_out.half));
			else {
				std::fill(std::begin(a_out.half), std::end(a_out.half), 0.0f);
				a_out.half[3] = std::numeric_limits<float>::max();
				a_out.half[7] = -1.0f;
			}
			if (a_lastLayer)
				std::memcpy(a_out.layerFade, a_lastLayer->lodFadeNode, sizeof(a_out.layerFade));
			else {
				std::fill(std::begin(a_out.layerFade), std::end(a_out.layerFade), 0.0f);
				a_out.layerFade[3] = -1.0f;
			}
		}

		/**
		 * @brief A row's other half from the job's table. Without one it is a miss, unless a detach took its geometry or its listed root out of
		 * the world (its plan names them a little longer).
		 */
		bool ComposeRow(const ScenePublish::SceneTable& a_table, const Plan::Item& a_item, const void* a_listedRoot, ScenePublish::ReadKind a_kind, const char* a_where, ScenePublish::OtherHalf& a_out)
		{
			const auto* geometry = a_item.geometry.get();
			const auto state = a_table.Compose(geometry, a_listedRoot, a_item.layerSlot != kNoObjectSlot, a_out);
			const bool composed = state == ScenePublish::ChainState::Known;
			ScenePublish::NoteRead(composed, a_kind);
			if (state == ScenePublish::ChainState::Unknown)
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::OtherHalf, geometry,
					[&] { return Engine::LiveReads::Describe(geometry, a_where) + "; " + a_table.ExplainCompose(geometry, a_listedRoot); });
			return composed;
		}

		/** @brief The row's other half from the scene family's record, and the layer's row from the row. */
		void ApplyOtherHalf(const ScenePublish::OtherHalf& a_record, bool a_layer, BindlessPlacement& a_row, BindlessPlacement& a_layerRow)
		{
			std::memcpy(a_row.sunEntry, a_record.half, sizeof(a_record.half));
			if (a_layer) {
				a_layerRow = a_row;
				std::memcpy(a_layerRow.lodFadeNode, a_record.layerFade, sizeof(a_record.layerFade));
			}
		}

		/** @brief a_item's row and its layer's: the transform half from a record (an actor's, an object's or a placement) and the other half from a_scene. */
		void ItemFromRecords(const Plan::Item& a_item, const float (&a_transform)[28], const ScenePublish::OtherHalf& a_scene, BindlessPlacement& a_row, BindlessPlacement& a_layer)
		{
			static_assert(sizeof(a_transform) == offsetof(BindlessPlacement, sunEntry));
			std::memcpy(&a_row, a_transform, sizeof(a_transform));
			ApplyOtherHalf(a_scene, a_item.layerSlot != kNoObjectSlot, a_row, a_layer);
		}

		/**
		 * @brief a_item's row and its layer's with the transform half of a_last, the slot's last row, or zeros for a new block: for a class item,
		 * whose class places world, previous world and bound from its own snapshot (FinishDeferred) and whose palette draws nothing until its first
		 * one, and for an item with no placement yet.
		 */
		void ItemFromLast(const Plan::Item& a_item, const BindlessPlacement* a_last, const ScenePublish::OtherHalf& a_scene, BindlessPlacement& a_row, BindlessPlacement& a_layer)
		{
			a_row = a_last ? *a_last : BindlessPlacement{};
			ApplyOtherHalf(a_scene, a_item.layerSlot != kNoObjectSlot, a_row, a_layer);
		}

		/** @brief The writers' diagnostic's sampler (CS_WRITER_OBSERVE): a mover's row and its layer's, on the writer's thread. */
		void SamplePublished(const WriterPublish::Target& a_target, WriterPublish::Sample& a_out)
		{
			const auto& geometry = *a_target.geometry;
			FrameValues::SampleRow(geometry, a_target.listedRoot, geometry.GetGeometryRuntimeData().shaderProperty.get(), a_out.row);
			if (a_target.layer) {
				a_out.layer = a_out.row;
				StoreFadeNode(geometry, LayerPropertyOf(geometry), a_out.layer.lodFadeNode);
			}
			const auto& previous = DrawnPreviousWorld(geometry);
			a_out.drawnIsWorld = &previous == &geometry.world;
			a_out.moving = std::memcmp(&geometry.world, &previous, sizeof(RE::NiTransform)) != 0;
		}

		/**
		 * @brief The move keys an object answers to: itself, every reference on its chain, or every node above it if there is none, and its
		 * nearest ordered node. A superset of the scene pass's keys, so the producer samples whatever the light path would. From the scene
		 * family's chain facts: a miss is counted and keys the object by itself. Returns the form ID of the actor that owns the object, or 0.
		 */
		RE::FormID KeysOf(const RE::NiAVObject& a_object, std::vector<const void*>& a_out)
		{
			ScenePublish::ChainFacts facts;
			if (ScenePublish::ChainFactsOf(&a_object, facts) != ScenePublish::ChainState::Unknown) {
				a_out = std::move(facts.keys);
				return facts.ownerType == RE::FormType::ActorCharacter ? facts.ownerID : 0;
			}
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::ChainFacts, &a_object, [&] { return Engine::LiveReads::Describe(&a_object, "move keys"); });
			a_out.assign(1, &a_object);
			return 0;
		}

		// Engine references go to the retire queue, let go on the main thread.
		template <class T>
		void ReleaseLater(RE::NiPointer<T>& a_reference)
		{
			if (a_reference)
				EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(a_reference)));
		}

		/**
		 * @brief Where the uploads' own staging regions live (CS_DCLF_FV_STAGING): the arena's memory, device-local where the device
		 * has it, unless the switch says host. The scatter reads video memory faster than host memory, and the job writes either equally fast.
		 */
		org::FrameArena::OversizeMemory StagingMemory()
		{
			static const auto memory = SwitchValue(Switch::FrameValuesStaging) == "host" ? org::FrameArena::OversizeMemory::Host :
			                                                                                 org::FrameArena::OversizeMemory::Arena;
			return memory;
		}

		/**
		 * @brief The bytes to ask the arena for a scatter region of @p a_bytes: past 4 MB the next step of a x1.5 ladder from 1 MB.
		 * The bound grows a little with each load, and a region of a new size fits none of the arena's empty chunks: a burst of
		 * frames would make one chunk per frame in flight. On the ladder the last burst's chunks fit until the bound grows past the step.
		 */
		/** @brief CS_DCLF_FV_PREWARM: the next ladder step's staging chunks are made ahead on a worker (default), or 0: when a step first asks. */
		bool PrewarmOn()
		{
			static const bool s_on = !::Switches::Off("CS_DCLF_FV_PREWARM");
			return s_on;
		}

		std::uint64_t StagingBytes(std::uint64_t a_bytes)
		{
			if (a_bytes <= org::FrameArena::kLargeOversizeBytes)
				return a_bytes;
			std::uint64_t size = 1ull << 20;
			while (size < a_bytes)
				size += size / 2;
			return size;
		}
	}

	struct FrameValues::Impl
	{
		enum Part : std::size_t
		{
			kPlacements,
			kPalettes,
			kShading
		};
		static constexpr std::array<const char*, kBuiltInPools> kPartNames{ "placements", "palettes", "shading" };

		/** @brief One buffer's runs and bytes sent since the last take. */
		struct Sent
		{
			std::atomic<std::uint64_t> runs{ 0 }, bytes{ 0 };
		};

		Impl()
		{
			MakeRegistered();
			WriterPublish::SetSampler(&SamplePublished);
			WriterPublish::SetTransformSampler(&SampleTransformPublished);
			ScenePublish::SetPlacementSampler(&SampleTransformPublished);
		}

		/** @brief A registered row set, made with the built-in ones (the features' row sets are all registered at install). */
		struct Registered
		{
			const Extensions::FrameRowSetEntry* entry = nullptr;
			Sent sent;
			std::optional<std::uint64_t> sampleFloor;  // chain: the floor a game-side sample opens its build at
		};

		// The built-in row sets' counters, by part.
		std::array<Sent, kBuiltInPools> builtInSent;
		// Render thread.
		struct LateStage
		{
			std::shared_ptr<const LatePoses::FramePlan> plan;
			bool active = false;  // the kicked job writes the late twins, and UseLatePoses switches to them
		} late;
		// The scene set's buffers, set once the set is made. Read by pass declarations on any thread.
		mutable std::mutex setBuffersLock;
		FrameValueBuffers setBuffers;
		std::shared_ptr<org::LatchBlock> scatterLatch;
		std::once_flag scatterLatchMade;
		// Render thread. The kicked job's targets and its scatter header, which the first scatter commit after Kick takes.
		FrameValueTargets targets;
		RenderGraph::Staging scatterHeader;
		bool scatterTaken = false;
		// Chain. What each version holds once the scatter that wrote it ran (confirmed), and what the last upload sent (pending).
		// An upload confirms the last one's pending only when Kick saw its scatter taken, so a frame no epoch scattered is sent again.
		struct Filled
		{
			std::uint64_t serial = 0, epoch = 0;
			bool valid = false;
		};
		// By FrameValueBuffers index: the built-in buffers, then the registered row sets.
		std::vector<Filled> confirmed, pending;
		bool lastUploadLate = false;
		// Chain. The shading field owners the version's rows name, confirmed like the rows.
		std::shared_ptr<const std::vector<std::shared_ptr<const void>>> confirmedOwners, pendingOwners;
		// Chain. The upload's pieces for the scatter, in send order.
		struct ScatterPiece
		{
			std::uint32_t buffer = 0;
			const void* data = nullptr;
			std::uint64_t bytes = 0, dstOffset = 0;
		};
		std::vector<ScatterPiece> scatterPieces;
		std::vector<org::StreamingUploadRange> gatherRanges;
		using ResourceOwners = std::vector<std::shared_ptr<const void>>;
		std::shared_ptr<ResourceOwners> frameFieldOwners;
		std::deque<std::pair<std::uint64_t, std::shared_ptr<ResourceOwners>>> retiredFieldOwners;

		void RetireFieldOwners()
		{
			if (frameFieldOwners)
				retiredFieldOwners.emplace_back(::RenderGraph::Frame::Retirement::SubmittedPoint(), std::move(frameFieldOwners));
			const auto completed = ::RenderGraph::Frame::Retirement::Clock()->Completed();
			while (!retiredFieldOwners.empty() && retiredFieldOwners.front().first <= completed)
				retiredFieldOwners.pop_front();
		}

		// Producer-owned: references follow the CPU rows. The version keeps the last confirmed upload's (confirmedOwners).
		std::unordered_map<std::uint64_t, std::shared_ptr<const void>> fieldOwners;
		std::vector<ShadingFieldValue> pendingFieldValues;
		// Chain. Field values that name a pool row (Api::ShadingFieldContribution::rowsOf), by slot * kShadingRowFields + field, until
		// the frame's version of the row set holds the row. Meanwhile the upload sends the field's earlier bytes instead (HoldFields).
		struct HeldField
		{
			std::uint32_t pool = 0, row = 0;
			std::array<float, Api::kShadingFieldValueFloats> previous{};
			bool sent = false;  // an upload sent previous, so the value goes out again once it is released
		};
		std::unordered_map<std::uint64_t, HeldField> heldFields;

		std::unique_ptr<Registered[]> registered;
		std::size_t registeredCount = 0;
		// Render thread: each pool's version's descriptor this frame.
		std::vector<std::uint32_t> registeredIndex;
		// A writer pass's ref latch per pool, set by RowSetRef. Made with the pools, before any declaration.
		std::vector<std::shared_ptr<RenderGraph::RefLatch>> poolRefLatches;
		std::shared_ptr<const Plan> plan;
		std::uint64_t planSerial = 0;
		ankerl::unordered_dense::map<const void*, Plan::Item> rootViewMovers;
		std::vector<std::shared_ptr<const Plan>> unsampled;
		std::vector<ShadingItem> unsampledShading;
		std::vector<ShadingFieldValue> unsampledFieldValues;
		// By sampling job: the plans it applies, held until it is done. Game half.
		std::deque<std::pair<std::uint64_t, std::shared_ptr<const Plan>>> plans;
		// The render's upload job: its sequence is the GPU's frame wait value. Render thread.
		std::uint64_t seq = 0;
		bool kicked = false;
		// The sampling jobs, one per ticket. Game half.
		std::uint64_t sampleSeq = 0;
		std::atomic<std::uint64_t> sampleKicked{ 0 };
		// Sampling and upload jobs run one at a time on one chain, so the kept rows need no lock.
		std::atomic<std::uint64_t> chainDone{ 0 };
		ValuesChain chain;
		// The most object slots a sampling kick's shading rows held. perRender row sets' kicks get it with the upload.
		std::atomic<std::uint64_t> shadingSlots{ 0 };
		// Chain: the floors the last upload opened its builds at. Applying staged tickets outside an upload opens the drawn builds at them. Floors
		// only rise, so an older one trims less and stays safe.
		std::array<std::optional<std::uint64_t>, kBuiltInPools> drawnFloors;
		std::uint64_t pendingSampleUs = 0;  // chain: the sampling time since the last upload
		bool unavailableLogged = false;

		// The sampled rows: what the newest sampling job read. Only the sampling jobs read and write them. Each job stages what it
		// changed for the uploads (Staged), so a render never sends a later ticket's rows than its own.
		KeptWholeArray<BindlessPlacement> rows;
		KeptWholeArray<PaletteRow> palettes;
		KeptWholeArray<BindlessShading> shading;
		// The render's views of the drawn rows, taken by its upload job before done. The render thread reads them once done reaches seq and lets
		// them go at EndFrame; the next upload job replaces them only after the next Kick.
		org::async::KeptElements<BindlessPlacement> renderRows;
		org::async::KeptElements<PaletteRow> renderPalettes;
		org::async::KeptElements<BindlessShading> renderShading;
		// A registered row set's producer reads its frame's publication only while its Kick is the newest.
		std::atomic<std::uint64_t> kickedSeq{ 0 };
		std::vector<std::uint8_t> listed;
		std::vector<std::uint8_t> blockListed;
		std::vector<std::uint8_t> shadingListed;
		// Written slots whose previous transform still differs from the current. Resampled until equal.
		std::vector<Plan::Item> settling;
		// The actor family: written items under an actor that are not movers (a guard's shield and its symbol, which follow
		// the body and stay listed while it moves) are keyed under the actor while listed, so its records hold them. The item holds its
		// geometry while keyed. Geometries under no actor are kept with a null actor so the owner walk runs once.
		struct WrittenItem
		{
			Plan::Item item;
			const void* actor = nullptr;
			std::uint64_t listedAt = 0;  // the sampling job that last listed it
		};
		ankerl::unordered_dense::map<const void*, WrittenItem> writtenItems;
		std::uint64_t writtenJobs = 0;
		static constexpr std::uint64_t kWrittenKeepJobs = 120;  // an item not listed for this many jobs leaves
		void ClearWrittenItems();
		// Written items that are not movers, by slot, with their move keys: a key that names one makes it due again, so a static moved
		// in place (setpos, MoveTo, a Havok settle, 3D placed after its first sample) is sampled where it went. The newest plan's item
		// for the slot is held until a plan releases the slot's owner.
		struct WrittenSlot
		{
			Plan::Item item;
			std::vector<const void*> keys;
			bool due = false;
		};
		ankerl::unordered_dense::map<std::uint32_t, WrittenSlot> writtenSlots;
		ankerl::unordered_dense::map<const void*, std::vector<std::uint32_t>> writtenKeys;
		std::vector<std::uint32_t> dueWritten;  // listed by the next sampling job
		void IndexWritten(const Plan::Item& a_item);
		void UnindexWritten(std::uint32_t a_slot, std::uint64_t a_released);
		std::vector<std::uint32_t> listedSlots, listedBlocks;
		// How the drawn rows take a staged row's previous transform. Natively a written row's previous is what the last render drew.
		enum RowPrevious : std::uint8_t
		{
			kKeepPrevious,     // no sample wrote the transform (a root's sun entry or fade node): keep the drawn row's previous
			kDrawnPrevious,    // a continued object: what the last upload drew
			kSampledPrevious,  // the sampled one: a new object, LOD, or guest
		};
		// By slot, written by the sampling job for the rows it writes. Staging moves them into the staged rows and clears them.
		std::vector<std::uint8_t> rowPrevious;
		// Which clock a written row's values step on, for the presentation blend. No clock: the
		// row has no actor or object record, and draws its newest value. A first-person member's row blends in the first-person
		// camera's space. The player's third-person rows and skins take the render's body turn (FrameCamera::PlayerBodyTurn).
		enum RowClock : std::uint8_t
		{
			kNoClock = 0,
			kMainClock = 1,
			kLaneClock = 2,
			kClockMask = 3,
			kFirstPersonRow = 4,
			kPlayerBody = 8,
		};
		static std::uint8_t RowClockOf(Simulation::Publication::Clock a_clock)
		{
			return a_clock == Simulation::Publication::Clock::Main ? kMainClock : kLaneClock;
		}
		/** @brief An actor record's clock, marked as the player's body for the player's record. */
		static std::uint8_t ActorClockOf(const WriterPublish::ActorRecord& a_record)
		{
			constexpr RE::FormID kPlayer = 0x14;
			return RowClockOf(a_record.clock) | (a_record.formID == kPlayer ? kPlayerBody : 0);
		}
		// By slot, beside rowPrevious, and moved and cleared with it.
		std::vector<std::uint8_t> rowClock;
		/** @brief The turn of a row under billboards, else null, and the palette block it gives the rows of too, else none. */
		struct RowTurn
		{
			PlacementRows::Turn turn;
			std::uint32_t block = kNoObjectSlot;

			RowTurn() = default;
			/** @brief For a row that owns the palette block of a_rows rows at a_offset. */
			RowTurn(PlacementRows::Turn a_turn, std::uint32_t a_offset, std::uint32_t a_rows) :
				turn(std::move(a_turn)), block(turn && a_rows && PlacementRows::TurnPaletteRows(*turn) == a_rows ? a_offset : kNoObjectSlot) {}
			bool operator==(const RowTurn& a_other) const { return block == a_other.block && PlacementRows::SameTurn(turn, a_other.turn); }
		};
		// By slot. The transform half of a row with a turn holds the unturned values.
		std::vector<RowTurn> rowTurn;
		std::vector<ScenePublish::SampledWrite> rowWrite;  // producer, by slot: the placement its owner's row was sampled from last
		/** @brief A palette block a sampling job wrote: both halves, whether its previous half is what was drawn (natively), and its clock. */
		struct StagedBlock
		{
			std::uint32_t offset = 0, rows = 0;
			bool drawnPrevious = false;
			std::uint8_t clock = kNoClock;
		};
		/**
		 * @brief A class block a sampling job handed a copy for (PaletteRowsWrite::held): the render half expands it every render. A null
		 * copy drops the block's earlier one, so its rows are the sampled ones again.
		 */
		struct HeldBlock
		{
			std::uint32_t offset = 0, rows = 0;
			std::uint8_t paletteClass = 0;  // class index - 1
			bool firstPerson = false;
			std::shared_ptr<const void> copy;
		};
		/**
		 * @brief A first-person anchor: world = rotation x local + eye. A sample's is its game camera's rotation at the first-person eye
		 * (CameraSample::firstPersonEye), where the engine draws the first-person view from; a render's is its drawn camera's at its drawn
		 * first-person eye (FrameCamera::FirstPersonEye). Relative to it a member's place is its animation alone. The world camera is no
		 * anchor: running, the eye trails it by one update's step, which changes with every update's length.
		 */
		struct BlendCamera
		{
			float r[9]{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };  // row-major
			float e[3]{};
		};
		static BlendCamera BlendCameraOf(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye)
		{
			BlendCamera camera;
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					camera.r[i * 3 + j] = a_rotation.entry[i][j];
			camera.e[0] = a_eye.x;
			camera.e[1] = a_eye.y;
			camera.e[2] = a_eye.z;
			return camera;
		}
		/** @brief A sampling job's sample times: its Main and Lane source seconds (0 unknown) and its snapshot's first-person anchor. */
		struct SampleTimes
		{
			std::array<double, Snapshot::PresentationClock::kClocks> clock{};
			BlendCamera camera;
			bool haveCamera = false;
		};
		/**
		 * @brief Who a slot's row or a palette block's rows belong to, by slot or by block offset. A row or block continues only for the
		 * same geometry and owner generation (Plan::Item's): a new owner starts from an explicit reset, with its previous value its current
		 * and no blend entry, and a new block draws nothing until its first good sample. A plan's release ends an owner, so an item that
		 * carries the released generation (or an older one) is stale.
		 */
		struct Owner
		{
			const void* geometry = nullptr;  // whose samples the rows hold; null for none
			std::uint64_t generation = 0;    // that owner's generation
			std::uint64_t released = 0;      // the newest generation a plan released here
			bool continues = false;          // its last sample was good and it did not leave the kept set since
		};
		std::vector<Owner> rowOwners, blockOwners;  // chain owned
		static bool Stale(const std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation)
		{
			return a_generation && a_at < a_owners.size() && a_generation <= a_owners[a_at].released;
		}
		/** @brief What taking a slot or block for an item found: whether the rows there are its own, and whether they continue its last good sample. */
		struct Claim
		{
			bool own = false, continued = false;
		};
		static Claim ClaimOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, const void* a_geometry, std::uint64_t a_generation);
		static void ReleaseOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation);
		/** @brief a_item left the kept set: its rows and block, while still its own, start anew at its next sample. */
		void Leave(const Plan::Item& a_item);
		/** @brief Blend entries the drawn rows end before a ticket's writes: a slot's, or every block entry overlapping a block's rows. */
		struct Retired
		{
			std::uint32_t first = 0, rows = 0;
			bool block = false;
		};
		std::vector<Retired> sampledRetired;     // the running job's
		std::vector<StagedBlock> sampledBlocks;  // the running job's
		std::vector<HeldBlock> sampledHeld;      // the running job's
		std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> sampledFieldOwners;  // the running job's, null erases
		/**
		 * @brief What one sampling job changed in the sampled rows, kept until an upload of its ticket or a later one applies it to the
		 * drawn rows. The game half samples update n+1 while the render thread may still draw ticket n; staging keeps n+1's rows away
		 * from those renders, so a render draws its ticket's row set, with values blended to presentation time (BlendDrawn).
		 */
		struct Staged
		{
			std::uint64_t seq = 0;  // the sampling job's
			SampleTimes times;
			std::size_t rowCount = 0, paletteCount = 0, shadingCount = 0;  // the sampled arrays' sizes after it
			std::vector<std::pair<std::uint32_t, std::uint32_t>> rowRuns, paletteRuns, shadingRuns;  // (first, count)
			std::vector<BindlessPlacement> rowData;
			std::vector<RowPrevious> rowModes;  // by element of rowData
			std::vector<std::uint8_t> rowClocks;  // by element of rowData
			std::vector<std::pair<std::uint32_t, RowTurn>> turns;  // the slots of rowData with a turn, in its order
			std::vector<PaletteRow> paletteData;
			std::vector<BindlessShading> shadingData;
			std::vector<StagedBlock> blocks;
			std::vector<HeldBlock> held;
			std::vector<Retired> retired;  // applied before the ticket's rows
			std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> fieldOwners;
		};
		std::deque<Staged> staged;
		// Tickets no upload took pile up only without renders. Past this many the oldest go to the drawn rows early.
		static constexpr std::size_t kMaxStaged = 8;
		void StageSampled(std::uint64_t a_seq, const SampleTimes& a_times);
		void ApplyStaged(std::uint64_t a_through);
		/** @brief Erases the block blend entries whose rows overlap [a_offset, a_offset + a_rows). */
		void EraseBlockBlends(std::uint32_t a_offset, std::uint32_t a_rows);
		/**
		 * @brief Drops the moving-block entries whose rows overlap [a_offset, a_offset + a_rows).
		 * @param a_keepSame keeps an entry naming exactly this block (a continued owner).
		 */
		void EraseMovingBlocks(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame);
		/** @brief Sorts and dedupes the moving lists. Forced applies without uploads would grow them for the whole pause. */
		void DedupeMoving();
		void ApplyOne(const Staged& a_staged, bool a_native);
		void OpenDrawnBuilds(const std::array<std::optional<std::uint64_t>, kBuiltInPools>& a_floors);
		// The rows uploads send: the staged tickets applied in order, never past the uploading render's ticket. Natively every previous
		// value is what the last upload drew. Chain owned.
		struct Drawn
		{
			KeptWholeArray<BindlessPlacement> rows;
			KeptWholeArray<PaletteRow> palettes;
			KeptWholeArray<BindlessShading> shading;
			// The sampling job whose staging last wrote each slot and palette block. Applied after the last upload means not drawn yet:
			// then the row's previous already holds what was drawn.
			std::vector<std::uint64_t> rowSerial, blockSerial;
			std::uint64_t applied = 0;   // the newest sampling job applied
			std::uint64_t uploaded = 0;  // the newest applied when the last upload sent
			// Slots and palette blocks (offset, rows) applied moving. The next upload draws them; the one after draws them still unless
			// a newer ticket wrote them again.
			std::vector<std::uint32_t> moving, drawnMoving;
			std::vector<std::pair<std::uint32_t, std::uint32_t>> movingBlocks, drawnMovingBlocks;
		} drawn;
		std::atomic<std::uint64_t> stillRows{ 0 }, stillBlocks{ 0 }, staleBlocks{ 0 }, aheadUploads{ 0 }, heldBack{ 0 };
		// The class blocks the render half expands, by block offset: the newest applied ticket's copy, and the copy and camera the drawn
		// rows were last expanded from. Chain owned.
		struct HeldEntry
		{
			std::uint32_t rows = 0;
			std::uint8_t paletteClass = 0;
			bool firstPerson = false;
			std::shared_ptr<const void> copy;
			// The copy the drawn rows were expanded from, null when they hold none. Held, so no newer copy can take its address.
			std::shared_ptr<const void> expanded;
			std::uint32_t liveRows = 0;  // after an expansion, the rows past which the drawn rows are zero
		};
		std::map<std::uint32_t, HeldEntry> heldBlocks;
		Api::PaletteRowsCamera heldCamera;  // the camera of the last expansion
		std::vector<Api::PaletteRowsExpandWrite> heldWrites;
		static constexpr std::size_t kExpandGrain = 32;  // blocks per expand call once a render's expansion fans out
		std::vector<std::uint32_t> heldOffsets;
		std::atomic<std::uint64_t> heldExpanded{ 0 }, heldExpandedRows{ 0 }, heldSkipped{ 0 }, heldRepeats{ 0 }, heldUs{ 0 };
		/** @brief Drops the held class blocks whose rows overlap [a_offset, a_offset + a_rows), except, with a_keepSame, one at a_offset with a_rows rows. */
		void EraseHeld(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame);
		// Uploads: field values held for a pool row past the frame's version, and rows past their version, summed over uploads.
		std::atomic<std::uint64_t> fieldsHeld{ 0 }, rowsPastVersion{ 0 };
		void DrawStill();

		// The presentation blend. Native, with Motion Interpolation on. Chain owned.
		// A row or palette block applied with its previous value taken from what was drawn, and with a clock, gets an entry: up to three
		// timed samples and the value the last upload drew. Each upload draws the pair around its presentation time, lerped, with the
		// last drawn value as previous. An entry leaves once the newest sample was drawn twice (previous == current).
		// A row's blended floats: its 3x4 world, its bound and its sun entry (the root's sphere the sun cascades' caster test reads).
		static constexpr std::uint32_t kRowBlendWidth = 20;
		struct Blend
		{
			std::uint8_t clock = kNoClock;  // kMainClock or kLaneClock, with kFirstPersonRow
			std::uint8_t count = 0;         // samples held, oldest first
			std::uint32_t width = 0;        // floats a value: a row's kRowBlendWidth, or a block's or a turn's rows
			std::uint32_t worlds = 0;       // how many of its matrices, from the first, are in world space: one of a turn's, else all
			std::array<double, 3> time{};
			std::array<BlendCamera, 3> camera{};  // first person: the main camera of each sample's snapshot
			std::vector<float> values;            // the samples, then at [3] the value the last upload drew

			float* Sample(std::size_t a_index) { return values.data() + a_index * width; }
			const float* Sample(std::size_t a_index) const { return values.data() + a_index * width; }
			float* Drawn() { return values.data() + 3 * std::size_t(width); }
		};
		ankerl::unordered_dense::map<std::uint32_t, Blend> rowBlends;    // by slot
		ankerl::unordered_dense::map<std::uint32_t, Blend> blockBlends;  // by palette block offset
		ankerl::unordered_dense::map<std::uint32_t, Blend> turnBlends;   // by slot: the matrices of a row's turn
		std::uint64_t blendEpoch = 0;
		// The newest applied tickets' sample times on each clock, the time before it (a still row's last value holds until then), and
		// the newest applied ticket's first-person anchor (first-person rows are placed by it when a render has no drawn eye).
		std::array<double, Snapshot::PresentationClock::kClocks> appliedTime{}, appliedBefore{};
		BlendCamera appliedCamera, appliedCameraBefore;
		std::vector<float> blendScratch;
		std::vector<std::uint32_t> blendErase;
		std::atomic<std::uint64_t> blendRows{ 0 }, blendBlocks{ 0 }, blendMade{ 0 }, blendBreaks{ 0 }, blendUs{ 0 };
		/** @brief Adds a sample to the entry of a_key, made with a_drawn as the value drawn so far when there is none. */
		bool PushBlend(ankerl::unordered_dense::map<std::uint32_t, Blend>& a_map, std::uint32_t a_key, std::uint8_t a_clock, std::uint32_t a_width,
			std::uint32_t a_worlds, const float* a_value, const float* a_drawn, const SampleTimes& a_times);
		// The drawn rows under billboards. Each upload turns them to its render's camera (TurnDrawn), with or without a new sample.
		struct Turned
		{
			PlacementRows::Turn turn;  // the newest applied ticket's
			std::uint32_t block = kNoObjectSlot;  // RowTurn's
			bool changed = true;       // it is another one than the last upload turned
			bool drawn = false;        // an upload sent world
			float world[12]{}, bound[4]{};
			std::vector<PaletteRow> palette;  // the block's, as world
		};
		ankerl::unordered_dense::map<std::uint32_t, Turned> turnedRows;  // by slot
		Api::PaletteRowsCamera turnCamera;                               // the camera of the last turn
		std::atomic<std::uint64_t> turnRows{ 0 }, turnComputed{ 0 }, turnUs{ 0 }, turnMaxUs{ 0 };
		void EraseTurned(std::uint32_t a_slot)
		{
			turnedRows.erase(a_slot);
			turnBlends.erase(a_slot);
		}
		// Diagnostics: the newest samples of the blended rows and blocks, for comparisons against the engine (CaptureParity,
		// FrameAudit). Made by uploads only while asked.
		struct Newest
		{
			ankerl::unordered_dense::map<std::uint32_t, std::array<float, 12>> worlds;               // by slot
			ankerl::unordered_dense::map<std::uint32_t, std::vector<PaletteRow>> blocks;             // by block offset: the current half
		};
		std::atomic<bool> newestWanted{ false };
		std::shared_ptr<const Newest> newest, renderNewest;
		std::vector<std::array<float, 4>> lastSphere;
		std::vector<std::uint64_t> sphereSeq;
		std::atomic<bool> spheresWanted{ false };
		::RenderGraph::Frame::LatestSlot<Direct::SnapshotSpheres> spheresSlot;
		std::atomic<bool> streamSpheresWanted{ false };
		::RenderGraph::Frame::LatestSlot<Direct::SnapshotSpheres> streamSpheresSlot;

		// The moved-only sampling. Plans are applied in order as deltas onto kept movers and roots, indexed by move key.
		// Each keeps engine references that go to the render thread when it leaves.
		struct KeptMover
		{
			Plan::Item item;
			std::vector<const void*> keys;
			bool live = false, keyed = false, everyFrame = false;
		};
		struct KeptRoot
		{
			RE::NiPointer<RE::NiAVObject> root;
			std::vector<Plan::Item> dependents;
			ankerl::unordered_dense::map<const void*, std::uint32_t> dependentAt;
			std::vector<const void*> keys;
			bool live = false, keyed = false;
		};
		std::vector<KeptMover> keptMovers;
		std::vector<KeptRoot> keptRoots;
		std::vector<std::uint32_t> freeMovers, freeRoots;
		ankerl::unordered_dense::map<const void*, std::uint32_t> moverAt, rootAt;
		std::size_t liveMovers = 0, liveRoots = 0;
		struct Keyed
		{
			std::vector<std::uint32_t> movers, roots;
		};
		ankerl::unordered_dense::map<const void*, Keyed> keyIndex;
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> slotRoots;
		// Movers due every frame: palette rows class items.
		std::vector<std::uint32_t> everyFrameMovers;
		std::vector<std::uint32_t> newMovers, newRoots;  // due once
		std::atomic<std::uint64_t> plansApplied{ 0 }, planResets{ 0 }, planItems{ 0 };
		void ApplyPlan(const Plan& a_plan);
		void ClearKept();
		void KeyMover(std::uint32_t a_mover);
		void UnkeyMover(std::uint32_t a_mover);
		void KeyRoot(std::uint32_t a_root);
		void UnkeyRoot(std::uint32_t a_root);
		void UpsertMover(const Plan::Item& a_item);
		void RemoveMover(const void* a_geometry);
		void UpsertRoot(const Plan::Root& a_root);
		void RemoveRoot(const void* a_node);
		void RemoveDependent(const void* a_node, const void* a_geometry);
		void ListSlotRoot(const Plan::Item& a_item, std::uint32_t a_root);
		void UnlistSlotRoot(const Plan::Item& a_item, std::uint32_t a_root);
		std::vector<const void*> drainedKeys;
		std::vector<const void*> lastKeys;  // the gate is this frame or the last
		// Keys due at the next producer, because their sample changed a row and must settle.
		std::vector<const void*> owedKeys;
		// The simulation lane's NPC generation of the last sampling job when it was a main-only pass's, else 0. Two main-only
		// jobs of one generation have no lane step between them, so only the player can have changed.
		std::uint64_t lastMainOnlyGeneration = 0;
		// Each actor's record the last job saw, so a newly sealed record makes the actor's movers due.
		std::uint64_t actorsVersionSeen = 0;
		std::uint64_t objectsVersionSeen = 0;  // the last object table the producer marked movers from
		std::uint64_t sceneSeen = 0;           // the last scene table the producer marked rows from
		// The kept set changed since the scene family was handed it.
		bool keptChanged = true;
		void HandKeptSet();
		ankerl::unordered_dense::map<const void*, std::uint64_t> actorSeqSeen;
		bool OwnedByPlayer(const RE::NiAVObject* a_object) const;
		std::vector<std::uint8_t> moverDue, rootDue;
		std::vector<std::uint32_t> dueMovers, dueRoots;
		// The third-person root the last sampling job hid (FrameGlobals::thirdPersonHidden), null for none. A change resamples its movers.
		const void* hiddenRoot = nullptr;
		std::vector<const void*> watchedList;
		ankerl::unordered_dense::set<const void*> watchedPartitions;
		std::atomic<std::uint64_t> done{ 0 };
		// The scatter's declaration of the frame wait, made on first use.
		std::shared_ptr<org::VersionedBuffer> frameWaitBuffer;
		std::once_flag frameWaitBufferMade;
		std::atomic<std::uint64_t> sampledSeq{ 0 };
		void MarkSampled(std::uint64_t a_seq) { sampledSeq.store(a_seq, std::memory_order_release); }

		// Since the last report.
		std::atomic<std::uint64_t> frames{ 0 }, sampled{ 0 }, rowsChanged{ 0 }, skins{ 0 }, paletteRowsChanged{ 0 }, shadingSampled{ 0 }, shadingChanged{ 0 },
			wetnessChanged{ 0 }, unplannedSkins{ 0 }, waitingSkins{ 0 }, runs{ 0 }, bytes{ 0 }, failures{ 0 }, settled{ 0 }, seeded{ 0 };
		std::atomic<std::uint64_t> movers{ 0 }, moversDue{ 0 }, roots{ 0 }, rootsDue{ 0 }, moveKeys{ 0 }, moveNodes{ 0 }, npcSettlesSkipped{ 0 };
		std::atomic<std::uint64_t> sampleUs{ 0 }, uploadUs{ 0 }, maxTotalUs{ 0 };
		std::atomic<std::uint64_t> stagingReserved{ 0 }, stagingWriteUs{ 0 }, wholeResends{ 0 }, overflowUploads{ 0 }, fullReservations{ 0 };
		// The scatter's staging. Each upload has a region of its own, sized for the recent uploads, and Kick lends it an overflow
		// region, which holds any upload, when one is free: no earlier upload may still use it. Otherwise its own region holds any
		// upload. One overflow region was busy for the frames its upload took on the GPU, so in a burst of large uploads most
		// frames reserved the whole bound (tens of MB) in their own regions, and the arena made and freed chunks of that size
		// as bursts came and went. A slot per frame in flight keeps one free.
		// Render thread: each slot's region, the upload it is lent to, and the retirement point the GPU must pass before it is
		// written again.
		static constexpr std::size_t kOverflowSlots = 4;
		struct OverflowSlot
		{
			RenderGraph::Staging region;
			FrameValuesScatter::Layout layout;
			std::uint64_t lentTo = 0, busyUntil = 0;
			// Chain: the upload that wrote the region last.
			std::atomic<std::uint64_t> usedBy{ 0 };
		};
		std::array<OverflowSlot, kOverflowSlots> overflowSlots;
		// Render thread: the kicks in the current window of upload needs, and the last window's peaks.
		std::uint32_t needWindowKicks = 0;
		// The ladder step whose next step's chunks were last asked for ahead (PrewarmNextStep), so each step asks once.
		std::uint64_t prewarmedStep = 0;
		// The ladder step the scatter regions take, and the kicks in a row that needed a lower one.
		std::uint64_t stagingStep = 0;
		std::uint32_t lowerStepKicks = 0;
		std::uint64_t needDataLast = 0, needEntriesLast = 0;
		// Chain: this window's peak need.
		std::atomic<std::uint64_t> needData{ 0 }, needEntries{ 0 };
		std::atomic<std::uint64_t> overflowSize{ 0 };  // the overflow regions' bytes, for the report

		/** @brief A first-person member's rows and palettes, sampled at Kick before Main::Draw moves the skeleton into its root's space. */
		struct RootViewSample
		{
			std::uint32_t slot = kNoObjectSlot, layerSlot = kNoObjectSlot, boneOffset = 0, boneRows = 0;
			std::uint64_t slotGeneration = 0, layerGeneration = 0, blockGeneration = 0;  // the item's owner generations
			const void* geometry = nullptr;
			PlacementRows::Turn turn;
			BindlessPlacement row{}, layer{};
			// The palette, boneRows rows each when sampled. Empty when the live sample failed.
			std::vector<PaletteRow> current, previous;
		};

		struct Job
		{
			bool upload = false;      // the render's upload job, else a ticket's sampling job
			std::uint64_t chain = 0;  // its place on the chain
			std::uint64_t seq = 0;    // the upload's frame wait value, or the sampling job's own sequence
			std::uint64_t ticketSample = 0;  // an upload's: its ticket's sampling job, the newest staged ticket it may apply
			const Plan* plan = nullptr;
			std::uint64_t planSerial = 0;
			std::vector<const Plan*> written;
			std::vector<ShadingItem> shadingItems;
			std::vector<ShadingFieldValue> fieldValues;
			std::shared_ptr<ResourceOwners> fieldResources;
			// Shading rows cover the plan's slots or the newest slot an item names. A slot can bind before a plan covers it, and a dropped
			// item is never named again, so its row would stay zero.
			std::size_t shadingSlots = 0;
			std::shared_ptr<const FrameGlobals> globals;
			// A main-only pass of the decoupled simulation lane, and the lane's NPC generation then (0 otherwise).
			bool mainOnly = false;
			std::uint64_t npcGeneration = 0;
			// The simulation publication's step the ticket's snapshot took.
			std::shared_ptr<const Simulation::Publication::Step> sim;
			// The job's scene table, set before it is dispatched (ValuesChain::Condition::Table). Null for an upload.
			std::shared_ptr<const ScenePublish::SceneTable> scene;
			// A sampling job's sample times (its snapshot's capture time, its step's lane time) for the presentation blend.
			SampleTimes times;
			// An upload's presentation values: its render's (PresentationClock::Current at Kick).
			Snapshot::PresentationClock::Frame present;
			// An upload's render's first-person anchor (Snapshot::FrameCamera::FirstPersonEye at Kick), which places the first-person
			// members where its first-person view draws from.
			BlendCamera place;
			bool havePlace = false;
			// An upload's render's drawn main camera for the held class blocks (Snapshot::FrameCamera::View at Kick, native only).
			Api::PaletteRowsCamera drawnCamera;
			// An upload's render's turn of the player's body (Snapshot::FrameCamera::PlayerBodyTurn at Kick).
			Snapshot::FrameCamera::BodyTurn bodyTurn;
			// An upload's: the adopted versions it writes, its scatter header, and whether the last upload's scatter ran.
			FrameValueTargets targets;
			// The upload's own staging region (the header, then its table and rows) and the overflow region Kick lent it, or null.
			RenderGraph::Staging header, overflow;
			FrameValuesScatter::Layout layout, overflowLayout;
			std::size_t overflowSlot = 0;  // the slot of the lent overflow region
			bool lastScattered = false;
			struct RegisteredPart
			{
				std::shared_ptr<const void> input;
				std::optional<std::uint64_t> oldestContentEpoch;
			};
			std::vector<RegisteredPart> registered;
			std::shared_ptr<rhi::TimelinePtr> timeline;
			std::vector<RootViewSample> rootViewSamples;
			// By class index - 1.
			std::array<Api::PaletteRowsInput, Api::kPaletteRowsClasses> paletteInputs{};
			std::shared_ptr<const Direct::ViewBatchSet> viewBatches;
			std::vector<Direct::ForwardSortRow>* forwardRows = nullptr;  // the frame slot's, which no one else touches until done
			std::shared_ptr<const LatePoses::FramePlan> latePlan;
		};
		// The late copies' rows and the ranges they overrode in the last send. The next build marks those ranges changed.
		LatePoses::Rows lateRows;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> lateDirtyPlacements, lateDirtyPalettes;
		std::vector<org::StreamingUploadRange> overrideRanges, splicedRanges;
		void BuildLateRows(const Job& a_job);
		void MarkLateDirty();
		struct Listed
		{
			const Plan::Item* item;
			bool palette;
			bool settles = false;
			bool mover = false;  // due again next frame when its sample changed something
			bool continued = false;         // the slot's row continues its owner's last good sample
			bool paletteContinued = false;  // the palette block too
			bool own = false;               // the slot's row holds its owner's samples (it may have left and returned since)
			bool paletteOwn = false;        // the palette block too
		};
		void KeyWrittenItems(const std::vector<Listed>& a_items);
		static constexpr std::size_t kSampleGrain = 64;
		// A particle system item also counts its rows, so one with 100 particles costs about 20 plain items.
		static constexpr std::size_t kSampleChunkCost = 64;
		static constexpr std::size_t kSampleRowsPerUnit = 24;
		// Per chunk, marked afterwards because the journals are single-threaded.
		struct Changed
		{
			std::vector<std::uint32_t> slots;
			std::vector<std::pair<std::uint32_t, std::uint32_t>> paletteRuns;  // (first row, rows)
			std::vector<const Plan::Item*> settling;
			std::vector<const void*> owed;
			std::vector<StagedBlock> blocks;
			std::vector<HeldBlock> held;
			// Rows and palette blocks with no good sample this time: their next good one starts anew.
			std::vector<std::uint32_t> unsampledSlots, unsampledBlocks;
			std::uint64_t skins = 0, unplannedSkins = 0, waitingSkins = 0;
			void Clear()
			{
				slots.clear();
				paletteRuns.clear();
				settling.clear();
				owed.clear();
				blocks.clear();
				held.clear();
				unsampledSlots.clear();
				unsampledBlocks.clear();
				skins = unplannedSkins = waitingSkins = 0;
			}
		};
		// Producer scratch kept across frames so nothing allocates per frame once grown.
		std::vector<Listed> sampleItems;
		std::vector<Changed> sampleChanged;
		std::vector<std::size_t> sampleBounds;
		std::vector<const ShadingItem*> shadingItemsScratch;
		std::vector<org::StreamingUploadRange> uploadRanges;
		// Written from many threads after the one Mutable() call each.
		struct SampleOut
		{
			std::vector<BindlessPlacement>& out;
			std::vector<PaletteRow>& paletteOut;
			std::vector<std::uint8_t>& rowPrevious;  // Impl::rowPrevious
			std::vector<std::uint8_t>& rowClock;     // Impl::rowClock
			std::vector<RowTurn>& rowTurn;           // Impl::rowTurn
			std::vector<ScenePublish::SampledWrite>& rowWrite;  // Impl::rowWrite
			bool native = false;  // the drawn rows take previous values from what was drawn
			const void* hiddenRoot = nullptr;  // the ticket hides the rows under this node (kHiddenBoundRadius)
			const WriterPublish::ActorTable* actors = nullptr;    // the actors' rows and palettes, of the job's step
			const WriterPublish::ObjectTable* objects = nullptr;  // other movers' rows, of the job's step
			const ScenePublish::SceneTable& scene;                // the job's table, for what no actor or object record has
			// The skin partitions RaceMenu is copying (SkinPartitionWatch): only an item holding one checks its skin for a swap.
			const ankerl::unordered_dense::set<const void*>* watched = nullptr;
		};
		/**
		 * @brief Writes a skin's palette block if it changes: a_current and a_previous. Lists the block in a_blocks with its clock, natively
		 * with a continued block's previous half to come from what was drawn. A block that is not a_own's yet (a new owner) is listed even
		 * when its sampled rows match: the drawn rows can hold a class block's last expansion, which the sampled rows never do. Returns
		 * whether it listed the block.
		 */
		static bool WritePalette(const SampleOut& a_out, std::uint32_t a_offset, std::uint32_t a_rows, bool a_own, bool a_continued, std::uint8_t a_clock, const void* a_current,
			const void* a_previous, std::vector<StagedBlock>& a_blocks, std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs);
		struct PaletteRun
		{
			const Extensions::PaletteRowsEntry* entry = nullptr;
			std::vector<Api::PaletteRowsItem> items;
		};
		using PaletteRuns = std::array<PaletteRun, Api::kPaletteRowsClasses>;
		struct Deferred
		{
			const Listed* listed = nullptr;
			std::size_t slotsAt = 0, paletteRunsAt = 0, owedAt = 0;
			std::uint32_t paletteClass = 0, write = 0, paletteAt = 0;
			void* state = nullptr;
			bool layerChanged = false;
			bool renderExpands = false;  // its write could hand a copy (PaletteRowsChunk::renderExpands)
			BindlessPlacement row{};
		};
		struct DeferredChunk
		{
			std::array<Deferred, kSampleGrain> items;
			std::array<Api::PaletteRowsWrite, kSampleGrain> writes;
			std::uint32_t count = 0, rowCount = 0;
			std::vector<PaletteRow> rows;
		};
		struct ItemScratch
		{
			BindlessPlacement row, layer;
			DeferredChunk* deferred = nullptr;
			std::array<std::size_t, Api::kPaletteRowsClasses> cursors{};
		};
		void ListItem(const Plan::Item& a_item, bool a_settles, bool a_mover, std::size_t a_rows, std::size_t a_blocks, std::vector<Listed>& a_items);
		void MarkSampledRoots();
		void ApplyRootViewSamples(const Job& a_job, const SampleOut& a_out, std::uint64_t& a_marked, std::uint64_t& a_paletteMarked);
		static void SampleBounds(const std::vector<Listed>& a_items, std::vector<std::size_t>& a_bounds);
		void SampleItems(const Job& a_job, const std::vector<Listed>& a_items, const SampleOut& a_out, std::vector<Changed>& a_changed);
		static void BeginPaletteRuns(const Job& a_job, const std::vector<Listed>& a_items, PaletteRuns& a_runs);
		static void SampleChunk(const Job& a_job, const std::vector<Listed>& a_items, const PaletteRuns& a_runs, std::size_t a_begin, std::size_t a_end,
			const SampleOut& a_out, Changed& a_mine);
		static void SampleListed(const Listed& a_listed, const PaletteRuns& a_runs, const SampleOut& a_out, Changed& a_mine, ItemScratch& a_scratch);
		static Deferred& Defer(const Listed& a_listed, std::uint32_t a_class, const Api::PaletteRowsItem& a_classItem, ItemScratch& a_scratch);
		static void WriteDeferred(const Job& a_job, const PaletteRuns& a_runs, DeferredChunk& a_deferred);
		static void FinishDeferred(const SampleOut& a_out, Changed& a_mine, DeferredChunk& a_deferred);
		static bool SamplePalette(const Plan::Item& a_item, bool a_continued, bool a_own, const SampleOut& a_out, Changed& a_mine,
			const WriterPublish::ActorGeometry* a_published, const WriterPublish::ActorRecord* a_record);
		/**
		 * @brief A palette block with no good sample this time: its next good one starts anew. A block that is not a_own's yet (a new
		 * owner) is zeroed so it draws nothing, as a new row does, rather than its last owner's rows. Returns whether it wrote.
		 */
		static bool UnsampledPalette(const Plan::Item& a_item, bool a_own, const SampleOut& a_out, Changed& a_mine);
		void SampleRoots(const SampleOut& a_out, std::vector<std::vector<std::uint32_t>>& a_rootChanged);
		void MarkSampled(const std::vector<Changed>& a_changed, const std::vector<std::vector<std::uint32_t>>& a_rootChanged, std::uint64_t& a_marked,
			std::uint64_t& a_paletteMarked);
		// Game half: the frame starts of the game-side row sets (a_perRender false) or of the perRender row sets.
		static void FrameStartRegistered(const std::shared_ptr<const FrameGlobals>& a_globals, bool a_perRender);
		void ApplyRootViewPlans(const std::vector<std::shared_ptr<const Plan>>& a_plans);
		void QueuePlans(std::vector<std::shared_ptr<const Plan>>& a_plans);
		void MakeRegistered();
		void KickRegistered(Job& a_job, const FrameGlobals* a_globals, bool a_perRender);
		void SampleRootViews(const std::vector<std::shared_ptr<const Plan>>& a_plans, const SetSnapshot& a_claims, std::vector<RootViewSample>& a_out);
		void WaitTurn(std::uint64_t a_chain);
		void EndTurn(std::uint64_t a_chain);
		// The job's copy group place ends once its engine reads are done, before its own bookkeeping.
		void RunSample(Job& a_job, Snapshot::CopyGroup::Member& a_member);
		void RunUpload(Job& a_job);
		/** @brief The upload's blend step: each blend entry's row or block drawn at the render's presentation time. After DrawStill. */
		void BlendDrawn(const Job& a_job);
		/** @brief The upload's last step on the rows: each one under billboards, and its skin's palette, turned to the render's drawn camera. After BlendDrawn. */
		void TurnDrawn(const Job& a_job);
		/**
		 * @brief Native, once per render, after the blend step: every held class block's rows expanded from its copy with the render's
		 * drawn camera. A block whose copy and camera are those of its last expansion keeps its rows. a_repeat: the render applied no
		 * new ticket.
		 */
		void ExpandHeld(const Job& a_job, bool a_repeat);
		/** @brief A kicked sampling job, dispatched once its copy group has started and the chain reaches it. */
		struct PendingSample
		{
			Job job;
			std::uint64_t snapshotId = 0;
			std::int64_t dispatchNs = 0;  // the stall probe's parts: when the chain dispatched it
			Snapshot::CopyGroup::Member member;  // the job's place in its copy group, released once it read the engine
		};
		void RunPendingSample(PendingSample& a_pending);
		void Sample(const Job& a_job);
		void ApplyPlans(const Job& a_job);
		void TrackSphere(std::uint64_t a_seq, std::uint32_t a_slot, const BindlessPlacement& a_row);
		void PostSnapshotSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		static void StoreLiveSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		/** @brief The stall probe's presentation measurement: the watched bodies' positions and headings as upload a_seq draws them. */
		void MeasureDrawnBodies(std::uint64_t a_seq, const std::vector<PaletteRow>& a_palettes) const;
		void StoreForwardRows(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		// The forward rows the last producer filled, read by the render thread once done reaches forwardRowsSeq.
		const std::vector<Direct::ForwardSortRow>* forwardRowsTarget = nullptr;
		std::uint64_t forwardRowsSeq = 0;
		void MarkMover(std::uint32_t a_mover);
		void MarkRoot(std::uint32_t a_root);
		void MarkDue(const Job& a_job);
		void SampleShadingRows(const Job& a_job, std::size_t a_slots);
		enum class Pools
		{
			GameSide,
			RenderSide,
			All
		};
		template <class Call>
		void ForEachRegistered(const Job& a_job, Pools a_pools, Call&& a_call);
		/** @brief Gathers every buffer's pieces and writes them into the job's staging. Sends every version whole when the runs do not fit. */
		void Upload(const Job& a_job);
		/** @brief Every buffer's pieces for the scatter, in send order. */
		void GatherAll(const Job& a_job);
		// Chain. Set while an upload sends every version whole: its runs did not fit the table Kick sized.
		bool sendWhole = false;
		/** @brief The shading overrides of the held fields whose rows the job's versions lack. Releases the others. Drawn builds open. */
		void HoldFields(const Job& a_job, std::vector<org::StreamingUploadRange>& a_overrides);
		/** @brief A registered row set's send: Gather for a_pool's version, through the row set's emit. */
		void GatherPool(const Job& a_job, std::size_t a_pool, std::uint64_t a_contentEpoch, const void* a_view, Api::FrameRowSetProducer::EmitRowsFn a_emit);
		/** @brief The oldest content a_buffer's version holds, or nullopt when it is written whole next. */
		std::optional<std::uint64_t> HeldEpoch(const Job& a_job, std::size_t a_buffer) const;
		/**
		 * @brief The rows a_buffer's version lacks, as scatter pieces: changed since the confirmed upload, or every row on a new version.
		 * Nothing past the version's units. a_overrides are sorted, disjoint ranges sent instead of the rows there.
		 */
		template <class T>
		void Gather(const Job& a_job, FrameValueBuffer a_buffer, const KeptWholeArray<T>& a_rows, std::span<const org::StreamingUploadRange> a_overrides = {});
		std::uint64_t gathered = 0;  // chain: the buffers the running upload gathered, by bit
		/**
		 * @brief Copies the pieces into the job's staging and fills its header's chunk count. The gathered buffers' sends become pending.
		 * False, writing nothing, when the pieces do not fit the region Kick sized.
		 */
		bool WriteScatter(const Job& a_job);
		/** @brief What any upload to a_targets' scattered versions needs at most: table entries, and bytes of rows with their padding. */
		struct ScatterBound
		{
			std::uint64_t entries = 0, dataBytes = 0;
		};
		static ScatterBound FullBound(const FrameValueTargets& a_targets);
		/** @brief A table of a_entries from a_at (16-byte aligned), then a_dataBytes of rows. */
		static FrameValuesScatter::Layout LayoutAt(std::uint64_t a_at, std::uint64_t a_entries, std::uint64_t a_dataBytes);
		/** @brief Render thread, at Kick. The upload's staging: its own region and the overflow region if lent. Together they hold any upload. */
		void ReserveStaging(Job& a_job);
		/** @brief The journals' floors for the drawn arrays: the oldest content a version holds. nullopt keeps nothing. */
		std::array<std::optional<std::uint64_t>, kBuiltInPools> DrawnFloors(const Job& a_job, bool a_lateCounted) const;
		/** @brief A sampling job's build of a sampled array. Its journal keeps only this build's changes, which staging reads. */
		template <class T>
		static void BeginSampledBuild(KeptWholeArray<T>& a_rows)
		{
			a_rows.BeginBuild(a_rows.ContentEpoch());
		}
	};

	void FrameValues::Impl::WaitTurn(std::uint64_t a_chain)
	{
		// One job at a time, in kick order. Each builds on the rows the previous one left, and upload signals rise monotonically.
		for (auto finished = chainDone.load(std::memory_order_acquire); finished + 1 < a_chain; finished = chainDone.load(std::memory_order_acquire))
			chainDone.wait(finished, std::memory_order_acquire);
	}

	void FrameValues::Impl::EndTurn(std::uint64_t a_chain)
	{
		chainDone.store(a_chain, std::memory_order_release);
		chainDone.notify_all();
	}

	namespace
	{
		/** @brief Logs a wait of 100 ms or more, at most once a second. The game's animation jobs wait for every sampling job. */
		void NoteLongWait(std::chrono::steady_clock::time_point a_start, const char* a_what, std::uint64_t a_seq)
		{
			const auto now = std::chrono::steady_clock::now();
			const auto ms = std::chrono::duration<double, std::milli>(now - a_start).count();
			if (ms < 100.0)
				return;
			static std::atomic<std::int64_t> last{ 0 };
			const auto tick = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
			if (auto seen = last.load(std::memory_order_relaxed); tick != seen && last.compare_exchange_strong(seen, tick, std::memory_order_relaxed))
				logger::warn("[DCLF] frame values job {}: {} took {:.0f} ms (the sampling jobs behind it, and the engine's animation jobs that wait for them, wait too)",
					a_seq, a_what, ms);
		}
	}

	namespace
	{
		// The stall probe's parts: the snapshot of the sampling job this thread runs, 0 for none.
		thread_local std::uint64_t t_partSnapshot = 0;
		// The items loop's palettes, summed over its chunks while it runs with the parts on: the engine's palette update, then the copy.
		std::atomic<bool> g_paletteParts{ false };
		std::atomic<std::int64_t> g_paletteUpdateNs{ 0 }, g_paletteWriteNs{ 0 }, g_paletteRows{ 0 };
	}

	void FrameValues::Impl::RunSample(Job& a_job, Snapshot::CopyGroup::Member& a_member)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.SampleJob");
		const auto queued = std::chrono::steady_clock::now();
		{
			const StallProbe::GroupPartScope part(StallProbe::GroupPart::SampleTurn, t_partSnapshot);
			WaitTurn(a_job.chain);
		}
		NoteLongWait(queued, "the sampling job's wait for its chain turn", a_job.seq);
		pendingFieldValues.insert(pendingFieldValues.end(), a_job.fieldValues.begin(), a_job.fieldValues.end());
		// Game-side pools' builds open at the floors the last upload opened its builds at.
		for (std::size_t i = 0; i < a_job.registered.size(); ++i)
			a_job.registered[i].oldestContentEpoch = registered[i].sampleFloor;
		const auto start = std::chrono::steady_clock::now();
		{
			const Snapshot::CopyGroup::MemberScope scope;
			try {
				Sample(a_job);
			} catch (const std::exception& e) {
				if (failures++ == 0)
					logger::error("[DCLF] frame values' sampling {} failed: {}; the next upload sends the rows as they are", a_job.seq, e.what());
			}
		}
		// The engine reads are done: the copy group may end and release the engine's later lists. What follows reads only DCLF's rows.
		a_member.Release();
		MarkSampled(a_job.seq);
		// Staged even after a failure: what the job wrote is in the sampled rows, and the next job's build forgets it.
		StageSampled(a_job.seq, a_job.times);
		if (staged.size() > kMaxStaged) {
			OpenDrawnBuilds(drawnFloors);
			ApplyStaged(staged[staged.size() - kMaxStaged - 1].seq);
			DedupeMoving();
		}
		const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		sampleUs += us;
		pendingSampleUs += us;
		EndTurn(a_job.chain);
	}

	void FrameValues::Impl::RunUpload(Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues");
		WaitTurn(a_job.chain);
		// It reads only sampled rows and render-side state, never the engine.
		// The last upload's sends are in the versions only if an epoch took its scatter. Otherwise they are sent again.
		for (std::size_t b = 0; b < pending.size(); ++b) {
			if (a_job.lastScattered && pending[b].valid)
				confirmed[b] = pending[b];
			pending[b].valid = false;
		}
		if (a_job.lastScattered && pendingOwners)
			confirmedOwners = pendingOwners;
		pendingOwners.reset();
		// The versions' shading rows name these until the job's scatter replaces them.
		if (confirmedOwners)
			a_job.fieldResources->push_back(confirmedOwners);
		// A late twin keeps the journal only while the late poses run, or every upload in between would read its history.
		const bool lateCounted = a_job.latePlan || lastUploadLate;
		lastUploadLate = a_job.latePlan != nullptr;
		drawnFloors = DrawnFloors(a_job, lateCounted);
		// A row set's journal keeps what its version lacks. The game-side samples until the next upload open at the same floor.
		for (std::size_t i = 0; i < a_job.registered.size(); ++i)
			registered[i].sampleFloor = a_job.registered[i].oldestContentEpoch = HeldEpoch(a_job, kFrameValueBuffers + i);
		const auto start = std::chrono::steady_clock::now();
		try {
			// Each upload opens its own builds of the drawn rows, so what it applies and marks is a new content epoch every version is sent.
			OpenDrawnBuilds(drawnFloors);
			// Only forced early applies (kMaxStaged) can have sent a later ticket's rows than this render's.
			if (drawn.applied > a_job.ticketSample)
				++aheadUploads;
			const std::uint64_t appliedSeq = drawn.applied;
			ApplyStaged(a_job.ticketSample);
			if (!staged.empty())
				++heldBack;
			// The late copies' rows of the last upload go back to the plain rows in the versions that held them.
			MarkLateDirty();
			DrawStill();
			BlendDrawn(a_job);
			TurnDrawn(a_job);
			ExpandHeld(a_job, drawn.applied == appliedSeq);
			const auto& out = drawn.rows.Get();
			if (StallProbe::On())
				MeasureDrawnBodies(a_job.seq, drawn.palettes.Get());
			StoreLiveSpheres(a_job, out);
			StoreForwardRows(a_job, out);
			PostSnapshotSpheres(a_job, out);
			{
				DCLF_ZONE("CS.DCLF.FV.S.OnSampled");
				Direct::OnFrameValuesSampled(a_job.seq, std::span<const BindlessPlacement>(out));
			}
			{
				DCLF_ZONE("CS.DCLF.FV.S.RenderSidePools");
				ForEachRegistered(a_job, Pools::RenderSide, [](const Extensions::FrameRowSetEntry& a_entry, Api::FrameRowSetProducer& a_producer) { a_entry.sample(a_producer); });
			}
			if (a_job.latePlan)
				BuildLateRows(a_job);
			Upload(a_job);
			uploadUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		} catch (const std::exception& e) {
			if (failures++ == 0)
				logger::error("[DCLF] frame values {} failed: {}; the frame draws the rows its buffers held", a_job.seq, e.what());
		}
		// Always signal, from the CPU: the frame's scatters wait for it. A failed job's header still says nothing to copy.
		if (!a_job.timeline || !*a_job.timeline || (*a_job.timeline)->HostSignal(a_job.seq) != rhi::Result::Ok)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("frame values {} could not signal the frame's wait; the GPU would wait for it forever", a_job.seq));
		const auto total = std::exchange(pendingSampleUs, 0) +
		                   static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		for (auto max = maxTotalUs.load(std::memory_order_relaxed); total > max && !maxTotalUs.compare_exchange_weak(max, total, std::memory_order_relaxed);) {}
		++frames;
		renderRows = drawn.rows.Shared();
		renderPalettes = drawn.palettes.Shared();
		renderShading = drawn.shading.Shared();
		renderNewest = std::exchange(newest, nullptr);
		done.store(a_job.seq, std::memory_order_release);
		done.notify_all();
		EndTurn(a_job.chain);
	}

	namespace
	{
		// A producer never drops an engine reference. They go to the render thread.
		void ReleaseItem(Plan::Item& a_item)
		{
			ReleaseLater(a_item.geometry);
			ReleaseLater(a_item.listedRoot);
		}

		template <class Index>
		void EraseIndex(std::vector<Index>& a_list, Index a_index)
		{
			if (const auto at = std::find(a_list.begin(), a_list.end(), a_index); at != a_list.end()) {
				*at = a_list.back();
				a_list.pop_back();
			}
		}
	}

	void FrameValues::Impl::ApplyPlans(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.ApplyPlans");
		for (const auto* written : a_job.written)
			ApplyPlan(*written);
	}

	void FrameValues::Impl::ApplyPlan(const Plan& a_plan)
	{
		++plansApplied;
		if (a_plan.reset || !a_plan.moversLeft.empty() || !a_plan.rootsLeft.empty() || !a_plan.dependentsLeft.empty() || !a_plan.movers.empty() || !a_plan.roots.empty())
			keptChanged = true;
		if (a_plan.reset) {
			++planResets;
			ClearKept();
		}
		// The owners released first: an item that names one is stale from here, and the rows and blocks end their blend entries.
		for (const auto& released : a_plan.slotsReleased) {
			ReleaseOwner(rowOwners, released.at, released.generation);
			sampledRetired.push_back({ released.at, 1, false });
			UnindexWritten(released.at, released.generation);
		}
		for (const auto& released : a_plan.blocksReleased) {
			ReleaseOwner(blockOwners, released.at, released.generation);
			sampledRetired.push_back({ released.at, released.rows, true });
		}
		planItems += a_plan.moversLeft.size() + a_plan.rootsLeft.size() + a_plan.dependentsLeft.size() + a_plan.movers.size() + a_plan.roots.size();
		for (const void* geometry : a_plan.moversLeft)
			RemoveMover(geometry);
		for (const void* node : a_plan.rootsLeft)
			RemoveRoot(node);
		for (const auto& [node, geometry] : a_plan.dependentsLeft)
			RemoveDependent(node, geometry);
		for (const auto& item : a_plan.movers)
			UpsertMover(item);
		for (const auto& root : a_plan.roots)
			UpsertRoot(root);
	}

	void FrameValues::Impl::KeyWrittenItems(const std::vector<Listed>& a_items)
	{
		++writtenJobs;
		for (const auto& entry : a_items) {
			const auto& item = *entry.item;
			if (entry.mover || !item.geometry || item.firstPerson || item.itemClass != Api::FrameValueItemClass::None || moverAt.contains(item.geometry.get()))
				continue;
			auto [it, added] = writtenItems.try_emplace(item.geometry.get());
			auto& kept = it->second;
			kept.listedAt = writtenJobs;
			if (!added)
				continue;
			kept.item = item;
			// The scene family keeps written and settling items too, so their other half comes from records after the first.
			keptChanged = true;
			// The nearest reference above the geometry names its owner (a key: compared, never followed).
			RE::FormID actorID = 0;
			ScenePublish::ChainFacts facts;
			if (ScenePublish::ChainFactsOf(item.geometry.get(), facts) != ScenePublish::ChainState::Unknown) {
				if (facts.ownerType == RE::FormType::ActorCharacter)
					kept.actor = facts.owner, actorID = facts.ownerID;
			} else
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::ChainFacts, item.geometry.get(),
					[&] { return Engine::LiveReads::Describe(item.geometry.get(), "written item's owner"); });
			if (kept.actor)
				WriterPublish::Index({ &kept.actor, 1 }, { item.geometry.get(), item.listedRoot.get(), item.layerSlot != kNoObjectSlot, true, actorID, item.skinPartition, item.boneRows });
		}
		if (writtenJobs % 16)
			return;
		for (auto it = writtenItems.begin(); it != writtenItems.end();) {
			auto& kept = it->second;
			if (writtenJobs - kept.listedAt <= kWrittenKeepJobs && !moverAt.contains(it->first)) {
				++it;
				continue;
			}
			// Each source removes its own target: a geometry that became a mover keeps the mover's.
			if (kept.actor)
				WriterPublish::Unindex({ &kept.actor, 1 }, kept.item.geometry.get());
			if (!moverAt.contains(it->first))
				Leave(kept.item);
			ReleaseItem(kept.item);
			it = writtenItems.erase(it);
			keptChanged = true;
		}
	}

	FrameValues::Impl::Claim FrameValues::Impl::ClaimOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, const void* a_geometry, std::uint64_t a_generation)
	{
		if (a_owners.size() <= a_at)
			a_owners.resize(std::size_t(a_at) + 1);
		auto& owner = a_owners[a_at];
		Claim claim;
		claim.own = owner.geometry == a_geometry && owner.generation == a_generation;
		claim.continued = claim.own && owner.continues;
		owner.geometry = a_geometry;
		owner.generation = a_generation;
		// A sample that fails clears it again (MarkSampled).
		owner.continues = true;
		return claim;
	}

	void FrameValues::Impl::ReleaseOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation)
	{
		if (a_owners.size() <= a_at)
			a_owners.resize(std::size_t(a_at) + 1);
		auto& owner = a_owners[a_at];
		owner.released = (std::max)(owner.released, a_generation);
		if (owner.generation <= owner.released) {
			owner.geometry = nullptr;
			owner.continues = false;
		}
	}

	void FrameValues::Impl::Leave(const Plan::Item& a_item)
	{
		const void* geometry = a_item.geometry.get();
		const auto end = [&](std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation) {
			if (a_at < a_owners.size() && a_owners[a_at].geometry == geometry && a_owners[a_at].generation == a_generation)
				a_owners[a_at].continues = false;
		};
		end(rowOwners, a_item.slot, a_item.slotGeneration);
		if (a_item.layerSlot != kNoObjectSlot)
			end(rowOwners, a_item.layerSlot, a_item.layerGeneration);
		if (a_item.boneRows)
			end(blockOwners, a_item.boneOffset, a_item.blockGeneration);
		// Other entries end by themselves once drawn still. A first-person member's never do (the drawn camera places it every render),
		// so they end with it.
		if (!a_item.firstPerson)
			return;
		sampledRetired.push_back({ a_item.slot, 1, false });
		if (a_item.layerSlot != kNoObjectSlot)
			sampledRetired.push_back({ a_item.layerSlot, 1, false });
		if (a_item.boneRows)
			sampledRetired.push_back({ a_item.boneOffset, a_item.boneRows, true });
	}

	void FrameValues::Impl::IndexWritten(const Plan::Item& a_item)
	{
		if (!a_item.geometry || a_item.firstPerson || a_item.itemClass != Api::FrameValueItemClass::None || a_item.slot == kNoObjectSlot ||
			Stale(rowOwners, a_item.slot, a_item.slotGeneration))
			return;
		auto [it, added] = writtenSlots.try_emplace(a_item.slot);
		auto& written = it->second;
		const bool sameOwner = !added && written.item.geometry.get() == a_item.geometry.get() && written.item.slotGeneration == a_item.slotGeneration;
		ReleaseItem(written.item);
		written.item = a_item;
		// The same owner keeps its keys: a geometry's chain changes only with a new owner.
		if (sameOwner)
			return;
		for (const void* key : written.keys)
			if (const auto at = writtenKeys.find(key); at != writtenKeys.end()) {
				EraseIndex(at->second, a_item.slot);
				if (at->second.empty())
					writtenKeys.erase(at);
			}
		(void)KeysOf(*a_item.geometry, written.keys);
		for (const void* key : written.keys)
			writtenKeys[key].push_back(a_item.slot);
	}

	void FrameValues::Impl::UnindexWritten(std::uint32_t a_slot, std::uint64_t a_released)
	{
		const auto it = writtenSlots.find(a_slot);
		if (it == writtenSlots.end() || (it->second.item.slotGeneration && it->second.item.slotGeneration > a_released))
			return;
		for (const void* key : it->second.keys)
			if (const auto at = writtenKeys.find(key); at != writtenKeys.end()) {
				EraseIndex(at->second, a_slot);
				if (at->second.empty())
					writtenKeys.erase(at);
			}
		ReleaseItem(it->second.item);
		writtenSlots.erase(it);
	}

	void FrameValues::Impl::ClearWrittenItems()
	{
		for (auto& [geometry, kept] : writtenItems)
			ReleaseItem(kept.item);
		writtenItems.clear();
	}

	void FrameValues::Impl::ClearKept()
	{
		WriterPublish::Clear();
		ClearWrittenItems();
		for (auto& mover : keptMovers) {
			if (mover.live)
				Leave(mover.item);
			ReleaseItem(mover.item);
		}
		for (auto& root : keptRoots) {
			ReleaseLater(root.root);
			for (auto& dependent : root.dependents)
				ReleaseItem(dependent);
		}
		keptMovers.clear();
		keptRoots.clear();
		freeMovers.clear();
		freeRoots.clear();
		moverAt.clear();
		rootAt.clear();
		liveMovers = liveRoots = 0;
		keyIndex.clear();
		slotRoots.clear();
		everyFrameMovers.clear();
		newMovers.clear();
		newRoots.clear();
	}

	void FrameValues::Impl::KeyMover(std::uint32_t a_mover)
	{
		auto& mover = keptMovers[a_mover];
		// Palette rows class items, such as camera-facing particles, are due every frame with no keys.
		if (mover.item.itemClass != Api::FrameValueItemClass::None) {
			mover.everyFrame = true;
			everyFrameMovers.push_back(a_mover);
			return;
		}
		if (mover.item.firstPerson)
			return;
		const auto actorID = KeysOf(*mover.item.geometry, mover.keys);
		for (const void* key : mover.keys)
			keyIndex[key].movers.push_back(a_mover);
		mover.keyed = true;
		WriterPublish::Index(mover.keys, { mover.item.geometry.get(), mover.item.listedRoot.get(), mover.item.layerSlot != kNoObjectSlot, true, actorID,
			mover.item.skinPartition, mover.item.boneRows });
	}

	void FrameValues::Impl::UnkeyMover(std::uint32_t a_mover)
	{
		auto& mover = keptMovers[a_mover];
		if (std::exchange(mover.everyFrame, false))
			EraseIndex(everyFrameMovers, a_mover);
		if (std::exchange(mover.keyed, false)) {
			for (const void* key : mover.keys)
				if (const auto it = keyIndex.find(key); it != keyIndex.end()) {
					EraseIndex(it->second.movers, a_mover);
					if (it->second.movers.empty() && it->second.roots.empty())
						keyIndex.erase(it);
				}
			WriterPublish::Unindex(mover.keys, mover.item.geometry.get());
		}
		mover.keys.clear();
	}

	void FrameValues::Impl::KeyRoot(std::uint32_t a_root)
	{
		auto& root = keptRoots[a_root];
		(void)KeysOf(*root.root, root.keys);
		for (const void* key : root.keys)
			keyIndex[key].roots.push_back(a_root);
		root.keyed = true;
	}

	void FrameValues::Impl::UnkeyRoot(std::uint32_t a_root)
	{
		auto& root = keptRoots[a_root];
		if (std::exchange(root.keyed, false))
			for (const void* key : root.keys)
				if (const auto it = keyIndex.find(key); it != keyIndex.end()) {
					EraseIndex(it->second.roots, a_root);
					if (it->second.movers.empty() && it->second.roots.empty())
						keyIndex.erase(it);
				}
		root.keys.clear();
	}

	void FrameValues::Impl::UpsertMover(const Plan::Item& a_item)
	{
		if (!a_item.geometry)
			return;
		std::uint32_t m;
		if (const auto it = moverAt.find(a_item.geometry.get()); it != moverAt.end()) {
			m = it->second;
			UnkeyMover(m);
			ReleaseItem(keptMovers[m].item);
		} else {
			if (!freeMovers.empty()) {
				m = freeMovers.back();
				freeMovers.pop_back();
			} else {
				m = static_cast<std::uint32_t>(keptMovers.size());
				keptMovers.emplace_back();
			}
			moverAt.emplace(a_item.geometry.get(), m);
			keptMovers[m].live = true;
			++liveMovers;
		}
		keptMovers[m].item = a_item;
		if (moverDue.size() < keptMovers.size())
			moverDue.resize(keptMovers.size(), 0);
		KeyMover(m);
		newMovers.push_back(m);
	}

	void FrameValues::Impl::RemoveMover(const void* a_geometry)
	{
		const auto it = moverAt.find(a_geometry);
		if (it == moverAt.end())
			return;
		const std::uint32_t m = it->second;
		moverAt.erase(it);
		UnkeyMover(m);
		auto& mover = keptMovers[m];
		Leave(mover.item);
		ReleaseItem(mover.item);
		mover.item = {};
		mover.live = false;
		freeMovers.push_back(m);
		--liveMovers;
	}

	void FrameValues::Impl::ListSlotRoot(const Plan::Item& a_item, std::uint32_t a_root)
	{
		for (const std::uint32_t slot : { a_item.slot, a_item.layerSlot })
			if (slot != kNoObjectSlot) {
				auto& rootsOf = slotRoots[slot];
				if (std::find(rootsOf.begin(), rootsOf.end(), a_root) == rootsOf.end())
					rootsOf.push_back(a_root);
			}
	}

	void FrameValues::Impl::UnlistSlotRoot(const Plan::Item& a_item, std::uint32_t a_root)
	{
		for (const std::uint32_t slot : { a_item.slot, a_item.layerSlot })
			if (const auto it = slot != kNoObjectSlot ? slotRoots.find(slot) : slotRoots.end(); it != slotRoots.end()) {
				EraseIndex(it->second, a_root);
				if (it->second.empty())
					slotRoots.erase(it);
			}
	}

	void FrameValues::Impl::UpsertRoot(const Plan::Root& a_root)
	{
		std::uint32_t r;
		if (const auto it = rootAt.find(a_root.root.get()); it != rootAt.end()) {
			r = it->second;
		} else {
			// The coordinator counts this defect. Leave the root and its dependents out.
			if (!a_root.root)
				return;
			if (!freeRoots.empty()) {
				r = freeRoots.back();
				freeRoots.pop_back();
			} else {
				r = static_cast<std::uint32_t>(keptRoots.size());
				keptRoots.emplace_back();
			}
			rootAt.emplace(a_root.root.get(), r);
			auto& root = keptRoots[r];
			root.root = a_root.root;
			root.live = true;
			++liveRoots;
			if (rootDue.size() < keptRoots.size())
				rootDue.resize(keptRoots.size(), 0);
			KeyRoot(r);
		}
		auto& root = keptRoots[r];
		for (const auto& dependent : a_root.dependents) {
			if (!dependent.geometry)
				continue;
			if (const auto at = root.dependentAt.find(dependent.geometry.get()); at != root.dependentAt.end()) {
				auto& kept = root.dependents[at->second];
				UnlistSlotRoot(kept, r);
				ReleaseItem(kept);
				kept = dependent;
			} else {
				root.dependentAt.emplace(dependent.geometry.get(), static_cast<std::uint32_t>(root.dependents.size()));
				root.dependents.push_back(dependent);
			}
			ListSlotRoot(dependent, r);
		}
		newRoots.push_back(r);
	}

	void FrameValues::Impl::RemoveDependent(const void* a_node, const void* a_geometry)
	{
		const auto it = rootAt.find(a_node);
		if (it == rootAt.end())
			return;
		const std::uint32_t r = it->second;
		auto& root = keptRoots[r];
		const auto at = root.dependentAt.find(a_geometry);
		if (at == root.dependentAt.end())
			return;
		const std::uint32_t index = at->second;
		root.dependentAt.erase(at);
		UnlistSlotRoot(root.dependents[index], r);
		ReleaseItem(root.dependents[index]);
		if (index + 1 != root.dependents.size()) {
			root.dependents[index] = std::move(root.dependents.back());
			root.dependentAt.insert_or_assign(root.dependents[index].geometry.get(), index);
		}
		root.dependents.pop_back();
		newRoots.push_back(r);
	}

	void FrameValues::Impl::RemoveRoot(const void* a_node)
	{
		const auto it = rootAt.find(a_node);
		if (it == rootAt.end())
			return;
		const std::uint32_t r = it->second;
		rootAt.erase(it);
		UnkeyRoot(r);
		auto& root = keptRoots[r];
		for (auto& dependent : root.dependents) {
			UnlistSlotRoot(dependent, r);
			ReleaseItem(dependent);
		}
		ReleaseLater(root.root);
		root = {};
		freeRoots.push_back(r);
		--liveRoots;
	}

	void FrameValues::Impl::HandKeptSet()
	{
		if (!std::exchange(keptChanged, false))
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.SceneKept");
		const auto start = std::chrono::steady_clock::now();
		auto kept = std::make_shared<ScenePublish::Kept>();
		kept->entries.reserve(liveMovers);
		static std::uint64_t version = 0;
		kept->version = ++version;
		const auto add = [&](const Plan::Item& a_item, const RE::NiPointer<RE::NiAVObject>& a_listedRoot) {
			if (!a_item.geometry || a_item.firstPerson)
				return;
			kept->entries.push_back({ a_item.geometry, a_listedRoot, a_item.layerSlot != kNoObjectSlot });
		};
		for (const auto& mover : keptMovers)
			if (mover.live)
				add(mover.item, mover.item.listedRoot);
		// A root's dependents take their sun entry from the root (Plan::Root).
		for (const auto& root : keptRoots)
			if (root.live)
				for (const auto& dependent : root.dependents)
					add(dependent, root.root);
		// Written and settling items that are not movers: listed in the last kWrittenKeepJobs jobs.
		for (const auto& [geometry, written] : writtenItems)
			add(written.item, written.item.listedRoot);
		kept->buildNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
		ScenePublish::Keep(std::move(kept));
	}

	void FrameValues::Impl::MarkMover(std::uint32_t a_mover)
	{
		if (a_mover >= keptMovers.size() || !keptMovers[a_mover].live)
			return;
		if (!std::exchange(moverDue[a_mover], 1))
			dueMovers.push_back(a_mover);
	}

	void FrameValues::Impl::MarkRoot(std::uint32_t a_root)
	{
		if (a_root >= keptRoots.size() || !keptRoots[a_root].live)
			return;
		if (!std::exchange(rootDue[a_root], 1))
			dueRoots.push_back(a_root);
	}

	bool FrameValues::Impl::OwnedByPlayer(const RE::NiAVObject* a_object) const
	{
		static const void* const player = RE::PlayerCharacter::GetSingleton();
		ScenePublish::ChainFacts facts;
		if (ScenePublish::ChainFactsOf(a_object, facts) != ScenePublish::ChainState::Unknown)
			return facts.owner == player;
		Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::ChainFacts, a_object, [&] { return Engine::LiveReads::Describe(a_object, "player ownership"); });
		return false;
	}

	void FrameValues::Impl::MarkDue(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Due");
		for (const auto m : dueMovers)
			moverDue[m] = 0;
		for (const auto r : dueRoots)
			rootDue[r] = 0;
		dueMovers.clear();
		dueRoots.clear();
		ApplyPlans(a_job);
		const auto markKey = [&](const void* a_key) {
			// A written item the key names is sampled again (a non-mover moved in place).
			if (const auto written = writtenKeys.find(a_key); written != writtenKeys.end())
				for (const auto slot : written->second)
					if (const auto at = writtenSlots.find(slot); at != writtenSlots.end() && !std::exchange(at->second.due, true))
						dueWritten.push_back(slot);
			const auto it = keyIndex.find(a_key);
			if (it == keyIndex.end())
				return;
			for (const auto m : it->second.movers)
				MarkMover(m);
			for (const auto r : it->second.roots)
				MarkRoot(r);
		};
		// This frame's keys. For each node Havok wrote, key both the reference above it and the node itself.
		drainedKeys.clear();
		const void* last = nullptr;
		moveKeys += FrameValueMoves::keys.Drain([&](const void* a_key) {
			if (a_key != std::exchange(last, a_key))
				drainedKeys.push_back(a_key);
		});
		// The nodes Havok or a controller wrote pushed themselves and their owner as keys, named in the hook.
		moveNodes += FrameValueMoves::nodePushes.exchange(0, std::memory_order_relaxed);
		for (const void* key : drainedKeys) {
			PoseWatch::OnMoveKey(key, PoseWatch::KeyStep::Drained);
			if (const auto it = keyIndex.find(key); it != keyIndex.end() && !it->second.movers.empty())
				PoseWatch::OnMoveKey(key, PoseWatch::KeyStep::Mapped);
		}
		// The job's records and table say what changed in them (below). The keys name writes that may have come after both: a row sampled
		// for one would take the old value, and nothing would make it due again.
		drainedKeys.clear();
		// The rows follow the records, which a step seals after the writers' keys were drained, so a record the job has not
		// seen makes its actor's movers due (and they settle as keyed movers do).
		if (const auto* actors = WriterPublish::ReadActors(a_job.sim.get()); actors && actors->actors && a_job.sim->version != actorsVersionSeen) {
			actorsVersionSeen = a_job.sim->version;
			if (actorSeqSeen.size() > 4 * actors->actors->size() + 64)
				actorSeqSeen.clear();
			actors->ForEach([&](const void* a_actor, const WriterPublish::ActorRecord& a_record) {
				if (auto& seen = actorSeqSeen[a_actor]; seen != a_record.seq) {
					seen = a_record.seq;
					markKey(a_actor);
					drainedKeys.push_back(a_actor);
				}
			});
		}
		// The same for other movers' records. A table made from the one the producer saw last lists what changed; after a missed
		// table every record's mover comes due once.
		if (const auto* objects = WriterPublish::ReadObjects(a_job.sim.get()); objects && objects->version != objectsVersionSeen) {
			const bool all = objects->after != objectsVersionSeen;
			std::uint64_t marked = 0;
			const auto mark = [&](const RE::BSGeometry* a_geometry) {
				markKey(a_geometry);
				++marked;
			};
			if (all)
				objects->ForEach(mark);
			else
				for (const auto* geometry : *objects->changed)
					mark(geometry);
			objectsVersionSeen = objects->version;
			WriterPublish::NoteObjectMarks(marked, all);
		}
		// The same for what the rows read of the scene. A table lists what changed since the one before it; after a missed one everything
		// comes due once. A geometry with an actor's or object's row is due by its record.
		ScenePublish::SinceSeen(
			a_job.scene->number, sceneSeen, *a_job.scene,
			[&](const ScenePublish::SceneTable& a_table) {
				for (const void* key : *a_table.changed)
					markKey(key);
				const auto* actors = WriterPublish::ReadActors(a_job.sim.get());
				const auto* objects = WriterPublish::ReadObjects(a_job.sim.get());
				for (const void* geometry : *a_table.placed) {
					const auto* published = actors ? actors->Find(static_cast<const RE::BSGeometry*>(geometry)) : nullptr;
					if (!(published && published->rows) && !(objects && objects->Find(static_cast<const RE::BSGeometry*>(geometry))))
						markKey(geometry);
				}
			},
			[&] {
				for (std::uint32_t m = 0; m < keptMovers.size(); ++m)
					MarkMover(m);
				for (std::uint32_t root = 0; root < keptRoots.size(); ++root)
					MarkRoot(root);
				for (auto& [slot, written] : writtenSlots)
					if (!std::exchange(written.due, true))
						dueWritten.push_back(slot);
			});
		// The ticket shows or hides the player's third-person body: every row under it changes, moved or not.
		static const FrameGlobals kNoGlobals;
		const auto& globals = a_job.globals ? *a_job.globals : kNoGlobals;
		const void* hidden = globals.thirdPersonHidden ? globals.thirdPersonRoot : nullptr;
		if (hidden != std::exchange(hiddenRoot, hidden))
			markKey(globals.thirdPersonOwner);
		// The last job's keys and the owed ones come due again so previous transforms and palettes settle. Between two main-only passes
		// of one lane step nothing but the player moved: the NPCs' engine state is what the last job read, so their re-samples would
		// read the same bytes (they were 2 of every 5 jobs' NPC samples in crowd-anim). Only the player's come due then.
		const bool npcsStill = a_job.mainOnly && a_job.npcGeneration == lastMainOnlyGeneration;
		lastMainOnlyGeneration = a_job.mainOnly ? a_job.npcGeneration : 0;
		const auto markSettling = [&](const void* a_key) {
			if (!npcsStill) {
				markKey(a_key);
				return;
			}
			const auto it = keyIndex.find(a_key);
			if (it == keyIndex.end())
				return;
			for (const auto m : it->second.movers) {
				if (m < keptMovers.size() && keptMovers[m].live && OwnedByPlayer(keptMovers[m].item.geometry.get()))
					MarkMover(m);
				else
					++npcSettlesSkipped;
			}
			for (const auto r : it->second.roots) {
				if (r < keptRoots.size() && keptRoots[r].live && OwnedByPlayer(keptRoots[r].root.get()))
					MarkRoot(r);
				else
					++npcSettlesSkipped;
			}
		};
		for (const void* key : lastKeys)
			markSettling(key);
		for (const void* key : owedKeys)
			markSettling(key);
		owedKeys.clear();
		std::swap(lastKeys, drainedKeys);
		for (const auto m : newMovers)
			MarkMover(m);
		for (const auto r : newRoots)
			MarkRoot(r);
		newMovers.clear();
		newRoots.clear();
		// RaceMenu may be replacing a skin partition. Every item holding a watched copy's source stays due until a capture records the copy
		// or the copy is freed, so the palette sample sees the new one.
		if (SkinPartitionWatch::Any()) {
			SkinPartitionWatch::Collect(watchedList);
			watchedPartitions.clear();
			watchedPartitions.insert(watchedList.begin(), watchedList.end());
			const auto watches = [&](const Plan::Item& a_item) { return a_item.skinPartition && watchedPartitions.contains(a_item.skinPartition); };
			for (std::uint32_t m = 0; m < keptMovers.size(); ++m)
				if (keptMovers[m].live && watches(keptMovers[m].item))
					MarkMover(m);
			for (std::uint32_t r = 0; r < keptRoots.size(); ++r)
				if (keptRoots[r].live && std::ranges::any_of(keptRoots[r].dependents, watches))
					MarkRoot(r);
		} else if (!watchedPartitions.empty()) {
			watchedPartitions.clear();
		}
		for (const auto m : everyFrameMovers)
			MarkMover(m);
	}

	void FrameValues::Impl::Sample(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Sample");
		const auto& work = *a_job.plan;
		std::optional<StallProbe::GroupPartScope> part(std::in_place, StallProbe::GroupPart::SampleBegin, t_partSnapshot);
		TracyCZoneN(sBegin, "CS.DCLF.FV.S.BeginBuild", true);
		BeginSampledBuild(rows);
		BeginSampledBuild(palettes);
		auto& out = rows.Mutable();
		if (out.size() < work.slots) {
			const std::size_t first = out.size();
			out.resize(work.slots, BindlessPlacement{});
			rows.MarkRange(first, work.slots - first);
		}
		// Two row sets per block, current and previous.
		auto& paletteOut = palettes.Mutable();
		if (const std::size_t paletteRows = 2ull * work.boneCapacity; paletteOut.size() < paletteRows) {
			const std::size_t first = paletteOut.size();
			paletteOut.resize(paletteRows, PaletteRow{});
			palettes.MarkRange(first, paletteRows - first);
		}
		if (rowPrevious.size() < out.size())
			rowPrevious.resize(out.size(), kKeepPrevious);
		if (rowClock.size() < out.size())
			rowClock.resize(out.size(), kNoClock);
		if (rowTurn.size() < out.size())
			rowTurn.resize(out.size());
		if (rowWrite.size() < out.size())
			rowWrite.resize(out.size());
		TracyCZoneEnd(sBegin);
		MarkDue(a_job);
		HandKeptSet();
		WriterPublish::BeginSample();
		part.emplace(StallProbe::GroupPart::SampleList, t_partSnapshot);
		TracyCZoneN(sList, "CS.DCLF.FV.S.ListItems", true);
		auto& items = sampleItems;
		items.clear();
		items.reserve(dueMovers.size() + (a_job.written.empty() ? 0 : a_job.written.back()->written.size()) + settling.size());
		const std::size_t blocks = paletteOut.size() / 2;
		if (listed.size() < out.size())
			listed.resize(out.size(), 0);
		if (blockListed.size() < blocks)
			blockListed.resize(blocks, 0);
		const std::size_t slots = out.size();
		for (const auto m : dueMovers)
			ListItem(keptMovers[m].item, false, true, slots, blocks, items);
		for (auto it = a_job.written.rbegin(); it != a_job.written.rend(); ++it)
			for (const auto& item : (*it)->written)
				ListItem(item, true, false, slots, blocks, items);
		// The plans' written items join the written index, oldest first so a slot holds its newest item.
		for (const auto* writtenPlan : a_job.written)
			for (const auto& item : writtenPlan->written)
				IndexWritten(item);
		// Written items a move key named: sampled again, and settled as written items are. A geometry that became a mover is sampled
		// as one.
		for (const auto slot : dueWritten)
			if (const auto it = writtenSlots.find(slot); it != writtenSlots.end()) {
				it->second.due = false;
				if (!moverAt.contains(it->second.item.geometry.get()))
					ListItem(it->second.item, true, false, slots, blocks, items);
			}
		dueWritten.clear();
		// Carried settling items go last because a slot listed above is newer. They may hold the last engine references.
		auto carried = std::move(settling);
		settling.clear();
		struct HandOver
		{
			std::vector<Plan::Item>& items;
			~HandOver()
			{
				for (auto& item : items) {
					EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.geometry)));
					EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.listedRoot)));
				}
			}
		} handOver{ carried };
		for (const auto& item : carried)
			ListItem(item, true, false, slots, blocks, items);
		KeyWrittenItems(items);
		TracyCZoneValue(sList, items.size());
		TracyCZoneEnd(sList);
		if (t_partSnapshot) {
			const auto palettesListed = std::ranges::count_if(items, [](const Listed& a_listed) { return a_listed.palette; });
			part->Values(static_cast<std::uint32_t>(items.size()), static_cast<std::uint32_t>(palettesListed));
		}
		part.emplace(StallProbe::GroupPart::SampleRootViews, t_partSnapshot);
		TracyCZoneN(sRoots0, "CS.DCLF.FV.S.MarkRootsAndRootView", true);
		MarkSampledRoots();
		const auto* simStep = a_job.sim.get();
		const SampleOut sampleOut{ out, paletteOut, rowPrevious, rowClock, rowTurn, rowWrite, Snapshot::FrameCamera::Owned(), hiddenRoot, WriterPublish::ReadActors(simStep),
			WriterPublish::ReadObjects(simStep), *a_job.scene, &watchedPartitions };
		std::uint64_t rootViewMarked = 0, rootViewPaletteMarked = 0;
		ApplyRootViewSamples(a_job, sampleOut, rootViewMarked, rootViewPaletteMarked);
		auto& changed = sampleChanged;
		for (auto& chunk : changed)
			chunk.Clear();
		SampleBounds(items, sampleBounds);
		changed.resize(sampleBounds.size() - 1);
		TracyCZoneEnd(sRoots0);
		part.reset();
		TracyCZoneN(sItems, "CS.DCLF.FV.S.SampleItems", true);
		SampleItems(a_job, items, sampleOut, changed);
		TracyCZoneEnd(sItems);
		if (WriterPublish::Observing()) {
			DCLF_ZONE_NAMED(sObserve, "CS.DCLF.FV.S.WriterObserve", true);
			for (const auto& entry : items) {
				const auto& item = *entry.item;
				if (item.geometry && !item.firstPerson && item.itemClass == Api::FrameValueItemClass::None)
					WriterPublish::ObserveDue({ item.geometry.get(), item.listedRoot.get(), item.layerSlot != kNoObjectSlot }, entry.mover);
			}
			WriterPublish::ObserveIdle();
		}
		part.emplace(StallProbe::GroupPart::SampleRoots, t_partSnapshot);
		part->Values(static_cast<std::uint32_t>(dueRoots.size()));
		TracyCZoneN(sRoots, "CS.DCLF.FV.S.SampleRoots", true);
		TracyCZoneValue(sRoots, dueRoots.size());
		// Roots write their dependents' sun entries and fade nodes after the items.
		std::vector<std::vector<std::uint32_t>> rootChanged(dueRoots.size());
		SampleRoots(sampleOut, rootChanged);
		TracyCZoneEnd(sRoots);
		part.emplace(StallProbe::GroupPart::SampleMark, t_partSnapshot);
		TracyCZoneN(sMarked, "CS.DCLF.FV.S.MarkSampled", true);
		std::uint64_t marked = 0, paletteMarked = 0;
		MarkSampled(changed, rootChanged, marked, paletteMarked);
		// The held copies went to staging. The chunks' scratch does not keep them alive until the next job.
		for (auto& chunk : changed)
			chunk.held.clear();
		sampled += static_cast<std::uint64_t>(items.size() + a_job.rootViewSamples.size());
		rowsChanged += marked + rootViewMarked;
		paletteRowsChanged += paletteMarked + rootViewPaletteMarked;
		movers += liveMovers;
		moversDue += dueMovers.size();
		roots += liveRoots;
		rootsDue += dueRoots.size();
		for (const auto slot : listedSlots)
			listed[slot] = 0;
		for (const auto block : listedBlocks)
			blockListed[block] = 0;
		listedSlots.clear();
		listedBlocks.clear();
		TracyCZoneEnd(sMarked);
		part.emplace(StallProbe::GroupPart::SampleShading, t_partSnapshot);
		part->Values(static_cast<std::uint32_t>(a_job.shadingItems.size()));
		SampleShadingRows(a_job, a_job.shadingSlots);
		part.emplace(StallProbe::GroupPart::SampleRegistered, t_partSnapshot);
		DCLF_ZONE_NAMED(sRegistered, "CS.DCLF.FV.S.Registered", true);
		ForEachRegistered(a_job, Pools::GameSide, [](const Extensions::FrameRowSetEntry& a_entry, Api::FrameRowSetProducer& a_producer) {
			a_entry.sample(a_producer);
		});
	}

	void FrameValues::Impl::TrackSphere(std::uint64_t a_seq, std::uint32_t a_slot, const BindlessPlacement& a_row)
	{
		// Only slots a ticket wrote can have moved their bound.
		if (lastSphere.size() <= a_slot) {
			lastSphere.resize(std::size_t(a_slot) + 1, std::array<float, 4>{});
			sphereSeq.resize(std::size_t(a_slot) + 1, 0);
		}
		auto& last = lastSphere[a_slot];
		if (std::memcmp(last.data(), a_row.bound, sizeof(a_row.bound)) != 0) {
			std::memcpy(last.data(), a_row.bound, sizeof(a_row.bound));
			sphereSeq[a_slot] = a_seq;
		}
	}

	void FrameValues::Impl::PostSnapshotSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		if (streamSpheresWanted.exchange(false, std::memory_order_acq_rel)) {
			DCLF_ZONE("CS.DCLF.FrameValues.StreamingSpheres");
			auto table = std::make_unique<Direct::SnapshotSpheres>();
			table->seq = a_job.seq;
			table->sphere.resize(a_out.size());
			for (std::size_t i = 0; i < a_out.size(); ++i)
				std::memcpy(table->sphere[i].data(), a_out[i].bound, sizeof(a_out[i].bound));
			if (MeshDetail::Enabled()) {
				table->world.resize(a_out.size());
				for (std::size_t i = 0; i < a_out.size(); ++i)
					std::memcpy(table->world[i].data(), a_out[i].world, sizeof(a_out[i].world));
			}
			table->owner.resize(a_out.size(), nullptr);
			for (std::size_t i = 0; i < std::min(rowOwners.size(), a_out.size()); ++i)
				table->owner[i] = rowOwners[i].geometry;
			streamSpheresSlot.Post(std::move(table));
		}
		if (!spheresWanted.exchange(false, std::memory_order_acq_rel))
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.SnapshotSpheres");
		auto table = std::make_unique<Direct::SnapshotSpheres>();
		const std::size_t slots = a_out.size();
		table->seq = a_job.seq;
		table->sphere.resize(slots);
		for (std::size_t i = 0; i < slots; ++i)
			std::memcpy(table->sphere[i].data(), a_out[i].bound, sizeof(a_out[i].bound));
		table->owner.resize(slots, nullptr);
		for (std::size_t i = 0; i < std::min(rowOwners.size(), slots); ++i)
			table->owner[i] = rowOwners[i].geometry;
		// Moving slots take the live column every frame.
		table->moving.assign(slots, 0);
		for (std::size_t i = 0; i < std::min(slots, sphereSeq.size()); ++i)
			table->moving[i] = sphereSeq[i] && sphereSeq[i] + 2 > a_job.seq ? 1 : 0;
		const auto mark = [&](std::uint32_t a_slot) {
			if (a_slot < slots)
				table->moving[a_slot] = 1;
		};
		for (const auto& mover : keptMovers)
			if (mover.live) {
				mark(mover.item.slot);
				mark(mover.item.layerSlot);
			}
		for (const auto& item : settling)
			mark(item.slot);
		// Under a billboard the bound follows the camera.
		for (const auto& [slot, entry] : turnedRows)
			mark(slot);
		spheresSlot.Post(std::move(table));
	}

	void FrameValues::Impl::StoreForwardRows(const Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		const auto* set = a_job.viewBatches.get();
		auto* target = a_job.forwardRows;
		if (!set || !target)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.ForwardRows");
		if (target->size() < a_out.size())
			target->resize(a_out.size());
		const BindlessPlacement* source = a_out.data();
		const std::size_t sourceRows = a_out.size();
		Direct::ForwardSortRow* sortRows = target->data();
		for (const Direct::ViewType type : { Direct::ViewType::Forward, Direct::ViewType::Refraction })
			for (const auto& batch : set->List(type)) {
				const auto* objects = batch.object;
				for (std::uint32_t lane = 0; lane < batch.count; ++lane)
					if (const std::uint32_t object = objects[lane]; object < sourceRows)
						sortRows[object] = Direct::ForwardSortRowOf(source[object]);
			}
		forwardRowsTarget = target;
		forwardRowsSeq = a_job.seq;
	}

	void FrameValues::Impl::MeasureDrawnBodies(std::uint64_t a_seq, const std::vector<PaletteRow>& a_palettes) const
	{
		// A skinned geometry's placement row does not follow its actor; its palette does. The body's position is the mean of its bones'
		// skin translations (each bone's three rows hold the translation in w), from the block's current half. Its heading is the yaw
		// of the bones' summed model-forward column (column 1), drawn and in the block's newest blend sample.
		constexpr auto kRows = static_cast<std::size_t>(StallProbe::WatchedRow::kCount);
		std::array<RE::NiPoint3, kRows> at{};
		std::array<float, kRows> heading{}, newestHeading{};
		std::array<bool, kRows> have{};
		const auto headingOf = [](const float* a_rows, std::uint32_t a_count) {
			double x = 0.0, y = 0.0;
			for (std::uint32_t b = 0; b + 3 <= a_count; b += 3) {
				x += a_rows[(b + 0) * 4 + 1];
				y += a_rows[(b + 1) * 4 + 1];
			}
			return static_cast<float>(std::atan2(x, y));
		};
		for (std::size_t k = 0; k < kRows; ++k) {
			const auto [offset, blockRows] = StallProbe::WatchedBlock(static_cast<StallProbe::WatchedRow>(k));
			const auto current = PaletteRowsOf(offset, blockRows).current;
			if (blockRows < 3 || std::size_t(current) + blockRows > a_palettes.size())
				continue;
			double sum[3]{};
			for (std::uint32_t b = 0; b + 3 <= blockRows; b += 3)
				for (std::uint32_t r = 0; r < 3; ++r)
					sum[r] += a_palettes[current + b + r].v[3];
			const double bones = blockRows / 3;
			at[k] = { static_cast<float>(sum[0] / bones), static_cast<float>(sum[1] / bones), static_cast<float>(sum[2] / bones) };
			static_assert(sizeof(PaletteRow) == 4 * sizeof(float));
			heading[k] = headingOf(a_palettes[current].v, blockRows);
			newestHeading[k] = heading[k];
			if (const auto it = blockBlends.find(offset); it != blockBlends.end() && it->second.count && it->second.width == blockRows * 4)
				newestHeading[k] = headingOf(it->second.Sample(it->second.count - 1), blockRows);
			have[k] = true;
		}
		StallProbe::OnDrawnRows(a_seq, at, heading, newestHeading, have);
	}

	void FrameValues::Impl::StoreLiveSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		const auto* set = a_job.viewBatches.get();
		if (!set)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.LiveSpheres");
		const std::size_t parity = Direct::LiveParity(a_job.seq);
		// The set starts both live columns from the snapshot. A mover's sphere is unknown there, so it is written every frame.
		for (const auto& ref : set->moverLanes) {
			const auto& batch = set->lists[ref.view][ref.batch];
			const std::uint32_t object = batch.object[ref.lane];
			if (object >= a_out.size())
				continue;
			const auto& bound = a_out[object].bound;
			const auto& live = batch.liveSpheres[parity];
			live.cx[ref.lane] = bound[0];
			live.cy[ref.lane] = bound[1];
			live.cz[ref.lane] = bound[2];
			live.r[ref.lane] = bound[3];
		}
		Direct::NoteLiveSpheres(*set, a_job.seq);
	}

	void FrameValues::RequestSnapshotSpheres()
	{
		impl->spheresWanted.store(true, std::memory_order_release);
	}

	std::unique_ptr<Direct::SnapshotSpheres> FrameValues::TakeSnapshotSpheres()
	{
		return impl->spheresSlot.Take();
	}

	void FrameValues::RequestStreamingSpheres()
	{
		impl->streamSpheresWanted.store(true, std::memory_order_release);
	}

	std::unique_ptr<Direct::SnapshotSpheres> FrameValues::TakeStreamingSpheres()
	{
		return impl->streamSpheresSlot.Take();
	}

	// First-person items are sampled by the render thread, except palette rows class items.
	void FrameValues::Impl::ListItem(const Plan::Item& a_item, bool a_settles, bool a_mover, std::size_t a_rows, std::size_t a_blocks, std::vector<Listed>& a_items)
	{
		if (a_item.boneRows && a_item.geometry && PoseWatch::On()) {
			PoseWatch::OnItem(a_item.geometry.get(), a_mover ? PoseWatch::ItemStep::DueMover : PoseWatch::ItemStep::Written);
			if (a_item.slot < a_rows && listed[a_item.slot])
				PoseWatch::OnItem(a_item.geometry.get(), PoseWatch::ItemStep::SlotTaken);
		}
		if ((a_item.firstPerson && a_item.itemClass == Api::FrameValueItemClass::None) || a_item.slot >= a_rows || !a_item.geometry || listed[a_item.slot])
			return;
		// An item of an older plan, or a carried settling item, may name a slot or palette block a later plan released. Its owner left,
		// and the rows may be another object's now: a recycled block can start anywhere inside the old one.
		const bool layer = a_item.layerSlot != kNoObjectSlot && a_item.layerSlot < a_rows;
		if (Stale(rowOwners, a_item.slot, a_item.slotGeneration) || (layer && Stale(rowOwners, a_item.layerSlot, a_item.layerGeneration)) ||
			(a_item.boneRows && Stale(blockOwners, a_item.boneOffset, a_item.blockGeneration)))
			return;
		// A kept mover's skin is sampled as the newest plan keys it: a written or settling item of it with another key is older.
		if (a_settles && a_item.boneRows && a_item.itemClass == Api::FrameValueItemClass::None)
			if (const auto owner = moverAt.find(a_item.geometry.get()); owner != moverAt.end() && Plan::Key::Of(keptMovers[owner->second].item) != Plan::Key::Of(a_item))
				return;
		listed[a_item.slot] = 1;
		listedSlots.push_back(a_item.slot);
		auto row = ClaimOwner(rowOwners, a_item.slot, a_item.geometry.get(), a_item.slotGeneration);
		if (layer) {
			const auto layerRow = ClaimOwner(rowOwners, a_item.layerSlot, a_item.geometry.get(), a_item.layerGeneration);
			row.own = row.own && layerRow.own;
			row.continued = row.continued && layerRow.continued;
		}
		const bool palette = a_item.boneRows && std::size_t(a_item.boneOffset) + a_item.boneRows <= a_blocks && !blockListed[a_item.boneOffset];
		Claim block;
		if (palette) {
			blockListed[a_item.boneOffset] = 1;
			listedBlocks.push_back(a_item.boneOffset);
			block = ClaimOwner(blockOwners, a_item.boneOffset, a_item.geometry.get(), a_item.blockGeneration);
		}
		if (!palette && a_item.boneRows)
			PoseWatch::OnItem(a_item.geometry.get(), PoseWatch::ItemStep::NoPalette);
		a_items.push_back({ &a_item, palette, a_settles, a_mover, row.continued, block.continued, row.own, block.own });
	}

	// A root writes its dependents' sun entry and fade node after their rows, so resample it when any was sampled.
	void FrameValues::Impl::MarkSampledRoots()
	{
		for (const auto slot : listedSlots)
			if (const auto it = slotRoots.find(slot); it != slotRoots.end())
				for (const auto r : it->second)
					MarkRoot(r);
	}

	void FrameValues::Impl::ApplyRootViewSamples(const Job& a_job, const SampleOut& a_out, std::uint64_t& a_marked, std::uint64_t& a_paletteMarked)
	{
		auto& out = a_out.out;
		auto& paletteOut = a_out.paletteOut;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> paletteRuns;
		Changed unsampledChange;
		for (const auto& sample : a_job.rootViewSamples) {
			if (sample.slot >= out.size())
				continue;
			// As ListItem: a sample taken before a plan released its slot or block is stale.
			const bool hasLayer = sample.layerSlot != kNoObjectSlot && sample.layerSlot < out.size();
			if (Stale(rowOwners, sample.slot, sample.slotGeneration) || (hasLayer && Stale(rowOwners, sample.layerSlot, sample.layerGeneration)) ||
				(sample.boneRows && Stale(blockOwners, sample.boneOffset, sample.blockGeneration)))
				continue;
			BindlessPlacement row = sample.row, layer = sample.layer;
			auto claim = ClaimOwner(rowOwners, sample.slot, sample.geometry, sample.slotGeneration);
			if (hasLayer) {
				const auto layerClaim = ClaimOwner(rowOwners, sample.layerSlot, sample.geometry, sample.layerGeneration);
				claim.own = claim.own && layerClaim.own;
				claim.continued = claim.continued && layerClaim.continued;
			}
			// A new owner's first sample has no motion: its previous transform is its current one.
			if (!claim.continued) {
				std::memcpy(row.previousWorld, row.world, sizeof(row.world));
				std::memcpy(layer.previousWorld, layer.world, sizeof(layer.world));
			}
			// As SampleListed: natively the drawn rows take the previous transform from what the last render drew.
			const bool drawnPrevious = a_out.native && claim.continued && !(GeometryPort::kMainPassRenderFlags & 0x10);
			const auto mode = drawnPrevious ? kDrawnPrevious : kSampledPrevious;
			// The first-person skeleton steps with the main passes and blends in the first-person camera's space.
			constexpr std::uint8_t clock = kMainClock | kFirstPersonRow;
			const RowTurn turn(sample.turn, sample.boneOffset, sample.boneRows), layerTurn(sample.turn, 0, 0);
			// A new owner's row is staged even when equal, so the drawn rows start it anew.
			if (!claim.own || std::memcmp(&out[sample.slot], &row, sizeof(row)) != 0 || a_out.rowTurn[sample.slot] != turn) {
				a_out.rowTurn[sample.slot] = turn;
				out[sample.slot] = row;
				a_out.rowPrevious[sample.slot] = mode;
				a_out.rowClock[sample.slot] = clock;
				rows.Mark(sample.slot);
				++a_marked;
			}
			if (hasLayer && (!claim.own || std::memcmp(&out[sample.layerSlot], &layer, sizeof(layer)) != 0 || a_out.rowTurn[sample.layerSlot] != layerTurn)) {
				a_out.rowTurn[sample.layerSlot] = layerTurn;
				out[sample.layerSlot] = layer;
				a_out.rowPrevious[sample.layerSlot] = mode;
				a_out.rowClock[sample.layerSlot] = clock;
				rows.Mark(sample.layerSlot);
				++a_marked;
			}
			if (!sample.boneRows)
				continue;
			const auto at = PaletteRowsOf(sample.boneOffset, sample.boneRows);
			if (std::size_t(at.previous) + sample.boneRows > paletteOut.size() || std::size_t(at.current) + sample.boneRows > paletteOut.size())
				continue;
			const auto block = ClaimOwner(blockOwners, sample.boneOffset, sample.geometry, sample.blockGeneration);
			paletteRuns.clear();
			bool written = false;
			if (sample.current.size() != sample.boneRows || sample.previous.size() != sample.boneRows) {
				// The live sample failed: as SamplePalette's.
				Plan::Item item;
				item.boneOffset = sample.boneOffset;
				item.boneRows = sample.boneRows;
				unsampledChange.Clear();
				written = UnsampledPalette(item, block.own, a_out, unsampledChange);
				blockOwners[sample.boneOffset].continues = false;
				sampledBlocks.insert(sampledBlocks.end(), unsampledChange.blocks.begin(), unsampledChange.blocks.end());
			} else {
				// A new owner's first palette has no motion either.
				const auto* previous = block.continued ? sample.previous.data() : sample.current.data();
				written = WritePalette(a_out, sample.boneOffset, sample.boneRows, block.own, block.continued, clock, sample.current.data(), previous, sampledBlocks, paletteRuns);
			}
			if (written) {
				palettes.MarkRange(at.current, 2 * sample.boneRows);
				a_paletteMarked += 2 * sample.boneRows;
			}
		}
	}

	bool FrameValues::Impl::WritePalette(const SampleOut& a_out, std::uint32_t a_offset, std::uint32_t a_rows, bool a_own, bool a_continued, std::uint8_t a_clock,
		const void* a_current, const void* a_previous, std::vector<StagedBlock>& a_blocks, std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs)
	{
		auto& paletteOut = a_out.paletteOut;
		const auto at = PaletteRowsOf(a_offset, a_rows);
		const std::size_t bytes = std::size_t(a_rows) * sizeof(PaletteRow);
		const bool previousChanges = std::memcmp(&paletteOut[at.previous], a_previous, bytes) != 0;
		const bool currentChanges = std::memcmp(&paletteOut[at.current], a_current, bytes) != 0;
		if (a_own && !previousChanges && !currentChanges)
			return false;
		// The previous rows first: they may be read from the current ones.
		if (previousChanges)
			std::memcpy(&paletteOut[at.previous], a_previous, bytes);
		if (currentChanges)
			std::memcpy(&paletteOut[at.current], a_current, bytes);
		// Natively the drawn rows take a continued block's previous half from what the last render drew.
		a_blocks.push_back({ a_offset, a_rows, a_out.native && a_continued, a_clock });
		a_runs.emplace_back(at.current, 2 * a_rows);
		return true;
	}

	void FrameValues::Impl::SampleItems(const Job& a_job, const std::vector<Listed>& a_items, const SampleOut& a_out, std::vector<Changed>& a_changed)
	{
		auto& executor = ::RenderGraph::Frame::SharedExecutor();
		// A class's beginRun belongs to the producer alone, so run it before the parallel loop.
		PaletteRuns paletteRuns;
		BeginPaletteRuns(a_job, a_items, paletteRuns);
		// The stall probe's parts: the loop's wall time against its chunks' summed time and CPU.
		const auto partId = t_partSnapshot;
		const auto loopThread = ::GetCurrentThreadId();
		const auto loopBegin = partId ? StallProbe::ClockNs() : 0;
		std::atomic<std::int64_t> chunkNs{ 0 }, chunkCycles{ 0 };
		std::atomic<std::uint32_t> helperChunks{ 0 };
		if (partId) {
			g_paletteUpdateNs.store(0, std::memory_order_relaxed);
			g_paletteWriteNs.store(0, std::memory_order_relaxed);
			g_paletteRows.store(0, std::memory_order_relaxed);
			g_paletteParts.store(true, std::memory_order_relaxed);
		}
		executor.ParallelFor("CS.DCLF.FrameValues.Items", a_changed.size(), 1, [&](std::size_t a_begin, std::size_t a_end) {
			const auto begin = partId ? StallProbe::ClockNs() : 0;
			const auto cycles = partId ? StallProbe::ThreadCycles() : 0;
			for (std::size_t c = a_begin; c < a_end; ++c) {
				DCLF_ZONE("CS.DCLF.FrameValues.Items");
				SampleChunk(a_job, a_items, paletteRuns, sampleBounds[c], sampleBounds[c + 1], a_out, a_changed[c]);
			}
			if (partId) {
				chunkNs.fetch_add(StallProbe::ClockNs() - begin, std::memory_order_relaxed);
				chunkCycles.fetch_add(StallProbe::ThreadCycles() - cycles, std::memory_order_relaxed);
				if (::GetCurrentThreadId() != loopThread)
					helperChunks.fetch_add(1, std::memory_order_relaxed);
			}
		});
		if (partId) {
			const auto chunks = static_cast<std::uint32_t>(a_changed.size());
			StallProbe::OnGroupPart(StallProbe::GroupPart::SampleItems, loopBegin, StallProbe::ClockNs(), partId, chunks, helperChunks.load());
			StallProbe::OnGroupPart(StallProbe::GroupPart::SampleItemsWork, 0, chunkNs.load(), partId, chunks, 0, nullptr, chunkCycles.load());
			g_paletteParts.store(false, std::memory_order_relaxed);
			StallProbe::OnGroupPart(StallProbe::GroupPart::SamplePalettes, g_paletteUpdateNs.load(), g_paletteUpdateNs.load() + g_paletteWriteNs.load(), partId,
				static_cast<std::uint32_t>(g_paletteRows.load()), static_cast<std::uint32_t>(g_paletteWriteNs.load() / 1000));
		}
		for (std::size_t c = 0; c < paletteRuns.size(); ++c)
			if (paletteRuns[c].entry)
				paletteRuns[c].entry->contribution.endRun({ a_job.paletteInputs[c], paletteRuns[c].items });
	}

	// Split by cost, not count, so the frame's particle systems spread over the pool instead of filling one or two chunks.
	void FrameValues::Impl::SampleBounds(const std::vector<Listed>& a_items, std::vector<std::size_t>& a_bounds)
	{
		a_bounds.clear();
		a_bounds.push_back(0);
		std::size_t cost = 0;
		for (std::size_t i = 0; i < a_items.size(); ++i) {
			const auto& listed = a_items[i];
			const bool classRows = listed.palette && listed.item->itemClass != Api::FrameValueItemClass::None;
			cost += 1 + (classRows ? listed.item->boneRows / kSampleRowsPerUnit : 0);
			if (cost >= kSampleChunkCost || i + 1 - a_bounds.back() == kSampleGrain) {
				a_bounds.push_back(i + 1);
				cost = 0;
			}
		}
		if (a_bounds.back() != a_items.size())
			a_bounds.push_back(a_items.size());
	}

	void FrameValues::Impl::BeginPaletteRuns(const Job& a_job, const std::vector<Listed>& a_items, PaletteRuns& a_runs)
	{
		std::array<std::size_t, Api::kPaletteRowsClasses> counts{};
		for (std::size_t c = 0; c < a_runs.size(); ++c)
			a_runs[c].entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1));
		const auto classOf = [&](const Listed& a_listed) -> std::size_t {
			const auto c = static_cast<std::size_t>(a_listed.item->itemClass);
			return a_listed.palette && c != 0 && c <= a_runs.size() && a_runs[c - 1].entry ? c : 0;
		};
		for (const auto& listed : a_items)
			if (const auto c = classOf(listed))
				++counts[c - 1];
		for (std::size_t c = 0; c < a_runs.size(); ++c)
			a_runs[c].items.reserve(counts[c]);
		for (std::uint32_t i = 0; i < a_items.size(); ++i)
			if (const auto c = classOf(a_items[i]))
				a_runs[c - 1].items.push_back({ a_items[i].item->geometry.get(), nullptr, i });
		for (std::size_t c = 0; c < a_runs.size(); ++c)
			if (a_runs[c].entry)
				a_runs[c].entry->contribution.beginRun({ a_job.paletteInputs[c], a_runs[c].items });
	}

	// Class items are deferred and written per class once, then finished in place so the chunk's lists keep the run's order.
	void FrameValues::Impl::SampleChunk(const Job& a_job, const std::vector<Listed>& a_items, const PaletteRuns& a_runs, std::size_t a_begin, std::size_t a_end,
		const SampleOut& a_out, Changed& a_mine)
	{
		ItemScratch scratch;
		for (std::size_t c = 0; c < a_runs.size(); ++c) {
			const auto& items = a_runs[c].items;
			const auto first = std::lower_bound(items.begin(), items.end(), a_begin,
				[](const Api::PaletteRowsItem& a_item, std::size_t a_listed) { return a_item.listed < a_listed; });
			scratch.cursors[c] = static_cast<std::size_t>(first - items.begin());
		}
		for (std::size_t i = a_begin; i < a_end; ++i)
			SampleListed(a_items[i], a_runs, a_out, a_mine, scratch);
		if (!scratch.deferred)
			return;
		WriteDeferred(a_job, a_runs, *scratch.deferred);
		FinishDeferred(a_out, a_mine, *scratch.deferred);
	}

	void FrameValues::Impl::SampleListed(const Listed& a_listed, const PaletteRuns& a_runs, const SampleOut& a_out, Changed& a_mine, ItemScratch& a_scratch)
	{
		auto& out = a_out.out;
		auto& row = a_scratch.row;
		auto& layer = a_scratch.layer;
		const auto& [itemPointer, palette, settles, mover, continued, paletteContinued, own, paletteOwn] = a_listed;
		const auto& item = *itemPointer;
		const auto paletteClass = static_cast<std::uint32_t>(item.itemClass);
		const bool deferred = palette && paletteClass != 0 && paletteClass <= a_runs.size() && a_runs[paletteClass - 1].entry;
		const Api::PaletteRowsItem* classItem = deferred ? &a_runs[paletteClass - 1].items[a_scratch.cursors[paletteClass - 1]++] : nullptr;
		// A first-person class item reads no engine memory and never settles.
		const bool firstPerson = item.firstPerson;
		bool changes = false;
		// The transform half is a sample's, not the slot's last or a class's.
		bool sampled = false;
		PlacementRows::Turn turn;
		// An actor's transform half and palette come from the simulation publication's record.
		const WriterPublish::ActorRecord* record = nullptr;
		const WriterPublish::ActorGeometry* published = a_out.actors && !firstPerson && paletteClass == 0 ? a_out.actors->Find(item.geometry.get(), &record) : nullptr;
		// A surface-only geometry (a skin slot keyed before FrameValues listed it) has no row in the record yet.
		if (published && !published->rows)
			published = nullptr;
		// Another mover's transform half comes from its object record.
		const WriterPublish::ObjectRecord* object = !published && a_out.objects && !firstPerson && paletteClass == 0 ? a_out.objects->Find(item.geometry.get()) : nullptr;
		// The transform half of a row no actor or object record carries.
		const ScenePublish::Placement* placement = nullptr;
		bool placementMoving = false;
		// The row's other half. Without one the row keeps its last (a new owner's row takes neutral values).
		ScenePublish::OtherHalf scene;
		if (!firstPerson && !ComposeRow(a_out.scene, item, item.listedRoot.get(), mover ? ScenePublish::ReadKind::Mover : ScenePublish::ReadKind::Written,
								mover ? "mover's other half" : "written item's other half", scene)) {
			const bool lastLayer = own && item.layerSlot != kNoObjectSlot && item.layerSlot < out.size();
			KeptOtherHalf(own ? &out[item.slot] : nullptr, lastLayer ? &out[item.layerSlot] : nullptr, scene);
		}
		if (firstPerson)
			row = out[item.slot];
		else {
			if (published) {
				ItemFromRecords(item, published->transform, scene, row, layer);
				turn = published->turn;
				sampled = true;
				// The presentation measurement's watched bodies: the player's and the watched NPC's palette block.
				if (published->paletteRows && item.boneRows && StallProbe::On())
					StallProbe::OnActorPalette(record->formID, item.geometry.get(), item.boneOffset, item.boneRows);
			} else if (object) {
				ItemFromRecords(item, object->transform, scene, row, layer);
				turn = object->turn;
				sampled = true;
				WriterPublish::NoteObjectRead();
			} else if (classItem)
				ItemFromLast(item, own ? &out[item.slot] : nullptr, scene, row, layer);
			else {
				// The transform half from the table's placement, taken in the write hooks. With none, the row keeps its owner's
				// last transform (a new owner's stays empty and draws nothing) and its next good sample starts anew. A placement the world
				// update has not written yet (Pending) is not a miss; with none at all the miss is counted.
				const auto state = a_out.scene.PlacementOf(item.geometry.get(), placement);
				if (placement) {
					ItemFromRecords(item, placement->transform, scene, row, layer);
					turn = placement->turn;
					sampled = true;
					// The write this row was sampled from last: the engine's next update copied its world to its previous world.
					auto& last = a_out.rowWrite[item.slot];
					if (!own)
						last = {};
					const bool rests = last.Rests(placement->write);
					placementMoving = placement->moving && !rests;
					if (rests) {
						std::memcpy(row.previousWorld, row.world, sizeof(row.world));
						std::memcpy(layer.previousWorld, layer.world, sizeof(layer.world));
					}
				} else {
					ItemFromLast(item, own ? &out[item.slot] : nullptr, scene, row, layer);
					if (own)
						turn = a_out.rowTurn[item.slot].turn;
					a_mine.unsampledSlots.push_back(item.slot);
					if (state == ScenePublish::ChainState::Unknown)
						Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Placement, item.geometry.get(),
							[&] { return Engine::LiveReads::Describe(item.geometry.get(), mover ? "mover's placement" : "written item's placement"); });
				}
			}
			if (a_out.hiddenRoot && Under(*item.geometry, a_out.hiddenRoot))
				row.bound[3] = layer.bound[3] = kHiddenBoundRadius;
			// A new owner's first sample has no motion: its previous transform is its current one, not the engine's previous (the origin
			// for fresh 3D) nor the slot's last owner's.
			if (!continued && sampled) {
				std::memcpy(row.previousWorld, row.world, sizeof(row.world));
				std::memcpy(layer.previousWorld, layer.world, sizeof(layer.world));
			}
		}
		// Native: the drawn rows take the previous transform the last render drew for the object, not the engine's previous update, so a
		// repeated snapshot draws without motion and a render after skipped updates moves from what was really drawn. LOD keeps its current
		// transform. The sampled row keeps the engine's, so settling works as in guest.
		// A class item's row is placed by its class, with no previous transform, so it has neither flag to read.
		const bool lodPrevious = published ? published->drawnIsWorld :
		                         object    ? object->drawnIsWorld :
		                         placement ? placement->drawnIsWorld :
		                                     false;
		const bool drawnPrevious = sampled && continued && a_out.native && !lodPrevious && !(GeometryPort::kMainPassRenderFlags & 0x10);
		const auto mode = drawnPrevious ? kDrawnPrevious : kSampledPrevious;
		// The record's clock times the row for the presentation blend. A row with no actor or object record has none and draws its newest value.
		const std::uint8_t clock = published && record ? ActorClockOf(*record) : object ? RowClockOf(object->clock) : kNoClock;
		const bool moving = published ? published->moving :
		                    object    ? object->moving :
		                    placement ? placementMoving :
		                                false;
		if (settles && !firstPerson && moving)
			a_mine.settling.push_back(&item);
		const RowTurn slotTurn(turn, item.boneOffset, item.boneRows), layerTurn(turn, 0, 0);
		// A particle snapshot's data is never read here. Its row waits for its class's write.
		Deferred* waiting = classItem ? &Defer(a_listed, paletteClass - 1, *classItem, a_scratch) : nullptr;
		if (waiting) {
			waiting->row = row;
			waiting->slotsAt = a_mine.slots.size();
		} else if (!own || std::memcmp(&out[item.slot], &row, sizeof(row)) != 0 || (!firstPerson && a_out.rowTurn[item.slot] != slotTurn)) {
			// A new owner's row is staged even when equal, so the drawn rows start it anew.
			out[item.slot] = row;
			a_out.rowPrevious[item.slot] = mode;
			a_out.rowClock[item.slot] = firstPerson ? kNoClock : clock;
			if (!firstPerson)
				a_out.rowTurn[item.slot] = slotTurn;
			a_mine.slots.push_back(item.slot);
			changes = true;
		}
		if (!firstPerson && item.layerSlot != kNoObjectSlot && item.layerSlot < out.size() && (!own || std::memcmp(&out[item.layerSlot], &layer, sizeof(layer)) != 0 || a_out.rowTurn[item.layerSlot] != layerTurn)) {
			out[item.layerSlot] = layer;
			a_out.rowPrevious[item.layerSlot] = mode;
			a_out.rowClock[item.layerSlot] = clock;
			a_out.rowTurn[item.layerSlot] = layerTurn;
			a_mine.slots.push_back(item.layerSlot);
			changes = true;
		}
		if (waiting) {
			waiting->layerChanged = changes;
			waiting->paletteRunsAt = a_mine.paletteRuns.size();
			waiting->owedAt = a_mine.owed.size();
			return;
		}
		if (published)
			WriterPublish::NoteActorRead(palette, palette && published->paletteRows == item.boneRows);
		if (palette && SamplePalette(item, paletteContinued, paletteOwn, a_out, a_mine, published, record))
			changes = true;
		// Keep sampling a mover until a sample changes nothing, so its previous world and palette settle after motion stops.
		if (mover && changes)
			a_mine.owed.push_back(item.geometry.get());
	}

	FrameValues::Impl::Deferred& FrameValues::Impl::Defer(const Listed& a_listed, std::uint32_t a_class, const Api::PaletteRowsItem& a_classItem, ItemScratch& a_scratch)
	{
		if (!a_scratch.deferred) {
			// About 20 KB, reused per thread since a chunk runs on one thread. Every field is written before it is read.
			static thread_local std::unique_ptr<DeferredChunk> threadChunk;
			if (!threadChunk)
				threadChunk = std::make_unique<DeferredChunk>();
			threadChunk->count = threadChunk->rowCount = 0;
			a_scratch.deferred = threadChunk.get();
		}
		auto& chunk = *a_scratch.deferred;
		auto& deferred = chunk.items[chunk.count++];
		deferred.listed = &a_listed;
		deferred.paletteClass = a_class;
		deferred.state = a_classItem.state;
		deferred.paletteAt = chunk.rowCount;
		chunk.rowCount += a_listed.item->boneRows;
		return deferred;
	}

	void FrameValues::Impl::WriteDeferred(const Job& a_job, const PaletteRuns& a_runs, DeferredChunk& a_deferred)
	{
		auto& chunk = a_deferred;
		chunk.rows.assign(chunk.rowCount, PaletteRow{});
		// Natively the render half owns the camera, so a class that expands per render does it there, with the drawn camera.
		const bool native = Snapshot::FrameCamera::Owned();
		std::uint32_t next = 0;
		for (std::uint32_t c = 0; c < a_runs.size(); ++c) {
			const std::uint32_t first = next;
			const bool renderExpands = native && a_runs[c].entry && a_runs[c].entry->contribution.expand;
			for (std::uint32_t k = 0; k < chunk.count; ++k) {
				auto& deferred = chunk.items[k];
				if (deferred.paletteClass != c)
					continue;
				const auto& item = *deferred.listed->item;
				deferred.write = next;
				deferred.renderExpands = renderExpands;
				chunk.writes[next++] = { deferred.state, item.firstPerson, item.boneRows, chunk.rows[deferred.paletteAt].v };
			}
			if (next != first)
				a_runs[c].entry->contribution.sampleChunk(
					{ a_job.paletteInputs[c], std::span(chunk.writes).subspan(first, next - first), firstPersonPalette, renderExpands });
		}
	}

	// Reverse order, so inserting at a later place leaves earlier places unchanged.
	void FrameValues::Impl::FinishDeferred(const SampleOut& a_out, Changed& a_mine, DeferredChunk& a_deferred)
	{
		auto& out = a_out.out;
		auto& paletteOut = a_out.paletteOut;
		for (std::uint32_t k = a_deferred.count; k-- > 0;) {
			auto& deferred = a_deferred.items[k];
			auto& write = a_deferred.writes[deferred.write];
			const auto& item = *deferred.listed->item;
			auto& row = deferred.row;
			if (write.placed) {
				std::memcpy(row.world, write.world, sizeof(row.world));
				std::memcpy(row.previousWorld, write.world, sizeof(row.previousWorld));
				std::memcpy(row.bound, write.bound, sizeof(row.bound));
			}
			bool changes = deferred.layerChanged;
			if (std::memcmp(&out[item.slot], &row, sizeof(row)) != 0) {
				out[item.slot] = row;
				a_out.rowPrevious[item.slot] = kSampledPrevious;
				a_out.rowClock[item.slot] = kNoClock;
				a_out.rowTurn[item.slot] = {};
				a_mine.slots.insert(a_mine.slots.begin() + static_cast<std::ptrdiff_t>(deferred.slotsAt), item.slot);
				changes = true;
			}
			// A block whose write handed a copy is expanded by every render's upload, and its sampled rows are left as they were. A write
			// that could have and did not drops the block's earlier copy, and its rows are staged even when the sampled ones match them:
			// the drawn rows hold the last expansion, not the sampled rows.
			if (deferred.renderExpands) {
				const bool held = write.held != nullptr;
				a_mine.held.push_back({ item.boneOffset, item.boneRows, static_cast<std::uint8_t>(deferred.paletteClass), item.firstPerson, std::move(write.held) });
				if (held) {
					if (deferred.listed->mover && changes)
						a_mine.owed.insert(a_mine.owed.begin() + static_cast<std::ptrdiff_t>(deferred.owedAt), item.geometry.get());
					continue;
				}
			}
			// A class's block has no previous rows.
			const auto at = PaletteRowsOf(item.boneOffset, item.boneRows);
			const std::size_t bytes = std::size_t(item.boneRows) * sizeof(PaletteRow);
			if (deferred.renderExpands || std::memcmp(&paletteOut[at.current], write.palette, bytes) != 0) {
				std::memcpy(&paletteOut[at.current], write.palette, bytes);
				a_mine.paletteRuns.emplace(a_mine.paletteRuns.begin() + static_cast<std::ptrdiff_t>(deferred.paletteRunsAt), at.current, item.boneRows);
				changes = true;
			}
			if (deferred.listed->mover && changes)
				a_mine.owed.insert(a_mine.owed.begin() + static_cast<std::ptrdiff_t>(deferred.owedAt), item.geometry.get());
		}
	}

	bool FrameValues::Impl::UnsampledPalette(const Plan::Item& a_item, bool a_own, const SampleOut& a_out, Changed& a_mine)
	{
		a_mine.unsampledBlocks.push_back(a_item.boneOffset);
		if (a_own)
			return false;
		thread_local std::vector<PaletteRow> t_zeros;
		if (t_zeros.size() < a_item.boneRows)
			t_zeros.resize(a_item.boneRows, PaletteRow{});
		return WritePalette(a_out, a_item.boneOffset, a_item.boneRows, a_own, false, kNoClock, t_zeros.data(), t_zeros.data(), a_mine.blocks, a_mine.paletteRuns);
	}

	bool FrameValues::Impl::SamplePalette(const Plan::Item& a_item, bool a_continued, bool a_own, const SampleOut& a_out, Changed& a_mine,
		const WriterPublish::ActorGeometry* a_published, const WriterPublish::ActorRecord* a_record)
	{
		const auto& item = a_item;
		// RaceMenu may have stored a new partition. The main thread reads the skin (SkinPartitionWatch::CheckHolders); this job only names it.
		if (item.skinPartition && a_out.watched && a_out.watched->contains(item.skinPartition))
			SkinPartitionWatch::NoteHolder(item.geometry.get(), item.skinPartition);
		// The frame after motion stops, the update copies current to previous. That change keeps the skin due once more so motion vectors settle.
		auto& geometry = *item.geometry;
		const float* current = nullptr;
		const float* previous = nullptr;
		const bool parts = g_paletteParts.load(std::memory_order_relaxed);
		const auto begin = parts ? StallProbe::ClockNs() : 0;
		// The block's last written current, which the engine's update would copy to previous: a continued block's current half.
		const auto at = PaletteRowsOf(item.boneOffset, item.boneRows);
		const bool lastKnown = a_continued && std::size_t(at.current) + item.boneRows <= a_out.paletteOut.size();
		const float* lastCurrent = lastKnown ? a_out.paletteOut[at.current].v : nullptr;
		// An actor's palette steps on its record's clock; a placement's has none.
		std::uint8_t clock = kNoClock;
		const ScenePublish::Placement* placement = nullptr;
		// The actor's record publishes no palette for a skin whose bones it could not read (one from an earlier 3D, or one with an unbound
		// bone). The block then keeps its owner's last rows, or a new owner's draws
		// nothing.
		if (a_published && a_published->bonesStale)
			return UnsampledPalette(item, a_own, a_out, a_mine);
		// A skin its publish saw replaced outside the engine's writers (its capture is asked for) still takes the record's palette when the
		// row count fits the block. Holding the last rows instead froze the skin in place while the body moved, for as long as the plan
		// held the older skin. Counted.
		if (a_published && a_published->skinUnplanned && a_record && a_published->paletteRows == item.boneRows)
			++a_mine.unplannedSkins;
		if (a_published && a_record && a_published->paletteRows == item.boneRows) {
			clock = ActorClockOf(*a_record);
			// The record's palette is current, and previous is what the engine's update would have kept: the block's last
			// current (once a frame, as the sampling job runs once a frame), or the current itself for a new block.
			current = a_record->palette[a_published->paletteAt].data();
			previous = lastCurrent ? lastCurrent : current;
		} else if (const auto placedState = a_out.scene.PlacementOf(&geometry, placement);
			placement && placement->palette && placement->palette->size() == item.boneRows) {
			// A skin no actor record carries: its palette from the placement its writers took, previous as for an actor's.
			current = placement->palette->front().data();
			previous = lastCurrent ? lastCurrent : current;
		} else {
			// The skin was replaced by one with another bone count, and the plan still draws the old one, whose bones may be freed: the block
			// waits for the new skin's plan as a stale one does. A plan that doesn't follow the capture its publish asked for is a miss.
			constexpr std::uint32_t kSkinPlanPublishes = 64;
			if (a_published && a_published->skinUnplanned && a_published->skinUnplanned <= kSkinPlanPublishes) {
				++a_mine.waitingSkins;
				return UnsampledPalette(item, a_own, a_out, a_mine);
			}
			// Out of the world (it draws nothing), or placed before the world update wrote its bones: no palette yet.
			if (placedState == ScenePublish::ChainState::OutOfWorld || placedState == ScenePublish::ChainState::Pending)
				return UnsampledPalette(item, a_own, a_out, a_mine);
			// No record: the miss is counted.
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Palette, &geometry, [&] {
				return fmt::format("{} rows, actor record {} ({} rows), placement {}: {}", item.boneRows, a_record != nullptr, a_published ? a_published->paletteRows : 0u,
					placement && placement->palette ? placement->palette->size() : 0u, Engine::LiveReads::Describe(&geometry, "skin"));
			});
			return UnsampledPalette(item, a_own, a_out, a_mine);
		}
		// A new owner's first palette has no motion: its previous half is its current one.
		if (!a_continued)
			previous = current;
		const auto updated = parts ? StallProbe::ClockNs() : 0;
		++a_mine.skins;
		PoseWatch::OnPaletteSampled(geometry, current, item.boneRows);
		PoseWatch::OnItem(&geometry, PoseWatch::ItemStep::Sampled);
		const bool written = WritePalette(a_out, item.boneOffset, item.boneRows, a_own, a_continued, clock, current, previous, a_mine.blocks, a_mine.paletteRuns);
		if (parts) {
			g_paletteUpdateNs.fetch_add(updated - begin, std::memory_order_relaxed);
			g_paletteWriteNs.fetch_add(StallProbe::ClockNs() - updated, std::memory_order_relaxed);
			g_paletteRows.fetch_add(item.boneRows, std::memory_order_relaxed);
		}
		return written;
	}
	void FrameValues::Impl::SampleRoots(const SampleOut& a_out, std::vector<std::vector<std::uint32_t>>& a_rootChanged)
	{
		auto& out = a_out.out;
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.Roots", dueRoots.size(), 16, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.FrameValues.Roots");
			for (std::size_t r = a_begin; r < a_end; ++r) {
				const auto& root = keptRoots[dueRoots[r]];
				for (const auto& dependent : root.dependents) {
					// A dependent whose slot a plan released is stale: the slot may be another object's now.
					if (dependent.firstPerson || dependent.slot >= out.size() || !dependent.geometry || Stale(rowOwners, dependent.slot, dependent.slotGeneration) ||
						(dependent.layerSlot != kNoObjectSlot && Stale(rowOwners, dependent.layerSlot, dependent.layerGeneration)))
						continue;
					// The sun entry and fade nodes come from the table. Without them the dependent's rows keep their values.
					ScenePublish::OtherHalf scene;
					if (!ComposeRow(a_out.scene, dependent, root.root.get(), ScenePublish::ReadKind::Root, "root dependent's other half", scene))
						continue;
					const auto write = [&](std::uint32_t a_slot, const float* a_fade) {
						auto& row = out[a_slot];
						if (std::memcmp(row.sunEntry, scene.half, sizeof(row.sunEntry)) == 0 && std::memcmp(row.lodFadeNode, a_fade, sizeof(row.lodFadeNode)) == 0)
							return;
						std::memcpy(row.sunEntry, scene.half, sizeof(row.sunEntry));
						std::memcpy(row.lodFadeNode, a_fade, sizeof(row.lodFadeNode));
						a_rootChanged[r].push_back(a_slot);
					};
					write(dependent.slot, scene.half + 4);
					if (dependent.layerSlot != kNoObjectSlot && dependent.layerSlot < out.size())
						write(dependent.layerSlot, scene.layerFade);
				}
			}
		});
	}

	void FrameValues::Impl::MarkSampled(const std::vector<Changed>& a_changed, const std::vector<std::vector<std::uint32_t>>& a_rootChanged, std::uint64_t& a_marked,
		std::uint64_t& a_paletteMarked)
	{
		for (const auto& chunk : a_changed) {
			for (const auto* item : chunk.settling)
				settling.push_back(*item);
			owedKeys.insert(owedKeys.end(), chunk.owed.begin(), chunk.owed.end());
		}
		settled += settling.size();
		for (const auto& chunk : a_changed) {
			for (const auto slot : chunk.slots)
				rows.Mark(slot);
			a_marked += chunk.slots.size();
			for (const auto& [first, count] : chunk.paletteRuns) {
				palettes.MarkRange(first, count);
				a_paletteMarked += count;
			}
			skins += chunk.skins;
			unplannedSkins += chunk.unplannedSkins;
			waitingSkins += chunk.waitingSkins;
			sampledBlocks.insert(sampledBlocks.end(), chunk.blocks.begin(), chunk.blocks.end());
			sampledHeld.insert(sampledHeld.end(), chunk.held.begin(), chunk.held.end());
			for (const auto slot : chunk.unsampledSlots)
				if (slot < rowOwners.size())
					rowOwners[slot].continues = false;
			for (const auto offset : chunk.unsampledBlocks)
				if (offset < blockOwners.size())
					blockOwners[offset].continues = false;
		}
		for (std::size_t r = 0; r < dueRoots.size(); ++r) {
			for (const auto slot : a_rootChanged[r])
				rows.Mark(slot);
			a_marked += a_rootChanged[r].size();
			if (!a_rootChanged[r].empty())
				owedKeys.push_back(keptRoots[dueRoots[r]].root.get());
		}
	}

	namespace
	{
		struct ShadingFieldRange
		{
			std::size_t offset = 0, bytes = 0;
		};
		constexpr std::array<ShadingFieldRange, Extensions::kShadingRowFields> kShadingFieldRanges{ {
			{ offsetof(BindlessShading, skinPerGeometry), sizeof(BindlessShading::skinPerGeometry) },
			{ offsetof(BindlessShading, landscapeSeams), sizeof(BindlessShading::landscapeSeams) },
			{ offsetof(BindlessShading, skinMaterial), sizeof(BindlessShading::skinMaterial) },
			{ offsetof(BindlessShading, waterMaterial), sizeof(BindlessShading::waterMaterial) },
		} };

		/** @brief a_field's registration, or null. */
		const Extensions::ShadingFieldEntry* FieldEntryOf(Api::ShadingRowField a_field)
		{
			for (const auto& entry : Extensions::ShadingFields())
				if (entry.contribution.field == a_field)
					return &entry;
			return nullptr;
		}
		static_assert(sizeof(BindlessShading::skinPerGeometry) <= sizeof(ShadingFieldValue::value));
	}

	void FrameValues::Impl::SampleShadingRows(const Job& a_job, std::size_t a_slots)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Shading");
		BeginSampledBuild(shading);
		auto& out = shading.Mutable();
		if (out.size() < a_slots) {
			const std::size_t first = out.size();
			out.resize(a_slots, BindlessShading{});
			shading.MarkRange(first, a_slots - first);
		}
		// Each slot once, by its newest item, since the slot may have been reused.
		auto& items = shadingItemsScratch;
		items.clear();
		items.reserve(a_job.shadingItems.size());
		if (shadingListed.size() < out.size())
			shadingListed.resize(out.size(), 0);
		for (auto it = a_job.shadingItems.rbegin(); it != a_job.shadingItems.rend(); ++it)
			if (it->slot < out.size() && it->property && !std::exchange(shadingListed[it->slot], 1))
				items.push_back(&*it);
		for (const auto* item : items)
			shadingListed[item->slot] = 0;
		constexpr std::size_t kGrain = 128;
		std::vector<std::vector<std::uint32_t>> changed((items.size() + kGrain - 1) / kGrain);
		const auto& scene = *a_job.scene;
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.Shading", items.size(), kGrain, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.FrameValues.Shading");
			FrameGlobals::Scope scope(a_job.globals);
			auto& mine = changed[a_begin / kGrain];
			for (std::size_t i = a_begin; i < a_end; ++i) {
				const auto& item = *items[i];
				BindlessShading row = out[item.slot];
				const auto& property = *item.property.get();
				// The row from the inputs the property's write hooks recorded. With none, the row keeps its last values and the
				// miss is counted.
				LightingShadingInputs inputs;
				const auto state = scene.ShadingOf(&property, item.geometry.get(), inputs);
				// Out of the world it draws nothing: the row keeps its values.
				if (state == ScenePublish::ChainState::OutOfWorld)
					continue;
				if (state != ScenePublish::ChainState::Known) {
					Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Shading, &property,
						[&] { return Engine::LiveReads::Describe(item.geometry.get(), "shading item's geometry"); });
					continue;
				}
				if (const std::uint8_t port = Extensions::PortOfRtti(property.GetRTTI()))
					Extensions::SamplePortShading(port, property, item.pass, item.member, row, &inputs);
				else {
					// A shading contribution's derive reads the copy of the fade node the main thread took (CaptureDeriveNodes).
					const auto* fadeNode = item.fadeNodeCopy ? reinterpret_cast<const RE::BSFadeNode*>(item.fadeNodeCopy->data()) : nullptr;  // lifetime-ok: a CS-owned copy
					SampleShadingFrom(inputs, property, fadeNode, item.pass, item.member, row);
				}
				// The shading fields come only from the captures below, not from SampleShading.
				if (std::memcmp(&row, &out[item.slot], sizeof(row)) != 0) {
					out[item.slot] = row;
					mine.push_back(item.slot);
				}
			}
		});
		std::uint64_t marked = 0, wetMarked = 0;
		for (const auto& slots : changed) {
			for (const auto slot : slots)
				shading.Mark(slot);
			marked += slots.size();
		}
		for (const auto& [slot, field, value, resources] : pendingFieldValues) {
			if (slot >= out.size())
				continue;
			// The owners follow the drawn rows: they apply with the ticket's staged rows.
			sampledFieldOwners.emplace_back(std::uint64_t(slot) * Extensions::kShadingRowFields + static_cast<std::size_t>(field), resources);
			const auto& range = kShadingFieldRanges[static_cast<std::size_t>(field)];
			auto* fieldBytes = reinterpret_cast<std::byte*>(&out[slot]) + range.offset;
			if (std::memcmp(fieldBytes, value.data(), range.bytes) == 0)
				continue;
			// A value naming a pool row keeps the bytes it replaces until a version holds the row. A newer value keeps the oldest.
			if (const auto* entry = FieldEntryOf(field); entry && entry->contribution.rowsOf) {
				auto [held, made] = heldFields.try_emplace(std::uint64_t(slot) * Extensions::kShadingRowFields + static_cast<std::size_t>(field));
				if (made)
					std::memcpy(held->second.previous.data(), fieldBytes, range.bytes);
				held->second.pool = entry->contribution.rowsOf.index;
				held->second.row = std::bit_cast<std::uint32_t>(value[entry->contribution.rowWord]);
			}
			std::memcpy(fieldBytes, value.data(), range.bytes);
			shading.Mark(slot);
			++wetMarked;
		}
		pendingFieldValues.clear();
		shadingSampled += items.size();
		shadingChanged += marked;
		wetnessChanged += wetMarked;
	}

	// Catch the leased backing up with the journal's runs since its content. No frame reads it before the one that leased it,
	// and that frame waits for this producer's signal.
	namespace
	{
		/** @brief Replaces the bytes of a_ranges that a_overrides cover. Both sorted; the overrides disjoint. */
		void SpliceOverrides(std::vector<org::StreamingUploadRange>& a_ranges, std::span<const org::StreamingUploadRange> a_overrides,
			std::vector<org::StreamingUploadRange>& a_spliced)
		{
			a_spliced.clear();
			for (const auto& range : a_ranges) {
				std::size_t at = range.dstOffset;
				const std::size_t end = range.dstOffset + range.size;
				const auto piece = [&](std::size_t a_from, std::size_t a_to) {
					if (a_from < a_to)
						a_spliced.push_back({ static_cast<const std::byte*>(range.data) + (a_from - range.dstOffset), a_to - a_from, a_from });
				};
				auto it = std::ranges::upper_bound(a_overrides, at, std::less{}, [](const org::StreamingUploadRange& a_range) { return a_range.dstOffset + a_range.size; });
				for (; it != a_overrides.end() && it->dstOffset < end; ++it) {
					piece(at, std::min(end, it->dstOffset));
					at = std::max(at, it->dstOffset + it->size);
				}
				piece(at, end);
			}
			a_spliced.insert(a_spliced.end(), a_overrides.begin(), a_overrides.end());
			a_ranges.swap(a_spliced);
		}
	}

	std::optional<std::uint64_t> FrameValues::Impl::HeldEpoch(const Job& a_job, std::size_t a_buffer) const
	{
		const auto& held = confirmed[a_buffer];
		if (!held.valid || !a_job.targets[a_buffer].serial || held.serial != a_job.targets[a_buffer].serial)
			return std::nullopt;
		return held.epoch;
	}

	void FrameValues::Impl::GatherPool(const Job& a_job, std::size_t a_pool, std::uint64_t a_contentEpoch, const void* a_view, Api::FrameRowSetProducer::EmitRowsFn a_emit)
	{
		const std::size_t b = kFrameValueBuffers + a_pool;
		const auto& target = a_job.targets[b];
		if (!target.ref || !target.units || !a_job.header)
			return;
		// A version the confirmed upload did not fill is written whole. The emit stops at the version's rows; the rest wait for a bigger one.
		const std::uint64_t from = sendWhole ? 0 : HeldEpoch(a_job, b).value_or(0);
		auto& ranges = gatherRanges;
		ranges.clear();
		auto put = [&](const void* a_data, std::size_t a_bytes, std::size_t a_offset) { ranges.push_back({ a_data, a_bytes, a_offset }); };
		using Put = decltype(put);
		const Api::FrameRowSetProducer::RowSink sink{ &put, [](void* a_owner, const void* a_data, std::size_t a_bytes, std::size_t a_offset) {
															(*static_cast<Put*>(a_owner))(a_data, a_bytes, a_offset);
														} };
		const Api::FrameRowSetProducer::SendTarget sendTarget{ target.address, target.units };
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.Emit");
			a_emit(a_view, from, sendTarget, sink);
		}
		auto& pool = registered[a_pool].sent;
		for (const auto& range : ranges) {
			scatterPieces.push_back({ static_cast<std::uint32_t>(b), range.data, range.size, range.dstOffset });
			pool.bytes += range.size;
			bytes += range.size;
		}
		pool.runs += ranges.size();
		runs += ranges.size();
		pending[b] = { target.serial, a_contentEpoch, false };
		gathered |= std::uint64_t(1) << b;
	}

	// Emitted from the rows themselves. No producer writes them until the scatter's staging holds them.
	template <class T>
	void FrameValues::Impl::Gather(const Job& a_job, FrameValueBuffer a_buffer, const KeptWholeArray<T>& a_rows, std::span<const org::StreamingUploadRange> a_overrides)
	{
		const auto b = static_cast<std::size_t>(a_buffer);
		const auto& target = a_job.targets[b];
		if (!target.ref || !target.units || !a_job.header)
			return;
		// A version the confirmed upload did not fill, a new one after a growth or shrink, is written whole.
		const auto& held = confirmed[b];
		const std::uint64_t from = !sendWhole && held.valid && held.serial == target.serial ? held.epoch : 0;
		if (a_rows.Size() > target.units)
			rowsPastVersion += a_rows.Size() - target.units;
		auto& ranges = gatherRanges;
		ranges.clear();
		a_rows.Emit(from, [&](const void* a_data, std::size_t a_bytes, std::size_t a_offset) { ranges.push_back({ a_data, a_bytes, a_offset }); },
			static_cast<std::size_t>(target.units));
		if (!a_overrides.empty())
			SpliceOverrides(ranges, a_overrides, splicedRanges);
		auto& pool = builtInSent[b % kBuiltInPools];
		for (const auto& range : ranges) {
			scatterPieces.push_back({ static_cast<std::uint32_t>(b), range.data, range.size, range.dstOffset });
			pool.bytes += range.size;
			bytes += range.size;
		}
		pool.runs += ranges.size();
		runs += ranges.size();
		pending[b] = { target.serial, a_rows.ContentEpoch(), false };
		gathered |= std::uint64_t(1) << b;
	}

	std::array<std::optional<std::uint64_t>, FrameValues::kBuiltInPools> FrameValues::Impl::DrawnFloors(const Job& a_job, bool a_lateCounted) const
	{
		const auto holds = [&](FrameValueBuffer a_buffer) -> std::optional<std::uint64_t> {
			const auto b = static_cast<std::size_t>(a_buffer);
			const auto& held = confirmed[b];
			if (!held.valid || !a_job.targets[b].serial || held.serial != a_job.targets[b].serial)
				return std::nullopt;  // written whole next, so it needs no history
			return held.epoch;
		};
		const auto lower = [](std::optional<std::uint64_t> a_a, std::optional<std::uint64_t> a_b) {
			return a_a && a_b ? std::optional(std::min(*a_a, *a_b)) : (a_a ? a_a : a_b);
		};
		std::array<std::optional<std::uint64_t>, kBuiltInPools> floors;
		floors[kPlacements] = holds(FrameValueBuffer::Placements);
		floors[kPalettes] = holds(FrameValueBuffer::Palettes);
		floors[kShading] = holds(FrameValueBuffer::Shading);
		if (a_lateCounted) {
			floors[kPlacements] = lower(floors[kPlacements], holds(FrameValueBuffer::PlacementsLate));
			floors[kPalettes] = lower(floors[kPalettes], holds(FrameValueBuffer::PalettesLate));
		}
		return floors;
	}

	FrameValues::Impl::ScatterBound FrameValues::Impl::FullBound(const FrameValueTargets& a_targets)
	{
		using namespace FrameValuesScatter;
		// No send passes its version's rows and a version's pieces do not overlap, so the scattered versions' bytes hold any upload's
		// rows. A piece takes a table entry for each kChunkBytes it spans and pads to 16 bytes. The spare entries, 4096 and one for
		// every 4 KB of rows, hold a delta's runs with room and a whole send's at least twice over; a delta with more runs goes whole.
		ScatterBound bound;
		std::uint64_t versionBytes = 0;
		for (std::size_t b = 0; b < a_targets.size(); ++b) {
			const auto& target = a_targets[b];
			if (!target.ref || !target.units || !Scattered(b))
				continue;
			const std::uint64_t bytes = (target.bytes + 15) & ~std::uint64_t(15);
			versionBytes += bytes;
			bound.entries += (bytes + kChunkBytes - 1) / kChunkBytes;
		}
		bound.entries += 4096 + versionBytes / 4096;
		bound.dataBytes = versionBytes + bound.entries * 16;
		return bound;
	}

	FrameValuesScatter::Layout FrameValues::Impl::LayoutAt(std::uint64_t a_at, std::uint64_t a_entries, std::uint64_t a_dataBytes)
	{
		FrameValuesScatter::Layout layout;
		layout.tableAt = static_cast<std::uint32_t>((a_at + 15) & ~std::uint64_t(15));
		layout.tableEntries = static_cast<std::uint32_t>(a_entries);
		layout.dataAt = layout.tableAt + a_entries * sizeof(FrameValuesScatter::Chunk);
		layout.dataBytes = a_dataBytes;
		return layout;
	}

	void FrameValues::Impl::ReserveStaging(Job& a_job)
	{
		using namespace FrameValuesScatter;
		namespace Retirement = ::RenderGraph::Frame::Retirement;
		const auto full = FullBound(a_job.targets);
		// An overflow region comes back from the upload it was lent to once that upload is done. When it wrote there, its frame's scatter,
		// submitted by now, reads it until the GPU passes this point.
		OverflowSlot* free = nullptr;
		const std::uint64_t completed = Retirement::Clock()->Completed();
		for (auto& slot : overflowSlots) {
			if (slot.lentTo && done.load(std::memory_order_acquire) >= slot.lentTo) {
				if (slot.usedBy.load(std::memory_order_acquire) == slot.lentTo)
					slot.busyUntil = Retirement::SubmittedPoint();
				slot.lentTo = 0;
			}
			if (!free && !slot.lentTo && completed >= slot.busyUntil)
				free = &slot;
		}
		const bool lend = free != nullptr;
		if (lend) {
			// Made again with half again the bound when the set outgrew it, or when it is over three times the bound. A free one is not
			// read any more. It is in host memory: it holds the bound, about the scattered versions' size, and only a load's whole
			// writes or a burst use it.
			auto& slot = *free;
			const bool outgrown = slot.layout.tableEntries < full.entries || slot.layout.dataBytes < full.dataBytes;
			const bool oversized = slot.layout.Bytes() > 3 * LayoutAt(0, full.entries, full.dataBytes).Bytes();
			if (!slot.region || outgrown || oversized) {
				slot.layout = LayoutAt(0, full.entries + full.entries / 2, full.dataBytes + full.dataBytes / 2);
				slot.region = ::RenderGraph::AcquireStaging("frame values scatter overflow", slot.layout.Bytes(), org::FrameArena::OversizeMemory::Host);
				std::uint64_t total = 0;
				for (const auto& other : overflowSlots)
					total += other.region ? other.layout.Bytes() : 0;
				overflowSize.store(total, std::memory_order_relaxed);
			}
			a_job.overflow = slot.region;
			a_job.overflowLayout = slot.layout;
			a_job.overflowSlot = static_cast<std::size_t>(&slot - overflowSlots.data());
			slot.lentTo = a_job.seq;
		} else {
			fullReservations.fetch_add(1, std::memory_order_relaxed);
		}
		// The own region: twice the larger of the last window's and this window's peak, at least 1 MB of rows and 1024 entries, at
		// most the bound. Without the overflow it holds the bound.
		if (++needWindowKicks >= 128) {
			needWindowKicks = 0;
			needDataLast = needData.exchange(0, std::memory_order_relaxed);
			needEntriesLast = needEntries.exchange(0, std::memory_order_relaxed);
		}
		const std::uint64_t headerBytes = HeaderBytes(a_job.targets.size());
		std::uint64_t entries = full.entries, dataBytes = full.dataBytes;
		if (lend) {
			const auto peakData = (std::max)(needDataLast, needData.load(std::memory_order_relaxed));
			const auto peakEntries = (std::max)(needEntriesLast, needEntries.load(std::memory_order_relaxed));
			dataBytes = std::clamp<std::uint64_t>(2 * peakData, std::min<std::uint64_t>(1u << 20, full.dataBytes), full.dataBytes);
			entries = std::clamp<std::uint64_t>(2 * peakEntries, std::min<std::uint64_t>(1024, full.entries), full.entries);
		}
		a_job.layout = LayoutAt(headerBytes, entries, dataBytes);
		// A step goes up at once and down only after kStepDownKicks kicks in a row fit a lower one. The size swings between
		// steps as the windows' peaks change; going down at once would leave the larger step's chunks empty, the arena would free
		// them, and the next swing up would make them again (on D3D12 each is a committed buffer, several ms to make or release).
		constexpr std::uint32_t kStepDownKicks = 600;
		std::uint64_t step = StagingBytes(a_job.layout.Bytes());
		if (step >= stagingStep || ++lowerStepKicks >= kStepDownKicks) {
			stagingStep = step;
			lowerStepKicks = 0;
		} else {
			step = stagingStep;
		}
		a_job.header = ::RenderGraph::AcquireStaging("frame values scatter", step, StagingMemory());
		// Past three quarters of a ladder step, the next step's chunks are made ahead on a background worker, as many as this step
		// has. A new step then takes chunks that exist, and its driver allocations (several ms each on D3D12) leave this thread.
		if (step > org::FrameArena::kLargeOversizeBytes && a_job.layout.Bytes() * 4 > step * 3 && step != prewarmedStep && PrewarmOn()) {
			prewarmedStep = step;
			(void)::RenderGraph::PrewarmStaging("frame values scatter", step + step / 2, step, StagingMemory());
		}
		const Header written{ .targets = static_cast<std::uint32_t>(a_job.targets.size()) };
		std::memcpy(a_job.header->mapped, &written, sizeof(written));
		auto* refs = reinterpret_cast<RenderGraph::BufferRef*>(a_job.header->mapped + sizeof(Header));
		for (std::size_t b = 0; b < a_job.targets.size(); ++b)
			refs[b] = a_job.targets[b].ref;
		stagingReserved.fetch_add(a_job.layout.Bytes(), std::memory_order_relaxed);
	}

	bool FrameValues::Impl::WriteScatter(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Scatter");
		if (!a_job.header)
			return true;
		using namespace FrameValuesScatter;
		std::uint64_t chunks = 0, dataBytes = 0;
		for (const auto& piece : scatterPieces) {
			chunks += (piece.bytes + kChunkBytes - 1) / kChunkBytes;
			dataBytes += (piece.bytes + 15) & ~std::uint64_t(15);
		}
		const auto raise = [](std::atomic<std::uint64_t>& a_peak, std::uint64_t a_value) {
			for (auto peak = a_peak.load(std::memory_order_relaxed); a_value > peak && !a_peak.compare_exchange_weak(peak, a_value, std::memory_order_relaxed);) {}
		};
		raise(needData, dataBytes);
		raise(needEntries, chunks);
		const auto fits = [&](const Layout& a_layout) { return chunks <= a_layout.tableEntries && dataBytes <= a_layout.dataBytes; };
		const RenderGraph::Staging* region = nullptr;
		const Layout* layout = nullptr;
		if (fits(a_job.layout)) {
			region = &a_job.header;
			layout = &a_job.layout;
		} else if (a_job.overflow && fits(a_job.overflowLayout)) {
			region = &a_job.overflow;
			layout = &a_job.overflowLayout;
			overflowSlots[a_job.overflowSlot].usedBy.store(a_job.seq, std::memory_order_release);
			overflowUploads.fetch_add(1, std::memory_order_relaxed);
		} else {
			return false;
		}
		const auto start = std::chrono::steady_clock::now();
		if (chunks) {
			std::byte* base = (*region)->mapped;
			auto* table = reinterpret_cast<Chunk*>(base + layout->tableAt);
			// srcByte counts from the view's start, which is the region's chunk.
			const std::uint64_t dataFromView = (*region)->offset + layout->dataAt;
			std::uint64_t at = 0;
			std::size_t c = 0;
			for (const auto& piece : scatterPieces) {
				std::memcpy(base + layout->dataAt + at, piece.data, piece.bytes);
				for (std::uint64_t copied = 0; copied < piece.bytes; copied += kChunkBytes)
					table[c++] = { piece.buffer, static_cast<std::uint32_t>(piece.dstOffset + copied), static_cast<std::uint32_t>(dataFromView + at + copied),
						static_cast<std::uint32_t>(std::min<std::uint64_t>(kChunkBytes, piece.bytes - copied)) };
				at += (piece.bytes + 15) & ~std::uint64_t(15);
			}
			auto* header = reinterpret_cast<Header*>(a_job.header->mapped);
			header->view = (*region)->srvIndex;
			header->table = static_cast<std::uint32_t>((*region)->offset + layout->tableAt);
			// The table, rows and view before the count: the scatter reads the count first.
			std::atomic_thread_fence(std::memory_order_release);
			header->chunks = static_cast<std::uint32_t>(chunks);
		}
		stagingWriteUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		for (std::size_t b = 0; b < pending.size(); ++b)
			if (gathered & (std::uint64_t(1) << b))
				pending[b].valid = true;
		return true;
	}

	namespace
	{
		/** @brief The runs a sampled array's running build changed, and their elements. */
		template <class T>
		void StageRuns(const KeptWholeArray<T>& a_rows, std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs, std::vector<T>& a_data)
		{
			// The build opened at its own content epoch (BeginSampledBuild), so the journal holds only this build's entries.
			const auto changes = a_rows.View().changes;
			const auto& elements = a_rows.Get();
			changes.ForEachRun(changes.floor, elements.size(), [&](std::uint64_t a_first, std::uint64_t a_count) {
				a_runs.emplace_back(static_cast<std::uint32_t>(a_first), static_cast<std::uint32_t>(a_count));
				a_data.insert(a_data.end(), elements.begin() + static_cast<std::ptrdiff_t>(a_first), elements.begin() + static_cast<std::ptrdiff_t>(a_first + a_count));
			});
		}

		/** @brief Grows a drawn array to a_count rows, zeroed and marked. */
		template <class T>
		void GrowTo(KeptWholeArray<T>& a_rows, std::size_t a_count)
		{
			if (a_rows.Size() >= a_count)
				return;
			const std::size_t first = a_rows.Size();
			a_rows.Mutable().resize(a_count, T{});
			a_rows.MarkRange(first, a_count - first);
		}

		/** @brief Copies a staged array's runs into a drawn one and marks them. */
		template <class T>
		void CopyRuns(KeptWholeArray<T>& a_rows, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs, const std::vector<T>& a_data)
		{
			if (a_runs.empty())
				return;
			auto& out = a_rows.Mutable();
			std::size_t at = 0;
			for (const auto& [first, count] : a_runs) {
				std::copy_n(a_data.begin() + static_cast<std::ptrdiff_t>(at), count, out.begin() + first);
				a_rows.MarkRange(first, count);
				at += count;
			}
		}
	}

	// At the end of each sampling job: what it changed in the sampled rows, for the uploads of its ticket and later ones.
	void FrameValues::Impl::StageSampled(std::uint64_t a_seq, const SampleTimes& a_times)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Stage");
		auto& next = staged.emplace_back();
		next.seq = a_seq;
		next.times = a_times;
		next.rowCount = rows.Size();
		next.paletteCount = palettes.Size();
		next.shadingCount = shading.Size();
		StageRuns(rows, next.rowRuns, next.rowData);
		StageRuns(palettes, next.paletteRuns, next.paletteData);
		StageRuns(shading, next.shadingRuns, next.shadingData);
		next.rowModes.reserve(next.rowData.size());
		next.rowClocks.reserve(next.rowData.size());
		for (const auto& [first, count] : next.rowRuns)
			for (std::uint32_t slot = first; slot < first + count; ++slot) {
				next.rowModes.push_back(slot < rowPrevious.size() ? static_cast<RowPrevious>(rowPrevious[slot]) : kSampledPrevious);
				next.rowClocks.push_back(slot < rowClock.size() ? rowClock[slot] : kNoClock);
				if (slot < rowTurn.size() && rowTurn[slot].turn)
					next.turns.emplace_back(slot, rowTurn[slot]);
				if (slot < rowPrevious.size())
					rowPrevious[slot] = kKeepPrevious;
				if (slot < rowClock.size())
					rowClock[slot] = kNoClock;
			}
		next.blocks = std::exchange(sampledBlocks, {});
		next.held = std::exchange(sampledHeld, {});
		next.retired = std::exchange(sampledRetired, {});
		next.fieldOwners = std::exchange(sampledFieldOwners, {});
	}

	void FrameValues::Impl::OpenDrawnBuilds(const std::array<std::optional<std::uint64_t>, kBuiltInPools>& a_floors)
	{
		const auto open = [&](auto& a_rows, Part a_part) { a_rows.BeginBuild(a_floors[a_part] ? *a_floors[a_part] : a_rows.ContentEpoch()); };
		open(drawn.rows, kPlacements);
		open(drawn.palettes, kPalettes);
		open(drawn.shading, kShading);
	}

	void FrameValues::Impl::ApplyStaged(std::uint64_t a_through)
	{
		const bool native = Snapshot::FrameCamera::Owned();
		while (!staged.empty() && staged.front().seq <= a_through) {
			ApplyOne(staged.front(), native);
			staged.pop_front();
		}
	}

	// A ticket's staged rows onto the drawn rows. Natively, a continued object's previous transform and palette are what the last upload
	// drew: the drawn row's previous while no upload sent it since, else its current.
	void FrameValues::Impl::ApplyOne(const Staged& a_staged, bool a_native)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Apply");
		const std::size_t heldRows = drawn.rows.Size(), heldPalettes = drawn.palettes.Size();
		GrowTo(drawn.rows, a_staged.rowCount);
		GrowTo(drawn.palettes, a_staged.paletteCount);
		GrowTo(drawn.shading, a_staged.shadingCount);
		if (drawn.rowSerial.size() < drawn.rows.Size())
			drawn.rowSerial.resize(drawn.rows.Size(), 0);
		if (drawn.blockSerial.size() < drawn.palettes.Size() / 2)
			drawn.blockSerial.resize(drawn.palettes.Size() / 2, 0);
		const auto notDrawnSince = [&](std::uint64_t a_serial) { return a_serial > drawn.uploaded; };
		// Owners that left end their blend entries before the ticket's own writes, which may start a new owner's.
		// A retired block's still entries end too: its rows may be placed again at another offset, and DrawStill would copy the old
		// block's halves over the new layout.
		for (const auto& retired : a_staged.retired) {
			if (retired.block) {
				EraseBlockBlends(retired.first, retired.rows);
				EraseMovingBlocks(retired.first, retired.rows, false);
				EraseHeld(retired.first, retired.rows, false);
			} else {
				rowBlends.erase(retired.first);
				EraseTurned(retired.first);
			}
		}
		// The upload after this one sends these rows' spheres.
		const std::uint64_t sphereUpload = done.load(std::memory_order_acquire) + 1;
		// The presentation blend's clocks: this ticket's sample times, and the time before each (a still value holds until then).
		// A ticket kicked from a snapshot with Motion Interpolation off carries no times, so it makes no entries and erases the ones it writes.
		const bool blend = a_native && Snapshot::PresentationClock::Available();
		if (blend) {
			for (std::size_t c = 0; c < appliedTime.size(); ++c)
				if (a_staged.times.clock[c] > appliedTime[c]) {
					appliedBefore[c] = appliedTime[c];
					appliedTime[c] = a_staged.times.clock[c];
				}
			if (a_staged.times.haveCamera) {
				appliedCameraBefore = appliedCamera;
				appliedCamera = a_staged.times.camera;
			}
		}
		// Whether a value with a_clock gets an entry: it has a clock and its ticket a time on it. A first-person member needs only its
		// ticket's camera: its entry also places it by the drawn camera, with Motion Interpolation off too (one sample, no blend).
		const auto blends = [&](std::uint8_t a_clock) {
			const auto clock = a_clock & kClockMask;
			if (!blend || clock == kNoClock)
				return false;
			if (a_clock & kFirstPersonRow)
				return a_staged.times.haveCamera;
			return a_staged.times.clock[clock - 1] > 0.0;
		};

		if (!a_staged.rowRuns.empty()) {
			auto& out = drawn.rows.Mutable();
			std::size_t at = 0, turnAt = 0;
			for (const auto& [first, count] : a_staged.rowRuns) {
				for (std::uint32_t slot = first; slot < first + count; ++slot, ++at) {
					auto& held = out[slot];
					const auto mode = a_native && slot < heldRows ? a_staged.rowModes[at] : kSampledPrevious;
					float previous[sizeof(BindlessPlacement::previousWorld) / sizeof(float)];
					if (mode == kDrawnPrevious)
						std::memcpy(previous, notDrawnSince(drawn.rowSerial[slot]) ? held.previousWorld : held.world, sizeof(previous));
					else if (mode == kKeepPrevious)
						std::memcpy(previous, held.previousWorld, sizeof(previous));
					// What was drawn: the world above, and the bound and sun entry the row held.
					float drawnValue[kRowBlendWidth];
					std::memcpy(drawnValue, previous, sizeof(previous));
					std::memcpy(drawnValue + 12, held.bound, sizeof(held.bound));
					std::memcpy(drawnValue + 16, held.sunEntry, sizeof(held.sunEntry));
					held = a_staged.rowData[at];
					if (mode != kSampledPrevious)
						std::memcpy(held.previousWorld, previous, sizeof(previous));
					const std::uint8_t clockOfRow = a_staged.rowClocks[at];
					const bool firstPersonRow = (clockOfRow & kFirstPersonRow) != 0;
					if (mode == kSampledPrevious) {
						// A new first-person member: its sampled previous is what it starts from.
						std::memcpy(drawnValue, held.previousWorld, sizeof(held.previousWorld));
						std::memcpy(drawnValue + 12, held.bound, sizeof(held.bound));
						std::memcpy(drawnValue + 16, held.sunEntry, sizeof(held.sunEntry));
					}
					// Only a continued row whose previous is what was drawn blends: never a new object, LOD or a particle.
					// A row that lost its clock (its record went) or its owner draws its newest value from here.
					// A first-person member always has an entry while its ticket has a camera, which places it by the drawn camera.
					// Under billboards the turn's matrices blend in the row's place, and the turn writes its transform half.
					const bool turns = turnAt < a_staged.turns.size() && a_staged.turns[turnAt].first == slot;
					if (turns) {
						const auto& [turn, block] = a_staged.turns[turnAt++].second;
						auto& entry = turnedRows[slot];
						entry.block = block;
						const auto before = std::exchange(entry.turn, turn);
						entry.changed = true;
						if (mode == kSampledPrevious)
							entry.drawn = false;
						const bool continues = mode != kSampledPrevious && before && before->size() == turn->size() && PlacementRows::TurnBones(*before) == PlacementRows::TurnBones(*turn);
						if ((continues ? mode == kDrawnPrevious : firstPersonRow) && blends(clockOfRow))
							PushBlend(turnBlends, slot, clockOfRow, PlacementRows::TurnBlendedRows(*turn) * 4, 1, turn->front().data(), (continues ? before : turn)->front().data(), a_staged.times);
						else if (mode != kKeepPrevious)
							turnBlends.erase(slot);
					} else if (!turnedRows.empty())
						EraseTurned(slot);
					bool blending = false;
					if (turns)
						rowBlends.erase(slot);
					else if (blend && (mode == kDrawnPrevious || firstPersonRow) && blends(clockOfRow)) {
						float value[kRowBlendWidth];
						std::memcpy(value, held.world, sizeof(held.world));
						std::memcpy(value + 12, held.bound, sizeof(held.bound));
						std::memcpy(value + 16, held.sunEntry, sizeof(held.sunEntry));
						blending = PushBlend(rowBlends, slot, clockOfRow, kRowBlendWidth, 1, value, drawnValue, a_staged.times);
					} else if (mode != kKeepPrevious && !rowBlends.empty())
						rowBlends.erase(slot);
					// Blending rows stay out of the moving list: the blend step sets their previous.
					if (!turns && !blending && mode == kDrawnPrevious && std::memcmp(held.world, held.previousWorld, sizeof(held.world)) != 0)
						drawn.moving.push_back(slot);
					drawn.rowSerial[slot] = a_staged.seq;
					TrackSphere(sphereUpload, slot, held);
				}
				drawn.rows.MarkRange(first, count);
			}
		}

		// The drawn previous halves are read before the copy overwrites them.
		std::vector<PaletteRow> previousRows;
		if (a_native)
			for (const auto& block : a_staged.blocks) {
				const auto at = PaletteRowsOf(block.offset, block.rows);
				if (!block.drawnPrevious || std::size_t(at.previous) + block.rows > heldPalettes)
					continue;
				const auto& held = drawn.palettes.Get();
				const auto from = held.begin() + (notDrawnSince(drawn.blockSerial[block.offset]) ? at.previous : at.current);
				previousRows.insert(previousRows.end(), from, from + block.rows);
			}
		CopyRuns(drawn.palettes, a_staged.paletteRuns, a_staged.paletteData);
		std::size_t read = 0;
		for (const auto& block : a_staged.blocks) {
			const auto at = PaletteRowsOf(block.offset, block.rows);
			// A skin's rows here now: no held copy may write over them.
			EraseHeld(block.offset, block.rows, false);
			if (block.offset < drawn.blockSerial.size())
				drawn.blockSerial[block.offset] = a_staged.seq;
			if (!a_native || !block.drawnPrevious || std::size_t(at.previous) + block.rows > heldPalettes) {
				// A new skin in the block, or one whose previous half is sampled: its newest value from here. A recycled block can start
				// inside an older one's rows, so every entry it overlaps ends, and every still entry of another block's shape.
				EraseBlockBlends(block.offset, block.rows);
				EraseMovingBlocks(block.offset, block.rows, true);
				continue;
			}
			auto& out = drawn.palettes.Mutable();
			std::copy_n(previousRows.begin() + static_cast<std::ptrdiff_t>(read), block.rows, out.begin() + at.previous);
			read += block.rows;
			drawn.palettes.MarkRange(at.previous, block.rows);
			bool blending = false;
			if (blends(block.clock))
				blending = PushBlend(blockBlends, block.offset, block.clock, block.rows * 4, block.rows / 3, out[at.current].v, out[at.previous].v, a_staged.times);
			else if (!blockBlends.empty())
				blockBlends.erase(block.offset);
			if (!blending && std::memcmp(&out[at.current], &out[at.previous], std::size_t(block.rows) * sizeof(PaletteRow)) != 0)
				drawn.movingBlocks.emplace_back(block.offset, block.rows);
		}

		// The class blocks' copies, the newest replacing the older. A recycled block can start inside an older one's rows.
		for (const auto& block : a_staged.held) {
			EraseHeld(block.offset, block.rows, true);
			if (!block.copy) {
				heldBlocks.erase(block.offset);
				continue;
			}
			auto& entry = heldBlocks[block.offset];
			if (entry.rows != block.rows || entry.paletteClass != block.paletteClass)
				entry.expanded = nullptr;
			entry.rows = block.rows;
			entry.paletteClass = block.paletteClass;
			entry.firstPerson = block.firstPerson;
			entry.copy = block.copy;
		}

		CopyRuns(drawn.shading, a_staged.shadingRuns, a_staged.shadingData);
		for (const auto& [key, resources] : a_staged.fieldOwners) {
			if (resources)
				fieldOwners[key] = resources;
			else
				fieldOwners.erase(key);
		}
		drawn.applied = a_staged.seq;
	}

	void FrameValues::Impl::EraseBlockBlends(std::uint32_t a_offset, std::uint32_t a_rows)
	{
		if (blockBlends.empty())
			return;
		const std::uint64_t end = std::uint64_t(a_offset) + a_rows;
		for (auto it = blockBlends.begin(); it != blockBlends.end();) {
			const std::uint64_t entryEnd = std::uint64_t(it->first) + it->second.width / 4;
			if (it->first < end && a_offset < entryEnd)
				it = blockBlends.erase(it);
			else
				++it;
		}
	}

	void FrameValues::Impl::EraseMovingBlocks(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame)
	{
		const std::uint64_t end = std::uint64_t(a_offset) + a_rows;
		const auto stale = [&](const std::pair<std::uint32_t, std::uint32_t>& a_entry) {
			if (a_keepSame && a_entry.first == a_offset && a_entry.second == a_rows)
				return false;
			return a_entry.first < end && a_offset < std::uint64_t(a_entry.first) + a_entry.second;
		};
		const auto erased = std::erase_if(drawn.movingBlocks, stale) + std::erase_if(drawn.drawnMovingBlocks, stale);
		if (erased)
			staleBlocks.fetch_add(erased, std::memory_order_relaxed);
	}

	void FrameValues::Impl::EraseHeld(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame)
	{
		if (heldBlocks.empty())
			return;
		const std::uint64_t end = std::uint64_t(a_offset) + a_rows;
		// Blocks are disjoint, so only the one before a_offset can reach into the range from below.
		auto it = heldBlocks.lower_bound(a_offset);
		if (it != heldBlocks.begin()) {
			const auto before = std::prev(it);
			if (std::uint64_t(before->first) + before->second.rows > a_offset)
				it = before;
		}
		while (it != heldBlocks.end() && it->first < end) {
			if (a_keepSame && it->first == a_offset && it->second.rows == a_rows)
				++it;
			else
				it = heldBlocks.erase(it);
		}
	}

	void FrameValues::Impl::DedupeMoving()
	{
		std::ranges::sort(drawn.moving);
		drawn.moving.erase(std::unique(drawn.moving.begin(), drawn.moving.end()), drawn.moving.end());
		std::ranges::sort(drawn.movingBlocks);
		drawn.movingBlocks.erase(std::unique(drawn.movingBlocks.begin(), drawn.movingBlocks.end()), drawn.movingBlocks.end());
	}

	// Native, once per render: what the last render drew moving and no ticket applied since is drawn still now, so a repeated snapshot
	// draws without motion. What the tickets applied since wrote moving is what this render draws.
	void FrameValues::Impl::DrawStill()
	{
		if (!Snapshot::FrameCamera::Owned())
			return;
		std::vector<BindlessPlacement>* out = nullptr;
		for (const auto slot : drawn.drawnMoving) {
			if (slot >= drawn.rowSerial.size() || drawn.rowSerial[slot] > drawn.uploaded || slot >= drawn.rows.Size())
				continue;
			const auto& held = drawn.rows.Get()[slot];
			if (std::memcmp(held.world, held.previousWorld, sizeof(held.world)) == 0)
				continue;
			if (!out)
				out = &drawn.rows.Mutable();
			std::memcpy((*out)[slot].previousWorld, (*out)[slot].world, sizeof(BindlessPlacement::world));
			drawn.rows.Mark(slot);
			++stillRows;
		}
		std::vector<PaletteRow>* paletteOut = nullptr;
		for (const auto& [offset, count] : drawn.drawnMovingBlocks) {
			const auto at = PaletteRowsOf(offset, count);
			if (offset >= drawn.blockSerial.size() || drawn.blockSerial[offset] > drawn.uploaded || std::size_t(at.previous) + count > drawn.palettes.Size())
				continue;
			const std::size_t blockBytes = std::size_t(count) * sizeof(PaletteRow);
			const auto& held = drawn.palettes.Get();
			if (std::memcmp(&held[at.current], &held[at.previous], blockBytes) == 0)
				continue;
			if (!paletteOut)
				paletteOut = &drawn.palettes.Mutable();
			std::memcpy(&(*paletteOut)[at.previous], &(*paletteOut)[at.current], blockBytes);
			drawn.palettes.MarkRange(at.previous, count);
			++stillBlocks;
		}
		drawn.drawnMoving.swap(drawn.moving);
		drawn.moving.clear();
		drawn.drawnMovingBlocks.swap(drawn.movingBlocks);
		drawn.movingBlocks.clear();
		drawn.uploaded = drawn.applied;
	}

	namespace
	{
		// A step between two consecutive samples of one row or block longer than this (a teleport, a SetPosition) draws the newest
		// sample unblended. Rotation never breaks: the parts of one body turn by different amounts in one update (a robe's skirt bones
		// swing past 75 degrees in one update at high speed), and a break in one skin would draw it a sample ahead of the skins beside it. A change of
		// scale is no break either: a plugin that hides a bone shrinks it to almost nothing and back.
		constexpr float kBlendJump = 1024.0f;
		// Above this change of a unit rotation's element (about 75 degrees) an element-wise blend bends the part visibly, so the
		// rotation is slerped instead.
		constexpr float kSlerpTurn = 1.2f;

		/** @brief The unit quaternion (x, y, z, w) of a rotation matrix (row-major, rows of unit length). */
		void QuaternionOf(const float (&a_m)[9], float (&a_q)[4])
		{
			const float trace = a_m[0] + a_m[4] + a_m[8];
			if (trace > 0.0f) {
				const float s = std::sqrt(trace + 1.0f) * 2.0f;
				a_q[3] = 0.25f * s;
				a_q[0] = (a_m[7] - a_m[5]) / s;
				a_q[1] = (a_m[2] - a_m[6]) / s;
				a_q[2] = (a_m[3] - a_m[1]) / s;
			} else if (a_m[0] > a_m[4] && a_m[0] > a_m[8]) {
				const float s = std::sqrt(1.0f + a_m[0] - a_m[4] - a_m[8]) * 2.0f;
				a_q[3] = (a_m[7] - a_m[5]) / s;
				a_q[0] = 0.25f * s;
				a_q[1] = (a_m[1] + a_m[3]) / s;
				a_q[2] = (a_m[2] + a_m[6]) / s;
			} else if (a_m[4] > a_m[8]) {
				const float s = std::sqrt(1.0f + a_m[4] - a_m[0] - a_m[8]) * 2.0f;
				a_q[3] = (a_m[2] - a_m[6]) / s;
				a_q[0] = (a_m[1] + a_m[3]) / s;
				a_q[1] = 0.25f * s;
				a_q[2] = (a_m[5] + a_m[7]) / s;
			} else {
				const float s = std::sqrt(1.0f + a_m[8] - a_m[0] - a_m[4]) * 2.0f;
				a_q[3] = (a_m[3] - a_m[1]) / s;
				a_q[0] = (a_m[2] + a_m[6]) / s;
				a_q[1] = (a_m[5] + a_m[7]) / s;
				a_q[2] = 0.25f * s;
			}
		}

		/** @brief The rotation matrix (row-major) of a unit quaternion (x, y, z, w). */
		void RotationOf(const float (&a_q)[4], float (&a_m)[9])
		{
			const float x = a_q[0], y = a_q[1], z = a_q[2], w = a_q[3];
			a_m[0] = 1.0f - 2.0f * (y * y + z * z);
			a_m[1] = 2.0f * (x * y - z * w);
			a_m[2] = 2.0f * (x * z + y * w);
			a_m[3] = 2.0f * (x * y + z * w);
			a_m[4] = 1.0f - 2.0f * (x * x + z * z);
			a_m[5] = 2.0f * (y * z - x * w);
			a_m[6] = 2.0f * (x * z - y * w);
			a_m[7] = 2.0f * (y * z + x * w);
			a_m[8] = 1.0f - 2.0f * (x * x + y * y);
		}

		/**
		 * @brief Lerps two 3x4 matrices (row-major, translation in w) element-wise, then gives each rotation row the lerp of the two rows'
		 * lengths, so a turn between the samples does not shrink the part (a 60-degree step would shrink it by an eighth at the middle).
		 * A turn past kSlerpTurn slerps the rotation instead.
		 */
		void LerpMatrix(const float* a_a, const float* a_b, float a_alpha, float* a_out)
		{
			float la[3], lb[3], ua[9], ub[9];
			float turn = 0.0f;
			bool unit = true;
			for (int row = 0; row < 3; ++row) {
				const float* ra = a_a + row * 4;
				const float* rb = a_b + row * 4;
				la[row] = std::sqrt(ra[0] * ra[0] + ra[1] * ra[1] + ra[2] * ra[2]);
				lb[row] = std::sqrt(rb[0] * rb[0] + rb[1] * rb[1] + rb[2] * rb[2]);
				if (la[row] <= 1e-6f || lb[row] <= 1e-6f) {
					unit = false;
					continue;
				}
				for (int k = 0; k < 3; ++k) {
					ua[row * 3 + k] = ra[k] / la[row];
					ub[row * 3 + k] = rb[k] / lb[row];
					turn = (std::max)(turn, std::abs(ub[row * 3 + k] - ua[row * 3 + k]));
				}
			}
			const auto det = [](const float (&m)[9]) {
				return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
			};
			// A matrix scaled to nothing or mirrored has no rotation to slerp.
			if (unit && turn > kSlerpTurn && det(ua) > 0.0f && det(ub) > 0.0f) {
				float qa[4], qb[4], q[4], rotation[9];
				QuaternionOf(ua, qa);
				QuaternionOf(ub, qb);
				float cosine = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
				if (cosine < 0.0f) {
					cosine = -cosine;
					for (auto& v : qb)
						v = -v;
				}
				float wa = 1.0f - a_alpha, wb = a_alpha;
				if (cosine < 0.9995f) {
					const float angle = std::acos((std::min)(cosine, 1.0f));
					const float sine = std::sin(angle);
					wa = std::sin((1.0f - a_alpha) * angle) / sine;
					wb = std::sin(a_alpha * angle) / sine;
				}
				float length = 0.0f;
				for (int k = 0; k < 4; ++k) {
					q[k] = wa * qa[k] + wb * qb[k];
					length += q[k] * q[k];
				}
				length = std::sqrt(length);
				for (auto& v : q)
					v /= length;
				RotationOf(q, rotation);
				for (int row = 0; row < 3; ++row) {
					const float l = la[row] + (lb[row] - la[row]) * a_alpha;
					for (int k = 0; k < 3; ++k)
						a_out[row * 4 + k] = rotation[row * 3 + k] * l;
					a_out[row * 4 + 3] = a_a[row * 4 + 3] + (a_b[row * 4 + 3] - a_a[row * 4 + 3]) * a_alpha;
				}
				return;
			}
			for (int k = 0; k < 12; ++k)
				a_out[k] = a_a[k] + (a_b[k] - a_a[k]) * a_alpha;
			for (int row = 0; row < 3; ++row) {
				float* r = a_out + row * 4;
				const float l = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
				if (l > 1e-6f) {
					const float scale = (la[row] + (lb[row] - la[row]) * a_alpha) / l;
					r[0] *= scale;
					r[1] *= scale;
					r[2] *= scale;
				}
			}
		}

		/** @brief a_m (3x4, row-major, translation in w) into the camera's space: R^T (m - e). */
		void ToCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_m, float* a_out)
		{
			const float t[3]{ a_m[3] - a_e[0], a_m[7] - a_e[1], a_m[11] - a_e[2] };
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j)
					a_out[i * 4 + j] = a_r[0 * 3 + i] * a_m[0 * 4 + j] + a_r[1 * 3 + i] * a_m[1 * 4 + j] + a_r[2 * 3 + i] * a_m[2 * 4 + j];
				a_out[i * 4 + 3] = a_r[0 * 3 + i] * t[0] + a_r[1 * 3 + i] * t[1] + a_r[2 * 3 + i] * t[2];
			}
		}

		/** @brief The inverse of ToCamera: R m + e. */
		void FromCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_m, float* a_out)
		{
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j)
					a_out[i * 4 + j] = a_r[i * 3 + 0] * a_m[0 * 4 + j] + a_r[i * 3 + 1] * a_m[1 * 4 + j] + a_r[i * 3 + 2] * a_m[2 * 4 + j];
				a_out[i * 4 + 3] = a_r[i * 3 + 0] * a_m[3] + a_r[i * 3 + 1] * a_m[7] + a_r[i * 3 + 2] * a_m[11] + a_e[i];
			}
		}

		/** @brief A point into the camera's space and back. */
		void PointToCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_p, float* a_out)
		{
			const float t[3]{ a_p[0] - a_e[0], a_p[1] - a_e[1], a_p[2] - a_e[2] };
			for (int i = 0; i < 3; ++i)
				a_out[i] = a_r[0 * 3 + i] * t[0] + a_r[1 * 3 + i] * t[1] + a_r[2 * 3 + i] * t[2];
		}
		void PointFromCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_p, float* a_out)
		{
			for (int i = 0; i < 3; ++i)
				a_out[i] = a_r[i * 3 + 0] * a_p[0] + a_r[i * 3 + 1] * a_p[1] + a_r[i * 3 + 2] * a_p[2] + a_e[i];
		}

		/** @brief A heading turn about a vertical axis: a_yaw radians (positive turns right, as a camera's heading) through a_pivot. */
		struct HeadingTurn
		{
			float c = 1.0f, s = 0.0f, px = 0.0f, py = 0.0f;

			HeadingTurn(float a_yaw, const RE::NiPoint3& a_pivot) :
				c(std::cos(a_yaw)), s(std::sin(a_yaw)), px(a_pivot.x), py(a_pivot.y) {}

			/** @brief Turns a 3x4 matrix (row-major, translation in w): its rotation and its translation about the pivot. */
			void Matrix(float* a_m) const
			{
				a_m[3] -= px;
				a_m[7] -= py;
				for (int k = 0; k < 4; ++k) {
					const float x = a_m[k], y = a_m[4 + k];
					a_m[k] = c * x + s * y;
					a_m[4 + k] = c * y - s * x;
				}
				a_m[3] += px;
				a_m[7] += py;
			}

			/** @brief Turns a point about the pivot. */
			void Point(float* a_p) const
			{
				const float x = a_p[0] - px, y = a_p[1] - py;
				a_p[0] = c * x + s * y + px;
				a_p[1] = c * y - s * x + py;
			}
		};

		/** @brief Whether two 3x4 matrices are too far apart to blend: a translation jump. */
		bool Discontinuous(const float* a_a, const float* a_b)
		{
			const float dx = a_b[3] - a_a[3], dy = a_b[7] - a_a[7], dz = a_b[11] - a_a[11];
			return dx * dx + dy * dy + dz * dz > kBlendJump * kBlendJump;
		}
	}

	bool FrameValues::Impl::PushBlend(ankerl::unordered_dense::map<std::uint32_t, Blend>& a_map, std::uint32_t a_key, std::uint8_t a_clock,
		std::uint32_t a_width, std::uint32_t a_worlds, const float* a_value, const float* a_drawn, const SampleTimes& a_times)
	{
		const std::size_t clock = (a_clock & kClockMask) - 1;
		const double time = a_times.clock[clock];
		const bool firstPerson = a_clock & kFirstPersonRow;
		const bool row = a_width == kRowBlendWidth;
		const std::uint32_t matrices = row ? 1 : a_width / 12;
		auto [it, made] = a_map.try_emplace(a_key);
		auto& entry = it->second;
		if (!made && (entry.width != a_width || entry.clock != a_clock)) {
			// A different size or clock in the place: start again from what was drawn.
			made = true;
			entry = {};
		}
		const std::size_t valueBytes = std::size_t(a_width) * sizeof(float);
		if (made) {
			entry.clock = a_clock;
			entry.width = a_width;
			entry.worlds = a_worlds;
			entry.values.assign(std::size_t(a_width) * 4, 0.0f);
			std::memcpy(entry.Drawn(), a_drawn, valueBytes);
			// The drawn value held until the clock's previous sample: the motion starts there.
			if (const double before = appliedBefore[clock]; before > 0.0 && before < time) {
				std::memcpy(entry.Sample(0), a_drawn, valueBytes);
				entry.time[0] = before;
				entry.camera[0] = appliedCameraBefore;
				entry.count = 1;
			}
			++blendMade;
		}
		const auto camera = a_times.camera;
		if (entry.count && time <= entry.time[entry.count - 1]) {
			// The same source time again (a later pass republished it): the newer value replaces it.
			std::memcpy(entry.Sample(entry.count - 1), a_value, valueBytes);
			entry.camera[entry.count - 1] = camera;
			return true;
		}
		if (entry.count) {
			// A step too large to blend starts the entry again from this sample. First-person members compare in their anchor's
			// space, so a fast turn of the view is not a break.
			const float* last = entry.Sample(entry.count - 1);
			bool jump = false;
			float a[12], b[12];
			for (std::uint32_t m = 0; m < matrices && !jump; ++m) {
				const float* ma = last + m * 12;
				const float* mb = a_value + m * 12;
				if (firstPerson && m < a_worlds) {
					ToCamera(entry.camera[entry.count - 1].r, entry.camera[entry.count - 1].e, ma, a);
					ToCamera(camera.r, camera.e, mb, b);
					ma = a;
					mb = b;
				}
				jump = Discontinuous(ma, mb);
			}
			// A row hidden or shown (the third-person body's bound radius) is a break too.
			if (row && (last[15] == kHiddenBoundRadius) != (a_value[15] == kHiddenBoundRadius))
				jump = true;
			if (jump) {
				entry.count = 0;
				++blendBreaks;
			}
		}
		// A value held since its last sample holds until the clock's previous time, then moves to the new one.
		if (const double before = appliedBefore[clock]; entry.count && before > entry.time[entry.count - 1] && before < time) {
			if (entry.count == 3) {
				std::memmove(entry.Sample(0), entry.Sample(1), 2 * valueBytes);
				entry.time = { entry.time[1], entry.time[2], 0.0 };
				entry.camera = { entry.camera[1], entry.camera[2], BlendCamera{} };
				entry.count = 2;
			}
			std::memcpy(entry.Sample(entry.count), entry.Sample(entry.count - 1), valueBytes);
			entry.time[entry.count] = before;
			entry.camera[entry.count] = entry.camera[entry.count - 1];
			++entry.count;
		}
		if (entry.count == 3) {
			std::memmove(entry.Sample(0), entry.Sample(1), 2 * valueBytes);
			entry.time = { entry.time[1], entry.time[2], 0.0 };
			entry.camera = { entry.camera[1], entry.camera[2], BlendCamera{} };
			entry.count = 2;
		}
		if (firstPerson && row && a_worlds) {
			float local[12];
			ToCamera(camera.r, camera.e, a_value, local);
			Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Sample, a_key, { local[3], local[7], local[11] });
		}
		std::memcpy(entry.Sample(entry.count), a_value, valueBytes);
		entry.time[entry.count] = time;
		entry.camera[entry.count] = camera;
		++entry.count;
		return true;
	}

	void FrameValues::Impl::ExpandHeld(const Job& a_job, bool a_repeat)
	{
		if (heldBlocks.empty())
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.ExpandHeld");
		const auto start = std::chrono::steady_clock::now();
		const auto& camera = a_job.drawnCamera;
		const bool sameCamera = camera.valid == heldCamera.valid && std::memcmp(camera.rotation, heldCamera.rotation, sizeof(camera.rotation)) == 0 &&
		                        std::memcmp(camera.eye, heldCamera.eye, sizeof(camera.eye)) == 0;
		heldCamera = camera;
		std::vector<PaletteRow>* out = nullptr;
		std::uint64_t blocks = 0, rowCount = 0, skipped = 0;
		for (std::uint8_t c = 0; c < Api::kPaletteRowsClasses; ++c) {
			const auto* entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1));
			if (!entry || !entry->contribution.expand)
				continue;
			heldWrites.clear();
			heldOffsets.clear();
			for (auto& [offset, held] : heldBlocks) {
				if (held.paletteClass != c)
					continue;
				const auto at = PaletteRowsOf(offset, held.rows);
				if (std::size_t(at.current) + held.rows > drawn.palettes.Size())
					continue;
				// A frozen system seen from where it was last expanded draws the rows it has.
				if (sameCamera && held.expanded == held.copy) {
					++skipped;
					continue;
				}
				if (!out)
					out = &drawn.palettes.Mutable();
				// Until its first expansion the block's drawn rows hold what was there before: all of them are written.
				heldWrites.push_back({ held.copy.get(), held.firstPerson, held.rows, (*out)[at.current].v, held.expanded ? std::min(held.liveRows, held.rows) : held.rows });
				heldOffsets.push_back(offset);
			}
			if (heldWrites.empty())
				continue;
			// Blocks are independent. Past a few dozen they spread over DCLF's pool, as the sampling job's chunks do.
			const auto expand = entry->contribution.expand;
			const auto* globals = a_job.globals.get();
			if (heldWrites.size() <= kExpandGrain)
				expand({ camera, globals, heldWrites });
			else
				::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.ExpandHeld", heldWrites.size(), kExpandGrain,
					[&](std::size_t a_begin, std::size_t a_end) { expand({ camera, globals, std::span(heldWrites).subspan(a_begin, a_end - a_begin) }); });
			for (std::size_t w = 0; w < heldWrites.size(); ++w) {
				auto& held = heldBlocks[heldOffsets[w]];
				const std::uint32_t before = held.expanded ? std::min(held.liveRows, held.rows) : held.rows;
				const std::uint32_t written = std::min(std::max(before, heldWrites[w].liveRows), held.rows);
				held.expanded = held.copy;
				held.liveRows = heldWrites[w].liveRows;
				if (written)
					drawn.palettes.MarkRange(PaletteRowsOf(heldOffsets[w], held.rows).current, written);
				rowCount += written;
			}
			blocks += heldWrites.size();
		}
		heldExpanded += blocks;
		heldExpandedRows += rowCount;
		heldSkipped += skipped;
		if (a_repeat)
			heldRepeats += blocks;
		heldUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
	}

	// Native, once per upload, after DrawStill: every blend entry draws its pair around the render's presentation time. The
	// previous value is what the last upload drew. A render draws its ticket's row set, with values blended to presentation time.
	void FrameValues::Impl::BlendDrawn(const Job& a_job)
	{
		const bool wantNewest = newestWanted.load(std::memory_order_relaxed);
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Rows, rowBlends.size());
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Palettes, blockBlends.size());
		if (rowBlends.empty() && blockBlends.empty() && turnBlends.empty())
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.Blend");
		const auto start = std::chrono::steady_clock::now();
		const auto& frame = a_job.present;
		// First-person members are placed at the render's first-person anchor, which its first-person view draws from.
		const BlendCamera& place = a_job.havePlace ? a_job.place : appliedCamera;
		// A reset (a cut, a teleport, a load, a pause): every entry draws its newest sample and leaves, except a first-person member's.
		const bool reset = frame.epoch != std::exchange(blendEpoch, frame.epoch);
		std::shared_ptr<Newest> made = wantNewest ? std::make_shared<Newest>() : nullptr;
		auto& current = blendScratch;
		// The player's body turns with the drawn camera's stepped look input (FrameCamera::PlayerBodyTurn).
		const bool bodyTurns = a_job.bodyTurn.valid && a_job.bodyTurn.yaw != 0.0f;
		const HeadingTurn bodyTurn(bodyTurns ? a_job.bodyTurn.yaw : 0.0f, a_job.bodyTurn.pivot);
		// a_entry's value in current, turned when it is the player's body. True when it turned.
		const auto turnBody = [&](const Blend& a_entry) {
			if (!bodyTurns || !(a_entry.clock & kPlayerBody))
				return false;
			const bool row = a_entry.width == kRowBlendWidth;
			for (std::size_t m = 0; m < a_entry.worlds; ++m)
				bodyTurn.Matrix(current.data() + m * 12);
			for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4)
				bodyTurn.Point(current.data() + sphere);
			return true;
		};
		// a_entry's value now into current. True when it is the newest sample.
		const auto evaluate = [&](Blend& a_entry) {
			const std::size_t width = a_entry.width;
			current.resize(width);
			const std::size_t clock = (a_entry.clock & kClockMask) - 1;
			if (reset && a_entry.count > 1) {
				std::memmove(a_entry.Sample(0), a_entry.Sample(a_entry.count - 1), width * sizeof(float));
				a_entry.time[0] = a_entry.time[a_entry.count - 1];
				a_entry.camera[0] = a_entry.camera[a_entry.count - 1];
				a_entry.count = 1;
			}
			const bool firstPerson = a_entry.clock & kFirstPersonRow;
			const bool row = width == kRowBlendWidth;
			const std::size_t matrices = row ? 1 : width / 12;
			const auto takeNewest = [&] {
				const float* newestValue = a_entry.Sample(a_entry.count - 1);
				std::memcpy(current.data(), newestValue, width * sizeof(float));
				if (firstPerson) {
					// Its place in its sample's camera space, put at the drawn camera.
					const auto& c = a_entry.camera[a_entry.count - 1];
					float local[12];
					for (std::size_t m = 0; m < a_entry.worlds; ++m) {
						ToCamera(c.r, c.e, newestValue + m * 12, local);
						FromCamera(place.r, place.e, local, current.data() + m * 12);
					}
					for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4) {
						float p[3];
						PointToCamera(c.r, c.e, newestValue + sphere, p);
						PointFromCamera(place.r, place.e, p, current.data() + sphere);
					}
				}
				return true;
			};
			if (a_entry.count < 2 || !frame.active)
				return takeNewest();
			// The pair whose start is at or before the presentation time (Snapshot/Presented.h's rule). Older samples go.
			const double present = frame.present[clock];
			const std::size_t i = Snapshot::PairStart(a_entry.time.data(), a_entry.count, present);
			if (i) {
				const std::size_t keep = a_entry.count - i;
				std::memmove(a_entry.Sample(0), a_entry.Sample(i), keep * width * sizeof(float));
				for (std::size_t k = 0; k < keep; ++k) {
					a_entry.time[k] = a_entry.time[k + i];
					a_entry.camera[k] = a_entry.camera[k + i];
				}
				a_entry.count = static_cast<std::uint8_t>(keep);
			}
			const float alpha = frame.Alpha(static_cast<Snapshot::PresentationClock::Clock>(clock), a_entry.time[0], a_entry.time[1]);
			if (alpha >= 1.0f && a_entry.count == 2)
				return takeNewest();
			const float* a = a_entry.Sample(0);
			const float* b = a_entry.Sample(1);
			if (firstPerson) {
				// place x lerp(eyeA^-1 MA, eyeB^-1 MB), each anchor a first-person eye with its camera's rotation and place the render's:
				// the members stay locked to the first-person view however the camera moved between the samples, and how far the eye
				// trailed the camera in each sample does not reach the screen.
				const auto& ca = a_entry.camera[0];
				const auto& cb = a_entry.camera[1];
				float la[12], lb[12], mixed[12];
				for (std::size_t m = a_entry.worlds; m < matrices; ++m)
					LerpMatrix(a + m * 12, b + m * 12, alpha, current.data() + m * 12);
				for (std::size_t m = 0; m < a_entry.worlds; ++m) {
					ToCamera(ca.r, ca.e, a + m * 12, la);
					ToCamera(cb.r, cb.e, b + m * 12, lb);
					LerpMatrix(la, lb, alpha, mixed);
					FromCamera(place.r, place.e, mixed, current.data() + m * 12);
				}
				// The bound and the sun entry: centres in the camera's space, the larger radius.
				for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4) {
					float pa[3], pb[3], p[3];
					PointToCamera(ca.r, ca.e, a + sphere, pa);
					PointToCamera(cb.r, cb.e, b + sphere, pb);
					for (int k = 0; k < 3; ++k)
						p[k] = pa[k] + (pb[k] - pa[k]) * alpha;
					PointFromCamera(place.r, place.e, p, current.data() + sphere);
					current[sphere + 3] = (std::max)(a[sphere + 3], b[sphere + 3]);
				}
			} else {
				// Element-wise per matrix: records are final matrices with no hierarchy, and a step's rotation is moderate (larger ones
				// broke above).
				for (std::size_t m = 0; m < matrices; ++m)
					LerpMatrix(a + m * 12, b + m * 12, alpha, current.data() + m * 12);
				// The bound and the sun entry (the cascades' caster test): lerped centres, the larger radius.
				for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4) {
					for (std::size_t k = sphere; k < sphere + 3; ++k)
						current[k] = a[k] + (b[k] - a[k]) * alpha;
					current[sphere + 3] = (std::max)(a[sphere + 3], b[sphere + 3]);
				}
			}
			// Hidden bounds are never lerped: a hidden row keeps the newest bound.
			if (row && (a[15] == kHiddenBoundRadius || b[15] == kHiddenBoundRadius))
				std::memcpy(current.data() + 12, a_entry.Sample(a_entry.count - 1) + 12, 4 * sizeof(float));
			return false;
		};

		auto& erase = blendErase;
		erase.clear();
		std::vector<BindlessPlacement>* rowsOut = nullptr;
		const std::size_t slots = drawn.rows.Size();
		for (auto& [slot, entry] : rowBlends) {
			if (slot >= slots || entry.count == 0) {
				erase.push_back(slot);
				continue;
			}
			const bool atNewest = evaluate(entry);
			// A turned body is never still: it leaves the blend once the turn ends.
			const bool turned = turnBody(entry);
			if (entry.clock & kFirstPersonRow) {
				float local[12];
				ToCamera(place.r, place.e, current.data(), local);
				Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Member, slot, { local[3], local[7], local[11] });
			}
			const bool still = atNewest && !turned && std::memcmp(entry.Drawn(), current.data(), 12 * sizeof(float)) == 0;
			BindlessPlacement row = drawn.rows.Get()[slot];
			std::memcpy(row.world, current.data(), sizeof(row.world));
			std::memcpy(row.bound, current.data() + 12, sizeof(row.bound));
			std::memcpy(row.sunEntry, current.data() + 16, sizeof(row.sunEntry));
			std::memcpy(row.previousWorld, entry.Drawn(), sizeof(row.previousWorld));
			if (std::memcmp(&row, &drawn.rows.Get()[slot], sizeof(row)) != 0) {
				if (!rowsOut)
					rowsOut = &drawn.rows.Mutable();
				(*rowsOut)[slot] = row;
				drawn.rows.Mark(slot);
			}
			std::memcpy(entry.Drawn(), current.data(), kRowBlendWidth * sizeof(float));
			if (made)
				std::memcpy(made->worlds[slot].data(), entry.Sample(entry.count - 1), 12 * sizeof(float));
			// Drawn twice at the newest sample: the row is still and leaves the blend. A first-person member stays: the drawn camera
			// places it every render.
			if (still && !(entry.clock & kFirstPersonRow))
				erase.push_back(slot);
		}
		blendRows += rowBlends.size();
		for (const auto slot : erase)
			rowBlends.erase(slot);

		erase.clear();
		std::vector<PaletteRow>* palettesOut = nullptr;
		for (auto& [offset, entry] : blockBlends) {
			const std::uint32_t blockRows = entry.width / 4;
			const auto at = PaletteRowsOf(offset, blockRows);
			if (entry.count == 0 || std::size_t(at.previous) + blockRows > drawn.palettes.Size()) {
				erase.push_back(offset);
				continue;
			}
			const bool atNewest = evaluate(entry);
			const bool turned = turnBody(entry);
			const std::size_t valueBytes = std::size_t(entry.width) * sizeof(float);
			const bool still = atNewest && !turned && std::memcmp(entry.Drawn(), current.data(), valueBytes) == 0;
			const auto& held = drawn.palettes.Get();
			if (std::memcmp(held[at.current].v, current.data(), valueBytes) != 0 || std::memcmp(held[at.previous].v, entry.Drawn(), valueBytes) != 0) {
				if (!palettesOut)
					palettesOut = &drawn.palettes.Mutable();
				std::memcpy((*palettesOut)[at.current].v, current.data(), valueBytes);
				std::memcpy((*palettesOut)[at.previous].v, entry.Drawn(), valueBytes);
				drawn.palettes.MarkRange(at.current, 2ull * blockRows);
			}
			std::memcpy(entry.Drawn(), current.data(), valueBytes);
			if (made) {
				auto& rowsMade = made->blocks[offset];
				rowsMade.resize(blockRows);
				std::memcpy(rowsMade.data(), entry.Sample(entry.count - 1), valueBytes);
			}
			if (still && !(entry.clock & kFirstPersonRow))
				erase.push_back(offset);
		}
		blendBlocks += blockBlends.size();
		for (const auto offset : erase)
			blockBlends.erase(offset);
		// A turn's matrices: the value stays in the entry, where TurnDrawn takes it.
		erase.clear();
		for (auto& [slot, entry] : turnBlends) {
			const bool atNewest = evaluate(entry);
			const bool turnsBody = turnBody(entry);
			const std::size_t valueBytes = std::size_t(entry.width) * sizeof(float);
			const bool still = atNewest && !turnsBody && std::memcmp(entry.Drawn(), current.data(), valueBytes) == 0;
			std::memcpy(entry.Drawn(), current.data(), valueBytes);
			if (still && !(entry.clock & kFirstPersonRow))
				erase.push_back(slot);
		}
		blendRows += turnBlends.size();
		for (const auto slot : erase)
			turnBlends.erase(slot);
		newest = std::move(made);
		blendUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
	}

	void FrameValues::Impl::TurnDrawn(const Job& a_job)
	{
		// Without a drawn camera no world is drawn.
		if (turnedRows.empty() || !a_job.drawnCamera.valid)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.Turn");
		const auto start = std::chrono::steady_clock::now();
		const auto& camera = a_job.drawnCamera;
		const bool sameCamera = turnCamera.valid && std::memcmp(camera.rotation, turnCamera.rotation, sizeof(camera.rotation)) == 0 &&
		                        std::memcmp(camera.eye, turnCamera.eye, sizeof(camera.eye)) == 0;
		turnCamera = camera;
		RE::NiMatrix3 rotation;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				rotation.entry[i][j] = camera.rotation[i * 3 + j];
		const auto viewer = PlacementRows::Viewer::Of(rotation, { camera.eye[0], camera.eye[1], camera.eye[2] });
		std::vector<BindlessPlacement>* out = nullptr;
		std::vector<PaletteRow>* palettesOut = nullptr;
		std::vector<PaletteRow> previousPalette;
		std::uint64_t computed = 0;
		for (auto& [slot, entry] : turnedRows) {
			if (slot >= drawn.rows.Size())
				continue;
			const auto blend = turnBlends.find(slot);
			BindlessPlacement row = drawn.rows.Get()[slot];
			if (entry.drawn)
				std::memcpy(row.previousWorld, entry.world, sizeof(row.previousWorld));
			previousPalette = entry.palette;
			if (!sameCamera || entry.changed || blend != turnBlends.end()) {
				entry.palette.resize(PlacementRows::TurnPaletteRows(*entry.turn));
				PlacementRows::TurnTo(*entry.turn, blend != turnBlends.end() ? blend->second.Drawn() : entry.turn->front().data(), viewer, entry.world, entry.bound,
					entry.palette.empty() ? nullptr : entry.palette.front().v);
				// The render after a blend ends still has its last value to replace.
				entry.changed = blend != turnBlends.end();
				++computed;
			}
			std::memcpy(row.world, entry.world, sizeof(row.world));
			if (!entry.drawn)
				std::memcpy(row.previousWorld, entry.world, sizeof(row.previousWorld));
			// The block's rows hold the sampled bones, whose worlds are the last cull's: both halves are written over, whatever wrote them.
			if (const auto count = static_cast<std::uint32_t>(entry.palette.size()); count && entry.block != kNoObjectSlot) {
				if (!entry.drawn || previousPalette.size() != count)
					previousPalette = entry.palette;
				const auto at = PaletteRowsOf(entry.block, count);
				const std::size_t blockBytes = count * sizeof(PaletteRow);
				const auto& held = drawn.palettes.Get();
				if (std::size_t(at.current) + count <= held.size() && std::size_t(at.previous) + count <= held.size() &&
					(std::memcmp(&held[at.current], entry.palette.data(), blockBytes) != 0 || std::memcmp(&held[at.previous], previousPalette.data(), blockBytes) != 0)) {
					if (!palettesOut)
						palettesOut = &drawn.palettes.Mutable();
					std::memcpy(&(*palettesOut)[at.current], entry.palette.data(), blockBytes);
					std::memcpy(&(*palettesOut)[at.previous], previousPalette.data(), blockBytes);
					drawn.palettes.MarkRange(at.current, count);
					drawn.palettes.MarkRange(at.previous, count);
				}
			}
			entry.drawn = true;
			if (row.bound[3] != kHiddenBoundRadius)
				std::memcpy(row.bound, entry.bound, sizeof(row.bound));
			if (std::memcmp(&row, &drawn.rows.Get()[slot], sizeof(row)) == 0)
				continue;
			if (!out)
				out = &drawn.rows.Mutable();
			(*out)[slot] = row;
			drawn.rows.Mark(slot);
		}
		turnRows += turnedRows.size();
		turnComputed += computed;
		const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		turnUs += us;
		for (auto max = turnMaxUs.load(std::memory_order_relaxed); us > max && !turnMaxUs.compare_exchange_weak(max, us, std::memory_order_relaxed);) {}
	}

	void FrameValues::Impl::BuildLateRows(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.LatePoses");
		const auto newestSample = [](const ankerl::unordered_dense::map<std::uint32_t, Blend>& a_blends, std::uint32_t a_key) -> const float* {
			const auto it = a_blends.find(a_key);
			return it != a_blends.end() && it->second.count ? it->second.Sample(it->second.count - 1) : nullptr;
		};
		// Only plain kept movers, not first-person members or palette rows class items.
		const auto find = [&](const void* a_geometry, LatePoses::Location& a_at) {
			const auto it = moverAt.find(a_geometry);
			if (it == moverAt.end())
				return false;
			const auto& mover = keptMovers[it->second];
			if (!mover.live || mover.item.firstPerson || mover.item.itemClass != Api::FrameValueItemClass::None)
				return false;
			a_at = { mover.item.slot, mover.item.layerSlot, mover.item.boneOffset, mover.item.boneRows, newestSample(rowBlends, mover.item.slot),
				newestSample(rowBlends, mover.item.layerSlot), newestSample(blockBlends, mover.item.boneOffset) };
			return true;
		};
		LatePoses::BuildRows(*a_job.latePlan, find, drawn.rows.Get(), drawn.palettes.Get(), lateRows);
	}

	void FrameValues::Impl::MarkLateDirty()
	{
		for (const auto& [first, count] : lateDirtyPlacements)
			drawn.rows.MarkRange(first, count);
		for (const auto& [first, count] : lateDirtyPalettes)
			drawn.palettes.MarkRange(first, count);
		lateDirtyPlacements.clear();
		lateDirtyPalettes.clear();
	}

	void FrameValues::Impl::HoldFields(const Job& a_job, std::vector<org::StreamingUploadRange>& a_overrides)
	{
		const std::uint64_t shadingUnits = a_job.targets[static_cast<std::size_t>(FrameValueBuffer::Shading)].units;
		for (auto it = heldFields.begin(); it != heldFields.end();) {
			auto& held = it->second;
			const std::size_t b = kFrameValueBuffers + held.pool;
			const std::uint64_t slot = it->first / Extensions::kShadingRowFields;
			if (b < a_job.targets.size() && held.row < a_job.targets[b].units) {
				// The version holds the row now, so the value goes out, again if an earlier upload sent the held bytes.
				if (held.sent && slot < drawn.shading.Size())
					drawn.shading.Mark(static_cast<std::size_t>(slot));
				it = heldFields.erase(it);
				continue;
			}
			++fieldsHeld;
			const auto& range = kShadingFieldRanges[it->first % Extensions::kShadingRowFields];
			if (slot < drawn.shading.Size() && slot < shadingUnits) {
				a_overrides.push_back({ held.previous.data(), range.bytes, static_cast<std::size_t>(slot) * sizeof(BindlessShading) + range.offset });
				held.sent = true;
			}
			++it;
		}
		std::ranges::sort(a_overrides, {}, &org::StreamingUploadRange::dstOffset);
	}

	template <class Call>
	void FrameValues::Impl::ForEachRegistered(const Job& a_job, Pools a_pools, Call&& a_call)
	{
		struct Owner
		{
			Impl& impl;
			const Job& job;
		} owner{ *this, a_job };
		const auto send = [](void* a_owner, std::size_t a_pool, std::size_t a_count, std::uint64_t a_contentEpoch, const void* a_view,
							  Api::FrameRowSetProducer::EmitRowsFn a_emit) {
			auto& [impl, job] = *static_cast<Owner*>(a_owner);
			if (const std::size_t b = kFrameValueBuffers + a_pool; b < job.targets.size() && a_count > job.targets[b].units)
				impl.rowsPastVersion += a_count - job.targets[b].units;
			impl.GatherPool(job, a_pool, a_contentEpoch, a_view, a_emit);
		};
		for (std::size_t i = 0; i < a_job.registered.size(); ++i) {
			const bool perRender = registered[i].entry->perRender;
			if ((a_pools == Pools::GameSide && perRender) || (a_pools == Pools::RenderSide && !perRender))
				continue;
			// A GPU-written row set has no sample or send.
			if (registered[i].entry->gpuWritten)
				continue;
			const auto& part = a_job.registered[i];
			Api::FrameRowSetProducer producer;
			producer.seq = a_job.seq;
			producer.globals = a_job.globals.get();
			producer.scene = a_job.scene.get();
			producer.input = &part.input;
			if (a_job.upload && kFrameValueBuffers + i < a_job.targets.size())
				producer.rows = a_job.targets[kFrameValueBuffers + i].units;
			producer.oldestContentEpoch = part.oldestContentEpoch;
			producer.kickedSeq = a_job.upload ? &kickedSeq : &sampleKicked;
			producer.send = send;
			producer.owner = &owner;
			producer.pool = i;
			producer.seeded = &seeded;
			a_call(*registered[i].entry, producer);
		}
	}

	void FrameValues::Impl::Upload(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Upload");
		GatherAll(a_job);
		if (WriteScatter(a_job))
			return;
		// The runs outgrew the table Kick sized. The kept arrays hold every row current, so each version sent whole is right too,
		// and it takes few runs. It always fits: no send passes its version, and the own region or the lent overflow holds the bound.
		if (wholeResends++ == 0)
			logger::warn("[DCLF] frame values {}: {} runs outgrew the scatter's table ({} entries); this upload sends every version whole", a_job.seq,
				scatterPieces.size(), a_job.layout.tableEntries);
		sendWhole = true;
		GatherAll(a_job);
		sendWhole = false;
		if (!WriteScatter(a_job))
			throw std::runtime_error(fmt::format("its whole versions ({} pieces) do not fit the staging Kick sized ({} table entries and {} bytes, overflow {} and {})",
				scatterPieces.size(), a_job.layout.tableEntries, a_job.layout.dataBytes, a_job.overflow ? a_job.overflowLayout.tableEntries : 0,
				a_job.overflow ? a_job.overflowLayout.dataBytes : 0));
	}

	void FrameValues::Impl::GatherAll(const Job& a_job)
	{
		scatterPieces.clear();
		gathered = 0;
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.placements");
			Gather(a_job, FrameValueBuffer::Placements, drawn.rows);
		}
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.palettes");
			Gather(a_job, FrameValueBuffer::Palettes, drawn.palettes);
		}
		// The next build marks the late rows changed, so the twins are sent the frame's rows there again. Overrides past the version wait.
		const auto inVersion = [&](FrameValueBuffer a_buffer, std::uint64_t a_endRow) { return a_endRow <= a_job.targets[static_cast<std::size_t>(a_buffer)].units; };
		if (a_job.latePlan) {
			DCLF_ZONE("CS.DCLF.FrameValues.Send.latePlacements");
			auto& overrides = overrideRanges;
			overrides.clear();
			for (std::size_t i = 0; i < lateRows.placements.size(); ++i) {
				const std::uint32_t slot = lateRows.placementSlots[i];
				lateDirtyPlacements.emplace_back(slot, 1u);
				if (inVersion(FrameValueBuffer::PlacementsLate, std::uint64_t(slot) + 1))
					overrides.push_back({ &lateRows.placements[i], sizeof(BindlessPlacement), std::size_t(slot) * sizeof(BindlessPlacement) });
			}
			std::ranges::sort(overrides, {}, &org::StreamingUploadRange::dstOffset);
			Gather(a_job, FrameValueBuffer::PlacementsLate, drawn.rows, overrides);
		}
		if (a_job.latePlan) {
			DCLF_ZONE("CS.DCLF.FrameValues.Send.latePalettes");
			auto& overrides = overrideRanges;
			overrides.clear();
			std::size_t at = 0;
			for (const auto& [first, count] : lateRows.paletteRuns) {
				lateDirtyPalettes.emplace_back(first, count);
				if (inVersion(FrameValueBuffer::PalettesLate, std::uint64_t(first) + count))
					overrides.push_back({ &lateRows.palettes[at], std::size_t(count) * sizeof(PaletteRow), std::size_t(first) * sizeof(PaletteRow) });
				at += count;
			}
			std::ranges::sort(overrides, {}, &org::StreamingUploadRange::dstOffset);
			Gather(a_job, FrameValueBuffer::PalettesLate, drawn.palettes, overrides);
		}
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.shading");
			auto& overrides = overrideRanges;
			overrides.clear();
			HoldFields(a_job, overrides);
			auto owners = std::make_shared<ResourceOwners>();
			owners->reserve(fieldOwners.size());
			for (const auto& [key, owner] : fieldOwners)
				owners->push_back(owner);
			a_job.fieldResources->push_back(owners);
			Gather(a_job, FrameValueBuffer::Shading, drawn.shading, overrides);
			pendingOwners = std::move(owners);
		}
		// Tracy zone names are static, so the row set's name goes in the zone text.
		ForEachRegistered(a_job, Pools::All, [](const Extensions::FrameRowSetEntry& a_entry, Api::FrameRowSetProducer& a_producer) {
			DCLF_ZONE("CS.DCLF.FrameValues.Send.Registered");
			ZoneText(a_entry.name.data(), a_entry.name.size());
			a_entry.send(a_producer);
		});
	}

	FrameValues::FrameValues() :
		impl(std::make_unique<Impl>())
	{}

	FrameValues::~FrameValues() = default;

	FrameValues& FrameValues::Get()
	{
		static FrameValues values;
		return values;
	}

	void FrameValues::Impl::FrameStartRegistered(const std::shared_ptr<const FrameGlobals>& a_globals, bool a_perRender)
	{
		const Api::FrameRowSetFrameStart start{ a_globals };
		const auto& building = Snapshot::Building();
		const auto id = StallProbe::On() && building ? building->id : 0;
		for (const auto& entry : Extensions::RegisteredRowSets())
			if (entry.frameStart && entry.perRender == a_perRender) {
				const auto begin = id ? StallProbe::ClockNs() : 0;
				entry.frameStart(start);
				if (id)
					StallProbe::OnGroupPart(StallProbe::GroupPart::KickStep, begin, StallProbe::ClockNs(), id, 100, 0, entry.name.c_str());
			}
	}

	void FrameValues::Impl::ApplyRootViewPlans(const std::vector<std::shared_ptr<const Plan>>& a_plans)
	{
		for (const auto& applied : a_plans) {
			if (!applied)
				continue;
			auto release = [](Plan::Item& a_item) {
				ReleaseLater(a_item.geometry);
				ReleaseLater(a_item.listedRoot);
			};
			if (applied->reset) {
				for (auto& [geometry, item] : rootViewMovers)
					release(item);
				rootViewMovers.clear();
			}
			for (const void* geometry : applied->moversLeft)
				if (const auto it = rootViewMovers.find(geometry); it != rootViewMovers.end()) {
					release(it->second);
					rootViewMovers.erase(it);
				}
			for (const auto& item : applied->movers) {
				if (!item.geometry)
					continue;
				const auto it = rootViewMovers.find(item.geometry.get());
				if (it != rootViewMovers.end()) {
					release(it->second);
					if (item.firstPerson)
						it->second = item;
					else
						rootViewMovers.erase(it);
				} else if (item.firstPerson) {
					rootViewMovers.emplace(item.geometry.get(), item);
				}
			}
		}
	}

	void FrameValues::Impl::QueuePlans(std::vector<std::shared_ptr<const Plan>>& a_plans)
	{
		for (auto& queued : a_plans)
			if (queued) {
				unsampled.push_back(queued);
				plan = std::move(queued);
				++planSerial;
			}
	}

	void FrameValues::Impl::MakeRegistered()
	{
		const auto entries = Extensions::RegisteredRowSets();
		registered = std::make_unique<Registered[]>(entries.size());
		for (std::size_t i = 0; i < entries.size(); ++i) {
			registered[i].entry = &entries[i];
			poolRefLatches.push_back(std::make_shared<RenderGraph::RefLatch>());
		}
		registeredIndex.assign(entries.size(), 0u);
		registeredCount = entries.size();
		confirmed.assign(kFrameValueBuffers + entries.size(), {});
		pending.assign(kFrameValueBuffers + entries.size(), {});
		if (confirmed.size() > 64)
			::RenderGraph::Fatal("Drawcall Limit Fix", "more frame row sets than the upload job's gathered mask holds");
	}

	void FrameValues::Impl::KickRegistered(Job& a_job, const FrameGlobals* a_globals, bool a_perRender)
	{
		const std::size_t count = registeredCount;
		if (count != Extensions::RegisteredRowSets().size())
			::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values were made before every feature registered its pools");
		a_job.registered.resize(count);
		const Api::FrameRowSetKick kick{ a_job.seq, a_globals, a_job.shadingSlots };
		for (std::size_t i = 0; i < count; ++i) {
			if (registered[i].entry->perRender != a_perRender)
				continue;
			a_job.registered[i].input = registered[i].entry->kick(kick).input;
		}
	}

	void FrameValues::Impl::SampleRootViews(const std::vector<std::shared_ptr<const Plan>>& a_plans, const SetSnapshot& a_claims, std::vector<RootViewSample>& a_out)
	{
		// First person's write point: the main thread updates the first-person skeleton and nothing else writes it, so its rows and
		// palettes are read here, on that thread, after its update and before Main::Draw moves the skeleton.
		const Engine::LiveReads::HookScope hook;
		std::vector<const void*> watched;
		if (SkinPartitionWatch::Any())
			SkinPartitionWatch::Collect(watched);
		std::vector<std::uint8_t> taken;
		const std::uint8_t rootPhases = Extensions::Views().rootPhases;
		auto take = [&](const Plan::Item& a_item) {
			if (!a_item.firstPerson || !a_item.geometry || a_item.slot == kNoObjectSlot || !(a_claims.PhasesOf(a_item.geometry.get()) & rootPhases))
				return;
			if (taken.size() <= a_item.slot)
				taken.resize(a_item.slot + 1, 0);
			if (std::exchange(taken[a_item.slot], 1))
				return;
			auto& sample = a_out.emplace_back();
			sample.slot = a_item.slot;
			sample.layerSlot = a_item.layerSlot;
			sample.slotGeneration = a_item.slotGeneration;
			sample.layerGeneration = a_item.layerGeneration;
			sample.geometry = a_item.geometry.get();
			auto& geometry = *a_item.geometry;
			sample.turn = SampleRow(geometry, a_item.listedRoot.get(), geometry.GetGeometryRuntimeData().shaderProperty.get(), sample.row);
			if (a_item.layerSlot != kNoObjectSlot) {
				sample.layer = sample.row;
				StoreFadeNode(geometry, LayerPropertyOf(geometry), sample.layer.lodFadeNode);
			}
			if (!a_item.boneRows)
				return;
			sample.boneOffset = a_item.boneOffset;
			sample.boneRows = a_item.boneRows;
			sample.blockGeneration = a_item.blockGeneration;
			if (a_item.skinPartition && std::ranges::find(watched, a_item.skinPartition) != watched.end())
				SkinPartitionWatch::NoteHolder(&geometry, a_item.skinPartition);
			const float* current = nullptr;
			const float* previous = nullptr;
			if (!DCLF::SkinPalettes::Sample(geometry, a_item.boneRows, current, previous))
				return;
			const auto* currentRows = reinterpret_cast<const PaletteRow*>(current);
			const auto* previousRows = reinterpret_cast<const PaletteRow*>(previous);
			sample.current.assign(currentRows, currentRows + a_item.boneRows);
			sample.previous.assign(previousRows, previousRows + a_item.boneRows);
		};
		for (const auto& [geometry, item] : rootViewMovers)
			take(item);
		for (auto it = a_plans.rbegin(); it != a_plans.rend(); ++it)
			if (*it)
				for (const auto& item : (*it)->written)
					take(item);
	}

	void FrameValues::CaptureDeriveNodes(std::vector<ShadingItem>& a_shading)
	{
		const Engine::LiveReads::HookScope hook;
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const std::array<std::byte, kDeriveNodeBytes>>> copies;
		for (auto& item : a_shading) {
			auto* property = item.property.get();
			if (!property || !item.geometry || Extensions::PortOfRtti(property->GetRTTI()) || !Extensions::DerivesShading(property->flags.underlying()))
				continue;
			const auto* fadeNode = Engine::Lifetime::FadeNodeOf(*item.geometry, property);
			if (!fadeNode || fadeNode == Engine::EmptyFadeNode())
				continue;
			auto& copy = copies[fadeNode];
			if (!copy) {
				auto bytes = std::make_shared<std::array<std::byte, kDeriveNodeBytes>>();
				std::memcpy(bytes->data(), static_cast<const void*>(fadeNode), kDeriveNodeBytes);
				copy = std::move(bytes);
			}
			item.fadeNodeCopy = copy;
		}
	}

	struct FrameValues::RootViews
	{
		std::vector<Impl::RootViewSample> samples;
	};

	std::shared_ptr<FrameValues::RootViews> FrameValues::TakeRootViews(const std::vector<std::shared_ptr<const PlacementPlan>>& a_plans,
		const SetSnapshot* a_claims)
	{
		auto& s = *impl;
		s.ApplyRootViewPlans(a_plans);
		auto views = std::make_shared<RootViews>();
		if (a_claims)
			s.SampleRootViews(a_plans, *a_claims, views->samples);
		// The frame values' input point is a main-thread write point: the skins the sampling jobs named are read here.
		SkinPartitionWatch::CheckHolders();
		MaterialWrites::ReadAfterSetters();
		return views;
	}

	std::uint64_t FrameValues::KickSample(std::vector<std::shared_ptr<const PlacementPlan>> a_plans, std::vector<ShadingItem> a_shading,
		std::vector<ShadingFieldValue> a_fieldValues, std::shared_ptr<const FrameGlobals> a_globals, std::shared_ptr<RootViews> a_rootViews)
	{
		auto& s = *impl;
		const auto& kickBuilding = Snapshot::Building();
		const StallProbe::GroupPartScope kickPart(StallProbe::GroupPart::Kick, kickBuilding ? kickBuilding->id : 0);
		const auto kickId = kickBuilding ? kickBuilding->id : 0;
		std::optional<StallProbe::GroupPartScope> kickStep(std::in_place, StallProbe::GroupPart::KickStep, kickId);
		TracyCZoneN(kStart, "CS.DCLF.FV.K.FrameStartRegistered", true);
		// Runs whether or not the ticket has a sampling job. The game-side row sets' frame starts come first: their kicks take what they read.
		Impl::FrameStartRegistered(a_globals, false);
		TracyCZoneEnd(kStart);
		// The perRender row sets' frame starts feed only the renders' uploads, so they run after the sampling job is dispatched: the copy
		// group's start does not wait for them (texture transforms read every installed entry, which is slow).
		struct PerRenderFrameStarts
		{
			const std::shared_ptr<const FrameGlobals>& globals;
			~PerRenderFrameStarts()
			{
				DCLF_ZONE("CS.DCLF.FV.K.FrameStartPerRender");
				Impl::FrameStartRegistered(globals, true);
			}
		} perRenderFrameStarts{ a_globals };
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(1);
		TracyCZoneN(kPlans, "CS.DCLF.FV.K.Plans", true);
		// Untaken items first since they are older, then this ticket's.
		s.unsampledShading.insert(s.unsampledShading.end(), std::make_move_iterator(a_shading.begin()), std::make_move_iterator(a_shading.end()));
		s.unsampledFieldValues.insert(s.unsampledFieldValues.end(), a_fieldValues.begin(), a_fieldValues.end());
		s.QueuePlans(a_plans);
		TracyCZoneEnd(kPlans);
		// Startup tickets come before the upload queue exists, so their inputs wait for the first sampling job.
		if (!Available())
			return s.sampleSeq;
		TracyCZoneN(kJob, "CS.DCLF.FV.K.SampleJob", true);
		// Plans hold engine references, so they are released here, in the game half, once their job is done.
		const auto sampled = s.sampledSeq.load(std::memory_order_acquire);
		while (!s.plans.empty() && s.plans.front().first <= sampled)
			s.plans.pop_front();
		static const Plan kEmpty{};
		const std::uint64_t seq = ++s.sampleSeq;
		s.sampleKicked.store(seq, std::memory_order_release);
		Impl::Job job;
		job.seq = seq;
		job.plan = s.plan ? s.plan.get() : &kEmpty;
		job.planSerial = s.plan ? s.planSerial : 0;
		// Held until the job is done.
		for (auto& unsampled : s.unsampled) {
			job.written.push_back(unsampled.get());
			s.plans.emplace_back(seq, std::move(unsampled));
		}
		s.unsampled.clear();
		job.shadingItems = std::exchange(s.unsampledShading, {});
		job.fieldValues = std::exchange(s.unsampledFieldValues, {});
		job.shadingSlots = job.plan->slots;
		for (const auto& item : job.shadingItems)
			if (item.slot != kNoObjectSlot)
				job.shadingSlots = std::max<std::size_t>(job.shadingSlots, std::size_t(item.slot) + 1);
		for (const auto& value : job.fieldValues)
			if (value.slot != kNoObjectSlot)
				job.shadingSlots = std::max<std::size_t>(job.shadingSlots, std::size_t(value.slot) + 1);
		job.globals = a_globals;
		job.mainOnly = Simulation::Lane::MainOnlyPass();
		job.npcGeneration = job.mainOnly ? Simulation::NpcGeneration() : 0;
		job.sim = kickBuilding ? kickBuilding->sim : nullptr;
		// The presentation blend's sample times: Main records at the snapshot's capture, Lane records at their step's lane time. None while
		// the snapshot has Motion Interpolation off. The snapshot's first-person anchor is taken either way: first-person members are
		// placed at the drawn first-person eye relative to it.
		const auto* sample = kickBuilding ? &Snapshot::GameCameraAccess::Sample(*kickBuilding) : nullptr;
		if (sample && sample->valid) {
			const auto& view = sample->view;
			job.times.camera = Impl::BlendCameraOf(view.rotation, sample->hasFirstPersonEye ? sample->firstPersonEye : view.position);
			job.times.haveCamera = true;
		}
		if (kickBuilding && kickBuilding->motionInterp) {
			namespace Presentation = Snapshot::PresentationClock;
			if (sample->valid && sample->timeNs)
				job.times.clock[static_cast<std::size_t>(Presentation::Clock::Main)] = Presentation::MainTime(*kickBuilding);
			if (job.sim)
				job.times.clock[static_cast<std::size_t>(Presentation::Clock::Lane)] = Presentation::LaneTime(*job.sim);
		}
		// Before the job takes its place on the chain, so an upload kicked after it sees the slots.
		for (auto held = s.shadingSlots.load(std::memory_order_relaxed);
			job.shadingSlots > held && !s.shadingSlots.compare_exchange_weak(held, job.shadingSlots, std::memory_order_acq_rel);) {}
		TracyCZoneEnd(kJob);
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(2);
		TracyCZoneN(kReg, "CS.DCLF.FV.K.KickRegistered", true);
		s.KickRegistered(job, a_globals.get(), false);
		TracyCZoneEnd(kReg);
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(3);
		TracyCZoneN(kRoot, "CS.DCLF.FV.K.PaletteKicksAndRootViews", true);
		for (std::size_t c = 0; c < job.paletteInputs.size(); ++c)
			if (const auto* entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1)); entry && entry->contribution.kick)
				entry->contribution.kick({ seq, job.paletteInputs[c] });
		// The first-person members the game half sampled before Main::Draw's first-person shift (FUN_1414cb020).
		if (a_rootViews)
			job.rootViewSamples = std::move(a_rootViews->samples);
		TracyCZoneEnd(kRoot);
		if (s.plan)
			s.plans.emplace_back(seq, s.plan);
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(4);
		DCLF_ZONE("CS.DCLF.FV.K.DispatchSample");
		// The stall probe's movement table: the rows this job reads belong to the snapshot being built.
		const auto& building = Snapshot::Building();
		const std::uint64_t snapshotId = StallProbe::On() && building ? building->id : 0;
		auto pending = std::make_shared<Impl::PendingSample>();
		pending->job = std::move(job);
		pending->snapshotId = snapshotId;
		// Its place in kick order first, then its two conditions, which may already hold: the job's scene table and the copy group's start.
		s.chain.PushSampling(seq, [&s, pending](std::uint64_t a_chain) {
			pending->job.chain = a_chain;
			if (pending->snapshotId)
				pending->dispatchNs = StallProbe::ClockNs();
			// RunSample ends the member once the engine reads are done; the release here covers a job that never reached them.
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(SceneScheduler::Scope(), "frame values sampling", [&s, pending](const auto&) {
					s.RunPendingSample(*pending);
					pending->member.Release();
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' sampling was refused by DCLF's executor");
		});
		const auto meet = [&s, seq](ValuesChain::Condition a_condition) {
			if (!s.chain.Meet(seq, a_condition))
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the frame values' sampling job {} is not on the chain when its conditions are met", seq));
		};
		// After the plans were adopted: what they name is in the table.
		if (const auto table = ScenePublish::SendCut())
			table->WhenMade([pending, meet](const std::shared_ptr<const ScenePublish::SceneTable>& a_table) {
				pending->job.scene = a_table;
				meet(ValuesChain::Condition::Table);
			});
		else
			meet(ValuesChain::Condition::Table);
		const bool joined = Snapshot::CopyGroup::Join([pending, meet](Snapshot::CopyGroup::Member a_member) {
			pending->member = std::move(a_member);
			meet(ValuesChain::Condition::Group);
		});
		if (!joined)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' sampling was kicked while no copy group collected (the game half opens one first)");
		return seq;
	}

	void FrameValues::Impl::RunPendingSample(PendingSample& a_pending)
	{
		auto& job = a_pending.job;
		const auto snapshotId = a_pending.snapshotId;
		if (snapshotId)
			StallProbe::OnLookHop(StallProbe::LookHop::SampleIn, 0.0f, 0.0f, snapshotId);
		const auto startNs = snapshotId ? StallProbe::ClockNs() : 0;
		const auto cycles = snapshotId ? StallProbe::ThreadCycles() : 0;
		t_partSnapshot = snapshotId;
		RunSample(job, a_pending.member);
		t_partSnapshot = 0;
		if (snapshotId) {
			StallProbe::OnLookHop(StallProbe::LookHop::SampleOut, 0.0f, 0.0f, snapshotId);
			StallProbe::OnGroupPart(StallProbe::GroupPart::SampleJob, a_pending.dispatchNs, StallProbe::ClockNs(), snapshotId,
				static_cast<std::uint32_t>((startNs - a_pending.dispatchNs) / 1000), 0, nullptr, StallProbe::ThreadCycles() - cycles);
		}
		// Engine references go to the render thread, never dropped on a worker.
		for (auto& item : job.shadingItems)
			if (item.property)
				EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.property)));
	}

	bool FrameValues::Kick(std::shared_ptr<const FrameGlobals> a_globals, std::uint64_t a_ticketSample)
	{
		auto& s = *impl;
		s.kicked = false;
		TracyCZoneN(kBind, "CS.DCLF.FV.K.BindAndRetire", true);
		s.RetireFieldOwners();
		// Whether an epoch took the last kick's scatter, which tells its upload's successor what the versions hold.
		const bool lastScattered = s.scatterHeader && s.scatterTaken;
		s.scatterHeader.reset();
		s.scatterTaken = false;
		s.late.active = false;
		TracyCZoneEnd(kBind);
		auto* host = RenderGraphRuntime::Get().Host();
		auto timeline = RenderGraphRuntime::Get().FrameWaitTimeline();
		if (!host || !timeline) {
			if (host)
				host->SetFrameWaitValue(0);
			// With no backing leased, no index can name a backing the pool may release. The versions are the set's.
			s.late.plan = nullptr;
			frameIndex = paletteIndex = shadingIndex = 0;
			std::fill(s.registeredIndex.begin(), s.registeredIndex.end(), 0u);
			s.targets.clear();
			if (!s.unavailableLogged && s.seq) {
				s.unavailableLogged = true;
				logger::error("[DCLF] frame values unavailable ({}): DCLF's draws have no placements", !host ? "no render graph" : "no frame wait timeline");
			}
			return false;
		}
		TracyCZoneN(kJob, "CS.DCLF.FV.K.Job", true);
		const std::uint64_t seq = ++s.seq;
		s.kickedSeq.store(seq, std::memory_order_release);
		if (StallProbe::On())
			StallProbe::OnValuesKick(seq);
		Impl::Job job;
		job.upload = true;
		job.seq = seq;
		// Its shading slots were raised by every sampling job kicked before it. Its chain place comes at its dispatch.
		job.fieldResources = s.frameFieldOwners = std::make_shared<Impl::ResourceOwners>();
		job.shadingSlots = s.shadingSlots.load(std::memory_order_acquire);
		job.globals = a_globals;
		job.ticketSample = a_ticketSample;
		// The render's presentation values. The frame camera's take starts the render's presentation clocks, so make sure it ran.
		if (Snapshot::PresentationClock::Available() && Snapshot::FrameCamera::Owned()) {
			const auto& drawnCamera = Snapshot::FrameCamera::View();
			job.present = Snapshot::PresentationClock::Current();
			if (drawnCamera.valid) {
				RE::NiPoint3 eye = drawnCamera.position;
				Snapshot::FrameCamera::FirstPersonEye(eye);
				job.place = Impl::BlendCameraOf(drawnCamera.rotation, eye);
				job.havePlace = true;
			}
			job.bodyTurn = Snapshot::FrameCamera::PlayerBodyTurn();
		}
		// The camera the render draws with faces the held class blocks (late look and the presentation blend move it off the game's).
		if (Snapshot::FrameCamera::Owned())
			if (const auto& drawnCamera = Snapshot::FrameCamera::View(); drawnCamera.valid) {
				for (int i = 0; i < 3; ++i)
					for (int j = 0; j < 3; ++j)
						job.drawnCamera.rotation[i * 3 + j] = drawnCamera.rotation.entry[i][j];
				job.drawnCamera.eye[0] = drawnCamera.position.x;
				job.drawnCamera.eye[1] = drawnCamera.position.y;
				job.drawnCamera.eye[2] = drawnCamera.position.z;
				job.drawnCamera.valid = true;
			}
		job.viewBatches = viewBatches;
		job.forwardRows = std::exchange(forwardRows, nullptr);
		job.lastScattered = lastScattered;
		// The adopted set's versions, which the frame's draws read and the job writes. Adoption came at the frame's Begin.
		s.targets.assign(kFrameValueBuffers + s.registeredCount, {});
		IndirectDraws::Get().AdoptedFrameValues(s.targets);
		job.targets = s.targets;
		// The upload's staging, made here: the scatter's batch is submitted waiting for the job's signal, and the GPU can read memory
		// made after a submission only in later ones (FrameArena). The header has the targets now, the chunk count once the job wrote
		// the table and rows. Zero chunks copy nothing. The latch keeps the region for the run that takes it.
		s.ReserveStaging(job);
		s.scatterHeader = job.header;
		TracyCZoneEnd(kJob);
		TracyCZoneN(kReg, "CS.DCLF.FV.K.KickRegistered", true);
		s.KickRegistered(job, a_globals.get(), true);
		TracyCZoneEnd(kReg);
		TracyCZoneN(kLease, "CS.DCLF.FV.K.LatePoses", true);
		// The late twins are always in the set. A frame with a plan writes them and draws from them after the depth commit.
		s.late.active = s.late.plan && s.targets[static_cast<std::size_t>(FrameValueBuffer::PlacementsLate)].srvIndex &&
		                s.targets[static_cast<std::size_t>(FrameValueBuffer::PalettesLate)].srvIndex;
		job.latePlan = s.late.active ? std::move(s.late.plan) : nullptr;
		s.late.plan = nullptr;
		TracyCZoneEnd(kLease);
		job.timeline = std::move(timeline);
		DCLF_ZONE("CS.DCLF.FV.K.Dispatch");
		frameIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::Placements)].srvIndex;
		paletteIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::Palettes)].srvIndex;
		shadingIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::Shading)].srvIndex;
		for (std::size_t i = 0; i < s.registeredIndex.size(); ++i)
			s.registeredIndex[i] = s.targets[kFrameValueBuffers + i].srvIndex;
		// Batches submitted from here wait for the frame's values. The upload job always signals.
		host->SetFrameWaitValue(seq);
		s.kicked = true;
		auto upload = std::make_shared<Impl::Job>(std::move(job));
		s.chain.PushUpload(a_ticketSample, [&s, upload](std::uint64_t a_chain) {
			upload->chain = a_chain;
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(SceneScheduler::Scope(), "frame values", [&s, upload](const auto&) {
					s.RunUpload(*upload);
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' producer was refused by DCLF's executor");
		});
		return true;
	}

	void FrameValues::SetLatePoses(std::shared_ptr<const LatePoses::FramePlan> a_plan)
	{
		impl->late.plan = std::move(a_plan);
	}

	void FrameValues::UseLatePoses()
	{
		auto& s = *impl;
		if (!s.kicked || !s.late.active)
			return;
		frameIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::PlacementsLate)].srvIndex;
		paletteIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::PalettesLate)].srvIndex;
	}

	void FrameValues::SetBuffers(FrameValueBuffers a_buffers)
	{
		const std::lock_guard lock(impl->setBuffersLock);
		impl->setBuffers = std::move(a_buffers);
	}

	FrameValueBuffers FrameValues::Buffers() const
	{
		const std::lock_guard lock(impl->setBuffersLock);
		return impl->setBuffers;
	}

	std::shared_ptr<const org::LatchBlock> FrameValues::ScatterLatch()
	{
		std::call_once(impl->scatterLatchMade, [this] { impl->scatterLatch = org::LatchBlock::Create("cs.dclf.frame-values.scatter", FrameValuesScatter::kLatchBytes); });
		return impl->scatterLatch;
	}

	void FrameValues::LatchScatter(const org::RunRef& a_run)
	{
		auto& s = *impl;
		if (!s.kicked || !s.scatterHeader || s.scatterTaken) {
			// A run that skips the scatter reads a zero latch. The block is cleared before each submission, so this write only
			// makes the skip explicit. A header named here after its chunk took other staging would be read as targets.
			if (const auto latch = ScatterLatch()) {
				constexpr std::uint32_t kNone[2]{};
				latch->Write(a_run, 0, std::as_bytes(std::span(kNone)));
			}
			return;
		}
		const auto latch = ScatterLatch();
		if (!latch)
			return;
		const std::uint32_t words[2]{ s.scatterHeader->srvIndex, static_cast<std::uint32_t>(s.scatterHeader->offset) };
		latch->Write(a_run, 0, std::as_bytes(std::span(words)), s.scatterHeader);
		s.scatterTaken = true;
	}

	bool FrameValues::ScatterTaken() const
	{
		return impl->scatterTaken;
	}

	void FrameValues::ReturnScatter()
	{
		impl->scatterTaken = false;
	}

	void FrameValues::DeclareReads(org::RenderPassBuilder& a_builder, std::uint32_t a_sets)
	{
		DeclareReadsExcept(a_builder, a_sets, ~std::size_t(0));
	}

	void FrameValues::DeclareRowSetWrite(org::RenderPassBuilder& a_builder, Api::FrameRowSetId a_pool, std::uint32_t a_sets, RenderGraph::DeclaredRefs& a_out)
	{
		const auto buffers = Buffers();
		const std::size_t set = a_pool ? kFrameValueBuffers + a_pool.index : ~std::size_t(0);
		// A pass declares a buffer for one access, so the written pool is not also declared read.
		DeclareReadsExcept(a_builder, a_sets, set);
		if (set >= buffers.size() || !buffers[set] || a_pool.index >= impl->poolRefLatches.size())
			return;
		RenderGraph::DeclareRef(a_builder, *buffers[set], RenderGraph::RefAccess::Write, fmt::format("frame value pool {}", a_pool.index),
			impl->poolRefLatches[a_pool.index], a_out);
	}

	void FrameValues::DeclareReadsExcept(org::RenderPassBuilder& a_builder, std::uint32_t a_sets, std::size_t a_skip)
	{
		// The scene set's buffers, with the late twins a pass may read after the depth commit.
		const auto set = Buffers();
		if (set.empty())
			return;
		const auto declare = [&](std::size_t a_set) {
			if (a_set < set.size() && a_set != a_skip && set[a_set])
				a_builder.ShaderResource(*set[a_set]);
		};
		const auto declareSet = [&](FrameValueBuffer a_buffer) { declare(static_cast<std::size_t>(a_buffer)); };
		if (a_sets & kReadPlacements) {
			declareSet(FrameValueBuffer::Placements);
			declareSet(FrameValueBuffer::PlacementsLate);
		}
		if (a_sets & kReadPalettes) {
			declareSet(FrameValueBuffer::Palettes);
			declareSet(FrameValueBuffer::PalettesLate);
		}
		if (a_sets & kReadShading)
			declareSet(FrameValueBuffer::Shading);
		if (a_sets & kReadRowSets)
			for (std::size_t i = kFrameValueBuffers; i < set.size(); ++i)
				declare(i);
	}

	rhi::TimelinePoint FrameValues::FrameWaitPoint() const
	{
		auto* host = RenderGraphRuntime::Get().Host();
		const auto timeline = RenderGraphRuntime::Get().FrameWaitTimeline();
		const std::uint64_t value = host && impl->kicked ? host->FrameWaitValue() : 0;
		if (!value || !timeline || !*timeline)
			return {};
		return { (*timeline)->GetHandle(), value };
	}

	std::shared_ptr<org::VersionedBuffer> FrameValues::FrameWaitBuffer()
	{
		auto& s = *impl;
		std::call_once(s.frameWaitBufferMade, [&s] {
			const auto make = [](const char* a_name) {
				auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, 1, 4, false);
				buffer->SetName(a_name);
				buffer->Materialize();
				return buffer;
			};
			// The stand-in is what declarations resolve to. The one version it ever has is never read.
			s.frameWaitBuffer = org::VersionedBuffer::CreateLateBound(make("cs.dclf.frame-values.wait.stand-in"), org::VersionedBuffer::LateReady::FrameWait);
			(void)s.frameWaitBuffer->PublishLate(make("cs.dclf.frame-values.wait"));
		});
		return s.frameWaitBuffer;
	}

	void FrameValues::EndFrame()
	{
		auto& s = *impl;
		if (!s.kicked)
			return;
		s.kicked = false;
		// The render is done reading its rows. A job still running keeps them; the next one replaces them after the next Kick.
		if (s.done.load(std::memory_order_acquire) >= s.seq) {
			s.renderRows.reset();
			s.renderPalettes.reset();
			s.renderShading.reset();
			s.renderNewest.reset();
		}
		s.RetireFieldOwners();
	}

	bool FrameValues::ProducerDone(bool a_wait) const
	{
		auto& s = *impl;
		if (!s.seq)
			return false;
		if (a_wait)
			for (auto finished = s.done.load(std::memory_order_acquire); finished < s.seq; finished = s.done.load(std::memory_order_acquire))
				s.done.wait(finished, std::memory_order_acquire);
		return s.done.load(std::memory_order_acquire) >= s.seq;
	}

	const org::async::KeptChunks<BindlessPlacement>* FrameValues::RowsIfDone(bool a_wait) const
	{
		auto& s = *impl;
		if (!s.seq)
			return nullptr;
		if (a_wait)
			for (auto finished = s.done.load(std::memory_order_acquire); finished < s.seq; finished = s.done.load(std::memory_order_acquire))
				s.done.wait(finished, std::memory_order_acquire);
		if (s.done.load(std::memory_order_acquire) < s.seq)
			return nullptr;
		return s.renderRows.get();
	}

	org::async::KeptElements<BindlessPlacement> FrameValues::SharedRowsIfDone() const { return RowsIfDone() ? impl->renderRows : nullptr; }

	const float* FrameValues::NewestWorld(std::uint32_t a_slot) const
	{
		auto& s = *impl;
		s.newestWanted.store(true, std::memory_order_relaxed);
		if (!s.seq || s.done.load(std::memory_order_acquire) < s.seq || !s.renderNewest)
			return nullptr;
		const auto it = s.renderNewest->worlds.find(a_slot);
		return it != s.renderNewest->worlds.end() ? it->second.data() : nullptr;
	}

	const FrameValues::PaletteRow* FrameValues::NewestPalette(std::uint32_t a_offset, std::uint32_t a_rows) const
	{
		auto& s = *impl;
		s.newestWanted.store(true, std::memory_order_relaxed);
		if (!s.seq || s.done.load(std::memory_order_acquire) < s.seq || !s.renderNewest)
			return nullptr;
		const auto it = s.renderNewest->blocks.find(a_offset);
		return it != s.renderNewest->blocks.end() && it->second.size() == a_rows ? it->second.data() : nullptr;
	}

	bool FrameValues::ForwardRowsFilled(const std::vector<Direct::ForwardSortRow>* a_target) const
	{
		const auto& s = *impl;
		// The producer wrote them before it stored done.
		return a_target && s.seq && s.done.load(std::memory_order_acquire) >= s.seq && s.forwardRowsSeq == s.seq && s.forwardRowsTarget == a_target;
	}

	const org::async::KeptChunks<FrameValues::PaletteRow>* FrameValues::PalettesIfDone(bool a_wait) const
	{
		auto& s = *impl;
		if (!s.seq)
			return nullptr;
		if (a_wait)
			for (auto finished = s.done.load(std::memory_order_acquire); finished < s.seq; finished = s.done.load(std::memory_order_acquire))
				s.done.wait(finished, std::memory_order_acquire);
		if (s.done.load(std::memory_order_acquire) < s.seq)
			return nullptr;
		return s.renderPalettes.get();
	}

	const org::async::KeptChunks<BindlessShading>* FrameValues::ShadingIfDone(bool a_wait) const
	{
		auto& s = *impl;
		if (!s.seq)
			return nullptr;
		if (a_wait)
			for (auto finished = s.done.load(std::memory_order_acquire); finished < s.seq; finished = s.done.load(std::memory_order_acquire))
				s.done.wait(finished, std::memory_order_acquire);
		if (s.done.load(std::memory_order_acquire) < s.seq)
			return nullptr;
		return s.renderShading.get();
	}

	FrameValues::Counters FrameValues::TakeCounters()
	{
		auto& s = *impl;
		Counters c;
		c.frames = s.frames.exchange(0);
		if (!c.frames)
			return c;
		c.sampled = s.sampled.exchange(0);
		c.settled = s.settled.exchange(0);
		c.seeded = s.seeded.exchange(0);
		c.rowsChanged = s.rowsChanged.exchange(0);
		c.skins = s.skins.exchange(0);
		c.paletteRowsChanged = s.paletteRowsChanged.exchange(0);
		c.shadingSampled = s.shadingSampled.exchange(0);
		c.shadingChanged = s.shadingChanged.exchange(0);
		c.wetnessChanged = s.wetnessChanged.exchange(0);
		c.runs = s.runs.exchange(0);
		c.bytes = s.bytes.exchange(0);
		c.sampleUs = s.sampleUs.exchange(0);
		c.uploadUs = s.uploadUs.exchange(0);
		c.maxTotalUs = s.maxTotalUs.exchange(0);
		c.unplannedSkins = s.unplannedSkins.exchange(0);
		c.waitingSkins = s.waitingSkins.exchange(0);
		c.failures = s.failures.exchange(0);
		c.plans = s.plansApplied.exchange(0);
		c.planResets = s.planResets.exchange(0);
		c.planItems = s.planItems.exchange(0);
		c.movers = s.movers.exchange(0);
		c.moversDue = s.moversDue.exchange(0);
		c.roots = s.roots.exchange(0);
		c.rootsDue = s.rootsDue.exchange(0);
		c.moveKeys = s.moveKeys.exchange(0);
		c.moveNodes = s.moveNodes.exchange(0);
		c.npcSettlesSkipped = s.npcSettlesSkipped.exchange(0);
		c.tableWaits = s.chain.TakeTableWaits();
		c.stillRows = s.stillRows.exchange(0);
		c.stillBlocks = s.stillBlocks.exchange(0);
		c.staleBlocks = s.staleBlocks.exchange(0);
		c.aheadUploads = s.aheadUploads.exchange(0);
		c.heldBack = s.heldBack.exchange(0);
		c.fieldsHeld = s.fieldsHeld.exchange(0);
		c.rowsPastVersion = s.rowsPastVersion.exchange(0);
		c.blendRows = s.blendRows.exchange(0);
		c.blendBlocks = s.blendBlocks.exchange(0);
		c.blendMade = s.blendMade.exchange(0);
		c.blendBreaks = s.blendBreaks.exchange(0);
		c.blendUs = s.blendUs.exchange(0);
		c.turnRows = s.turnRows.exchange(0);
		c.turnComputed = s.turnComputed.exchange(0);
		c.turnUs = s.turnUs.exchange(0);
		c.turnMaxUs = s.turnMaxUs.exchange(0);
		c.heldExpanded = s.heldExpanded.exchange(0);
		c.heldRows = s.heldExpandedRows.exchange(0);
		c.heldSkipped = s.heldSkipped.exchange(0);
		c.heldRepeats = s.heldRepeats.exchange(0);
		c.heldUs = s.heldUs.exchange(0);
		c.stagingReserved = s.stagingReserved.exchange(0);
		c.stagingWriteUs = s.stagingWriteUs.exchange(0);
		c.wholeResends = s.wholeResends.exchange(0);
		c.overflowUploads = s.overflowUploads.exchange(0);
		c.fullReservations = s.fullReservations.exchange(0);
		c.overflowBytes = s.overflowSize.load(std::memory_order_relaxed);
		c.hostStaging = StagingMemory() == org::FrameArena::OversizeMemory::Host;
		return c;
	}

	std::uint32_t FrameValues::RowSetIndex(Api::FrameRowSetId a_pool) const
	{
		const auto& indices = impl->registeredIndex;
		return a_pool.index < indices.size() ? indices[a_pool.index] : 0u;
	}

	namespace
	{
		/** @brief The kicked frame's version of a_pool. Kick sets the targets before it kicks the pools, which may read them. */
		const FrameValueTarget* RowSetTarget(const FrameValueTargets& a_targets, Api::FrameRowSetId a_pool)
		{
			const std::size_t b = kFrameValueBuffers + a_pool.index;
			return a_pool && b < a_targets.size() && a_targets[b].ref ? &a_targets[b] : nullptr;
		}
	}

	std::uint64_t FrameValues::RowSetAddress(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		return target ? target->address : 0;
	}

	RenderGraph::BufferRef FrameValues::RowSetRef(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		if (!target)
			return {};
		// The writer's declaration checks this ref against the version it bound.
		if (a_pool.index < impl->poolRefLatches.size())
			impl->poolRefLatches[a_pool.index]->Set(target->ref);
		return target->ref;
	}

	std::uint64_t FrameValues::RowSetBytes(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		return target ? target->bytes : 0;
	}

	std::uint64_t FrameValues::RowSetRows(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		return target ? target->units : 0;
	}

	bool FrameValues::Scattered(std::size_t a_buffer)
	{
		const auto pools = Extensions::RegisteredRowSets();
		return a_buffer < kFrameValueBuffers || (a_buffer - kFrameValueBuffers < pools.size() && !pools[a_buffer - kFrameValueBuffers].gpuWritten);
	}

	bool FrameValues::Available() const
	{
		return RenderGraphRuntime::Get().Host() && RenderGraphRuntime::Get().FrameWaitTimeline();
	}

	std::vector<FrameValues::BufferStats> FrameValues::TakeBufferStats()
	{
		auto& s = *impl;
		const std::size_t registered = s.registeredCount;
		std::vector<BufferStats> out(kBuiltInPools + registered);
		for (std::size_t part = 0; part < out.size(); ++part) {
			auto& sent = part < kBuiltInPools ? s.builtInSent[part] : s.registered[part - kBuiltInPools].sent;
			auto& stats = out[part];
			stats.name = part < kBuiltInPools ? Impl::kPartNames[part] : s.registered[part - kBuiltInPools].entry->name.c_str();
			stats.runs = sent.runs.exchange(0, std::memory_order_relaxed);
			stats.bytes = sent.bytes.exchange(0, std::memory_order_relaxed);
		}
		return out;
	}
}
