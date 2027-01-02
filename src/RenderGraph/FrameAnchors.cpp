// The frame anchors' clients and shared state, and the graph extension that puts each stage's passes into its builds.

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include "RenderGraph/BuildManager.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "Snapshot/Holders.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <algorithm>
#include <bit>
#include <set>
#include <source_location>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		constexpr const char* kExtensionId = "cs.org.frame-anchors";

		bool HasPassesAt(const ClientDesc& a_client, Anchor a_anchor)
		{
			return std::ranges::any_of(a_client.passes, [&](const PassDesc& a_pass) { return a_pass.anchor == a_anchor; });
		}

		StepMask StepMaskOf(std::uint32_t a_declared, const ClientDesc& a_client)
		{
			StepMask mask = 0;
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (StepHolds(declaredInfo[a_declared].steps[k], a_client))
					mask |= StepMask{ 1 } << k;
			return mask;
		}

		bool HasRow(const std::array<std::uint64_t, 4>& a_rows, std::int32_t a_row)
		{
			return (a_rows[static_cast<std::size_t>(a_row) / 64] >> (static_cast<std::uint32_t>(a_row) % 64) & 1u) != 0;
		}

		/** @brief Whether a key has a pass. A null key has every pass. a_row is -1 for none. */
		bool KeyHas(const BuildKey* a_key, const ClientDesc& a_client, std::int32_t a_row)
		{
			if (!a_key || a_key->all)
				return true;
			const auto* client = a_key->Find(&a_client);
			if (!client)
				return true;
			if (!client->present)
				return false;
			return a_row < 0 || a_row >= 256 || HasRow(client->rows, a_row);
		}

		/** @brief 0 while the stage has no graph. */
		std::uint64_t BuiltSerial(const State& a_state, std::uint32_t a_declared)
		{
			const auto built = a_state.attachedBuilds[a_declared].load(std::memory_order_acquire);
			return built ? built->snapshot->serial : 0;
		}

		bool StagesBuiltSince(const State& a_state, StageMask a_stages, std::uint64_t a_serial)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if ((a_stages >> d & 1u) && BuiltSerial(a_state, d) < a_serial)
					return false;
			return true;
		}

		std::uint32_t AnchorMask(const ClientDesc& a_client)
		{
			std::uint32_t mask = 0;
			for (const auto& pass : a_client.passes)
				if (IndexOf(pass.anchor) < kAnchors)
					mask |= 1u << IndexOf(pass.anchor);
			return mask;
		}

		/** @brief Stops the game, naming the clients of the build that are still registered. */
		[[noreturn]] void FailBuild(std::uint32_t a_declared, const Snapshot& a_failed, const std::string& a_error)
		{
			auto lock = Guard();
			std::vector<std::shared_ptr<const ClientDesc>> clients;
			for (const auto& client : a_failed.clients)
				if ((StagesHolding(*client) >> a_declared & 1u) && std::ranges::find(Anchors().clients, client, &Client::desc) != Anchors().clients.end())
					clients.push_back(client);
			RenderGraph::Fatal("frame anchors", fmt::format("the {} graph failed to build with the clients [{}]: {}", declaredInfo[a_declared].names.label,
													IdsOf(clients), a_error));
		}

		/**
		* @brief What one stage's graph is built from. A graph keeps it until it is replaced, so it must not hold other stages' clients or the
		* resources their descriptions own.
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
				// Stored when the graph is installed: at attach for a managed build, which may be dropped, or at once for the host's own.
				stageBuilt = std::make_shared<StageBuilt>(snapshot, Anchors().nextKeys[declared].load(std::memory_order_acquire));
				const auto commit = [declared, built = stageBuilt] {
					Anchors().attachedBuilds[declared].store(built, std::memory_order_release);
				};
				const auto onFailed = [declared, built = snapshot](const std::string& a_error) {
					FailBuild(declared, *built, a_error);
				};
				// A staged build is recorded for frames before its attach.
				(void)RenderGraph::Builds::DeferStaged([declared, built = stageBuilt] {
					Anchors().stagedBuilds[declared].store(built, std::memory_order_release);
				});
				if (!RenderGraph::Builds::Defer(commit, onFailed))
					commit();
				// A declaration by id follows the import's versions too.
				for (const auto& [id, slot] : snapshot->imports)
					if (const org::ResourceIdentifier identifier(id); !a_graph._resolverMap.contains(identifier))
						a_graph.RegisterResolver(identifier, slot);
				for (const auto& client : snapshot->clients)
					if (client->registerResources)
						client->registerResources(a_graph);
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
			/** @brief A stage's passes in step order, after one shared-constants upload. An atExecution pass records at the stage's submission. */
			void GatherDeclared(org::RenderGraph& a_graph, std::uint32_t a_declared, std::uint32_t a_epoch, std::vector<org::ExternalPassDesc>& a_out) const
			{
				const auto& clients = SegmentClients(*snapshot, a_declared);
				const auto& info = declaredInfo[a_declared];
				const auto note = [&](const std::shared_ptr<org::RenderPass>& a_pass) {
					if (a_pass)
						stageBuilt->passes.push_back(a_pass);
				};
				const BuildKey* const buildKey = stageBuilt->key.get();
				const auto firstPass = a_out.size();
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
				for (std::uint32_t k = 0; k < info.stepCount; ++k) {
					const auto& step = info.steps[k];
					const auto emit = [&](const ScheduledPass& scheduled, std::uint32_t instance, bool instanced) {
						const auto& pass = *scheduled.pass;
						if (!KeyHas(buildKey, *scheduled.client, pass.row))
							return;
						const auto found = std::ranges::find(clients, scheduled.client);
						const auto bit = static_cast<std::uint32_t>(found - clients.begin());
						auto made = instanced ? pass.makeInstance(instance) : pass.make     ? pass.make() :
						                                                  pass.makeInstance ? pass.makeInstance(0) :
						                                                                      nullptr;
						if (!made)
							return;
						made->SetHostTag(SharedConstants::TagOf(segment, k));
						made->SetSkipWhen([a_declared, bit, instanced, instance, row = pass.row](const org::IHostExecutionData* a_data) {
							const auto* data = a_data ? a_data->Get<SegmentHostData>() : nullptr;
							if (!data || data->segment != a_declared)
								return false;
							if (row >= 0 && row < 256 && !HasRow(data->fields.rows, row))
								return true;
							// A client past the described ones is always on.
							if (bit >= RenderGraph::Frame::kSegmentClients)
								return false;
							if (!(data->fields.clientsOn >> bit & 1u))
								return true;
							return instanced && instance >= data->fields.instances[bit];
						});
						// It reads its run's gate answers when it records.
						const bool live = pass.atExecution && a_graph.PassEpochRecordsAtExecution();
						if (!live)
							note(made);
						std::string name = instanced ? fmt::format("{}.i{}", pass.name, instance) : pass.name;
						auto desc = pass.kind == PassKind::Compute ? org::ExternalPassDesc::Compute(std::move(name), std::move(made)) :
						            pass.kind == PassKind::Copy    ? org::ExternalPassDesc::Copy(std::move(name), std::move(made)) :
						                                             org::ExternalPassDesc::Render(std::move(name), std::move(made));
						if (pass.kind != PassKind::Render)
							desc.PreferQueue(org::QueueKind::Graphics);
						if (live)
							desc.RecordAtExecution();
						a_out.push_back(std::move(desc.Epoch(a_epoch)));
					};
					std::vector<const ClientDesc*> major;  // instanceMajor clients already made at this step
					for (const auto& scheduled : snapshot->passes) {
						if (scheduled.pass->anchor != step.anchor || !StepHolds(step, *scheduled.client))
							continue;
						// One pass per instance. Instance k is off when the description declares k or fewer.
						const bool instanced = scheduled.client->maxInstances > 1 && scheduled.pass->makeInstance;
						const auto [first, count] = instanced ? StepInstances(step, *scheduled.client) : std::pair<std::uint32_t, std::uint32_t>{ 0, 1 };
						if (instanced && scheduled.client->instanceMajor) {
							// Every pass of the first instance, then of the next: the taps' order.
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
				logger::info("[ORG] frame segments: a build of the {} holds {} passes", info.names.label, a_out.size() - firstPass);
			}

			std::shared_ptr<const Snapshot> snapshot;
			std::shared_ptr<StageBuilt> stageBuilt;  // set with a stage's snapshot
		};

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

		/** @brief Per declared segment, a bit for each step whose table entry names the client. */
		const std::array<StepMask, kDeclared>& NamedSteps(std::string_view a_id)
		{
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

		/** @brief The first step at an anchor, or kMaxSteps. */
		std::uint32_t StepAt(std::uint32_t a_declared, Anchor a_anchor)
		{
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (declaredInfo[a_declared].steps[k].anchor == a_anchor)
					return k;
			return kMaxSteps;
		}

		bool StepHolds(const Step& a_step, const ClientDesc& a_client)
		{
			if (a_step.anchor == Anchor::Count || !HasPassesAt(a_client, a_step.anchor))
				return false;
			return Table::Has(a_step.clients, a_client.id);
		}

		/** @brief The stages whose graphs hold a client's passes: a change of the client rebuilds these, and whatever waits for it waits for
		*  these. */
		StageMask StagesHolding(const ClientDesc& a_client)
		{
			StageMask stages = 0;
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (StepMaskOf(d, a_client))
					stages |= StageMask{ 1 } << d;
			return stages;
		}

		std::pair<std::uint32_t, std::uint32_t> StepInstances(const Step& a_step, const ClientDesc& a_client)
		{
			const std::uint32_t max = std::min<std::uint32_t>(a_client.maxInstances, 255);
			const std::uint32_t first = std::min<std::uint32_t>(a_step.firstInstance, max);
			const std::uint32_t count = a_step.instanceCount ? std::min<std::uint32_t>(a_step.instanceCount, max - first) : max - first;
			return { first, count };
		}

		/** @brief The same description, or for a client with a generation the same id. */
		bool SameClient(const std::shared_ptr<const ClientDesc>& a_built, const std::shared_ptr<const ClientDesc>& a_desc)
		{
			return a_built == a_desc || (a_built && a_desc && a_built->generation != 0 && a_built->id == a_desc->id);
		}

		std::uint32_t EpochOfDeclared(std::uint32_t a_declared) { return RenderGraphRuntime::EpochOf(declaredInfo[a_declared].segment); }

		/** @brief Empty when equal. */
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

		State& Anchors()
		{
			static State s_state;
			return s_state;
		}

		/**
		* @brief Keeps rendering from moving to another thread in the middle of a tap. Clients register, import and run on the render owner,
		* so a frame never waits here: the only other thread that takes it is the one ClaimRenderOwnership hands rendering to, and it waits for the
		* tap's end. Recursive since commit callbacks may register. Never take Renderer::Lock under it. The host's thread takes it only to stop the
		* game (FailBuild).
		*/
		std::unique_lock<std::recursive_mutex> Guard()
		{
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

		/** @brief kDeclared for any other epoch. */
		std::uint32_t DeclaredOfEpoch(std::uint32_t a_epoch)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (a_epoch == EpochOfDeclared(d))
					return d;
			return kDeclared;
		}

		/** @brief kDeclared for an anchor that stages share. */
		std::uint32_t DeclaredOfAnchor(std::uint32_t a_index)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (Table::WholeAnchors(d) >> a_index & 1u)
					return d;
			return kDeclared;
		}

		/** @brief What lookups and taps read of each client, the retired ones included. */
		void IndexClients(State& a_state)
		{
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
		}

		/** @brief At Begin, once the frame's builds are attached: removes the retired clients that none of them holds. */
		void DropRetired(State& a_state)
		{
			const auto held = [&](const Client& a_client) {
				for (const auto& stage : a_state.attachedBuilds) {
					const auto built = stage.load(std::memory_order_acquire);
					const auto* client = built ? built->snapshot->ClientOf(*a_client.desc) : nullptr;
					if (client && SameClient(*client, a_client.desc))
						return true;
				}
				return false;
			};
			if (std::erase_if(a_state.clients, [&](const Client& a_client) { return a_client.retired && !held(a_client); }))
				IndexClients(a_state);
		}

		/** @brief For the next builds. */
		void Publish(State& a_state)
		{
			auto snapshot = std::make_shared<Snapshot>();
			snapshot->serial = ++a_state.serial;
			for (const auto& client : a_state.clients) {
				if (client.retired)
					continue;
				snapshot->clientById.emplace(client.desc->id, static_cast<std::uint32_t>(snapshot->clients.size()));
				snapshot->clients.push_back(client.desc);
				for (const auto& pass : client.desc->passes)
					snapshot->passes.push_back({ client.desc, &pass });
			}
			std::ranges::stable_sort(snapshot->passes, [](const ScheduledPass& a, const ScheduledPass& b) {
				if (a.pass->anchor != b.pass->anchor)
					return a.pass->anchor < b.pass->anchor;
				return a.pass->order < b.pass->order;
			});
			for (const auto& [id, import] : a_state.imports)
				snapshot->imports.emplace_back(id, import->slot);
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				auto& held = snapshot->segmentClients[d];
				for (const auto& client : snapshot->clients)
					if (const auto steps = StepMaskOf(d, *client)) {
						snapshot->segmentById[d].emplace(client->id, static_cast<std::uint32_t>(held.size()));
						held.push_back(client);
						snapshot->segmentClientSteps[d].push_back(steps);
						if (client->sharedConstants)
							snapshot->sharedConstantSteps[d] |= steps;
					}
				// A client past the description's bits would replay every frame and never commit.
				if (held.size() > RenderGraph::Frame::kSegmentClients)
					RenderGraph::Fatal("frame anchors", fmt::format("the {} holds {} clients and a frame's description has room for {}; {} does not fit (raise kSegmentClients)",
															declaredInfo[d].names.label, held.size(), RenderGraph::Frame::kSegmentClients, held.back()->id));
			}
			IndexClients(a_state);
			a_state.snapshot.store(std::move(snapshot), std::memory_order_release);
		}

		/** @brief Builds the stages again at the next adoption point. a_structural marks a change of a resource's identity that no version covers. */
		void Rebuild(State& a_state, StageMask a_stages, std::string_view a_reason, bool a_structural)
		{
			if (!a_state.host)
				return;
			std::vector<std::uint32_t> epochs;
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (a_stages >> d & 1u)
					epochs.push_back(EpochOfDeclared(d));
			if (!epochs.empty())
				RenderGraph::Builds::Ask({ .epochs = std::move(epochs), .structural = a_structural }, fmt::format("frame anchors: {}", a_reason));
		}

		/** @brief StagesHolding, cached per registration. */
		StageMask HeldStages(Client& a_client)
		{
			if (a_client.heldOf != a_client.desc.get()) {
				a_client.held = StagesHolding(*a_client.desc);
				a_client.heldOf = a_client.desc.get();
			}
			return a_client.held;
		}

		bool WaitsToJoin(const State& a_state, Client& a_client)
		{
			return !StagesBuiltSince(a_state, HeldStages(a_client), a_client.serial);
		}

		/** @brief For a failure's message. */
		std::string IdsOf(const std::vector<std::shared_ptr<const ClientDesc>>& a_clients)
		{
			std::string ids;
			for (const auto& client : a_clients)
				ids += fmt::format("{}{}", ids.empty() ? "" : ", ", client->id);
			return ids.empty() ? std::string("none still registered") : ids;
		}

		/** @brief In registration order, which is the order of the clientsOn bits. */
		const std::vector<std::shared_ptr<const ClientDesc>>& SegmentClients(const Snapshot& a_snapshot, std::uint32_t a_declared)
		{
			return a_snapshot.segmentClients[a_declared];
		}

		bool ClientHolds(Client& a_client, std::uint32_t a_declared)
		{
			return (HeldStages(a_client) >> a_declared & 1u) != 0;
		}

		bool StepUsesSharedConstants(const Snapshot& a_snapshot, std::uint32_t a_declared, std::uint32_t a_step)
		{
			return (a_snapshot.sharedConstantSteps[a_declared] >> a_step & 1u) != 0;
		}
	}

	const char* Name(Anchor a_anchor)
	{
		return IndexOf(a_anchor) < kAnchors ? kAnchorNames[IndexOf(a_anchor)] : "unknown";
	}

	std::uint64_t UniqueRevision()
	{
		static std::atomic<std::uint64_t> s_newest{ 0 };
		return s_newest.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	const SegmentNames* NamesOf(std::uint32_t a_segment)
	{
		for (const auto& declared : declaredInfo)
			if (a_segment == static_cast<std::uint32_t>(declared.segment))
				return &declared.names;
		return nullptr;
	}

	bool Register(ClientDesc a_client, const std::source_location& a_where)
	{
		auto lock = Guard();
		auto& state = Anchors();
		if (!state.host || !RenderGraphRuntime::Get().IsActive()) {
			logger::warn("[ORG] frame anchors: {} not registered, the render graph is not active", a_client.id);
			return false;
		}
		// The recipe table must name the client at each of its passes' anchors.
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
		// Made at setup (Engine::Setup), before any client registers.
		if (a_client.sharedConstants && !SharedConstants::Ready())
			RenderGraph::Fatal("frame anchors", fmt::format("the client '{}' reads the shared constants, which were not made at setup", a_client.id));
		a_client.passRows = {};
		for (const auto& pass : a_client.passes)
			if (pass.row >= 0 && pass.row < 256)
				a_client.passRows[static_cast<std::size_t>(pass.row) / 64] |= 1ull << (static_cast<std::uint32_t>(pass.row) % 64);
		Client client;
		client.desc = std::make_shared<const ClientDesc>(std::move(a_client));
		StageMask stages = StagesHolding(*client.desc);
		auto* existing = FindClient(state, client.desc->id);
		std::shared_ptr<const ClientDesc> replaced;
		if (existing) {
			stages |= StagesHolding(*existing->desc);
			replaced = existing->desc;
			*existing = std::move(client);
		} else {
			existing = &state.clients.emplace_back(std::move(client));
		}
		Publish(state);
		existing->serial = state.serial;  // as of the snapshot just published
		{
			const RenderGraph::Frame::Boundary::Change change(existing->desc->id, replaced ? "register again" : "register", a_where);
			Rebuild(state, stages, fmt::format("client '{}' registered{}", existing->desc->id, replaced ? " again" : ""));
		}
		logger::info("[ORG] frame anchors: {} registered ({} passes)", existing->desc->id, existing->desc->passes.size());
		// A client registered again every frame never gets a build that switches in.
		if (replaced) {
			struct Streak
			{
				std::uint64_t frame = 0, length = 0, warnings = 0;
			};
			static std::map<std::string, Streak, std::less<>> streaks;
			constexpr std::uint64_t kStreakFrames = 8;
			const auto frame = RenderGraph::FrameClock::BeginFrame();
			auto& streak = streaks[existing->desc->id];
			streak.length = streak.frame + 1 == frame ? streak.length + 1 : streak.frame == frame ? streak.length :
			                                                                                        1;
			streak.frame = frame;
			if (streak.length % kStreakFrames == 0 && std::has_single_bit(streak.length / kStreakFrames))
				logger::warn(
					"[ORG] frame anchors: {} registered again on {} consecutive frames (frame {}, warning {}); its stages cannot switch in a "
					"build with it",
					existing->desc->id, streak.length, frame, ++streak.warnings);
		}
		return true;
	}

	void Retire(std::string_view a_id, const std::source_location& a_where)
	{
		auto lock = Guard();
		auto& state = Anchors();
		auto* existing = FindClient(state, a_id);
		if (!existing || existing->retired)
			return;
		existing->retired = true;
		const auto desc = existing->desc;
		Publish(state);
		const RenderGraph::Frame::Boundary::Change change(desc->id, "retire", a_where);
		Rebuild(state, StagesHolding(*desc), fmt::format("client '{}' retired", desc->id));
	}

	void Unregister(std::string_view a_id, const std::source_location& a_where)
	{
		auto lock = Guard();
		auto& state = Anchors();
		const auto existing = std::ranges::find_if(state.clients, [&](const Client& a_other) { return a_other.desc->id == a_id; });
		if (existing == state.clients.end())
			return;
		const StageMask stages = StagesHolding(*existing->desc);
		const auto desc = existing->desc;
		state.clients.erase(existing);
		Publish(state);
		const RenderGraph::Frame::Boundary::Change change(desc->id, "unregister", a_where);
		Rebuild(state, stages, fmt::format("client '{}' unregistered", desc->id));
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
		const auto waiting = [&] { return std::ranges::count_if(state.clients, [&](Client& a_client) { return !a_client.retired && WaitsToJoin(state, a_client); }); };
		if (waiting() == 0)
			return true;
		// Before the first present the graphs are built here, later off the render thread.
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

	std::vector<std::uint32_t> EpochOrder()
	{
		std::vector<std::uint32_t> epochs;
		for (const auto segment : Table::Timeline())
			epochs.push_back(RenderGraphRuntime::EpochOf(segment));
		return epochs;
	}

	void Attach(org::GraphHost& a_host)
	{
		auto& state = Anchors();
		state.host = &a_host;
		Publish(state);
		a_host.AddExtension(kExtensionId, [&state]() -> std::unique_ptr<org::IRenderGraphExtension> {
			return std::make_unique<AnchorExtension>(state.snapshot.load(std::memory_order_acquire));
		});
		std::string anchors;
		for (std::uint32_t i = 0; i < kAnchors; ++i) {
			const auto d = DeclaredOfAnchor(i);
			anchors += fmt::format("{}{} ({})", anchors.empty() ? "" : ", ", kAnchorNames[i],
				d < kDeclared ? fmt::format("the {}, epoch {}", declaredInfo[d].names.label, EpochOfDeclared(d)) : std::string("shared by stages"));
		}
		logger::info("[ORG] frame anchors: {}", anchors);
	}

	namespace
	{
		[[maybe_unused]] const bool g_anchorImportHolders = ::Snapshot::Holders::Register({ .name = "RenderGraph.FrameAnchors.Imports", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Render, .count = [] { return ::Snapshot::Holders::Count{ .items = detail::Anchors().imports.size() }; }, .limit = "one per engine image a client imports", .holds = "an engine import shared by the stage graphs" });
		[[maybe_unused]] const bool g_anchorClientHolders = ::Snapshot::Holders::Register({ .name = "RenderGraph.FrameAnchors.Clients", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Render, .count = [] { return ::Snapshot::Holders::Count{ .items = detail::Anchors().clients.size() }; }, .limit = "one per registered client", .holds = "a registered graph client and its passes" });
	}
}
