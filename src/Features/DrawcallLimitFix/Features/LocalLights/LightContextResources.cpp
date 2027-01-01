#include "SceneRenderer/Render/Resources/Helpers.h"

#include "Features/DrawcallLimitFix/Features/LocalLights/LightContextResources.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGateWords.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGates.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <ORGModuleServices/PublishedWords.h>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <utility>

namespace DCLF::Features::LocalLights
{
	namespace
	{
		Api::SceneResourcesId sceneId;
		constexpr const char* kObjectGatesName = "cs.dclf.object-gates";
		// Past this many gates the next publication drops and rebuilds the table, so chains of freed nodes are not kept forever.
		constexpr std::size_t kMaxGates = 4096;

		// Render thread. Gate 0 is the empty chain. Ids stay stable until the table is dropped.
		struct Gates
		{
			std::map<std::vector<std::uintptr_t>, std::uint32_t> interned;
			std::vector<Portals::GateChain> chains;
			std::uint64_t rootsKey = 0;
			bool rootsBuilt = false;
			std::vector<std::uint32_t> rootGate;  // By root slot.
			std::uint64_t columnKey = 0;          // Moves with every change of the column.
			bool columnBuilt = false;
			LogCursor changes;                  // The tables' change log, as far as the column follows it.
			std::vector<std::uint32_t> column;  // By object slot.
			// Immutable copy, because the CPU pipeline's culls read it off the render thread.
			std::shared_ptr<const std::vector<std::uint32_t>> published;

			void Reset()
			{
				interned.clear();
				chains.assign(1, {});
				interned.emplace(std::vector<std::uintptr_t>{}, 0u);
				rootsBuilt = columnBuilt = false;
			}

			std::uint32_t Intern(const Portals::GateChain& a_chain)
			{
				std::vector<std::uintptr_t> key;
				key.reserve(a_chain.size() * 4);
				for (const auto& link : a_chain)
					key.insert(key.end(), { std::uintptr_t(link.kind), reinterpret_cast<std::uintptr_t>(link.node), link.program, link.roomMode });
				const auto [it, added] = interned.try_emplace(std::move(key), static_cast<std::uint32_t>(chains.size()));
				if (added)
					chains.push_back(a_chain);
				return it->second;
			}
		};

		// Late-bound, with each publication's backing a version of one, so a reader on another queue waits for the upload that fills it.
		constexpr const char* kGatesStandInName = "cs.dclf.strict-gates.stand-in";

		/** @brief One selection's gate words. Hold it while you use its descriptor. */
		struct GatePublication
		{
			std::uint32_t frame = 0, descriptor = 0;
			std::uint64_t selection = 0;  // LightSelectionFrame::serial
			std::vector<std::uint32_t> words;
			std::shared_ptr<const org::BufferVersion> backing;
		};

		struct Scene
		{
			org::services::PublishedWords gateWords;  // Shaders read them as a ByteAddressBuffer.
			std::shared_ptr<const GatePublication> current;
			Draws::Versioned objectGates;                       // By object slot.
			org::services::FilledContents<> objectGatesFilled;  // Which version holds which column key.
			Gates gates;
		};

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			auto scene = std::make_shared<Scene>();
			auto pool = org::services::BackingPool::Create(PooledBackings::PerFrameHooks(), ::RenderGraph::Frame::Retirement::Clock(),
				{ .name = "cs.dclf.strict-gates", .maxPerClass = 0, .spareFree = PooledBackings::PerFrameSpares() });
			auto gatesStandIn = a_setup.StructuredBuffer(1, 4, kGatesStandInName);
			if (!gatesStandIn)
				return nullptr;
			scene->gateWords = { std::move(pool), std::move(gatesStandIn), "cs.dclf.strict-gates" };
			scene->objectGates = Draws::MakeVersioned(a_setup.StructuredBuffer(4096u, sizeof(std::uint32_t), kObjectGatesName), { .extent = { 0, 4, 4 } });
			scene->gates.Reset();
			a_setup.PerObject({ scene->objectGates });
			return scene;
		}

		// An object takes its fade root's gate, or its own chain's without a root. The chains are the scene family's records, so this reads no engine memory.
		void BuildColumn(Gates& a_gates, const SceneTables& a_tables)
		{
			const auto roots = Extensions::RootListOf(a_tables);
			const std::uint64_t structure = PortalViews::Get().ProgramsVersion();
			const std::uint64_t rootsKey = roots.contentEpoch * 0x9E3779B97F4A7C15ull ^ structure;
			Portals::GateChain chain;
			if (!a_gates.rootsBuilt || a_gates.rootsKey != rootsKey || a_gates.rootGate.size() != roots.nodes.size()) {
				a_gates.rootsKey = rootsKey;
				a_gates.rootsBuilt = true;
				a_gates.rootGate.assign(roots.nodes.size(), 0u);
				for (std::size_t r = 0; r < roots.nodes.size(); ++r)
					if (const void* root = roots.nodes[r]) {
						Portals::ChainOf(root, chain);
						a_gates.rootGate[r] = a_gates.Intern(chain);
					}
				a_gates.columnBuilt = false;
			}
			const auto place = [&](std::uint32_t a_slot) {
				const auto root = roots.RootOf(a_slot);
				std::uint32_t gate = 0;
				if (root < a_gates.rootGate.size() && roots.NodeOf(root))
					gate = a_gates.rootGate[root];
				else if (const auto* geometry = a_tables.objectGeometry[a_slot]) {
					Portals::ChainOf(geometry, chain);
					gate = a_gates.Intern(chain);
				}
				return std::exchange(a_gates.column[a_slot], gate) != gate;
			};
			const std::size_t slots = a_tables.objectGeometry.size();
			const std::uint32_t tablesGeneration = SceneRenderer::Scene::FrameView::Get().GetTablesGeneration();
			bool changed = false;
			if (!a_gates.columnBuilt || a_gates.column.size() != slots || !a_gates.changes.Continues(a_tables.changeLog, tablesGeneration)) {
				a_gates.columnBuilt = changed = true;
				a_gates.column.assign(slots, 0u);
				for (std::uint32_t o = 0; o < slots; ++o)
					place(o);
				a_gates.changes.Restart(tablesGeneration);
			} else {
				// A slot can move to a root that was listed before, or get another object, with no change to the roots.
				for (const auto& change : a_gates.changes.Unread(a_tables.changeLog))
					if ((change.causes & (kChangeBindings | kChangeGeometry)) && change.slot < slots)
						changed |= place(change.slot);
			}
			a_gates.changes.Advance(a_tables.changeLog);
			if (!changed)
				return;
			++a_gates.columnKey;
			a_gates.published = std::make_shared<const std::vector<std::uint32_t>>(a_gates.column);
		}

		// Uploads only the changed words, or all of them for a version not yet filled, such as after a growth.
		void UploadColumn(Scene& a_scene, const Api::CommitContext& a_commit)
		{
			BuildColumn(a_scene.gates, a_commit.tables);
			if (!a_commit.adopted.Names(*a_scene.objectGates))
				return;
			const auto& version = a_commit.adopted.Of(*a_scene.objectGates);
			const auto& column = a_scene.gates.column;
			// While the scene grows the adopted version can hold fewer objects than the tables. Fit keeps the rest from drawing.
			const auto fitting = static_cast<std::size_t>(std::min<std::uint64_t>(column.size(), version.units));
			const auto filled = a_scene.objectGatesFilled.Since(version.serial);
			if (filled && *filled == a_scene.gates.columnKey)
				return;
			static std::vector<std::uint32_t> sent;  // Render thread.
			std::vector<std::uint32_t> differing;
			if (!filled || sent.size() != column.size()) {
				if (fitting != 0)
					a_commit.uploads(a_scene.objectGates, column.data(), fitting * sizeof(std::uint32_t), 0);
			} else {
				for (std::uint32_t o = 0; o < fitting; ++o)
					if (sent[o] != column[o])
						differing.push_back(o);
				Draws::SendWordRuns(differing, [&](std::uint32_t a_first, std::uint32_t a_count) {
					a_commit.uploads(a_scene.objectGates, column.data() + a_first, std::size_t(a_count) * sizeof(std::uint32_t), std::uint64_t(a_first) * sizeof(std::uint32_t));
				});
			}
			sent = column;
			a_scene.objectGatesFilled.Filled(version.serial, a_scene.gates.columnKey);
		}

		/** @brief The selection of the light set this render draws, or null. */
		const LightSelectionFrame* DrawnSelection()
		{
			const auto* set = Features::Shadows::Native::RenderSet();
			return set ? set->selection.get() : nullptr;
		}

		// This frame's gate words, never an older frame's or another selection's. Null without a portal-strict light.
		std::shared_ptr<const GatePublication> CurrentGates(const Scene* a_scene, std::uint32_t a_frame)
		{
			const auto* selection = DrawnSelection();
			if (!a_scene || !a_scene->current || !selection || a_scene->current->frame != a_frame || a_scene->current->selection != selection->serial)
				return nullptr;
			return a_scene->current;
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			auto* scene = Extensions::SceneResourcesOf<Scene>(a_commit.scene, sceneId);
			if (!scene)
				return;
			const auto* selection = DrawnSelection();
			if (!selection || selection->strictContexts.empty()) {
				scene->current.reset();
				return;
			}
			const bool published = CurrentGates(scene, a_commit.frame) != nullptr;
			// Only here: the frame's later commits still use this publication's gate ids.
			if (!published && scene->gates.chains.size() > kMaxGates)
				scene->gates.Reset();
			// At every commit, because the column is versioned and a later commit's version must be filled too. Before the words, because it
			// interns the chains the verdicts cover.
			UploadColumn(*scene, a_commit);
			if (!published) {
				auto publication = std::make_shared<GatePublication>();
				publication->frame = a_commit.frame;
				publication->selection = selection->serial;
				const auto& chains = scene->gates.chains;
				publication->words = Portals::EncodeStrictGates(static_cast<std::uint32_t>(chains.size()), selection->strictContexts,
					[&](std::uint32_t a_gate, const Portals::Context& a_context) { return Portals::GateWord(chains[a_gate], a_context); });
				try {
					auto words = scene->gateWords.Publish(a_commit.uploads, publication->words);
					publication->descriptor = words.srv;
					publication->backing = std::move(words.version);
				} catch (const std::exception& e) {
					::RenderGraph::Fatal("the portal-strict lights' gates", e.what());
				}
				scene->current = std::move(publication);
			}
			a_commit.executionOwners.push_back(scene->current);
		}

		void SelectStrictGates(Api::CullBindingSelect& a_select)
		{
			const auto* scene = Extensions::SceneResourcesOf<Scene>(a_select.scene, sceneId);
			if (scene)
				a_select.Published(scene->gateWords.Versions());
			if (const auto publication = CurrentGates(scene, a_select.frame))
				a_select.Index(publication->descriptor);
		}

		void SelectObjectGates(Api::CullBindingSelect& a_select)
		{
			if (auto* scene = Extensions::SceneResourcesOf<Scene>(a_select.scene, sceneId))
				a_select.Versioned(scene->objectGates);
		}

		// Gives the CPU pipeline the same gates the GPU path binds.
		Direct::StrictGates FrameStrictGatesOf(const Draws::SceneBuffers& a_scene, std::uint32_t a_frame)
		{
			const auto* scene = Extensions::SceneResourcesOf<Scene>(a_scene, sceneId);
			const auto publication = CurrentGates(scene, a_frame);
			if (!publication || !scene->gates.published)
				return {};
			using Hold = std::pair<std::shared_ptr<const GatePublication>, std::shared_ptr<const std::vector<std::uint32_t>>>;
			auto hold = std::make_shared<const Hold>(publication, scene->gates.published);
			return Portals::StrictGatesOf(hold->first->words, *hold->second, hold);
		}
	}

	void RegisterStrictGates(Api::InstallContext& a_context)
	{
		Direct::SetStrictGatesSource(&FrameStrictGatesOf);
		sceneId = a_context.RegisterSceneResources({ .name = "strict light gates", .setup = &Setup });
		a_context.RegisterCommitHook({ .name = "strict light gates", .commit = &Commit });
		a_context.RegisterCullBinding({ .slot = Api::CullBindingSlot::StrictGates, .name = "cs.dclf.strict-gates", .select = &SelectStrictGates });
		a_context.RegisterCullBinding({ .slot = Api::CullBindingSlot::ObjectGates, .name = kObjectGatesName, .select = &SelectObjectGates });
	}
}
