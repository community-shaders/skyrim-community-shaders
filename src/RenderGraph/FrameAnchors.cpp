// Frame anchors: the recipe table's stages as the anchors read them, client registration, the anchors' shared state,
// and the graph extension that puts each stage's passes into its builds.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Snapshot/Holders.h"

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include "EngineZones.h"
#include "Globals.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "EnginePorts/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ScreenTaps.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Utils/Hash.h"

#include <DirectXTex.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/LatchBlock.h>
#include <Render/PassExecutionContext.h>
#include <Render/PreparedPass.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>
#include <unordered_set>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <source_location>
#include <typeindex>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		constexpr const char* kExtensionId = "cs.org.frame-anchors";

		// The recipe table's epochs in frame order. AddToFrame puts each stage's epoch just before the next one in this order.
		constexpr auto kTimeline = Table::Timeline();

		std::uint32_t RankOf(std::uint32_t a_segment)
		{
			for (std::uint32_t i = 0; i < kTimeline.size(); ++i)
				if (static_cast<std::uint32_t>(kTimeline[i]) == a_segment)
					return i;
			return static_cast<std::uint32_t>(kTimeline.size());
		}

		bool HasPassesAt(const ClientDesc& a_client, Anchor a_anchor)
		{
			return std::ranges::any_of(a_client.passes, [&](const PassDesc& a_pass) { return a_pass.anchor == a_anchor; });
		}

		/** @brief The steps of a declared segment that hold a client, a bit per step. */
		StepMask StepMaskOf(std::uint32_t a_declared, const ClientDesc& a_client)
		{
			StepMask mask = 0;
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (StepHolds(declaredInfo[a_declared].steps[k], a_client))
					mask |= StepMask{ 1 } << k;
			return mask;
		}

		/** @brief Whether a key has a pass present. A null key has every pass. a_row is -1 for none. */
		bool KeyHas(const BuildKey* a_key, const ClientDesc& a_client, std::int32_t a_row)
		{
			if (!a_key || a_key->all)
				return true;
			const auto* client = a_key->Find(&a_client);
			if (!client)
				return true;
			if (!client->present)
				return false;
			return a_row < 0 || a_row >= 256 || (client->rows[static_cast<std::size_t>(a_row) / 64] >> (static_cast<std::uint32_t>(a_row) % 64) & 1u) != 0;
		}

		/** @brief The serial the anchor's graphs were built from: for a shared anchor, the oldest stage's. */
		std::uint64_t BuiltSerial(const State& a_state, std::uint32_t a_index)
		{
			return a_state.built[a_index].load(std::memory_order_acquire);
		}

		/** @brief The epochs whose graphs hold the passes of the anchors in a_mask. */
		std::vector<std::uint32_t> EpochsOf(const State& a_state, std::uint32_t a_mask)
		{
			std::vector<std::uint32_t> epochs;
			// An anchor's passes are in the graphs of the stages with a step there.
			for (std::uint32_t i = 0; i < kAnchors; ++i) {
				if (!(a_mask >> i & 1u))
					continue;
				for (std::uint32_t d = 0; d < kDeclared; ++d)
					if (a_state.declaredEpochs[d] && (StepAnchorsOf(d) >> i & 1u) && std::ranges::find(epochs, EpochOfDeclared(d)) == epochs.end())
						epochs.push_back(EpochOfDeclared(d));
			}
			return epochs;
		}

		bool SegmentHolds(std::uint32_t a_declared, const ClientDesc& a_client);

		std::uint32_t AnchorMask(const ClientDesc& a_client)
		{
			std::uint32_t mask = 0;
			for (const auto& pass : a_client.passes)
				if (IndexOf(pass.anchor) < kAnchors)
					mask |= 1u << IndexOf(pass.anchor);
			return mask;
		}

		/** @brief Closes a departed registration's gates at every run until its anchors are rebuilt without it. a_kept belongs to the replacement. */
		void RetireGates(State& a_state, const ClientDesc& a_client, const std::vector<std::shared_ptr<RenderGraph::RunGate>>& a_kept = {})
		{
			std::vector<std::shared_ptr<RenderGraph::RunGate>> gates;
			for (const auto& gate : a_client.gates)
				if (gate && std::ranges::find(a_kept, gate) == a_kept.end())
					gates.push_back(gate);
			if (!gates.empty())
				a_state.retired.push_back({ std::move(gates), AnchorMask(a_client), a_state.serial });
		}

		/** @brief Whether gpuGated passes record ahead and gate on the GPU through indirect counts. Native mode. */
		bool GpuGates()
		{
			return RenderGraph::Engine::Native::Active();
		}

		/** @brief A stage's graph failed to build. Stops the game, naming the clients of the build that are still registered. Render thread. */
		[[noreturn]] void FailBuild(std::uint32_t a_declared, const Snapshot& a_failed, const std::string& a_error)
		{
			auto lock = Guard();
			std::vector<std::shared_ptr<const ClientDesc>> clients;
			for (const auto& client : a_failed.clients)
				if (SegmentHolds(a_declared, *client) && std::ranges::find(Anchors().clients, client, &Client::desc) != Anchors().clients.end())
					clients.push_back(client);
			RenderGraph::Fatal("frame anchors", fmt::format("the {} graph failed to build with the clients [{}]: {}", declaredInfo[a_declared].names.label,
													IdsOf(clients), a_error));
		}

		/** @brief Whether one of a declared segment's steps holds the client. */
		bool SegmentHolds(std::uint32_t a_declared, const ClientDesc& a_client)
		{
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (StepHolds(declaredInfo[a_declared].steps[k], a_client))
					return true;
			return false;
		}

		/**
		* @brief The part of a snapshot that one declared segment's graph is built from: its clients, their passes and the imports.
		* A graph keeps what it was built from until it is replaced, and a stage that doesn't rebuild must not keep another stage's
		* replaced clients, or the resources their descriptions own, alive.
		*/
		std::shared_ptr<const Snapshot> SegmentSnapshot(const Snapshot& a_full, std::uint32_t a_declared)
		{
			auto segment = std::make_shared<Snapshot>();
			segment->serial = a_full.serial;
			segment->clients = a_full.segmentClients[a_declared];
			for (const auto& scheduled : a_full.passes)
				if (a_full.segmentById[a_declared].contains(scheduled.client->id))
					segment->passes.push_back(scheduled);
			segment->imports = a_full.imports;
			segment->segmentClients[a_declared] = a_full.segmentClients[a_declared];
			segment->segmentClientSteps[a_declared] = a_full.segmentClientSteps[a_declared];
			segment->sharedConstantSteps[a_declared] = a_full.sharedConstantSteps[a_declared];
			for (std::uint32_t i = 0; i < segment->clients.size(); ++i)
				segment->clientById.emplace(segment->clients[i]->id, i);
			segment->segmentById[a_declared] = a_full.segmentById[a_declared];
			return segment;
		}

		class AnchorExtension final : public org::IRenderGraphExtension
		{
		public:
			explicit AnchorExtension(std::shared_ptr<const Snapshot> a_snapshot) :
				snapshot(std::move(a_snapshot)) {}

			void PrepareForBuild(org::RenderGraph& a_graph) override
			{
				if (!snapshot)
					return;
				const std::uint32_t epoch = a_graph.PassEpochFilter();
				const std::uint32_t declared = DeclaredOfEpoch(epoch);
				if (declared == kDeclared) {
					snapshot.reset();
					return;
				}
				snapshot = SegmentSnapshot(*snapshot, declared);
				// Record what this graph was built from when it is installed. That is at attach for a managed build, which may be dropped,
				// or at once for a build the host makes on the owner thread.
				// The passes this build makes. Their revisions are part of the segment's description.
				declaredPasses = std::make_shared<std::vector<std::weak_ptr<org::RenderPass>>>();
				// The stage's key as the build starts.
				key = Anchors().nextKeys[declared].load(std::memory_order_acquire);
				const auto commit = [declared, built = snapshot, passes = declaredPasses, built_key = key] {
					auto& anchors = Anchors();
					anchors.declaredSnapshots[declared].store(built, std::memory_order_release);
					anchors.declaredPasses[declared].store(passes, std::memory_order_release);
					anchors.declaredKeys[declared].store(built_key, std::memory_order_release);
					for (std::uint32_t i = 0; i < kAnchors; ++i)
						if (WholeAnchorsOf(declared) >> i & 1u) {
							anchors.built[i].store(built->serial, std::memory_order_release);
						} else if (StepAnchorsOf(declared) >> i & 1u) {
							// A shared anchor is in the graphs once every stage with a step there was built with its clients.
							std::uint64_t serial = UINT64_MAX;
							for (std::uint32_t d = 0; d < kDeclared; ++d)
								if (anchors.declaredEpochs[d] && (StepAnchorsOf(d) >> i & 1u)) {
									const auto snapshot = anchors.declaredSnapshots[d].load(std::memory_order_acquire);
									serial = (std::min)(serial, snapshot ? snapshot->serial : 0);
								}
							anchors.built[i].store(serial == UINT64_MAX ? 0 : serial, std::memory_order_release);
						}
				};
				tapped = std::make_shared<std::atomic<bool>>(false);
				const auto onFailed = [declared, epoch, built = snapshot, held = tapped](const std::string& a_error) {
					// A diagnostic capture's taps are not worth the game: the stage is built again without them.
					if (held->load(std::memory_order_acquire) && RenderGraph::ScreenTaps::Drop(a_error)) {
						RenderGraph::Builds::Ask({ .epochs = { epoch } }, "a diagnostic capture dropped its screen taps");
						return;
					}
					FailBuild(declared, *built, a_error);
				};
				// A staged build: its snapshot and passes describe the frames it is recorded for before its attach.
				(void)RenderGraph::Builds::DeferStaged([declared, built = snapshot, passes = declaredPasses, built_key = key] {
					auto& anchors = Anchors();
					anchors.stagedSnapshots[declared].store(built, std::memory_order_release);
					anchors.stagedPasses[declared].store(passes, std::memory_order_release);
					anchors.stagedKeys[declared].store(built_key, std::memory_order_release);
				});
				if (!RenderGraph::Builds::Defer(commit, onFailed))
					commit();
				// Each import's slot is the id's resolver, so a declaration by id follows its versions too.
				for (const auto& [id, slot] : snapshot->imports)
					if (const org::ResourceIdentifier identifier(id); !a_graph._resolverMap.contains(identifier))
						a_graph.RegisterResolver(identifier, slot);
				for (const auto& client : snapshot->clients)
					if (client->registerResources)
						client->registerResources(a_graph);
				// One line per build: the declared transients its clients registered.
				::RenderGraph::Frame::Detail::LogBuildTransients(declaredInfo[declared].names.label);
			}

			void GatherStructuralPasses(org::RenderGraph& a_graph, std::vector<org::ExternalPassDesc>& a_out) override
			{
				if (!snapshot)
					return;
				const std::uint32_t epoch = a_graph.PassEpochFilter();
				if (const std::uint32_t declared = DeclaredOfEpoch(epoch); declared != kDeclared)
					GatherDeclared(a_graph, declared, epoch, a_out);
			}

		private:
			/**
			* @brief A declared segment's graph, with its steps' passes in order and one shared-constants upload ahead of them.
			* atExecution passes record late, inline at the segment's submission, unless their draws are GPU-gated.
			*/
			void GatherDeclared(org::RenderGraph& a_graph, std::uint32_t a_declared, std::uint32_t a_epoch, std::vector<org::ExternalPassDesc>& a_out) const
			{
				const auto& clients = SegmentClients(*snapshot, a_declared);
				const auto& info = declaredInfo[a_declared];
				const auto note = [&](const std::shared_ptr<org::RenderPass>& a_pass) {
					if (declaredPasses && a_pass)
						declaredPasses->push_back(a_pass);
				};
				// A pass the build's key leaves out is not handed to ORG at all.
				const BuildKey* const buildKey = key.get();
				const auto firstPass = a_out.size();
				// Logs the stage's pass count once per build, to check a frame kind's stage carries only its own passes.
				struct CountLine
				{
					const std::vector<org::ExternalPassDesc>& out;
					std::size_t first;
					const char* label;
					~CountLine() { logger::info("[ORG] frame segments: a build of the {} holds {} passes", label, out.size() - first); }
				} countLine{ a_out, firstPass, info.names.label };
				const auto segment = static_cast<::RenderGraph::Frame::SegmentId>(a_declared);
				StepMask uploads = 0;  // the steps with a client that reads the shared constants
				for (std::uint32_t k = 0; k < info.stepCount; ++k)
					if (std::ranges::any_of(snapshot->clients, [&](const auto& a_client) {
							return a_client->sharedConstants && StepHolds(info.steps[k], *a_client) && KeyHas(buildKey, *a_client, -1);
						}))
						uploads |= StepMask{ 1 } << k;
				if (uploads) {
					auto upload = SharedConstants::MakeUploadPass(segment, uploads);
					note(upload);
					a_out.push_back(org::ExternalPassDesc::Copy("cs.shared.upload", std::move(upload))
							.PreferQueue(org::QueueKind::Graphics)
							.Epoch(a_epoch));
				}
				// A diagnostic capture's pictures, right before or after the pass whose textures they show.
				const auto tap = [&](std::string_view a_pass, bool a_before) {
					auto made = RenderGraph::ScreenTaps::TapAt(a_graph, a_epoch, a_pass, a_before);
					if (!made.tap)
						return;
					if (tapped)
						tapped->store(true, std::memory_order_release);
					const auto name = fmt::format("cs.capture.tap.{}.{}", a_before ? "before" : "after", a_pass);
					auto desc = org::ExternalPassDesc::Compute(name, std::move(made.tap));
					desc.PreferQueue(org::QueueKind::Graphics);
					desc.RecordAtExecution();
					a_out.push_back(std::move(desc.Epoch(a_epoch)));
					auto copy = org::ExternalPassDesc::Copy(name + ".copy", std::move(made.copy));
					copy.PreferQueue(org::QueueKind::Graphics);
					copy.RecordAtExecution();
					a_out.push_back(std::move(copy.Epoch(a_epoch)));
				};
				for (std::uint32_t k = 0; k < info.stepCount; ++k) {
					const auto& step = info.steps[k];
					const auto emit = [&](const ScheduledPass& scheduled, std::uint32_t instance, bool instanced) {
						const auto& pass = *scheduled.pass;
						if (!KeyHas(buildKey, *scheduled.client, pass.row))
							return;
						const auto found = std::ranges::find(clients, scheduled.client);
						const auto bit = static_cast<std::uint32_t>(found - clients.begin());
						auto made = instanced ? pass.makeInstance(instance) : pass.make ? pass.make() : pass.makeInstance ? pass.makeInstance(0) : nullptr;
						if (!made)
							return;
						made->SetHostTag(SharedConstants::TagOf(segment, k));
						made->SetSkipWhen([a_declared, bit, instanced, instance, row = pass.row](const org::IHostExecutionData* a_data) {
							const auto* data = a_data ? a_data->Get<SegmentHostData>() : nullptr;
							if (!data || data->segment != a_declared)
								return false;
							// A row the description did not select records only its barriers.
							if (row >= 0 && row < 256 && !(data->fields.rows[static_cast<std::size_t>(row) / 64] >> (static_cast<std::uint32_t>(row) % 64) & 1u))
								return true;
							// A client past the described ones is always on.
							if (bit >= RenderGraph::Frame::kSegmentClients)
								return false;
							if (!(data->fields.clientsOn >> bit & 1u))
								return true;
							return instanced && instance >= data->fields.instances[bit];
						});
						// A gated pass without indirect draws still reads its run's gate answers when it records, so it records at execution.
						const bool live = pass.atExecution && !(pass.gpuGated && GpuGates()) && pass.queue == PassQueue::Default && a_graph.PassEpochRecordsAtExecution();
						if (!live)
							note(made);
						std::string name = instanced ? fmt::format("{}.i{}", pass.name, instance) : pass.name;
						const std::string tapped = name;
						tap(tapped, true);
						auto desc = pass.kind == PassKind::Compute ? org::ExternalPassDesc::Compute(std::move(name), std::move(made)) :
						            pass.kind == PassKind::Copy    ? org::ExternalPassDesc::Copy(std::move(name), std::move(made)) :
						                                             org::ExternalPassDesc::Render(std::move(name), std::move(made));
						if (pass.queue == PassQueue::Compute)
							desc.PreferQueue(org::QueueKind::Compute);
						else if (pass.kind != PassKind::Render)
							desc.PreferQueue(org::QueueKind::Graphics);
						if (live)
							desc.RecordAtExecution();
						a_out.push_back(std::move(desc.Epoch(a_epoch)));
						tap(tapped, false);
					};
					std::vector<const ClientDesc*> major;  // instanceMajor clients already made at this step
					for (const auto& scheduled : snapshot->passes) {
						if (scheduled.pass->anchor != step.anchor || !StepHolds(step, *scheduled.client))
							continue;
						// A client with instances gets one pass per instance. Instance k is off when the description declares k or fewer.
						const bool instanced = scheduled.client->maxInstances > 1 && scheduled.pass->makeInstance;
						const auto [first, count] = instanced ? StepInstances(step, *scheduled.client) : std::pair<std::uint32_t, std::uint32_t>{ 0, 1 };
						if (instanced && scheduled.client->instanceMajor) {
							// Instance-major order, every pass of the first instance and then the next. This matches the taps' order.
							if (std::ranges::find(major, scheduled.client.get()) != major.end())
								continue;
							major.push_back(scheduled.client.get());
							for (std::uint32_t instance = first; instance < first + count; ++instance)
								for (const auto& other : snapshot->passes)
									if (other.client == scheduled.client && other.pass->anchor == step.anchor && other.pass->makeInstance)
										emit(other, instance, true);
							continue;
						}
						for (std::uint32_t instance = first; instance < first + count; ++instance)
							emit(scheduled, instance, instanced);
					}
				}
				tap(RenderGraph::ScreenTaps::kEnd, false);
			}

			// The passes and key a declared segment's build was made with.
			std::shared_ptr<std::vector<std::weak_ptr<org::RenderPass>>> declaredPasses;
			std::shared_ptr<std::atomic<bool>> tapped;  // this build holds a diagnostic capture's screen taps
			std::shared_ptr<const BuildKey> key;
			std::shared_ptr<const Snapshot> snapshot;
		};

		/** @brief Whether the recipe table names client a_id at a_anchor. */
		bool TableNames(std::string_view a_id, Anchor a_anchor)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				for (std::uint32_t k = 0; k < declaredInfo[d].stepCount; ++k)
					if (declaredInfo[d].steps[k].anchor == a_anchor && Table::Has(declaredInfo[d].steps[k].clients, a_id))
						return true;
			return false;
		}
	}

	namespace detail
	{
		std::uint32_t IndexOf(Anchor a_anchor) { return static_cast<std::uint32_t>(a_anchor); }

		/** @brief The steps of each declared segment whose table entry names a client id, a bit per step. Zeros for an id no step names. */
		const std::array<StepMask, kDeclared>& NamedSteps(std::string_view a_id)
		{
			// The table is constant, so the map is made once.
			static const auto byId = [] {
				std::unordered_map<std::string_view, std::array<StepMask, kDeclared>> map;
				for (std::uint32_t d = 0; d < kDeclared; ++d)
					for (std::uint32_t k = 0; k < declaredInfo[d].stepCount; ++k)
						for (const auto name : declaredInfo[d].steps[k].clients)
							if (!name.empty())
								map[name][d] |= StepMask{ 1 } << k;
				return map;
			}();
			static constexpr std::array<StepMask, kDeclared> kNone{};
			const auto found = byId.find(a_id);
			return found != byId.end() ? found->second : kNone;
		}

		/** @brief The anchors a declared segment has a step at, a bit each. */
		std::uint32_t StepAnchorsOf(std::uint32_t a_declared)
		{
			std::uint32_t mask = 0;
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (declaredInfo[a_declared].steps[k].anchor != Anchor::Count)
					mask |= 1u << static_cast<std::uint32_t>(declaredInfo[a_declared].steps[k].anchor);
			return mask;
		}

		/** @brief The anchors a declared segment holds wholly, a bit each. */
		std::uint32_t WholeAnchorsOf(std::uint32_t a_declared)
		{
			std::uint32_t mask = 0;
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (declaredInfo[a_declared].steps[k].anchor != Anchor::Count && declaredInfo[a_declared].steps[k].whole)
					mask |= 1u << static_cast<std::uint32_t>(declaredInfo[a_declared].steps[k].anchor);
			return mask;
		}

		/** @brief The step of a declared segment at an anchor (the first one), or kMaxSteps. */
		std::uint32_t StepAt(std::uint32_t a_declared, Anchor a_anchor)
		{
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (declaredInfo[a_declared].steps[k].anchor == a_anchor)
					return k;
			return kMaxSteps;
		}

		/** @brief Whether a step holds a client. */
		bool StepHolds(const Step& a_step, const ClientDesc& a_client)
		{
			if (a_step.anchor == Anchor::Count || !HasPassesAt(a_client, a_step.anchor))
				return false;
			return Table::Has(a_step.clients, a_client.id);
		}

		/** @brief The range of a_client's instances this step makes. */
		std::pair<std::uint32_t, std::uint32_t> StepInstances(const Step& a_step, const ClientDesc& a_client)
		{
			const std::uint32_t max = std::min<std::uint32_t>(a_client.maxInstances, 255);
			const std::uint32_t first = std::min<std::uint32_t>(a_step.firstInstance, max);
			const std::uint32_t count = a_step.instanceCount ? std::min<std::uint32_t>(a_step.instanceCount, max - first) : max - first;
			return { first, count };
		}

		/** @brief Whether a built client is a_desc's registration: the same desc, or by id for a client with a generation. */
		bool SameClient(const std::shared_ptr<const ClientDesc>& a_built, const std::shared_ptr<const ClientDesc>& a_desc)
		{
			return a_built == a_desc || (a_built && a_desc && a_built->generation != 0 && a_built->id == a_desc->id);
		}

		/** @brief Whether a declared segment ends at a point (its last step is no anchor's hook). */
		bool PointEnded(std::uint32_t a_declared) { return declaredInfo[a_declared].steps[declaredInfo[a_declared].stepCount - 1].point; }

		std::uint32_t EpochOfDeclared(std::uint32_t a_declared) { return RenderGraphRuntime::EpochOf(declaredInfo[a_declared].segment); }

		/** @brief The rows a client's passes carry, a bit each. */
		std::array<std::uint64_t, 4> RowsOf(const ClientDesc& a_client)
		{
			return a_client.passRows;
		}

		/** @brief A client's part of a key, whether it is present and which rows. */
		std::pair<bool, std::array<std::uint64_t, 4>> KeyPart(const BuildKey* a_key, const ClientDesc& a_client, std::size_t a_hint)
		{
			const auto& own = a_client.passRows;
			if (!a_key || a_key->all)
				return { true, own };
			const auto* client = a_key->Find(&a_client, a_hint);
			if (!client)
				return { true, own };
			if (!client->present)
				return { false, {} };
			std::array<std::uint64_t, 4> rows{};
			for (std::size_t w = 0; w < rows.size(); ++w)
				rows[w] = own[w] & client->rows[w];
			return { true, rows };
		}

		/** @brief Text listing what one key has that the other lacks. Empty when equal. */
		std::string DiffKeys(const BuildKey* a_before, const BuildKey* a_after, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients)
		{
			std::string added, dropped;
			const auto note = [](std::string& a_text, std::string_view a_what) { a_text += fmt::format("{}{}", a_text.empty() ? "" : ", ", a_what); };
			for (const auto& client : a_clients) {
				const auto [wasOn, wasRows] = KeyPart(a_before, *client);
				const auto [isOn, isRows] = KeyPart(a_after, *client);
				if (wasOn != isOn) {
					note(isOn ? added : dropped, client->id);
					continue;
				}
				std::uint32_t plus = 0, minus = 0;
				for (std::size_t w = 0; w < 4; ++w) {
					plus += static_cast<std::uint32_t>(std::popcount(isRows[w] & ~wasRows[w]));
					minus += static_cast<std::uint32_t>(std::popcount(wasRows[w] & ~isRows[w]));
				}
				if (plus)
					note(added, fmt::format("{} rows of {}", plus, client->id));
				if (minus)
					note(dropped, fmt::format("{} rows of {}", minus, client->id));
			}
			std::string text;
			if (!added.empty())
				text += fmt::format("present now: {}", added);
			if (!dropped.empty())
				text += fmt::format("{}absent now: {}", text.empty() ? "" : "; ", dropped);
			return text;
		}

		/** @brief Whether every pass a_inner has present is present in a_outer too, over a_clients. */
		bool KeyCovers(const BuildKey* a_outer, const BuildKey* a_inner, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients)
		{
			for (std::size_t i = 0; i < a_clients.size(); ++i) {
				const auto& client = a_clients[i];
				const auto [outerOn, outerRows] = KeyPart(a_outer, *client, i);
				const auto [innerOn, innerRows] = KeyPart(a_inner, *client, i);
				if (innerOn && !outerOn)
					return false;
				for (std::size_t w = 0; w < 4; ++w)
					if (innerRows[w] & ~outerRows[w])
						return false;
			}
			return true;
		}

		/** @brief Whether a key includes passes only because it predates their client's registration. */
		bool KeyProvisional(const BuildKey* a_key, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients)
		{
			if (!a_key || a_key->all)
				return true;
			return std::ranges::any_of(a_clients, [&](const auto& a_client) { return !a_key->Find(a_client.get()); });
		}

		RetiredTextures& Retired()
		{
			// Never destroyed: entries let go of their textures during static destruction too.
			static auto* retired = new RetiredTextures;
			return *retired;
		}

		/** @brief Render thread. Releases the D3D11 textures dropped since the last call once D3D11 is done with them. */
		void ServiceRetiredTextures()
		{
			auto& retired = Retired();
			if (!retired.any.load(std::memory_order_acquire))
				return;
			auto textures = std::make_shared<std::vector<winrt::com_ptr<ID3D11Texture2D>>>();
			{
				const std::lock_guard lock(retired.mutex);
				textures->swap(retired.textures);
				retired.any.store(false, std::memory_order_release);
			}
			RenderGraphRuntime::Get().ReleaseAfterD3D11(std::move(textures));
		}

		State& Anchors()
		{
			static State s_state;
			return s_state;
		}

		/**
		* @brief In graph mode (Engine::GraphMode), guards the anchors' state against a feature registering during a load.
		* Recursive since run callbacks may register. Never take Renderer::Lock under it. The host's thread never takes it.
		*/
		std::unique_lock<std::recursive_mutex> Guard()
		{
			if (!RenderGraph::Engine::GraphMode())
				return {};
			static std::recursive_mutex s_mutex;
			return std::unique_lock(s_mutex);
		}

		Client* FindClient(State& a_state, std::string_view a_id)
		{
			const auto found = a_state.clientIndex.find(a_id);
			if (found == a_state.clientIndex.end() || found->second >= a_state.clients.size())
				return nullptr;
			auto& client = a_state.clients[found->second];
			return client.desc->id == a_id ? &client : nullptr;
		}

		/** @brief The declared segment of a segment epoch's graph, or kDeclared. */
		std::uint32_t DeclaredOfEpoch(std::uint32_t a_epoch)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (Anchors().declaredEpochs[d] && a_epoch == EpochOfDeclared(d))
					return d;
			return kDeclared;
		}

		/** @brief The stage that holds the anchor wholly, or kDeclared for a shared anchor. */
		std::uint32_t DeclaredOfAnchor(const State& a_state, std::uint32_t a_index)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (a_state.declaredEpochs[d] && (WholeAnchorsOf(d) >> a_index & 1u))
					return d;
			return kDeclared;
		}

		/** @brief Publishes the clients and imports as they are now, for the next builds. */
		void Publish(State& a_state)
		{
			auto snapshot = std::make_shared<Snapshot>();
			snapshot->serial = ++a_state.serial;
			for (const auto& client : a_state.clients) {
				snapshot->clients.push_back(client.desc);
				for (const auto& pass : client.desc->passes)
					snapshot->passes.push_back({ client.desc, &pass });
			}
			// Stable: equal keys keep the registration order, and each client's own.
			std::ranges::stable_sort(snapshot->passes, [](const ScheduledPass& a, const ScheduledPass& b) {
				if (a.pass->anchor != b.pass->anchor)
					return a.pass->anchor < b.pass->anchor;
				return a.pass->order < b.pass->order;
			});
			for (const auto& [id, import] : a_state.imports)
				snapshot->imports.emplace_back(id, import->slot);
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				for (const auto& client : snapshot->clients)
					if (const auto steps = StepMaskOf(d, *client)) {
						snapshot->segmentClients[d].push_back(client);
						snapshot->segmentClientSteps[d].push_back(steps);
						if (client->sharedConstants)
							snapshot->sharedConstantSteps[d] |= steps;
					}
			for (std::uint32_t i = 0; i < snapshot->clients.size(); ++i)
				snapshot->clientById.emplace(snapshot->clients[i]->id, i);
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				for (std::uint32_t i = 0; i < snapshot->segmentClients[d].size(); ++i)
					snapshot->segmentById[d].emplace(snapshot->segmentClients[d][i]->id, i);
			// What lookups by id and taps read of each client, made once here instead of at every lookup and tap.
			a_state.clientIndex.clear();
			for (auto& list : a_state.anchorClients)
				list.clear();
			for (std::size_t i = 0; i < a_state.clients.size(); ++i) {
				auto& client = a_state.clients[i];
				client.anchors = AnchorMask(*client.desc);
				for (std::uint32_t d = 0; d < kDeclared; ++d)
					client.steps[d] = StepMaskOf(d, *client.desc);
				a_state.clientIndex.emplace(client.desc->id, i);
				for (std::uint32_t mask = client.anchors; mask; mask &= mask - 1)
					a_state.anchorClients[std::countr_zero(mask)].push_back(static_cast<std::uint32_t>(i));
			}
			a_state.snapshot.store(std::move(snapshot), std::memory_order_release);
		}

		/**
		* @brief Asks for the anchors' epochs to be built again at the next adoption point (Builds::Ask). a_reason is logged.
		* a_structural marks a resource identity change that no version covers, such as a replaced import.
		*/
		void Rebuild(State& a_state, std::uint32_t a_anchorMask, std::string_view a_reason, bool a_structural)
		{
			if (!a_state.host)
				return;
			auto epochs = EpochsOf(a_state, a_anchorMask);
			if (!epochs.empty())
				RenderGraph::Builds::Ask({ .epochs = std::move(epochs), .structural = a_structural }, fmt::format("frame anchors: {}", a_reason));
		}

		/** @brief Retired gates whose anchors' graphs were all built without their passes are let go. */
		void PruneRetired(State& a_state)
		{
			const auto builtFrom = [](const std::shared_ptr<const Snapshot>& a_built) { return a_built ? a_built->serial : 0; };
			std::erase_if(a_state.retired, [&](const RetiredGates& a_retired) {
				for (std::uint32_t i = 0; i < kAnchors; ++i) {
					if (!(a_retired.mask >> i & 1u))
						continue;
					if (a_state.built[i].load(std::memory_order_acquire) < a_retired.serial)
						return false;
					// A declared segment's graph holds its members' passes.
					for (std::uint32_t d = 0; d < kDeclared; ++d)
						if (a_state.declaredEpochs[d] && (StepAnchorsOf(d) >> i & 1u) &&
							builtFrom(a_state.declaredSnapshots[d].load(std::memory_order_acquire)) < a_retired.serial)
							return false;
				}
				return true;
			});
		}

		/** @brief Whether the client waits for one of its anchors' graphs to be built with its registration. */
		bool WaitsToJoin(const State& a_state, const Client& a_client)
		{
			const std::uint32_t mask = AnchorMask(*a_client.desc);
			for (std::uint32_t i = 0; i < kAnchors; ++i)
				if ((mask >> i & 1u) && a_client.serial > BuiltSerial(a_state, i))
					return true;
			return false;
		}

		/** @brief The ids of a_clients, comma separated, for a failure's message. */
		std::string IdsOf(const std::vector<std::shared_ptr<const ClientDesc>>& a_clients)
		{
			std::string ids;
			for (const auto& client : a_clients)
				ids += fmt::format("{}{}", ids.empty() ? "" : ", ", client->id);
			return ids.empty() ? std::string("none still registered") : ids;
		}

		/** @brief A declared segment's clients in registration order, which is the order of the clientsOn bits. */
		const std::vector<std::shared_ptr<const ClientDesc>>& SegmentClients(const Snapshot& a_snapshot, std::uint32_t a_declared)
		{
			return a_snapshot.segmentClients[a_declared];
		}

		/** @brief SegmentHolds, cached per registration. Render thread. */
		bool ClientHolds(Client& a_client, std::uint32_t a_declared)
		{
			if (a_client.heldOf != a_client.desc.get()) {
				a_client.held = 0;
				for (std::uint32_t d = 0; d < kDeclared; ++d)
					if (SegmentHolds(d, *a_client.desc))
						a_client.held |= std::uint64_t{ 1 } << d;
				a_client.heldOf = a_client.desc.get();
			}
			return (a_client.held >> a_declared & 1u) != 0;
		}

		/** @brief Whether a step's clients read CS's shared constants, so the segment uploads them for that step. */
		bool StepUsesSharedConstants(const Snapshot& a_snapshot, std::uint32_t a_declared, std::uint32_t a_step)
		{
			return (a_snapshot.sharedConstantSteps[a_declared] >> a_step & 1u) != 0;
		}

		/** @brief Whether any step of a declared segment reads CS's shared constants. */
		bool SegmentUsesSharedConstants(const Snapshot& a_snapshot, std::uint32_t a_declared)
		{
			return a_snapshot.sharedConstantSteps[a_declared] != 0;
		}
	}

	const char* Name(Anchor a_anchor)
	{
		return IndexOf(a_anchor) < kAnchors ? kInfo[IndexOf(a_anchor)].name : "unknown";
	}

	const SegmentNames* NamesOf(std::uint32_t a_segment)
	{
		for (const auto& declared : declaredInfo)
			if (a_segment == static_cast<std::uint32_t>(declared.segment))
				return &declared.names;
		return nullptr;
	}

	bool IsUnusedSegment(std::uint32_t a_segment)
	{
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (a_segment == static_cast<std::uint32_t>(declaredInfo[d].segment)) {
				const auto& state = Anchors();
				return !state.frozen || !state.declaredEpochs[d];
			}
		return false;
	}

	bool Register(ClientDesc a_client, const std::source_location& a_where)
	{
		auto lock = Guard();
		auto& state = Anchors();
		if (!state.host || !RenderGraphRuntime::Get().IsActive()) {
			logger::warn("[ORG] frame anchors: {} not registered, the render graph is not active", a_client.id);
			return false;
		}
		// Every pass must be at an anchor where the recipe table names the client.
		// A mismatch is fatal in development builds, and refused with one log line in release.
		for (const auto& pass : a_client.passes) {
			if (IndexOf(pass.anchor) >= kAnchors || TableNames(a_client.id, pass.anchor))
				continue;
			const auto message = fmt::format(
				"the client '{}' registered a pass ('{}') at the {} anchor, and no step of the recipe table names it there "
				"(src/RenderGraph/Frame/RecipeTable.h). Name the client at the step of the stage its work belongs to.",
				a_client.id, pass.name, Name(pass.anchor));
			if (RenderGraph::Frame::Driver::MismatchFatal())
				RenderGraph::Fatal("recipe mismatch", message);
			static std::set<std::string, std::less<>> logged;
			if (logged.insert(a_client.id).second)
				logger::error("[ORG] recipe mismatch: {} The client is refused.", message);
			RenderGraph::Frame::Driver::RaiseViolationWarning("recipe mismatch");
			return false;
		}
		if (a_client.id.empty() || a_client.passes.empty()) {
			logger::warn("[ORG] frame anchors: a client without an id or passes ({}) is not registered", a_client.id);
			return false;
		}
		std::vector<std::string_view> names;
		for (const auto& pass : a_client.passes) {
			const bool noAnchor = IndexOf(pass.anchor) >= kAnchors;
			if (noAnchor || pass.name.empty() || (!pass.make && !pass.makeInstance) || std::ranges::find(names, pass.name) != names.end()) {
				logger::warn("[ORG] frame anchors: {} not registered: its pass '{}' at {} {}", a_client.id, pass.name, Name(pass.anchor),
					noAnchor ? "names no anchor" : "has no name, no make, or a repeated name");
				return false;
			}
			names.push_back(pass.name);
		}
		// The shared constants are made at setup (Engine::Setup), before any client registers. No client waits for them.
		if (a_client.sharedConstants && !SharedConstants::Ready())
			RenderGraph::Fatal("frame anchors", fmt::format("the client '{}' reads the shared constants, which were not made at setup", a_client.id));
		a_client.passRows = {};
		for (const auto& pass : a_client.passes)
			if (pass.row >= 0 && pass.row < 256)
				a_client.passRows[static_cast<std::size_t>(pass.row) / 64] |= 1ull << (static_cast<std::uint32_t>(pass.row) % 64);
		Client client;
		client.desc = std::make_shared<const ClientDesc>(std::move(a_client));
		client.frames = RenderGraph::TestSupport::GraphFrames::CountsOf(client.desc->id);
		std::uint32_t mask = AnchorMask(*client.desc);
		auto* existing = FindClient(state, client.desc->id);
		std::shared_ptr<const ClientDesc> replaced;
		if (existing) {
			mask |= AnchorMask(*existing->desc);
			replaced = existing->desc;
			*existing = std::move(client);
		} else {
			existing = &state.clients.emplace_back(std::move(client));
		}
		Publish(state);
		existing->serial = state.serial;  // its passes and resources, as of the snapshot just published
		if (replaced)
			RetireGates(state, *replaced, existing->desc->gates);
		{
			const RenderGraph::Frame::Boundary::Change change(existing->desc->id, replaced ? "register again" : "register", a_where);
			Rebuild(state, mask, fmt::format("client '{}' registered{}", existing->desc->id, replaced ? " again" : ""));
		}
		logger::info("[ORG] frame anchors: {} registered ({} passes)", existing->desc->id, existing->desc->passes.size());
		// A client registered again every frame never gets a build that switches in, so its stages stay without it.
		if (replaced) {
			struct Streak
			{
				std::uint64_t frame = 0, length = 0, warnings = 0;
			};
			static std::map<std::string, Streak, std::less<>> streaks;
			constexpr std::uint64_t kStreakFrames = 8;
			const auto frame = RenderGraph::FrameClock::BeginFrame();
			auto& streak = streaks[existing->desc->id];
			streak.length = streak.frame + 1 == frame ? streak.length + 1 : streak.frame == frame ? streak.length : 1;
			streak.frame = frame;
			if (streak.length % kStreakFrames == 0 && std::has_single_bit(streak.length / kStreakFrames))
				logger::warn("[ORG] frame anchors: {} registered again on {} consecutive frames (frame {}, warning {}); its stages cannot switch in a "
							 "build with it", existing->desc->id, streak.length, frame, ++streak.warnings);
		}
		return true;
	}

	void Unregister(std::string_view a_id, const std::source_location& a_where)
	{
		auto lock = Guard();
		auto& state = Anchors();
		const auto existing = std::ranges::find_if(state.clients, [&](const Client& a_other) { return a_other.desc->id == a_id; });
		if (existing == state.clients.end())
			return;
		const std::uint32_t mask = AnchorMask(*existing->desc);
		const auto desc = existing->desc;
		state.clients.erase(existing);
		Publish(state);
		RetireGates(state, *desc);
		const RenderGraph::Frame::Boundary::Change change(desc->id, "unregister", a_where);
		Rebuild(state, mask, fmt::format("client '{}' unregistered", desc->id));
	}

	void SetLateEpochHook(std::function<void()> a_hook)
	{
		Anchors().lateHook = std::move(a_hook);
	}

	bool BuildPending(std::string_view a_caller)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner()) {
			logger::error("[ORG] frame anchors: {} asked for the graphs off the render owner; its clients join at the first build point", a_caller);
			return false;
		}
		auto lock = Guard();
		auto& runtime = RenderGraphRuntime::Get();
		if (!runtime.IsActive())
			return false;
		const auto waiting = [&] { return std::ranges::count_if(state.clients, [&](const Client& a_client) { return WaitsToJoin(state, a_client); }); };
		if (waiting() == 0)
			return true;
		// Before the first world frame the graphs are built here. After it they build off the render thread and clients join at attach.
		const bool builtNow = runtime.BuildSetupGraphs(a_caller);
		const auto left = waiting();
		if (left == 0)
			logger::info("[ORG] frame anchors: graphs built at {}; every registered client is in its anchors' graphs", a_caller);
		else if (!builtNow && runtime.IsActive())
			logger::info("[ORG] frame anchors: {}: {} clients join their anchors' graphs when the builds asked for are attached", a_caller, left);
		else
			logger::error("[ORG] frame anchors: graphs built at {}, but {} clients are still not in their anchors' graphs", a_caller, left);
		return left == 0;
	}

	void AddToFrame(std::vector<std::uint32_t>& a_epochs)
	{
		auto& state = Anchors();
		state.frozen = true;
		// Every CS stage gets an epoch, before the first epoch that runs after it in the frame. Every anchor is a stage's.
		// While the deferred+water stage draws DCLF's water, the stages DCLF's water epochs would split off are not in the frame.
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (RenderGraph::Frame::Recipes::WaterInDeferredStage() && RenderGraph::Frame::Recipes::SplitByWaterEpochs(static_cast<RenderGraph::Frame::SegmentId>(d)))
				continue;
			state.declaredEpochs[d] = true;
			const auto segment = static_cast<std::uint32_t>(declaredInfo[d].segment);
			const std::uint32_t epoch = RenderGraphRuntime::EpochOf(declaredInfo[d].segment);
			if (std::ranges::find(a_epochs, epoch) != a_epochs.end())
				continue;
			const auto after = std::ranges::find_if(a_epochs, [&](std::uint32_t a_epoch) { return RankOf(a_epoch) > RankOf(segment); });
			a_epochs.insert(after, epoch);
		}
	}

	void Attach(org::GraphHost& a_host)
	{
		auto& state = Anchors();
		state.host = &a_host;
		Publish(state);
		// Made at every graph build from the snapshot published then; with no graph built yet, adding it rebuilds nothing.
		a_host.AddExtension(kExtensionId, [&state]() -> std::unique_ptr<org::IRenderGraphExtension> {
			return std::make_unique<AnchorExtension>(state.snapshot.load(std::memory_order_acquire));
		});
		std::string anchors;
		for (std::uint32_t i = 0; i < kAnchors; ++i) {
			const auto d = DeclaredOfAnchor(state, i);
			anchors += fmt::format("{}{} ({})", anchors.empty() ? "" : ", ", kInfo[i].name,
				d < kDeclared ? fmt::format("the {}, epoch {}", declaredInfo[d].names.label, EpochOfDeclared(d)) : std::string("shared by stages"));
		}
		logger::info("[ORG] frame anchors: {}", anchors);
	}

	namespace
	{
		[[maybe_unused]] const bool g_anchorRetiredHolders = ::Snapshot::Holders::Register({ .name = "RenderGraph.FrameAnchors.RetiredGates", .bound = ::Snapshot::Holders::Bound::Frame,
			.side = ::Snapshot::Holders::Side::Render,
			.count = [] {
				std::size_t gates = 0;
				for (const auto& retired : detail::Anchors().retired)
					gates += retired.gates.size();
				return ::Snapshot::Holders::Count{ .items = gates };
			},
			.holds = "a run gate of a registration that left the graphs, kept while older graphs replay its passes" });
		[[maybe_unused]] const bool g_anchorImportHolders = ::Snapshot::Holders::Register({ .name = "RenderGraph.FrameAnchors.Imports", .bound = ::Snapshot::Holders::Bound::Process,
			.side = ::Snapshot::Holders::Side::Render, .count = [] { return ::Snapshot::Holders::Count{ .items = detail::Anchors().imports.size() }; },
			.limit = "one per engine image a client imports", .holds = "an engine import shared by the stage graphs" });
		[[maybe_unused]] const bool g_anchorClientHolders = ::Snapshot::Holders::Register({ .name = "RenderGraph.FrameAnchors.Clients", .bound = ::Snapshot::Holders::Bound::Process,
			.side = ::Snapshot::Holders::Side::Render, .count = [] { return ::Snapshot::Holders::Count{ .items = detail::Anchors().clients.size() }; },
			.limit = "one per registered client", .holds = "a registered graph client and its passes" });
	}
}
