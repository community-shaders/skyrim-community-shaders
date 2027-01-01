#pragma once

#include "RenderGraph/Frame/Starvation.h"
#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Payload/KeptStores.h"
#include "SceneRenderer/Render/Payload/MainPayload.h"
#include "SceneRenderer/Render/Payload/PayloadVersions.h"
#include "SceneRenderer/Render/Revision/Revision.h"
#include "SceneRenderer/Render/ScenePost.h"
#include "SceneRenderer/Render/Shadow/ShadowBuild.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Render/Shadow/ShadowPayload.h"
#include "Snapshot/Holders.h"
#include <ORGModuleServices/Async/LatestSlot.h>

namespace SceneRenderer
{
	namespace Direct
	{
		struct ViewBatchSet;
	}
	namespace Draws
	{
		class ViewBatchBuilder;
	}

	struct ImplSnapshotBuilder
	{
		/** @brief A publication's draws, built ahead and committed by the frames that install it. */
		struct DrawPublication
		{
			HeldTables<"built draws"> tables;
			friend ::Snapshot::VersionHolds::Record* HoldsOf(const DrawPublication& a_draws) { return a_draws.tables ? HoldsOf(*a_draws.tables) : nullptr; }
			std::shared_ptr<const StreamViews> streams;
			std::shared_ptr<MainPayload> main;
			std::shared_ptr<ShadowPayload> shadow;  // with its exclusions
			/** @brief What it was built from besides its publication. */
			struct Source
			{
				std::uint64_t versions = 0;  // the sealed set it embeds addresses from, 0 for none
				const void* main = nullptr;
				const void* shadow = nullptr;
				AheadInputs ahead;
				bool operator==(const Source&) const = default;
			} source;
		};
		template <::Snapshot::VersionHolds::SiteName Site>
		using HeldDraws = ::Snapshot::VersionHolds::Held<DrawPublication, Site>;
		/** @brief What the scene's buffers hold, main and shadow. Its serial moves with it. */
		struct PostedFit
		{
			std::array<SceneFit, 2> fit{};
			std::uint64_t serial = 0;
		};
		PostedFit postedFit;  // the render thread's
		// A fit reads only these, so it is remade only when one of them changes.
		std::uint64_t fitSetSerial = ~0ull;
		std::weak_ptr<const void> fitMain, fitShadow;
		org::async::LatestSlot<PostedFit> fitSlot;
		PostedFit takenFit;  // the coordinator's
		/** @brief The coordinator's hand-off to the snapshot builder. */
		struct SnapshotWork
		{
			HeldPublication<"the snapshot builder's work"> publication;
			std::uint32_t frame = 0;
			std::uint64_t world = 0;  // Holders::WorldStamp at the start of the pass that made the publication
		};
		/** @brief A complete scene snapshot handed from the builder to the frame. */
		struct SceneSnapshot
		{
			std::uint64_t serial = 0;
			std::uint64_t world = 0;  // the world it was made for (Snapshot::Holders::WorldStamp)
			HeldPublication<"scene snapshot"> publication;
			friend ::Snapshot::VersionHolds::Record* HoldsOf(const SceneSnapshot& a_snapshot) { return a_snapshot.publication ? HoldsOf(*a_snapshot.publication) : nullptr; }
			HeldDraws<"scene snapshot (draws)"> draws;
			// Null without draws or when a version's build failed. The snapshot then draws nothing.
			std::shared_ptr<const ScenePayload> payload;
			std::shared_ptr<const SceneRevision> revision;
			std::shared_ptr<const NamedVersions> versions;          // the revision's
			std::shared_ptr<const FrameValueStaging> frameStaging;  // the version of it they name
			// The main payload was built for the main resources. Otherwise its frames have no claims.
			bool drawsComplete = false;
			// The build each segment's recordings are of: its staged one if any when the inputs were posted, else its attached one.
			std::array<std::uint64_t, static_cast<std::size_t>(RenderGraphRuntime::Segment::Count)> epochBuilds{};
			// What its graphs are built from. Becomes the attached build state at the adoption.
			std::shared_ptr<const Draws::BuildState> build;
			// Null in the GPU pipeline or when they failed.
			std::shared_ptr<const Direct::ViewBatchSet> viewBatches;
			::Snapshot::Holders::Live<SceneSnapshot> live;  // DCLF.SceneSnapshots
		};
		org::async::LatestSlot<SnapshotWork> snapshotWorkSlot;  // the coordinator -> the builder
		// Publication pacing: the coordinator waits for the builder.
		std::atomic<std::uint64_t> snapshotWorkTaken{ 0 };
		// Set when the coordinator held changes back for the builder, which then wakes a scene pass as it takes the last publication. Both
		// sides use seq_cst, so one always sees the other.
		std::atomic<bool> publicationDeferred{ false };
		/** @brief Builder. Publications up to a_sequence were taken. */
		void NoteWorkTaken(std::uint64_t a_sequence);
		std::atomic<std::uint32_t> scenePassDoneFrame{ 0 };  // the last finished scene pass's frame
		// Set when the builder waits on the gate, so a Begin that takes a snapshot wakes it only then. Both sides use seq_cst, so one always
		// sees the other and no wake is missed.
		std::atomic<bool> publicationGated{ false };
		// Written by the builder for DescribeBuilderWait.
		std::atomic<const char*> builderWaitsFor{ "its first pass" };
		std::atomic<std::uint64_t> snapshotPosted{ 0 };
		/** @brief Closed until a Begin took the last snapshot, so the builder is never more than one ahead. A held publication starts no build
		 * meanwhile. */
		bool PublicationGateClosed() const { return ScenePost::NewestTaken() < snapshotBuilder.serial; }
		::Snapshot::VersionHolds::Held<SceneSnapshot, "the adopted snapshot"> adoptedSnapshot;
		PayloadVersions framePayload;
		bool framePayloadMade = false;
		/** @brief The frame's payload, or null before frame start made it. A covered epoch always has one. */
		const PayloadVersions* InstalledPayload() const { return framePayloadMade ? &framePayload : nullptr; }
		// Parts of the adopted snapshot, null before the first and after a world ends.
		const ScenePayload* InstalledScenePayload() const { return adoptedSnapshot ? adoptedSnapshot->payload.get() : nullptr; }
		const DrawPublication* InstalledDraws() const { return adoptedSnapshot ? adoptedSnapshot->draws.get() : nullptr; }
		const SceneRevision* AdoptedRevision() const { return adoptedSnapshot ? adoptedSnapshot->revision.get() : nullptr; }
		/** @brief The adopted snapshot's view batches, or null. */
		const std::shared_ptr<const Direct::ViewBatchSet>& InstalledViewBatches() const
		{
			static const std::shared_ptr<const Direct::ViewBatchSet> kNone;
			return adoptedSnapshot ? adoptedSnapshot->viewBatches : kNone;
		}
		// Scenes not adopted in the session, for the log's rate limit.
		std::uint64_t scenesDroppedLogged = 0;
		// Scenes dropped for their builds since the last new build state (restageInputSerial).
		::RenderGraph::Frame::StarvationWatch restageWatch{ "DCLF's staged builds" };
		std::uint64_t restageInputSerial = 0;
		// Adopted scenes that bind a version the frame does not read, in the session (CheckSceneVersions).
		std::uint64_t staleSceneVersions = 0;
		// Render thread. Whether the adopted scene is such a one, so it covers nothing. Checked when an adoption could change it.
		bool sceneVersionsStale = false;
		std::uint64_t versionsCheckedRevision = ~0ull;
		std::uint64_t versionsCheckedScene = ~0ull;  // the scene checked last
		// See IndirectDraws::SceneRecordedFrames.
		std::atomic<std::uint64_t> sceneRecordedFrames{ 0 };
		/** @brief The adopted set, or an empty one. Commits and latch writes take every versioned buffer's address, SRV index and capacity from it. */
		const NamedVersions& Adopted() const
		{
			static const NamedVersions kNone;
			return adoptedSnapshot && adoptedSnapshot->versions ? *adoptedSnapshot->versions : kNone;
		}
		// Replaced snapshots go back to the builder, so the render thread releases nothing of them.
		Retired<SceneSnapshot> retiredSnapshots;
		// LeaveWorld's asks, and those applied.
		std::atomic<std::uint64_t> builderLeavesAsked{ 0 };
		std::uint64_t builderLeavesApplied = 0;  // the builder's
		bool sourceKeepsLeft = false;            // the builder's: the payload sources still hold the left world's draws
		/** @brief The builder's state. One pass at a time on the pool. */
		struct SnapshotBuilder
		{
			enum class Stage : std::uint8_t
			{
				Idle,  // remade when the frame's inputs move
				Make,
				Waiting,  // none sealed because a growth or build is pending
				// Sealed and draws built. Waits for recordings and GPU-ready versions, then for the publication gate.
				Recordings,
			};
			Stage stage = Stage::Idle;
			std::unique_ptr<SnapshotWork> work;
			// Work taken while the gate is closed. The coordinator is not told, so it publishes no more meanwhile.
			std::unique_ptr<SnapshotWork> held;
			HeldDraws<"the snapshot builder's draws"> draws;
			// Published once per draws.
			std::shared_ptr<const ScenePayload> payload;
			// The source whose versions are in flight. When it fails, the snapshot is posted without a payload and the next make rebuilds it.
			std::shared_ptr<const PayloadSource> payloadSource;
			bool payloadFailed = false;
			// Made once the payload is published, and posted once their sequences are GPU ready.
			std::shared_ptr<Draws::ViewBatchBuilder> viewBatches;
			// The last posted snapshot's, kept while the sets name the same version.
			std::shared_ptr<const FrameValueStaging> frameStaging;
			std::uint64_t serial = 0;
			std::uint64_t stamp = 0;  // the work's world, which the posted scene carries
			bool fresh = false;       // work taken and not yet made: PassThrough is tried once for it
			// A make took the frame's inputs but posted no snapshot of them yet. The last posted one is of older inputs, so nothing passes
			// through to it.
			bool inputsUnposted = false;
			/** @brief What a posted snapshot says of the RevisionInputs its revision was sealed from. */
			struct SealedInputs
			{
				std::array<std::uint64_t, static_cast<std::size_t>(RenderGraphRuntime::Segment::Count)> epochBuilds{};
				std::shared_ptr<const Draws::BuildState> build;
			} sealedInputs;
			/**
			 * @brief The last snapshot posted with a revision and complete draws, and what it was built from. A publication with the same inputs
			 * posts it again with its own deltas.
			 */
			struct Posted
			{
				::Snapshot::VersionHolds::Held<SceneSnapshot, "the last posted snapshot"> snapshot;
			} posted;
		} snapshotBuilder;
		/** @brief What the last make that sealed a revision read. A make with the same key keeps that revision. */
		struct RevisionReuse
		{
			struct Key
			{
				// The tables are compared by value: the coordinator pools them, so the same object can come back with other rows. The catalog
				// is weak, so a freed one is never taken for a new one at the same address.
				std::uint64_t tables = 0;
				std::weak_ptr<const PipelineCatalog> catalog;
				std::uint32_t tablesGeneration = 0;
				std::uint64_t inputs = 0;      // RevisionInputs::generation
				std::uint64_t lookups = 0;     // RevisionMake::lookupsWitness
				std::uint64_t shadowRows = 0;  // ShadowRowsWitness
				std::uint64_t volatiles = 0;   // other inputs, such as the event lists' asks
				bool operator==(const Key& a_other) const
				{
					const auto of = [](const Key& a_key) {
						return std::tie(a_key.tables, a_key.tablesGeneration, a_key.inputs, a_key.lookups, a_key.shadowRows, a_key.volatiles);
					};
					return of(*this) == of(a_other) && !catalog.owner_before(a_other.catalog) && !a_other.catalog.owner_before(catalog);
				}
			} key;
			bool valid = false;  // key is the last sealed revision's, which has not failed since
		} revisionReuse;
		std::atomic<bool> snapshotInputsMoved{ false };  // the frame posted revision inputs since the builder's last make
		/** @brief The newest work, once a build may start from it. Otherwise null, with the work held and the gate's opening armed to wake the builder. */
		std::unique_ptr<SnapshotWork> WorkToBuild();
		/**
		 * @brief Whether the held work's world ended after it was posted. No frame would adopt it. The next world's first publication replaces it.
		 */
		bool HeldBetweenWorlds() const;
	};
}
