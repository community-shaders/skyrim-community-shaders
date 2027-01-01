#pragma once

#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"

// The DCLF set and the claims: the waiting slots, the commit's queue and decision, and the claims pool.

namespace SceneRenderer::Scene
{
	struct CoordinatorSet
	{
		// Bound slots waiting for readiness, read again when a source moved.
		std::vector<std::uint32_t> setWaiting;
		std::vector<std::uint8_t> setWaitingMark;
		bool setWaitingMoved = false;  // a mark changed in this commit
		std::vector<std::uint32_t> setQueue;
		std::vector<std::uint8_t> setQueueMark;
		LogCursor claimCheckCursor;
		std::uint32_t claimCheckLookups = 0;  // development builds: Lookups::generation at the last check
		// Claims whose tables do not draw them. A defect.
		std::uint64_t undrawnClaims = 0;
		std::string undrawnFirst;
		std::vector<const RE::BSGeometry*> setGeometry;  // per slot: the geometry its claim is published under. A layer has none
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint32_t> setMemberSlot;
		LogCursor setCursor;
		static constexpr std::uint32_t kWaitSources = 3;
		static constexpr std::uint8_t kWaitLookups = 1, kWaitShadow = 2, kWaitFit = 4;  // 1 << its source
		static constexpr std::uint8_t kWaitOther = 8;                                   // any source retakes it
		std::array<std::uint64_t, kWaitSources> setReadiness{ ~0ull, ~0ull, ~0ull };
		// Held so no other catalog can take its address.
		std::shared_ptr<const PipelineCatalog> setReadinessCatalog;
		std::vector<std::uint8_t> setWaitCause;
		std::vector<std::uint8_t> setWaitWhy;  // per slot: the first WaitReason of its last wait
		std::uint64_t setShadowModes = ~0ull;  // the modes and states caster readiness was last taken under
		std::uint32_t setPhaseMask = ~0u;      // SetCapability at the last commit, or 0 before the scene is built
		// The next publication's claims, kept current by each commit.
		decltype(SetSnapshot::phases) claimedPhases;
		EventLog<const RE::BSGeometry*> setPhaseLog;
		// Pooled like the tables. The phase log brings a free one up to date, or it is copied whole.
		struct ClaimsTraits
		{
			using Payload = LogCursor;  // into setPhaseLog
			using Spare = org::async::ReplaySpare;
		};
		org::async::ReplayPool<SetSnapshot, ClaimsTraits> claimsPool;
		bool setSnapshotDirty = true;  // claimedPhases, setPhaseMask, the vetoes or the own hides changed since
		using PendingMap = ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint8_t>;
		PendingMap setPending;
		bool setPendingDirty = true;
		// Face shapes that wait for the head snapshot their component promised (Resolution::Waiting), claimed but not drawn meanwhile.
		ankerl::unordered_dense::set<const RE::BSGeometry*> streamWaiting;
		bool setPendingChanged = false;
		struct SlotDecision
		{
			std::uint8_t phases = 0;  // every phase it takes part in once ready for all, else 0
			bool wait = false;
			WaitReason why{};        // the first it waits for
			std::uint8_t cause = 0;  // the readiness sources of all it waits for
		};
	};
}
