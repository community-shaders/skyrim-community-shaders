#include "Draws.h"

#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsState.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameData.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/LatePoses/LatePoseOverrides.h"

// Frame values and frame data report lines.

namespace DCLF::Reports
{
	std::string FrameValuesLine()
	{
		const auto c = FrameValues::Get().TakeCounters();
		if (!c.frames)
			return {};
		const double n = static_cast<double>(c.frames);
		auto line = fmt::format(
			"[DCLF] frame values: {} frames; a frame {:.0f} items sampled ({:.1f} written slots kept for their transforms to settle), {:.1f} fade roots seeded, {:.1f} rows changed, {:.0f} skins ({:.1f} palette rows changed), "
			"{:.1f} shading items sampled ({:.1f} rows changed, {:.1f} wetness changed), "
			"{:.1f} runs ({:.1f} KB) sent; {:.0f} us sampling, {:.0f} us sending, at most {} us; "
			"{} failures",
			c.frames, c.sampled / n, c.settled / n, c.seeded / n, c.rowsChanged / n, c.skins / n, c.paletteRowsChanged / n, c.shadingSampled / n, c.shadingChanged / n,
			c.wetnessChanged / n, c.runs / n, c.bytes / n / 1024.0, c.sampleUs / n, c.uploadUs / n, c.maxTotalUs,
			c.failures);
		// The scatter's staging: what Kick reserved for each upload, and the job's time writing the rows into it.
		line += fmt::format("; staging in {} memory: {:.1f} MB reserved and {:.0f} us writing a frame", c.hostStaging ? "host" : "vram", c.stagingReserved / n / (1024.0 * 1024.0),
			c.stagingWriteUs / n);
		line += fmt::format(", overflow {:.1f} MB ({} uploads wrote there, {} reserved the bound themselves)", c.overflowBytes / (1024.0 * 1024.0), c.overflowUploads,
			c.fullReservations);
		if (c.wholeResends)
			line += fmt::format(", {} uploads sent whole (their runs outgrew the table)", c.wholeResends);
		if (c.unplannedSkins)
			line += fmt::format("; {:.1f} skin palettes a frame taken while the plan held an older skin", c.unplannedSkins / n);
		if (c.waitingSkins)
			line += fmt::format("; {} skin palettes waited for the plan of a replaced skin with another bone count", c.waitingSkins);
		if (c.npcSettlesSkipped)
			line += fmt::format("; {:.1f} NPC settling re-samples skipped a frame between lane steps", c.npcSettlesSkipped / n);
		if (const auto& waits = c.tableWaits; waits.count)
			line += fmt::format("; {} sampling jobs waited for their scene table ({:.1f} us mean, {:.1f} us max)", waits.count, waits.ns / 1000.0 / waits.count, waits.maxNs / 1000.0);
		if (c.stillRows || c.stillBlocks || c.staleBlocks || c.aheadUploads || c.heldBack)
			line += fmt::format("; {} rows and {} palette blocks drawn still (repeats), {} still entries of retired blocks dropped, {} uploads sent a later ticket's rows, {} held a later ticket's back",
				c.stillRows, c.stillBlocks, c.staleBlocks, c.aheadUploads, c.heldBack);
		// Growth: rows waiting for a bigger version of their buffer, and shading field values waiting for a pool row.
		if (c.rowsPastVersion || c.fieldsHeld)
			line += fmt::format("; held back past the versions: {} rows, {} field values (summed over uploads)", c.rowsPastVersion, c.fieldsHeld);
		if (c.blendRows || c.blendBlocks || c.blendMade)
			line += fmt::format("; presentation blend: {:.1f} rows and {:.1f} palette blocks a frame, {} entries made, {} discontinuities, {:.0f} us a frame",
				c.blendRows / n, c.blendBlocks / n, c.blendMade, c.blendBreaks, c.blendUs / n);
		if (c.turnRows)
			line += fmt::format("; billboards: {:.1f} rows a frame, {:.1f} turned, {:.1f} us a frame, {} us max", c.turnRows / n, c.turnComputed / n, c.turnUs / n, c.turnMaxUs);
		if (c.heldExpanded || c.heldSkipped)
			line += fmt::format(
				"; class blocks expanded per render: {:.1f} blocks ({:.0f} rows) a frame, {:.1f} kept unchanged a frame, {} expanded by repeat "
				"renders, {:.0f} us a frame",
				c.heldExpanded / n, c.heldRows / n, c.heldSkipped / n, c.heldRepeats, c.heldUs / n);
		// Late poses. Hidden nodes found, and the plans and rows they shrank.
		if (const auto late = LatePoses::TakeReport(); !late.empty())
			line += "; " + late;
		// The placement deltas the producers applied onto their kept set.
		if (c.plans)
			line += fmt::format("; {} placement plans applied ({} resets, {:.1f} items a plan)", c.plans, c.planResets, static_cast<double>(c.planItems) / static_cast<double>(c.plans));
		if (auto& s = Diagnostics::DrawsState::Get().frameValues; s.shadingChecks) {
			line += fmt::format("; {} resident shading rows checked, {} never sampled{}{}", s.shadingChecks, s.shadingUnsampled,
				s.shadingUnsampled ? " <- UNSAMPLED; first: " : " <- OK", s.shadingUnsampled ? s.shadingFirst : std::string());
			s.shadingChecks = s.shadingUnsampled = 0;
			s.shadingFirst.clear();
		}
		// What the upload gathered for each buffer, built-in row sets then registered row sets.
		line += "\n[DCLF] frame values' buffers:";
		const auto buffers = FrameValues::Get().TakeBufferStats();
		for (std::size_t b = 0; b < buffers.size(); ++b)
			line += fmt::format("{} {} {:.1f} runs ({:.1f} KB) a frame", b ? ";" : "", buffers[b].name, buffers[b].runs / n, buffers[b].bytes / n / 1024.0);
		return line;
	}

	std::string FrameDataLine()
	{
		auto taken = FrameData::Take();
		if (!taken.frames)
			return {};
		const double n = static_cast<double>(taken.frames);
		std::vector<std::pair<const std::string*, FrameData::Counts>> sorted;
		std::uint64_t total = 0, writes = 0;
		for (const auto& [where, c] : taken.counts) {
			sorted.emplace_back(&where, c);
			total += c.bytes;
			writes += c.writes;
		}
		std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
		auto line = fmt::format("[DCLF] frame data through the render thread: {:.1f} KB a frame in {:.0f} writes over {} frames; by where:", total / n / 1024.0,
			writes / n, taken.frames);
		for (const auto& [where, c] : sorted)
			line += fmt::format(" {} {:.2f} KB ({:.1f} writes);", *where, c.bytes / n / 1024.0, c.writes / n);
		line.pop_back();
		return line;
	}
}
