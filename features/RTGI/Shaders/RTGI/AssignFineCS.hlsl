#include "RTGI/Fine.hlsli"

StructuredBuffer<uint> FineUse : register(t0);  // Frame in which a ray last read a probe
StructuredBuffer<uint> Counts : register(t1);   // See ScheduleProbesCS.hlsl
StructuredBuffer<uint> ProbeInfo : register(t7);
RWStructuredBuffer<uint4> HarmonicsRW : register(u0);
RWStructuredBuffer<uint> OwnersRW : register(u1);  // Per slot the probe + 1 whose map it has: first for whole cells, then for quarters and for their quarters
RWStructuredBuffer<uint> TraceListRW : register(u2);
RWBuffer<uint> TraceArgumentsRW : register(u3);
RWStructuredBuffer<uint> FineCountsRW : register(u4);  // Of this turn and the last

groupshared uint GroupClasses[RTGI::GRIDS];  // Probes of a cascade from this distance class on get maps of half its size
groupshared uint GroupHalved[RTGI::GRIDS];   // The last cells of its part, which hold those
groupshared bool GroupCrowded[RTGI::GRIDS];  // Maps that are no longer read have to go soon

namespace RTGI
{
	// Mirrors RTGI::ReadStatistics
	static const uint SET = 128, PLANNED = 0, HALVED = 3, WANTED = 6, HELD = 9, LISTED = 10, FAILED = 11, CHANGED = 12, DISTANCES = 16;
	static const uint CLASSES = 32;  // Per cascade

	uint Counter(uint kind, uint ago)
	{
		return ((Turn - ago) & 1) * SET + kind;
	}

	// Decides from the counts of the last turn how many probes of a cascade get its full size, and how much of its part the others have. Both
	// change only if they must, as probes that change their map start it again
	void Plan(uint grid)
	{
		static const float FULL = 0.85;  // Share of the cells that is handed out, or finding a free one would take long
		static const float ROOMY = 0.9, CROWDED = 0.6;
		uint cells = FINE_PARTS[grid + 1] - FINE_PARTS[grid], step = max(cells / 32, 1);  // Of the share with halved maps
		float each = float(1u << 2 * grid);                                               // Maps per cell
		uint stored = FineCountsRW[Counter(PLANNED + grid, 1)], classes = stored && grid < FINE_SMALLEST ? stored - 1 : CLASSES, halved = FineCountsRW[Counter(HALVED + grid, 1)];
		float all = 0.0, large = 0.0, next = 0.0;
		[loop] for (uint i = 0; i < CLASSES; i++)
		{
			float count = float(FineCountsRW[Counter(DISTANCES + CLASSES * grid + i, 1)]) / each;
			all += count;
			large += i < classes ? count : 0.0;
			next += i == classes ? count : 0.0;
		}
		[branch] if (grid < FINE_SMALLEST)
		{
			float room = FULL * float(cells - step);
			if (classes > 0 && large + (all - large) / 4.0 > room)
				classes--;
			else if (classes < CLASSES && large + next + (all - large - next) / 4.0 < ROOMY * room)
				classes++;
			uint needed = min(uint(ceil((all - large) / (4.0 * FULL * float(step)))) * step, cells);
			if (needed > halved || needed * 2 < halved)
				halved = needed;
		}
		GroupClasses[grid] = classes;
		GroupHalved[grid] = halved;
		GroupCrowded[grid] = halved > 0 || all > CROWDED * float(cells);
	}

	uint Owner(uint slot, uint level)
	{
		return (level > 0 ? FINE_CELLS : 0) + (level > 1 ? FINE_CELLS * 4 : 0) + slot;
	}

	void Assign(uint probe)
	{
		static const uint READ_LATELY = 8;  // Frames. Areas without a ray in some frames keep their maps current
		uint state = HarmonicsRW[FINE_STATES + probe].x, before = state, info = ProbeInfo[probe];
		uint2 cell = ProbeCell[probe];
		bool exists = (cell.y & CELL_HELD) && (info & PROBE_TRACED) && !(info & PROBE_INACTIVE);
		if (!exists && !(state & FINE_SLOT))
			return;
		uint grid = min(ProbeGrid(info), GRIDS - 1), first = FINE_PARTS[grid], last = FINE_PARTS[grid + 1], border = last - GroupHalved[grid], held = FineLevel(state);
		uint waited = Frame - FineUse[probe];
		bool wanted = exists && waited <= Frame - OldestProbeUse;
		bool halved = false;
		if (exists) {
			uint distance = min(uint(4.0 * log2(1.0 + length(float3(UnpackCell(cell)) - GridEye / GridSpacing(grid)))), CLASSES - 1);
			halved = grid < FINE_SMALLEST && (distance + (held > grid ? 1 : 0) >= GroupClasses[grid] || border == first);
			if (wanted) {
				InterlockedAdd(FineCountsRW[Counter(DISTANCES + CLASSES * grid + distance, 0)], 1);
				InterlockedAdd(FineCountsRW[Counter(WANTED + grid, 0)], 1);
			}
		}
		uint level = grid + (halved ? 1 : 0), from = (halved ? border : first) << 2 * level, to = (halved ? last : border) << 2 * level;
		// Gives back a map that is no longer needed or has the wrong size or place. While there is room, those that are not read stay, as the
		// camera may turn back
		[branch] if (state & FINE_SLOT)
		{
			uint slot = (state & FINE_SLOT) - 1;
			[branch] if (OwnersRW[Owner(slot, held)] != probe + 1)
				state = 0;
			else if (!exists || (!wanted && GroupCrowded[grid]) || held != level || slot < from || slot >= to)
			{
				OwnersRW[Owner(slot, held)] = 0;
				state = 0;
			}
		}
		[branch] if (wanted && !(state & FINE_SLOT) && to > from)
		{
			static const uint TRIES = 24;
			[loop] for (uint i = 0; i < TRIES && !(state & FINE_SLOT); i++)
			{
				uint slot = from + Hash(probe + Hash(Turn * TRIES + i)) % (to - from), owner;
				InterlockedCompareExchange(OwnersRW[Owner(slot, level)], 0, probe + 1, owner);
				if (owner == 0)
					state = (slot + 1) | level << FINE_LEVEL_SHIFT;
			}
			if (!(state & FINE_SLOT))
				InterlockedAdd(FineCountsRW[Counter(FAILED, 0)], 1);
		}
		[branch] if (state & FINE_SLOT)
		{
			// All that are read take turns, and new maps come first. Nothing is listed in a turn with many new probes, whose updates have fewer rays
			static const uint FIRST = 8, NEW = 12;                          // Updates after which a map counts fully, see FineShare, and until which it does not wait
			static const uint COUNTED_PLACED = 5, COUNTS = 64, GROUP = 64;  // Mirrors ScheduleProbesCS.hlsl
			static const float MOST_RATE = 10.0;                            // Updates per second
			uint count = state >> FINE_COUNT_SHIFT;
			if (!(info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES) || (info & PROBE_RELIT))
				count = 0;
			[branch] if (waited <= READ_LATELY)
			{
				uint order, slot;
				InterlockedAdd(FineCountsRW[Counter(HELD, 0)], 1);
				uint share = uint(min(min(FineBudget / float(max(FineCountsRW[Counter(HELD, 1)], 1)), MOST_RATE * TurnTime), 0.999) * 4294967040.0);
				bool due = count < NEW || probe * 2654435769u - Turn * share < share;
				[branch] if (due && float(Counts[(Turn & 1) * COUNTS + COUNTED_PLACED]) <= MostPlaced())
				{
					InterlockedAdd(FineCountsRW[Counter(LISTED, 0)], 1, order);
					[branch] if (float(order) < (count < FIRST ? 5.0 : 2.0) * FineBudget)
					{
						InterlockedAdd(TraceArgumentsRW[3], 1, slot);
						[branch] if (slot < MOST_RAYS / RAYS_PER_PROBE)
						{
							TraceListRW[slot] = probe | LISTED_FINE;
							InterlockedAdd(TraceArgumentsRW[0], RAYS_PER_PROBE / GROUP);
						}
					}
				}
			}
			// BlendFineCS counts the updates once their light is in the map
			state = (state & (FINE_SLOT | FINE_LEVEL << FINE_LEVEL_SHIFT)) | count << FINE_COUNT_SHIFT;
		}
		if (state != before)
			HarmonicsRW[FINE_STATES + probe] = uint4(state, 0, 0, 0);
	}
}

// Gives the probes that reflections read a sharp map, and lists as many of them for an update as the budget allows
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	[branch] if (thread < RTGI::GRIDS)
	{
		RTGI::Plan(thread);
		if (probe < RTGI::GRIDS) {
			FineCountsRW[RTGI::Counter(RTGI::PLANNED + thread, 0)] = GroupClasses[thread] + 1;
			FineCountsRW[RTGI::Counter(RTGI::HALVED + thread, 0)] = GroupHalved[thread];
		}
	}
	GroupMemoryBarrierWithGroupSync();
	RTGI::Assign(probe);
}
