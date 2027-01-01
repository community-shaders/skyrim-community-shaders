#pragma once

#include "RenderGraph/Frame/Revision.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/DeclareLane.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraph/Frame/Starvation.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Frame/VariablesLane.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Logging.h"
#include "Utils/Setting.h"

#include <ORGModuleServices/Async/ArtifactResources.h>
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/ComposedVersions.h>
#include <ORGModuleServices/GrowableBufferSet.h>
#include <ORGModuleServices/TexelEncoding.h>
#include <ORGModuleServices/Variables.h>
#include <ORGModuleServices/VersionedBufferBuild.h>
#include <ORGModuleServices/VersionedTextureGrowth.h>
#include <OpenRenderGraph/DriverWorkarounds.h>
#include <Render/RenderGraph/FramePlacement.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/KeptSlots.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fmt/ranges.h>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

/** @brief What the Revision*.cpp files share. Only they include it. */
namespace RenderGraph::Frame::Revision
{
	namespace detail
	{
		using GraphResources::Extent;

		/** @brief Added before the first frame, read at each adoption. */
		struct VersionsAdoptedListeners
		{
			std::mutex mutex;
			std::vector<std::function<void()>> listeners;
		};

		VersionsAdoptedListeners& VersionsAdopted();

		/** @brief A declared texture's newest extent. The twin may go first. */
		struct ExtentRequest
		{
			std::weak_ptr<const void> alive;
			GraphResources::Resource* twin = nullptr;
			Extent extent{};
			std::uint64_t renew = 0;  // nonzero: a new version even at the twin's extent
		};

		/** @brief A buffer's newest contents. A declared buffer's has no bytes, and its twin takes the version at adoption. */
		struct BufferRequest
		{
			std::weak_ptr<org::VersionedBuffer> buffer;
			std::uint32_t elements = 0;
			std::shared_ptr<std::vector<std::byte>> bytes;
			std::shared_ptr<const void> payload;
			std::weak_ptr<const void> twinAlive;
			GraphResources::StructuredBuffer* twin = nullptr;
		};

		/** @brief PublishTexture's. */
		struct TextureRequest
		{
			std::weak_ptr<org::VersionedTexture> texture;
			std::shared_ptr<org::GloballyIndexedResource> image;
			std::shared_ptr<const void> owner;
		};

		/** @brief A buffer's pending version. */
		struct RevisionBuffer
		{
			const void* key = nullptr;  // VersionedBuffer::Key
			std::weak_ptr<org::VersionedBuffer> buffer;
			std::string name;
			std::uint32_t elements = 0;
			std::shared_ptr<const org::BufferVersion> version;  // its owner is the request's payload
			std::shared_ptr<std::vector<std::byte>> bytes;      // kept until the upload completed. Null for a declared buffer
			std::weak_ptr<const void> twinAlive;
			GraphResources::StructuredBuffer* twin = nullptr;  // a declared buffer's
		};

		/** @brief Names the pending versions to the recordings made for the revision. */
		class RevisionBuffers final : public org::IResourceVersions
		{
		public:
			explicit RevisionBuffers(std::vector<RevisionBuffer> a_buffers) :
				buffers(std::move(a_buffers)) {}

			std::shared_ptr<const org::BufferVersion> Find(const org::VersionedBuffer& a_buffer) const noexcept override
			{
				for (const auto& entry : buffers)
					if (entry.key == a_buffer.Key())
						return entry.version;
				return nullptr;
			}

			std::vector<RevisionBuffer> buffers;
		};

		struct RevisionInputWait
		{
			std::string variable;
			InputWait wait;
			bool ready = false;
		};

		struct PreparedRevision
		{
			// Written on the render thread before its job starts. twins to renews are as planned, one entry per twin.
			std::uint64_t serial = 0;
			std::vector<std::shared_ptr<const GraphResources::PreparePlan>> plans;
			std::vector<GraphResources::Resource*> twins;
			std::vector<std::weak_ptr<const void>> alive;
			std::vector<std::string> names;
			std::vector<Extent> from;
			std::vector<Extent> to;
			std::vector<std::uint64_t> renews;
			// The 2D slots whose slice count it changes, or whose pending count it takes back, with the new count. Graphs built for those
			// switch in with it.
			std::vector<std::pair<std::shared_ptr<org::VersionedTexture>, std::uint32_t>> reshapes;
			std::vector<BufferRequest> bufferRequests;
			std::vector<TextureRequest> textureRequests;  // kept until adoption, so a superseded revision can give them back
			// The newest when it started, and the names of those changed since the revision before.
			std::shared_ptr<const org::services::VariableSnapshot> variables;
			std::string changedVariables;
			std::vector<RevisionInputWait> inputWaits;
			// The newest InputWait::pipelineGeneration, 0 for none.
			std::uint64_t pipelineGeneration = 0;
			// The stage builds its clients' registrations need.
			std::vector<FrameAnchors::StageBuildNeed> needs;
			std::uint64_t started = 0;  // the frame
			std::shared_ptr<org::runtime::IUploadService> uploads;
			org::GraphHost* host = nullptr;
			// For a size change where the driver needs the new versions in the old ones' descriptor slots (OpenRenderGraph/DriverWorkarounds.h).
			// The adoption then waits for the GPU and writes the slots.
			bool keepsSlots = false;
			// Written by its job before done.
			std::vector<org::services::TextureVersionRequest> versions;  // the twins'
			std::shared_ptr<const org::services::TextureVersionsMade> made;
			std::vector<std::shared_ptr<org::VersionedTexture>> published;  // the slots of textureRequests still alive
			std::vector<std::string> publishedNames;
			std::shared_ptr<const RevisionBuffers> buffers;
			std::shared_ptr<const org::async::GpuSubmissionSet> bufferUploads;  // null without any
			std::vector<std::uint32_t> closure;
			std::string error;
			double milliseconds = 0.0;
			std::atomic<bool> done{ false };
			// Render thread, once done.
			std::shared_ptr<const org::services::ComposedVersions> versionSet;
			std::shared_ptr<FrameAnchors::RevisionRecordings> recordings;
			std::vector<std::uint32_t> others;  // closure epochs that are not CS stages
			// The fragment source has epochs among others, so its fragment is recorded against versionSet and adopted with it.
			bool sourceMember = false;
			std::uint32_t recordingCount = 0;
			// Whether the builds for its reshapes were asked for, and of which epochs.
			bool reshapeBuildsAsked = false;
			std::vector<std::uint32_t> reshapeEpochs;
			// The frame placement it adopts, or null. reshapeEpochs are then the epochs it changes, and twins the textures it moves.
			std::shared_ptr<const org::FramePlacementVersion> layout;
			// What Advance waited for last, and whether a long wait was logged.
			std::string blocked;
			bool stuckLogged = false;
		};

		/** @brief Render thread. */
		struct SourceState
		{
			explicit SourceState(FragmentSource a_source) :
				source(std::move(a_source)), watch(source.name + "'s fragment for a revision") {}

			FragmentSource source;
			// Recorded against the revision in preparation.
			std::optional<Fragment> held;
			// The last adopted revision with its epochs, whose versions a fragment adopted alone must name.
			std::uint64_t adoptedVersions = 0;
			// FragmentSource::drawing, sampled at each Begin.
			bool drawing = false;
			// Fragments that could not serve a waiting revision, since the last new input.
			StarvationWatch watch;
		};

		/** @brief Listed until nothing holds the resource. */
		struct ReplacedVersion
		{
			std::weak_ptr<org::Resource> resource;
			std::string name;
			std::uint64_t bytes = 0;     // an estimate, 0 when the format has no texel size
			std::uint64_t replaced = 0;  // the frame of the adoption
		};

		struct Coordinator
		{
			bool installed = false;
			// From any thread.
			std::mutex bufferMutex;
			std::map<const void*, BufferRequest> bufferRequests;
			// From any thread.
			std::mutex textureMutex;
			std::map<const void*, TextureRequest> textureRequests;
			// Registered before the first frame and read without a lock after. May be null.
			std::unique_ptr<SourceState> source;
			// Render thread from here.
			std::map<GraphResources::Resource*, ExtentRequest> extents;
			std::uint64_t extentSerial = 0;
			std::uint64_t renewSerial = 0;
			std::uint64_t plannedSerial = 0;
			StarvationWatch revisionWatch{ "the frame revision's member recordings" };
			std::uint64_t serials = 0;
			// The newest snapshot taken at Begin, and the one the last started revision carries.
			std::shared_ptr<const org::services::VariableSnapshot> variables;
			std::shared_ptr<const org::services::VariableSnapshot> startedVariables;
			std::shared_ptr<PreparedRevision> preparing;
			// A superseded revision's, for the next one.
			std::vector<FrameAnchors::StageBuildNeed> carriedNeeds;
			// The versions adoptions replaced, until their memory goes (ForgetReleased). Only the render thread changes it, under the mutex, and
			// any other thread reads it under the mutex (HeldReplacedVersions).
			std::mutex replacedMutex;
			std::vector<ReplacedVersion> replaced;
			std::uint64_t adoptedLines = 0;
			// Which frame placements follow from a size change. Only where the driver needs its slots kept.
			org::runtime::SizeChangeMoves sizeMoves;
			// Mark's values, any thread.
			std::atomic<std::uint64_t> markRevision{ 0 }, markAdoptedVariables{ 0 }, markTakenVariables{ 0 };
			std::mutex producerMutex;
			std::map<std::string, InputProducer, std::less<>> producers;
		};

		/** @brief Never destroyed. */
		Coordinator& GetCoordinator();
		std::string ExtentText(const Extent& a_extent);

		// RevisionFragments.cpp

		std::string EpochText(std::uint32_t a_epoch);
		void NoteSourceMember(const Coordinator& a_coordinator, PreparedRevision& a_revision);
		RenderGraph::BuildManager& RequireBuilds(std::string_view a_what);
		void HoldForRevision(Coordinator& a_coordinator, std::optional<Fragment>& a_fragment);
		std::vector<std::uint32_t> ReshapeClosure(const PreparedRevision& a_revision);
		void DropHeldOnOldBuild(Coordinator& a_coordinator, const PreparedRevision& a_revision);
		bool AttachFragmentBuilds(Coordinator& a_coordinator, Fragment& a_fragment);
		void InstallFragment(const Coordinator& a_coordinator, const Fragment& a_fragment);
		void AdoptAlone(Coordinator& a_coordinator, std::optional<Fragment>& a_fragment);
		void DropHeldFragment(Coordinator& a_coordinator, std::string_view a_why);

		// RevisionPrepare.cpp

		std::vector<const org::IVersionedResource*> ChangedSlots(const PreparedRevision& a_revision, std::vector<std::shared_ptr<org::VersionedBuffer>>& a_held);
		void NoteNewInput(Coordinator& a_coordinator);
		void OnExtent(GraphResources::Resource& a_twin, const Extent& a_extent, bool a_renew);
		void StartPreparation(Coordinator& a_coordinator, std::uint64_t a_frame);

		// RevisionMemory.cpp

		void WatchReplaced(Coordinator& a_coordinator, const std::shared_ptr<org::Resource>& a_old, std::string_view a_name, std::uint64_t a_frame);
		void ForgetReleased(Coordinator& a_coordinator);

		// RevisionAdopt.cpp

		void Advance(Coordinator& a_coordinator, std::uint64_t a_frame);
		void ReportStuck(Coordinator& a_coordinator, std::uint64_t a_frame);
	}

	using namespace detail;
}
