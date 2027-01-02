#include "Scene.h"

#include "Engine.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/SceneObservers.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/SceneView.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "SceneRenderer/Scene/Coordinator/Internal.h"

#include <BasicTelemetry/ProcessMemory.h>
#include <OpenRenderGraph/Runtime.h>

namespace DCLF::Diagnostics
{
	std::string SceneView::WaitingText(const Scene::Coordinator& s)
	{
		std::array<std::uint32_t, SceneRenderer::kSetWaitReasons> counts{};
		std::string first;
		for (const std::uint32_t slot : s.setWaiting) {
			if (slot >= s.setWaitingMark.size() || !s.setWaitingMark[slot] || slot >= s.setWaitWhy.size())
				continue;
			const std::size_t why = (std::min<std::size_t>)(s.setWaitWhy[slot], counts.size() - 1);
			++counts[why];
			if (const auto* geometry = first.empty() && slot < s.tables.objectGeometry.size() ? s.tables.objectGeometry[slot] : nullptr)
				first = fmt::format("; first '{}' (slot {}, {})", s.NameOf(geometry), slot, SceneRenderer::kSetWaits[why].name);
		}
		std::string text;
		for (std::size_t why = 0; why < counts.size(); ++why)
			if (counts[why])
				text += fmt::format("{}{} {}", text.empty() ? "" : ", ", SceneRenderer::kSetWaits[why].name, counts[why]);
		return text.empty() ? "nothing" : text + first;
	}

	std::string SceneView::HeldVersionsLine(const Scene::Coordinator& s)
	{
		std::vector<const SceneTables*> held;
		for (const auto& pooled : *s.tablesPool)
			if (pooled.snapshot.use_count() > 1 && pooled.snapshot != s.publishedTables)
				held.push_back(pooled.snapshot.get());
		if (held.empty())
			return {};
		std::ranges::sort(held, {}, &SceneTables::publishedSequence);
		auto text = fmt::format("[DCLF] retirement: publication {}, {} older snapshots held", s.publicationSequence, held.size());
		for (std::size_t i = 0; i < held.size() && i < 3; ++i)
			if (const auto* holds = held[i]->holds)
				text += fmt::format("; {} by: {}", held[i]->publishedSequence, ::Snapshot::VersionHolds::Describe(*holds));
		return text;
	}

	std::string SceneView::MemoryLine(const Scene::Coordinator& s)
	{
		constexpr double kMb = 1024.0 * 1024.0;
		const auto& t = s.tables;
		std::uint64_t held = 0, free = 0;
		// A borrowed block has no generation, and its owner counts it.
		for (std::size_t slot = 0; slot < t.boneRows.size(); ++slot)
			if (t.BoneGeneration(static_cast<std::uint32_t>(slot)))
				held += t.boneRows[slot];
		for (const auto& [first, rows] : t.boneFree)
			free += rows;
		auto text = fmt::format("[DCLF] skeleton rows: {} handed out, {} held by objects, {} free, {} waiting for old versions, room for {}; slots: {} live, {} free, {} waiting",
			t.boneTop, held, free, std::int64_t(t.boneTop) - std::int64_t(held + free), t.BoneCapacity(), t.CountLive(), t.objectFree.size(), t.objectsRetiring);
		if (auto* runtime = org::Runtime::Current(); runtime && runtime->Arena()) {
			const auto arena = runtime->Arena()->TakeStats();
			text += fmt::format("; staging chunks: {} ({} large), {:.0f} MB, {:.0f} MB in use", arena.chunks, arena.oversizeChunks, arena.chunkBytes / kMb, arena.liveBytes / kMb);
		}
		if (const auto process = basic_telemetry::process_memory::ReadProcess(); process.valid)
			text += fmt::format("; process: {:.0f} MB private", process.privateBytes / kMb);
		return text;
	}

	std::string SceneView::DefectLines(Scene::Coordinator& s)
	{
		std::string text;
		const auto mark = [&](std::uint64_t a_count, const char* a_what, const char* a_marker, const std::string& a_first = {}) {
			if (a_count)
				text += fmt::format("[DCLF] {} {} <- {}{}{}\n", a_count, a_what, a_marker, a_first.empty() ? "" : "; first: ", a_first);
		};
		auto& m = s.mirror;
		mark(std::exchange(m.evictions, 0), "mirror records named by an attach out of the world, which left it by no detach a hook saw", "MIRROR EVICTED",
			std::exchange(m.firstEviction, {}));
		const auto d = std::exchange(s.defects, {});
		mark(d.materialsUncovered, "material records the port does not cover", "MATERIAL PORT");
		mark(d.propertiesUnpinned, "tracked geometries' properties with no pin", "UNPINNED PROPERTY", d.firstProperty);
		mark(d.fadeNodesUnpinned, "fade nodes on their geometry's chain with no pin", "UNPINNED FADE NODE", d.firstFadeNode);
		mark(SceneCapture::TakeMaterialsFreed(), "materials not read, as the game had freed them", "FREED MATERIAL");
		if (d.subtreesUnmirrored || d.geometriesUnmirrored || d.categoryChildrenMissing)
			text += fmt::format("[DCLF] no mirror record: {} category walk subtrees, {} tracked geometries, {} new category nodes <- WRITE HOOK GAP\n",
				d.subtreesUnmirrored, d.geometriesUnmirrored, d.categoryChildrenMissing);
		mark(d.slotViolations, "bound objects whose slots are not alive", "SLOT VIOLATION");
		mark(d.patchedMembers, "members bound again in place", "SET PATCHED");
		return text + TakeMirrorParityLines();
	}

	void SceneView::Report(Scene::Coordinator& s, std::uint32_t a_sceneFrame)
	{
		const auto p = std::exchange(s.pumpStats, {});
		const auto& stats = s.stats;
		logger::info("[DCLF] scene pump: {} passes over {} frames, {} changed nothing, {} publications; {:.3f} ms a pass (max {:.3f})", p.passes,
			p.passes ? a_sceneFrame - p.firstFrame + 1 : 0u, p.unchanged, p.published, p.ms / (std::max<std::uint64_t>)(p.passes, 1), p.maxMs);
		std::string native;
		for (std::size_t i = 1; i < stats.ineligible.size(); ++i)
			if (stats.ineligible[i])
				native += fmt::format(" {}={}", kIneligibleNames[i], stats.ineligible[i]);
		logger::info("[DCLF] tracked {} under {} category nodes: {} objects, {} geometries, {} pipelines, {} materials; left native:{}; {} members, waiting for: {}",
			stats.tracked, stats.categoryNodes, stats.objects, stats.geometries, stats.pipelines, stats.materials, native, s.setMemberSlot.size(), WaitingText(s));
		Reports::LogLines(Reports::ReleaseGuardLine());
		for (const auto& lines : Extensions::RegisteredReportLines())
			if (lines.point == Api::ReportPoint::Coordinator && (lines.always || Reports::FullStatistics()))
				Reports::LogLines(s.ReportTextOf(lines));
		// Claims are never taken back from a publication, so one it cannot draw is a defect.
		if (const auto undrawn = std::exchange(s.undrawnClaims, 0))
			logger::warn("[DCLF] claims published that their records do not draw: {} (first: {}) <- UNDRAWN CLAIM", undrawn, std::exchange(s.undrawnFirst, {}));
		Reports::LogLines(MemoryLine(s));
		// Such a version keeps every slot, skeleton row and engine reference freed after it, for as long as it is held.
		if (const auto [left, oldest] = ::Snapshot::VersionHolds::Get().LeftBehind(); left)
			logger::info("[DCLF] {} old scene versions still held, the oldest: {}", left, ::Snapshot::VersionHolds::DescribeOldest());
		if (!Reports::FullStatistics())
			return;
		Reports::LogLines(DefectLines(s));
		Reports::LogLines(HeldVersionsLine(s));
	}
}

namespace DCLF::Reports
{
	void ScenePassEnd(Scene::Coordinator& a_store, std::uint32_t a_sceneFrame)
	{
		// Passes run one at a time, so the clock needs no lock.
		static Crossing crossing;
		if (crossing.Due(a_sceneFrame))
			Diagnostics::SceneView::Report(a_store, a_sceneFrame);
	}
}
