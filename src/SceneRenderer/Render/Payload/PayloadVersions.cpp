// The payload parts' version chains and backing pools, and the frame's payload read from the installed snapshot.
#include "RenderGraph/BufferRefs.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Runtime/SceneGraph.h"
#include "Utils/Zones.h"

#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include <ORGModuleServices/ElasticCapacity.h>

#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/BufferChains.h>
#include <ORGModuleServices/VersionedBufferBuild.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/Runtime/IUploadService.h>

namespace SceneRenderer::Draws
{
	namespace
	{
		using org::services::BufferByteRange;

		constexpr std::size_t Part(PayloadPart a_part) { return static_cast<std::size_t>(a_part); }

		// Inputs and geometries are 4-byte words, as the shaders read them. The latches name the row parts by address.
		struct PartPool
		{
			const char* name;
			std::uint32_t stride;
			bool deviceAddress;
		};
		constexpr std::array<PartPool, kPayloadParts> kPools{ { { "objects", sizeof(BindlessObject), false }, { "extras", 16, false },
			{ "geometries", 4, false }, { "material-rows", kMaterialRowBytes, true }, { "pipeline-rows", kPipelineRowBytes, true }, { "inputs", 4, false },
			{ "shadow-rows", sizeof(ShadowMaterialRow), true } } };

		/** @brief Declared by the readers. MakeFramePayload publishes its version. */
		RenderGraph::LateRefBuffer& PartLate(std::size_t a_part)
		{
			static const auto parts = [] {
				std::array<std::unique_ptr<RenderGraph::LateRefBuffer>, kPayloadParts> made;
				for (std::size_t k = 0; k < kPayloadParts; ++k)
					made[k] = std::make_unique<RenderGraph::LateRefBuffer>(fmt::format("cs.dclf.payload.{}.late", kPools[k].name));
				return made;
			}();
			return *parts[a_part];
		}

		// One a frame in flight may bind, the newest version and the one being built. A build without a free one waits.
		constexpr std::uint32_t kBackingsPerClass = RenderGraphRuntime::kGameFramesInFlight + 2;

		/** @brief Tails are rows after the journalled ones, written whole into each version. */
		constexpr bool Tailed(PayloadPart a_part) { return a_part == PayloadPart::Geometries || a_part == PayloadPart::Inputs; }

		void ReportFailure(std::size_t a_part, std::uint64_t a_version, std::string_view a_error);

		/** @brief Producer thread, at a part's first post. */
		std::shared_ptr<org::services::BackingPool> MakePool(std::size_t a_part,
			std::function<void(org::services::BackingPoolEvent, std::string_view, std::uint64_t)> a_telemetry)
		{
			// A payload version lives for a scene revision or two, so its churn goes to ORG's per-frame blocks, which never move.
			auto hooks = PooledBackings::PerFrameHooks();
			hooks.telemetry = std::move(a_telemetry);
			// A fresh backing costs a GPU copy, not an upload, so more spares only hold VRAM.
			return org::services::BackingPool::Create(std::move(hooks), ::RenderGraph::Frame::Retirement::Clock(),
				{ .name = fmt::format("cs.dclf.payload.{}", kPools[a_part].name), .maxPerClass = kBackingsPerClass, .framesInFlight = RenderGraphRuntime::kGameFramesInFlight, .spareFree = 1 });
		}

		org::services::BufferChainsDesc ChainsDesc()
		{
			org::services::BufferChainsDesc desc;
			for (std::size_t k = 0; k < kPayloadParts; ++k)
				desc.chains.push_back({ .name = fmt::format("cs.dclf.payload.{}", kPools[k].name), .stride = kPools[k].stride, .deviceAddress = kPools[k].deviceAddress, .tailed = Tailed(static_cast<PayloadPart>(k)) });
			desc.makePool = MakePool;
			// Built from its predecessor on the preparation pool.
			desc.post = [](org::services::VersionedBufferBuildInput a_input, org::services::BufferChainDone a_done) {
				return Runtime::SceneGraph::Shared().PostPayloadPart(std::move(a_input), std::move(a_done));
			};
			// For its next Settle.
			desc.wake = [] { WakeSnapshotBuilder(); };
			desc.failed = ReportFailure;
			// A part that changes every frame keeps a backing per frame in flight, so it doesn't grow by a power of two.
			desc.growth = org::services::GrowthPolicy::Headroom(25, 64);
			// The predecessor's copy is clipped to this version's rows.
			desc.shrink = PooledBackings::Shrink();
			return desc;
		}

		struct PartsState
		{
			org::services::BufferChains chains{ ChainsDesc() };           // the snapshot builder's, apart from the any-thread reads
			std::uint64_t sources = 0;                                    // the snapshot builder's: MakeSource's serials
			bool uploaderReported = false;                                // the snapshot builder's
			std::vector<std::weak_ptr<const PayloadSource>> sourcesMade;  // the snapshot builder's, for ReleaseKeeps
			std::shared_ptr<const ScenePayload> installed;                // render thread: the frame's (Install)
		};
		/** @brief Never destroyed, since leases and build results can arrive while the process tears down. */
		PartsState& Parts()
		{
			static auto* state = new PartsState();
			return *state;
		}

		/** @brief Snapshot builder. No frame can draw without the part. */
		void ReportFailure(std::size_t a_part, std::uint64_t a_version, std::string_view a_error)
		{
			::RenderGraph::Fatal("DCLF scene payload", fmt::format("version {} of its {} failed: {}", a_version, PayloadPools::kPartNames[a_part], a_error));
		}

		/** @brief Emits the row parts a buffer at a_contentEpoch lacks. */
		template <class Emit>
		void EmitMaterialRows(const KeptView<MaterialRow>& a_rows, std::uint64_t a_contentEpoch, Emit&& a_emit)
		{
			constexpr std::size_t kPartBytes = sizeof(MaterialRow) / kMaterialRowParts;
			a_rows.changes.ForEachRun(a_contentEpoch, a_rows.Count() * kMaterialRowParts, [&](std::uint64_t a_first, std::uint64_t a_count) {
				const auto begin = static_cast<std::size_t>(a_first) * kPartBytes, end = begin + static_cast<std::size_t>(a_count) * kPartBytes;
				const std::size_t firstRow = begin / sizeof(MaterialRow), endRow = (end + sizeof(MaterialRow) - 1) / sizeof(MaterialRow);
				a_rows.elements->ForEachSpan(firstRow, endRow - firstRow, [&](const MaterialRow* a_data, std::size_t a_rowCount, std::size_t a_row) {
					const std::size_t spanBegin = a_row * sizeof(MaterialRow);
					const std::size_t from = std::max(begin, spanBegin), to = std::min(end, spanBegin + a_rowCount * sizeof(MaterialRow));
					a_emit(reinterpret_cast<const std::byte*>(a_data) + (from - spanBegin), to - from, from);
				});
			});
		}

		/** @brief A part's journalled elements. Rows after them are its tail. */
		struct PartJournal
		{
			const ChangeJournal::Snapshot& changes;
			std::uint64_t unitBytes;  // per journalled element
			std::uint64_t count;
		};

		/** @brief a_part must be present. */
		PartJournal JournalOf(const PayloadSource& a_source, PayloadPart a_part)
		{
			const auto of = []<class T>(const KeptView<T>& a_view) { return PartJournal{ a_view.changes, sizeof(T), a_view.Count() }; };
			switch (a_part) {
			case PayloadPart::Objects:
				return of(a_source.views->objects);
			case PayloadPart::Extras:
				return { a_source.views->extras.changes, 16, a_source.views->extras.Rows() };
			case PayloadPart::Geometries:
				return of(a_source.geometries->slots);
			case PayloadPart::MaterialRows:
				{
					const auto& rows = a_source.main->materialRows;
					return { rows.changes, sizeof(MaterialRow) / kMaterialRowParts, rows.Count() * kMaterialRowParts };
				}
			case PayloadPart::PipelineRows:
				return of(a_source.main->pipelineRows);
			case PayloadPart::Inputs:
				return of(*a_source.region);
			default:  // ShadowRows
				return of(a_source.shadow->materialRows);
			}
		}
	}

	bool PayloadSource::Present(std::size_t a_part) const
	{
		switch (static_cast<PayloadPart>(a_part)) {
		case PayloadPart::MaterialRows:
		case PayloadPart::PipelineRows:
			return main != nullptr;
		case PayloadPart::ShadowRows:
			return shadow != nullptr;
		default:
			return true;
		}
	}

	std::uint64_t PayloadSource::Elements(std::size_t a_part) const
	{
		// Geometries and Inputs count words.
		switch (static_cast<PayloadPart>(a_part)) {
		case PayloadPart::Geometries:
			return units[a_part] * sizeof(GeometryDraw) / 4;
		case PayloadPart::Inputs:
			return units[a_part] * sizeof(DrawInput) / 4;
		default:
			return units[a_part];
		}
	}

	std::uint64_t PayloadSource::ContentEpoch(std::size_t a_part) const { return JournalOf(*this, static_cast<PayloadPart>(a_part)).changes.contentEpoch; }

	std::uint64_t PayloadSource::TailStart(std::size_t a_part) const
	{
		const auto part = static_cast<PayloadPart>(a_part);
		if (!Tailed(part))
			return kNoTail;
		const auto journal = JournalOf(*this, part);
		return journal.count * journal.unitBytes;
	}

	std::optional<std::vector<BufferByteRange>> PayloadSource::ChangedSince(std::size_t a_part, std::uint64_t a_epoch) const
	{
		const auto [changes, unitBytes, count] = JournalOf(*this, static_cast<PayloadPart>(a_part));
		if (!changes.contentEpoch || !a_epoch || a_epoch < changes.floor || a_epoch > changes.contentEpoch)
			return std::nullopt;
		std::vector<BufferByteRange> out;
		changes.ForEachRun(a_epoch, count, [&](std::uint64_t a_first, std::uint64_t a_run) { out.push_back({ a_first * unitBytes, a_run * unitBytes }); });
		return out;
	}

	void PayloadSource::EmitDelta(std::size_t a_part, std::optional<std::uint64_t> a_from, std::uint64_t a_version, std::uint64_t a_previous,
		const org::services::ChainDeltaWrite& a_write) const
	{
		// Without a_from, past every journal position, so everything goes.
		const std::uint64_t from = a_from.value_or(~std::uint64_t{ 0 });
		const auto sink = [&](const void* a_data, std::size_t a_bytes, std::size_t a_offset) { a_write(a_data, a_bytes, a_offset); };
		const auto tail = [&]<class T>(const std::vector<T>& a_rows) {
			if (!a_rows.empty())
				sink(a_rows.data(), a_rows.size() * sizeof(T), static_cast<std::size_t>(TailStart(a_part)));
		};
		switch (static_cast<PayloadPart>(a_part)) {
		case PayloadPart::Objects:
			views->objects.Emit(from, sink);
			break;
		case PayloadPart::Extras:
			views->extras.Emit(from, sink);
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::ExtrasSent{ a_version, a_previous, from, views->extras, views->tables.get() });
			break;
		case PayloadPart::Geometries:
			geometries->slots.Emit(from, sink);
			tail(geometries->streamRows);
			break;
		case PayloadPart::MaterialRows:
			EmitMaterialRows(main->materialRows, from, sink);
			break;
		case PayloadPart::PipelineRows:
			main->pipelineRows.Emit(from, sink);
			break;
		case PayloadPart::Inputs:
			region->Emit(from, sink);
			if (shadowList)
				tail(*shadowList);
			break;
		default:  // ShadowRows
			shadow->materialRows.Emit(from, sink);
			break;
		}
	}

	namespace PayloadPools
	{
		std::shared_ptr<const PayloadSource> MakeSource(::Snapshot::VersionHolds::Held<void, "payload source"> a_keep, const StreamViews& a_views, const MainPayload* a_main,
			const ShadowPayload* a_shadow)
		{
			DCLF_ZONE("CS.DCLF.Payload.Source");
			if (!a_main && !a_shadow)
				return nullptr;
			auto out = std::make_shared<PayloadSource>();
			out->keep = std::move(a_keep);
			out->views = &a_views;
			out->main = a_main;
			out->shadow = a_shadow;
			if (a_main)
				out->products = a_main->products;
			// Both payloads share the geometry table.
			out->geometries = a_main ? &a_main->geometryDraws : &a_shadow->geometries;
			// The scene list is the region, then the shadow frame inputs.
			out->region = a_main ? &a_main->resident : &a_shadow->regionInputs;
			out->shadowList = a_shadow ? &a_shadow->inputList : nullptr;
			auto& units = out->units;
			units[Part(PayloadPart::Objects)] = a_views.objects.Count();
			units[Part(PayloadPart::Extras)] = a_views.extras.Rows();
			units[Part(PayloadPart::Geometries)] = out->geometries->Count();
			units[Part(PayloadPart::MaterialRows)] = a_main ? a_main->materialRows.Count() : 0;
			units[Part(PayloadPart::PipelineRows)] = a_main ? a_main->pipelineRows.Count() : 0;
			units[Part(PayloadPart::Inputs)] = out->region->Count() + (out->shadowList ? out->shadowList->size() : 0);
			units[Part(PayloadPart::ShadowRows)] = a_shadow ? a_shadow->materialRows.Count() : 0;
			auto& made = Parts().sourcesMade;
			std::erase_if(made, [](const auto& a_source) { return a_source.expired(); });
			made.push_back(out);
			out->serial = ++Parts().sources;
			return out;
		}

		bool ReleaseKeeps()
		{
			auto& s = Parts();
			if (!s.chains.Settle())
				return false;
			for (const auto& made : s.sourcesMade)
				if (const auto source = made.lock())
					source->keep.reset();
			s.sourcesMade.clear();
			return true;
		}

		bool Settle()
		{
			return Parts().chains.Settle();
		}

		bool Post(const std::shared_ptr<const PayloadSource>& a_source, const std::shared_ptr<org::runtime::IUploadService>& a_uploads)
		{
			auto& s = Parts();
			// The builds copy from the predecessor on the dedicated upload queue.
			if (!a_uploads || !a_uploads->HasDedicatedStreamingQueue()) {
				if (!std::exchange(s.uploaderReported, true))
					logger::info("[DCLF] the scene payload's versions wait for the dedicated upload queue: snapshots have no payload until it is made");
				return false;
			}
			return s.chains.Post(a_source, a_uploads);
		}

		std::shared_ptr<const ScenePayload> Finish(const PayloadSource& a_source)
		{
			auto out = std::make_shared<ScenePayload>();
			if (!Parts().chains.Finish(a_source, out->versions))
				return nullptr;
			out->units = a_source.units;
			out->products = a_source.products;
			return out;
		}

		void Install(std::shared_ptr<const ScenePayload> a_payload)
		{
			Parts().installed = std::move(a_payload);
		}

		void DeclareReads(org::RenderPassBuilder& a_builder)
		{
			RenderGraph::DeclaredRefs unchecked;  // MakeFramePayload's refs are the published versions' own
			for (std::size_t k = 0; k < kPayloadParts; ++k)
				PartLate(k).Declare(a_builder, RenderGraph::RefAccess::Read, unchecked);
		}

		bool MakeFramePayload(PayloadVersions& a_out)
		{
			a_out = {};
			const auto& installed = Parts().installed;
			if (!installed)
				return false;
			const auto& payload = *installed;
			for (std::size_t k = 0; k < kPayloadParts; ++k) {
				const auto& version = payload.versions[k];
				if (!version)
					continue;
				const auto& backing = version->lease;
				const RenderGraph::BufferRef published = PartLate(k).Publish(backing->buffer, version);
				// Shaders read rows through the ref, layouts by the address.
				a_out.parts[k] = { backing->srvIndex, kPools[k].deviceAddress ? backing->address : 0,
					kPools[k].deviceAddress ? published : RenderGraph::BufferRef{}, payload.units[k] };
				if (!a_out.parts[k].srvIndex)
					return false;
			}
			return true;
		}

		void BindInstalled(std::uint64_t a_point)
		{
			if (const auto& installed = Parts().installed; installed && a_point)
				for (const auto& version : installed->versions)
					if (version)
						version->lease.Bind(a_point);
		}

		bool Available()
		{
			auto* host = RenderGraphRuntime::Get().Host();
			auto uploads = host ? org::host::RetainUploads(*host) : nullptr;
			return uploads && uploads->HasDedicatedStreamingQueue();
		}

		std::optional<std::uint64_t> OldestContentEpoch(PayloadPart a_part)
		{
			return Parts().chains.OldestContentEpoch(Part(a_part));
		}
	}
}
