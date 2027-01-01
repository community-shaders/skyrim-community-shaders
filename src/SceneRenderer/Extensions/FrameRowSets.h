#pragma once

// What a row set's frame start, kick and producer get. Each object is valid for that call only.

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace SceneRenderer
{
	struct FrameGlobals;
	struct SceneTables;
	namespace ScenePublish
	{
		struct SceneTable;
	}
}

namespace SceneRenderer::Api
{
	class FrameRowSetFrameStart
	{
	public:
		const std::shared_ptr<const FrameGlobals>& globals;  // null when none were captured
	};

	// On the snapshot builder.
	class FrameRowSetRequirements
	{
	public:
		const SceneTables& tables;
		std::uint32_t objectRows = 0;  // stable object-slot high-water mark
		std::uint32_t posted = 0;      // the row set's postRows, 0 without one
	};

	class FrameRowSetKick
	{
	public:
		std::uint64_t seq = 0;                  // the job's: a ticket's sampling job, or a perRender row set's upload
		const FrameGlobals* globals = nullptr;  // null when none were captured
		std::uint64_t objectSlots = 0;          // object slots the frame's shading rows hold
	};

	// For sample and send.
	class FrameRowSetProducer
	{
	public:
		// Receives a row journal's runs since a_contentEpoch.
		struct RowSink
		{
			void* owner = nullptr;
			void (*put)(void* a_owner, const void* a_data, std::size_t a_bytes, std::size_t a_offset) = nullptr;
			void operator()(const void* a_data, std::size_t a_bytes, std::size_t a_offset) const { put(owner, a_data, a_bytes, a_offset); }
		};
		// The version a send fills. The sink's data must stay put until the upload job ends. Rows past capacityUnits wait.
		struct SendTarget
		{
			std::uint64_t address = 0;
			std::uint64_t capacityUnits = 0;
		};
		using EmitRowsFn = void (*)(const void* a_view, std::uint64_t a_contentEpoch, const SendTarget& a_target, const RowSink& a_sink);
		using SendRowsFn = void (*)(void* a_owner, std::size_t a_pool, std::size_t a_count, std::uint64_t a_contentEpoch, const void* a_view, EmitRowsFn a_emit);

		std::uint64_t seq = 0;                  // the job's: a ticket's sampling job, or a perRender row set's upload
		const FrameGlobals* globals = nullptr;  // null when none were captured
												// The job's scene table in a game-side sample, the one its placement rows come from. Null when the rows are read live.
		const ScenePublish::SceneTable* scene = nullptr;
		const std::shared_ptr<const void>* input = nullptr;  // what the row set's kick handed over this frame
															 // In the upload job, the rows the frame's version holds. Rows past it are not sent. 0 in a game-side sample and without a version.
		std::uint64_t rows = 0;

		// The texture-transform buffer index the frame's shaders read, as captured after Main::Update's flip. 0 without globals.
		std::uint32_t TextureTransformBuffer() const;
		template <class T>
		const T* Input() const
		{
			return static_cast<const T*>(input ? input->get() : nullptr);
		}
		// Sample. Opens a_rows' build at the job's floor. Changes are forgotten when no backing holds content.
		template <class Row>
		void BeginBuild(KeptWholeArray<Row>& a_rows) const
		{
			a_rows.BeginBuild(oldestContentEpoch ? *oldestContentEpoch : a_rows.ContentEpoch());
		}
		// Send. Writes the runs the version lacks, up to its rows. Throws on failure, which fails the frame's values.
		template <class Row>
		void Send(const KeptWholeArray<Row>& a_rows) const
		{
			send(owner, pool, a_rows.Size(), a_rows.ContentEpoch(), &a_rows, [](const void* a_view, std::uint64_t a_contentEpoch, const SendTarget& a_target, const RowSink& a_sink) {
				static_cast<const KeptWholeArray<Row>*>(a_view)->Emit(a_contentEpoch, a_sink, static_cast<std::size_t>(a_target.capacityUnits));
			});
		}

		// Set by FrameValues.
		std::optional<std::uint64_t> oldestContentEpoch;
		SendRowsFn send = nullptr;
		void* owner = nullptr;
		std::size_t pool = 0;
	};
}

namespace SceneRenderer::Extensions
{
	// Render thread, from one kick to the next. The descriptor of a_pool's version, or 0 without a producer.
	std::uint32_t FrameRowSetIndex(Api::FrameRowSetId a_pool);
	// Render thread. By registration, 0 without a postRows.
	void PostFrameRowSetRows(std::vector<std::uint32_t>& a_out);
	// Render thread. The posted rows that the adopted scene's buffers were sized from.
	void AdoptFrameRowSetRows(std::span<const std::uint32_t> a_rows);
	// Any thread. The last adopted scene's posted rows of a_pool. While postRows never falls, every scene adopted later holds them too.
	std::uint32_t FrameRowSetRoom(Api::FrameRowSetId a_pool);
}
