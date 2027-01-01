#pragma once

#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Render/Main/FrameLayout.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/HeldVersion.h"
#include "SceneRenderer/Shading/LightingConstants.h"

// Stores kept across frames and journalled, so a buffer is sent only what changed since its content epoch, and the stream views made
// from them.

namespace SceneRenderer::Draws
{

	// What a build addresses in an epoch's buffers. The payload's tables are not here.
	struct ResourceAddresses
	{
		RenderGraph::BufferRef streamBuffer;  // SceneBuffers::vertexStream while its entry class is taken
		Extensions::FrameBindingValues frameBindings{};
		std::uint32_t sequenceDecals = 0;  // the sequences' decal range per group. A decal past it waits for their growth
		SceneFit fit;                      // what the scene's buffers hold. An object past them waits
		const void* identity = nullptr;    // the resources they are of
	};

	/** @brief Per-object records, rewritten only when the change log names a column they use. */
	struct ObjectRecordStore
	{
		LogCursor cursor;
		MarkedList changedObjects;
		KeptArray<BindlessObject> records;
	};

	/**
	 * @brief A view rasterizer state's buckets. Depth-only pipelines come first so alpha-tested casters fail the depth test sooner. A
	 * pipeline published after the epoch's state was taken draws nothing this frame.
	 */
	struct RowBuckets
	{
		std::vector<std::uint32_t> pipelines;     // by bucket
		std::vector<std::uint32_t> bucketOfSlot;  // by key slot: its bucket, or Lookups::kNone
		bool operator==(const RowBuckets&) const = default;
	};

	using ModeKeyDraws = std::array<ankerl::unordered_dense::map<ShadowPipelineKey, std::uint64_t, ShadowPipelineKeyHash>, kShadowModeCount>;

	/** @brief The draws the scene's objects can produce, kept from the change log. The revision producer updates it once per make. */
	struct DrawBoundStore
	{
		static constexpr std::uint32_t kNoPipeline = ~0u;
		LogCursor cursor;
		bool ranged = false;                     // the tables had a drawn ranges column
		std::vector<std::uint32_t> produced;     // by object slot: its draws
		std::vector<std::uint32_t> pipeline;     // by object slot: the pipeline slot they count toward, kNoPipeline for a decal's
		std::vector<std::uint64_t> perPipeline;  // by pipeline slot
		std::uint64_t draws = 0;
		/** @brief What an object casts with in each shadow mode, and its draws. */
		struct ShadowShare
		{
			std::uint32_t produced = 0;
			bool caster = false;  // not kObjectNoShadow
			std::uint32_t technique = 0;
			std::array<std::uint32_t, kOcclusionViews> occlusion{};
			std::uint32_t rasterFlags = 0;
			std::uint64_t vertexLayout = 0;
			bool operator==(const ShadowShare&) const = default;
			/** @brief Its key under a_mode. False when it does not draw in that mode. */
			bool KeyOf(std::uint32_t a_mode, ShadowPipelineKey& a_key) const;
		};
		// Draws per mode and caster key for every object that can cast. Shadow view capacities follow it, so they change with the scene,
		// not the frame's casters.
		std::vector<ShadowShare> shadow;  // by object slot
		ModeKeyDraws modeKeyDraws;
		// Over all modes. Each view family takes one draw, not each mode.
		std::uint64_t casterRows = 0;
		// Bumped when modeKeyDraws changes, which sizes the shadow shapes.
		std::uint64_t shadowVersion = 0;

		std::uint32_t Draws() const { return static_cast<std::uint32_t>(std::min<std::uint64_t>(draws, UINT32_MAX)); }
		std::uint32_t PipelineDraws(std::size_t a_pipeline) const
		{
			return a_pipeline < perPipeline.size() ? static_cast<std::uint32_t>(std::min<std::uint64_t>(perPipeline[a_pipeline], UINT32_MAX)) : 0u;
		}
	};

	/** @brief Brings the draw bound up to date with the tables' change log. A new store is filled from the tables. */
	void UpdateDrawBound(DrawBoundStore& a_store, const SceneTables& a_tables, std::uint32_t a_generation);

	using ObjectRecordsOut = KeptView<BindlessObject>;

	/** @brief The extras rows, read straight from the tables and journalled. */
	struct ExtrasStore
	{
		LogCursor cursor;
		ChangeJournal rows;
	};

	/** @brief A build's view of the extras rows. Content epoch 0 means sent whole. */
	struct ExtrasOut
	{
		const float* extras = nullptr;
		std::uint32_t extraRows = 0;
		ChangeJournal::Snapshot changes;
		std::uint64_t ContentEpoch() const { return changes.contentEpoch; }
		std::uint32_t Rows() const { return extraRows; }
		const float* Row(std::uint64_t a_row) const { return extras + std::size_t(a_row) * 4; }
		/** @brief Emits the rows a buffer at a_contentEpoch lacks. */
		template <class Fn>
		void Emit(std::uint64_t a_contentEpoch, Fn&& a_emit) const
		{
			if (extraRows && extras)
				changes.ForEachRun(a_contentEpoch, extraRows, [&](std::uint64_t a_first, std::uint64_t a_count) { a_emit(Row(a_first), std::size_t(a_count) * 16, std::size_t(a_first) * 16); });
		}
	};

	void UpdateExtras(ExtrasStore& a_store, std::uint64_t a_oldestContentEpoch, const SceneTables& a_tables, std::uint32_t a_generation, ExtrasOut& a_out);

	/** @brief A build's geometry table. The vertex stream rows follow the slots and are sent whole every build. */
	struct GeometryDrawsOut
	{
		KeptView<GeometryDraw> slots;
		std::vector<GeometryDraw> streamRows;
		std::size_t SlotCount() const { return slots.Count(); }
		std::size_t Count() const { return SlotCount() + streamRows.size(); }
		std::uint64_t ContentEpoch() const { return slots.ContentEpoch(); }
		void Reset() { *this = {}; }
	};

	/** @brief The scene streams of one set of tables, as immutable views for every build and commit. */
	struct StreamViews
	{
		HeldTables<"scene streams, of draws or a payload"> tables;
		std::uint32_t generation = 0;
		ObjectRecordsOut objects;
		ExtrasOut extras;
		KeptView<GeometryDraw> geometries;
	};

	/** @brief The geometry slots' draws, repacked from the tables' geometry log. */
	struct GeometryStore
	{
		LogCursor cursor;
		KeptArray<GeometryDraw> packed;
	};

	/** @brief Snapshot builder only. Brings the stores up to a_tables and returns them as views, which keep the tables. */
	std::shared_ptr<const StreamViews> MakeStreamViews(ObjectRecordStore& a_objects, ExtrasStore& a_extras, GeometryStore& a_geometries, const TablesContentEpochs& a_oldest,
		std::shared_ptr<const SceneTables> a_tables, std::uint32_t a_generation, std::uint32_t a_frame);

	// The change causes a record is built from.
	constexpr std::uint32_t kObjectRecordCauses = kChangeBindings | kChangeAncestorValue | kChangeSkin | kChangeExtras;

	void UpdateObjectRecords(ObjectRecordStore& a_store, std::uint64_t a_oldestContentEpoch, const SceneTables& a_tables, std::uint32_t a_generation,
		std::uint32_t a_frame, ObjectRecordsOut& a_out);
}
