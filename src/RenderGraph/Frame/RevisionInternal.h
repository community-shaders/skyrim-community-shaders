#pragma once

#include "RenderGraph/Frame/Revision.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/LatestSlot.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/D3D11Wrapper.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/DeclareLane.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraph/Frame/Starvation.h"
#include "Utils/Logging.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Frame/VariablesLane.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PipelineVersions.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Setting.h"

#include <ORGModuleServices/Async/RevisionAssembly.h>
#include <ORGModuleServices/Async/SerializedTaskPump.h>
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/ComposedVersions.h>
#include <ORGModuleServices/GrowableBufferSet.h>
#include <ORGModuleServices/VersionedBufferBuild.h>
#include <ORGModuleServices/TexelEncoding.h>
#include <ORGModuleServices/Variables.h>
#include <ORGModuleServices/VersionedTextureGrowth.h>
#include <Render/RenderGraph/FramePlacement.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <fmt/ranges.h>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

/**
* @brief Shared by the frame revision's files (Revision.cpp and Revision*.cpp): the revision's slots, the requests and the prepared
* revision, the fragment sources' state, the coordinator, and the helpers more than one of them uses. Only those files include it.
*/
namespace RenderGraph::Frame::Revision
{
	namespace detail
	{
		using GraphResources::Extent;

		/** @brief OnVersionsAdopted's listeners. Added before the first frame, read at each adoption. */
		struct VersionsAdoptedListeners
		{
			std::mutex mutex;
			std::vector<std::function<void()>> listeners;
		};

		VersionsAdoptedListeners& VersionsAdopted();

		// The revision's fragments. Inputs hold the variables' snapshot. Input waits hold the work
		// outside the frame that changed variables need (RegisterInputProducer), such as a swap chain replacement.
		inline constexpr std::uint32_t kRevisionInputs = 0;
		inline constexpr std::uint32_t kRevisionTextures = 1;
		inline constexpr std::uint32_t kRevisionBuffers = 2;
		inline constexpr std::uint32_t kRevisionBuilds = 3;
		inline constexpr std::uint32_t kRevisionRecordings = 4;
		inline constexpr std::uint32_t kRevisionInputWaits = 5;
		// Each fragment source's fragments: its fragment, then the buffer set its recordings name. They
		// inherit like the others, so a revision of CS stages keeps a source's adopted fragment and a fragment alone keeps the rest.
		inline constexpr std::uint32_t kRevisionFragmentSlots = 6;
		inline constexpr std::uint32_t kRevisionSlots = kRevisionFragmentSlots + 2 * kMaxFragmentSources;

		constexpr std::uint32_t FragmentSlot(FragmentSourceId a_source) { return kRevisionFragmentSlots + 2 * a_source; }
		constexpr std::uint32_t FragmentBuffersSlot(FragmentSourceId a_source) { return kRevisionFragmentSlots + 2 * a_source + 1; }

		// Segment values a source may own. RenderGraphRuntime::Segment has fewer.
		inline constexpr std::uint32_t kMaxSegments = 256;

		/** @brief A declared texture's newest extent, held by its twin's Alive() token since the twin may go first. */
		struct ExtentRequest
		{
			std::weak_ptr<const void> alive;
			GraphResources::Resource* twin = nullptr;
			Extent extent{};
			std::uint64_t frame = 0;  // the frame of the first extent since the twin last had the one asked for
			std::uint64_t renew = 0;  // nonzero: a new version even at the twin's extent (a declaration's renew count changed)
		};

		/**
		* @brief A buffer's newest contents, waiting for the next revision. A declared buffer's (Frame::DeclareBuffer) has no bytes:
		* its new element count needs no upload, and its twin takes the version at adoption.
		*/
		struct BufferRequest
		{
			std::weak_ptr<org::VersionedBuffer> buffer;
			std::uint32_t elements = 0;
			std::shared_ptr<std::vector<std::byte>> bytes;
			std::shared_ptr<const void> payload;
			std::weak_ptr<const void> twinAlive;
			GraphResources::StructuredBuffer* twin = nullptr;
		};

		/** @brief A texture the caller made, waiting to become its slot's next version (PublishTexture). */
		struct TextureRequest
		{
			std::weak_ptr<org::VersionedTexture> texture;
			std::shared_ptr<org::GloballyIndexedResource> image;
			std::shared_ptr<const void> owner;
		};

		/** @brief One buffer of a revision: its pending version and what the version was made for. */
		struct RevisionBuffer
		{
			const void* key = nullptr;  // VersionedBuffer::Key
			std::weak_ptr<org::VersionedBuffer> buffer;
			std::string name;
			std::uint32_t elements = 0;
			std::shared_ptr<const org::BufferVersion> version;
			std::shared_ptr<const void> payload;
			std::shared_ptr<std::vector<std::byte>> bytes;  // kept until the upload completed. Null for a declared buffer
			std::weak_ptr<const void> twinAlive;
			GraphResources::StructuredBuffer* twin = nullptr;  // a declared buffer's twin, which takes the version at adoption
		};

		/** @brief The value of the buffers fragment: names its buffers' pending versions to the recordings made for the revision. */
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

		/** @brief The value of the inputs fragment: the variables' values the revision started with. */
		struct RevisionInputs
		{
			std::shared_ptr<const org::services::VariableSnapshot> variables;
		};

		/** @brief One input a revision waits for, from a variable's producer. */
		struct RevisionInputWait
		{
			std::string variable;
			InputWait wait;
			bool ready = false;
		};

		/** @brief The value of the input waits fragment: what adoption runs for each input. */
		struct RevisionInputWaits
		{
			std::vector<std::function<void()>> adopt;
		};

		/** @brief The value of the builds fragment: the staged builds the revision attaches. */
		struct RevisionBuilds
		{
			std::vector<std::uint32_t> epochs;
		};

		/** @brief The value of the recordings fragment. */
		struct RevisionMemberRecordings
		{
			std::shared_ptr<FrameAnchors::RevisionRecordings> recordings;
		};

		/** @brief The value of a source's fragment slot. It names the fragment, and the source owns it. */
		struct RevisionSourceFragment
		{
			std::uint64_t serial = 0;
			std::uint64_t frameVersions = 0;
		};

		/** @brief The value of a source's buffers slot: the serial of the source's buffer set its recordings name. */
		struct RevisionSourceBuffers
		{
			std::uint64_t serial = 0;
		};

		/** @brief One revision: what the render thread planned, what the lane made of it, and its recordings. */
		struct PreparedRevision
		{
			// Written on the render thread before the lane takes it.
			std::uint64_t serial = 0;
			std::vector<std::shared_ptr<const GraphResources::PreparePlan>> plans;
			std::vector<GraphResources::Resource*> twins;
			std::vector<std::weak_ptr<const void>> alive;
			std::vector<std::string> names;
			std::vector<Extent> from;  // each twin's extent when planned
			std::vector<Extent> to;
			std::vector<std::uint64_t> renews;  // each twin's renew serial when planned
			// The 2D slots whose slice count it changes, or whose pending new count it takes back, with the count each gets (ORG
			// array-size versions). Graphs built for those counts switch in with it.
			std::vector<std::pair<std::shared_ptr<org::VersionedTexture>, std::uint32_t>> reshapes;
			std::vector<BufferRequest> bufferRequests;
			std::vector<TextureRequest> textureRequests;  // kept until adoption, so a superseded revision can give them back
			// The newest variables when it started, and the names of those changed since the revision before.
			std::shared_ptr<const org::services::VariableSnapshot> variables;
			std::string changedVariables;
			// What its variable changes need outside the frame, and the fragment that resolves once all of it is ready.
			std::vector<RevisionInputWait> inputWaits;
			std::shared_ptr<org::async::RevisionFragment> inputWaitsFragment;
			// The newest pipeline generation an input wait needs every graph at (InputWait::pipelineGeneration), 0 for none.
			std::uint64_t pipelineGeneration = 0;
			// The stage builds its declared clients' registrations need (Frame/Declare.h).
			std::vector<FrameAnchors::StageBuildNeed> needs;
			std::uint64_t firstInput = 0;
			std::uint64_t planned = 0;  // the frame it was handed to the lane
			std::shared_ptr<org::runtime::IUploadService> uploads;
			org::GraphHost* host = nullptr;
			// Written on the lane, then done.
			std::vector<GraphResources::PreparedVersion> versions;
			std::shared_ptr<const org::services::TextureVersionsMade> made;
			std::vector<std::shared_ptr<org::VersionedTexture>> published;  // the slots of textureRequests still alive
			std::vector<std::string> publishedNames;
			std::shared_ptr<const RevisionBuffers> buffers;
			std::shared_ptr<org::async::RevisionFragment> buffersFragment;
			std::shared_ptr<const org::async::GpuSubmissionSet> bufferTickets;  // notifies buffersFragment
			std::vector<std::uint32_t> closure;
			std::string error;
			double milliseconds = 0.0;
			std::atomic<bool> done{ false };
			// Render thread, once the lane is done.
			std::shared_ptr<const org::services::ComposedVersions> versionSet;
			std::shared_ptr<FrameAnchors::RevisionRecordings> recordings;
			std::vector<std::uint32_t> others;  // closure epochs that are not CS stages
			// A bit per fragment source with epochs among others. Each records a fragment against versionSet, adopted with it.
			std::uint32_t sourceMembers = 0;
			std::uint32_t recordingCount = 0;
			// Render thread: whether the builds for its reshapes were asked for, and the epochs asked.
			bool reshapeBuildsAsked = false;
			std::vector<std::uint32_t> reshapeEpochs;
			// The frame placement it adopts, or null. Then reshapeEpochs are the epochs it changes, whose graphs are built for it, and
			// twins are the textures it moves. buildsAttached: every staged build attached, as one set with the layout.
			std::shared_ptr<const org::FramePlacementVersion> layout;
			bool buildsAttached = false;
			// Render thread: the step Advance stopped at last, and whether a long wait was logged.
			std::string blocked;
			bool stuckLogged = false;
		};

		/** @brief Counts of small values: exact up to the last bucket, which holds the rest. */
		struct ValueCounts
		{
			std::array<std::uint32_t, 256> counts{};
			std::uint64_t total = 0;
			std::uint64_t highest = 0;

			void Note(std::uint64_t a_value)
			{
				++counts[(std::min)(a_value, static_cast<std::uint64_t>(counts.size() - 1))];
				++total;
				highest = (std::max)(highest, a_value);
			}
		};

		struct RevisionStats
		{
			std::uint64_t prepared = 0, adopted = 0, superseded = 0, askedAgain = 0, builds = 0, buffers = 0, variableRevisions = 0;
			std::uint32_t maxMembers = 0, maxRecordings = 0, maxBuilds = 0;
			ValueCounts inputFrames;
			// Fragments: adopted alone, adopted with a revision, and dropped by FragmentDrop.
			std::uint64_t fragmentsAlone = 0, fragmentsWithRevision = 0;
			std::array<std::uint64_t, 4> fragmentsDropped{};
		};

		/** @brief A registered fragment source and where its fragments stand. */
		struct SourceState
		{
			explicit SourceState(FragmentSource a_source) :
				source(std::move(a_source)), watch(source.name + "'s fragment for a revision") {}

			FragmentSource source;
			// Its newest fragment, from its builder (PublishFragment). A replaced one is released on the poster's thread.
			LatestSlot<Fragment, WholeValue> posted;
			// Render thread from here. A fragment recorded against the revision in preparation, adopted with it.
			std::optional<Fragment> held;
			// The last adopted revision that had its epochs in the closure: the frame versions a fragment adopted alone must name.
			std::uint64_t adoptedVersions = 0;
			// Whether its epochs ran in the last frame (FragmentSource::drawing), sampled at each Begin.
			bool drawing = false;
			// Fragments that could not serve a revision waiting for this source, since the last new input.
			StarvationWatch watch;
		};

		/** @brief A version an adoption replaced, watched until nothing holds its resource. */
		struct ReplacedVersion
		{
			std::weak_ptr<org::Resource> resource;
			std::string name;
			std::uint64_t bytes = 0;     // about: mip 0 times the mips' share, 0 when the format has no texel size
			std::uint64_t replaced = 0;  // the frame its adoption ran
			bool reported = false;       // logged as still held
		};

		/** @brief The payload of a buffer's adopted version. The weak buffer tells a destroyed one from a new one at its address. */
		struct AdoptedPayloadEntry
		{
			std::weak_ptr<org::VersionedBuffer> buffer;
			std::shared_ptr<const void> payload;
		};

		std::array<std::uint8_t, kMaxSegments> MakeSegmentSources();

		struct Coordinator
		{
			bool installed = false;
			// The lane's hand-off: the render thread posts one revision, the lane takes it.
			LatestSlot<std::shared_ptr<PreparedRevision>, WholeValue> laneJob;
			// Buffer contents, from any thread.
			std::mutex bufferMutex;
			std::map<const void*, BufferRequest> bufferRequests;
			std::uint64_t bufferFirstInput = 0;
			// Textures the callers made, from any thread.
			std::mutex textureMutex;
			std::map<const void*, TextureRequest> textureRequests;
			std::uint64_t textureFirstInput = 0;
			// Under bufferMutex. An entry goes when its buffer does (ReleaseRetired).
			std::map<const void*, AdoptedPayloadEntry> adoptedPayloads;
			// The fragment sources, registered before the first frame and read without a lock after.
			std::array<std::unique_ptr<SourceState>, kMaxFragmentSources> sources;
			std::uint32_t sourceCount = 0;
			// The source of each segment, kMaxFragmentSources for none.
			std::array<std::uint8_t, kMaxSegments> segmentSource = MakeSegmentSources();
			// Render thread from here.
			std::map<GraphResources::Resource*, ExtentRequest> extents;
			std::uint64_t extentSerial = 0;
			std::uint64_t renewSerial = 0;
			std::uint64_t plannedSerial = 0;
			// The starvation rule for the revision's member recordings.
			StarvationWatch revisionWatch{ "the frame revision's member recordings" };
			std::uint64_t serials = 0;
			// The variables: the newest snapshot taken at Begin and the one the last started revision carries.
			std::shared_ptr<const org::services::VariableSnapshot> variables;
			std::shared_ptr<const org::services::VariableSnapshot> startedVariables;
			std::uint64_t variablesFirstChange = 0;  // the frame of the first change no revision carries yet
			std::shared_ptr<PreparedRevision> preparing;
			std::shared_ptr<PreparedRevision> adopted;
			// The needs of a superseded revision, carried to the next one.
			std::vector<FrameAnchors::StageBuildNeed> carriedNeeds;
			std::deque<std::pair<std::uint64_t, std::shared_ptr<PreparedRevision>>> retiring;
			// Render thread. The versions adoptions replaced, watched until their memory goes (ReleaseRetired logs it).
			std::vector<ReplacedVersion> replaced;
			std::uint64_t replacedReleased = 0, replacedReleasedBytes = 0;  // for the session
			// The still-held versions for HeldReplacedVersions, published by ReleaseRetired; any thread reads them.
			std::mutex heldMutex;
			std::vector<HeldVersion> held;
			std::uint64_t heldPublished = 0;  // the frame of the last publication
			std::unique_ptr<org::async::RevisionAssembler> assembler = std::make_unique<org::async::RevisionAssembler>(kRevisionSlots);
			std::uint64_t adoptedLines = 0;
			// Mark's values, any thread.
			std::atomic<std::uint64_t> markRevision{ 0 }, markAdoptedVariables{ 0 }, markTakenVariables{ 0 };
			// The input producers by variable name (RegisterInputProducer).
			std::mutex producerMutex;
			std::map<std::string, InputProducer, std::less<>> producers;
			// The census, read by LogStats on any thread.
			std::mutex statsMutex;
			RevisionStats window;
			RevisionStats session;
		};

		/** @brief The coordinator. Never destroyed. */
		Coordinator& GetCoordinator();
		std::string ExtentText(const Extent& a_extent);

		// --- Fragment sources and their fragments (RevisionFragments.cpp) ---

		std::string EpochText(std::uint32_t a_epoch);
		void NoteSourceMembers(const Coordinator& a_coordinator, PreparedRevision& a_revision);
		bool HasSourceMember(const PreparedRevision* a_revision, FragmentSourceId a_source);
		RenderGraph::BuildManager& RequireBuilds(std::string_view a_what);
		std::optional<Fragment> TakePosted(Coordinator& a_coordinator, FragmentSourceId a_source, std::optional<Fragment> a_fragment);
		std::vector<std::uint32_t> ReshapeClosure(const PreparedRevision& a_revision);
		bool FragmentOnReshapeBuilds(const PreparedRevision& a_revision, const Fragment& a_fragment);
		bool AttachLayoutBuilds(Coordinator& a_coordinator, PreparedRevision& a_revision, std::string& a_why);
		bool AttachFragmentBuilds(Coordinator& a_coordinator, SourceState& a_state, Fragment& a_fragment);
		void SetFragment(org::async::RevisionAssembler::Draft& a_draft, FragmentSourceId a_source, const Fragment& a_fragment);
		void InstallFragment(SourceState& a_state, const Fragment& a_fragment);
		bool AdoptAlone(Coordinator& a_coordinator, FragmentSourceId a_source, std::optional<Fragment>& a_fragment);
		bool FragmentPinned(const Fragment& a_fragment, std::uint64_t a_generation);
		void DropHeldFragments(Coordinator& a_coordinator, std::string_view a_why);

		// --- Inputs and the lane's preparation (RevisionPrepare.cpp) ---

		void NoteNewInput(Coordinator& a_coordinator);
		void OnExtent(GraphResources::Resource& a_twin, const Extent& a_extent, bool a_renew);
		void OnBufferElements(Coordinator& a_coordinator, GraphResources::StructuredBuffer& a_buffer, std::uint32_t a_elements, bool a_zero,
			std::uint64_t a_frame);
		void StartPreparation(Coordinator& a_coordinator, std::uint64_t a_frame);

		// --- The memory of replaced versions (RevisionMemory.cpp) ---

		void WatchReplaced(Coordinator& a_coordinator, const std::shared_ptr<org::Resource>& a_old, std::string_view a_name, std::uint64_t a_frame);
		void ReleaseRetired(Coordinator& a_coordinator, std::uint64_t a_frame);

		// --- Advance and adoption (RevisionAdopt.cpp) ---

		void Advance(Coordinator& a_coordinator, std::uint64_t a_frame);
		void ReportStuck(Coordinator& a_coordinator, std::uint64_t a_frame);
	}

	// The files' shared helpers are found from the revision's namespace, as the file-local ones are.
	using namespace detail;
}
