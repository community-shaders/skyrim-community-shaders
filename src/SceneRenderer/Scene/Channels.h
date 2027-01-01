#pragma once

// Every message between the frame (Scene::FrameView) and the coordinator's passes, each lock-free with one producer side and one consumer
// side. Beside them the scene lane only asks IndirectDraws whether an object's pipelines and buffers are ready (FitsScene, ViewSlotReady,
// PhaseWait) and hands it the publication (PostSnapshotWork).

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/AncestorValues.h"
#include "SceneRenderer/Extensions/Views.h"

#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/Scene/Coordinator/SharedBindings.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include <ORGModuleServices/Async/LatestSlot.h>
#include <ORGModuleServices/Async/PublicationLog.h>
#include <ORGModuleServices/Async/PublishedValue.h>
#include <ORGModuleServices/RetirementChain.h>

namespace SceneRenderer
{
	struct FrameGlobals;
	/** @brief OMS's Retired over a queue that lives as long as the process, like the engine event queues. */
	template <class T>
	using Retired = org::services::Retired<T, org::runtime::QueueTeardown::Leak>;
}

namespace SceneRenderer::Scene
{
	/** @brief Posted latest-wins by the game half, which wakes the pump. A pass keeps the last one while nothing newer is posted. */
	struct FrameInputs
	{
		std::shared_ptr<const FrameGlobals> globals;
		std::uint32_t frame = 0;
		std::uint32_t membershipWitness = 0;
		std::uint32_t verdictsGeneration = 0;
	};

	/** @brief Light Limit Fix's room indices, posted by the render thread when their generation moves. */
	struct AncestorMapInput
	{
		std::shared_ptr<const Extensions::AncestorValueMap> map;
		std::uint64_t generation = 0;
	};

	/** @brief As the game half found them, since the scene work reads no TES, cell or portal graph. Immutable, and holds the nodes it names. */
	struct CategoryCapture
	{
		std::uint64_t generation = 0;
		std::uint64_t signature = 0;
		ankerl::unordered_dense::set<RE::NiNode*> nodes;
		std::vector<RE::NiPointer<RE::NiNode>> held;  // all but the unheld roots
		struct Root
		{
			RE::NiPointer<RE::NiAVObject> root;  // null for an unheld root
			RE::NiNode* category = nullptr;
			// For an unheld root only a key, which may be read while the capture's pins hold it.
			RE::NiAVObject* object = nullptr;
		};
		ankerl::unordered_dense::map<const RE::NiAVObject*, Root> roots;
		// MapScene::kHiddenCategories of the loaded cells. Keys only.
		ankerl::unordered_dense::set<const void*> mapHidden;
		// Holds the unheld roots until the batch that applied the capture is done.
		mutable std::vector<RE::NiPointer<RE::NiRefObject>> pins;
		// By view, a CategoryRoot view's root or null.
		std::array<const RE::NiNode*, Extensions::kViewSets> viewRoots{};
		// By Api::CategoryRootId, what the registration's root answered. Null for one that gathers.
		std::vector<const RE::NiNode*> listedRoots;
		// Such as the particle manager's masters. Keys only.
		ankerl::unordered_dense::set<const RE::NiAVObject*> unheld;
		// Of the unheld, the nodes that geometries draw. The capture holds them, since their own events bring them to the mirror.
		std::vector<RE::NiPointer<RE::NiNode>> geometryRoots;  // holder: DCLF.FrameView.CategoryCaptures
	};

	/** @brief Brought up to date where the selection is not current (Coordinator::ListSwitchCatchUps). */
	using SwitchCatchUp = std::vector<RE::NiPointer<RE::NiAVObject>>;

	/** @brief The ancestor `missing` came into the world by no attach a hook saw, so the game half takes that one again. */
	struct AttachRetake
	{
		RE::NiPointer<RE::NiAVObject> root;
		const void* missing = nullptr;
	};

	struct Channels
	{
		static Channels& Get()
		{
			static Channels channels;
			return channels;
		}

		// Frame -> coordinator.
		org::async::LatestSlot<FrameInputs> frameInputs;
		org::async::LatestSlot<std::shared_ptr<const CategoryCapture>> categoryPosted;
		org::async::LatestSlot<AncestorMapInput> ancestorMapPosted;
		// The game half's. The scene lane peeks at it and compares.
		org::async::PublishedValue<const SharedBindings::ProjectedCapture> projectedPosted;
		// The passes run no live check then.
		std::atomic<bool> loadingSeen{ false };
		Retired<ScenePublication> retiredPublications;

		// Coordinator -> frame.
		org::async::PublicationLog<PublicationDeltas> publicationLog;  // walked by the frame's start
		RenderGraph::Frame::EventQueue<std::shared_ptr<SwitchCatchUp>, 64> switchCatchUps;
		RenderGraph::Frame::EventQueue<AttachRetake, 64> attachRetakes;
		std::atomic<bool> worldCatchUpWanted{ false };  // a load began: the next catch-up lists every switch
		// The game half may let go of the category captures up to it.
		std::atomic<std::uint64_t> categoryAppliedGeneration{ 0 };
		// The newest capture whose pins the coordinator is done with.
		std::atomic<std::uint64_t> categoryPinsReleased{ 0 };
		std::atomic<bool> categoryDetachSeen{ false };  // the next frame start must capture the categories
	};
}
