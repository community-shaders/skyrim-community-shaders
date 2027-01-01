// Sorts the pixels of the main view's foliage IDs into lists, one per pipeline row and material row, so that a lighting group binds one set
// of textures. One pass runs the kernels in this order, each after a full barrier.

#include "Common/LinearDispatch.hlsli"
#include "SceneRenderer/FoliageVisibility.hlsli"

cbuffer FoliageListsConstants : register(b0)
{
	uint TablesIndex;   // RWByteAddressBuffer
	uint PixelsIndex;   // RWByteAddressBuffer, a word per pixel of the screen: x, and y from bit 16
	uint IdsIndex;      // Texture2D<uint2>
	uint CountIndex;    // RWByteAddressBuffer, the main view's draw counts
	uint RecordsIndex;  // ByteAddressBuffer, the draws' records
	uint Width;
	uint Height;
	uint Padding;
};

static const uint kNoList = 0xFFFFFFFFu;
// The waterfall loops' bound: the largest wave.
static const uint kWaveLanes = 128;

uint ListBase(uint a_number) { return kFoliageLists + a_number * kFoliageListStride; }
uint RecordBase(uint a_number) { return a_number * kFoliageRecordStride; }
uint BucketBase(uint a_bucket) { return a_bucket * kFoliageBucketStride; }
uint PoseGroups(uint a_vertices) { return (a_vertices + kFoliagePoseGroup - 1) / kFoliagePoseGroup; }
uint LightGroups(uint a_pixels) { return (a_pixels + 63) / 64; }

uint DrawNumbers()
{
	RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
	return min(count.Load(kCountFoliageNumbersWord * 4), kFoliageNumbers);
}

[numthreads(64, 1, 1)] void Clear(uint a_thread : SV_DispatchThreadID) {
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	if (a_thread * 16 < kFoliageLists)
		tables.Store4(a_thread * 16, uint4(0, 0, 0, 0));
}

	// Draws whose rows and bucket are the same share the list of the first draw to take the slot.
	[numthreads(64, 1, 1)] void Setup(uint a_number : SV_DispatchThreadID)
{
	if (a_number >= DrawNumbers())
		return;
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	ByteAddressBuffer records = ResourceDescriptorHeap[RecordsIndex];
	const uint bucket = records.Load(RecordBase(a_number) + kFoliageRecordBucket);
	uint list = kNoList;
	[branch] if (bucket != 0)
	{
		const uint4 rows = records.Load4(RecordBase(a_number) + 4);
		uint hash = bucket * 0x9E3779B1u;
		hash = (hash ^ rows.x) * 0x85EBCA77u;
		hash = (hash ^ (hash >> 15) ^ rows.y) * 0xC2B2AE3Du;
		hash = (hash ^ (hash >> 13) ^ rows.z) * 0x27D4EB2Fu;
		hash = (hash ^ (hash >> 15) ^ rows.w) * 0x165667B1u;
		hash ^= hash >> 16;
		// A draw that finds no slot gets a list of its own, which only costs more groups.
		uint found = a_number;
		bool searching = true;
		[loop] for (uint probe = 0; probe < 64 && searching; ++probe)
		{
			uint previous;
			tables.InterlockedCompareExchange(kFoliageHash + ((hash + probe) & (kFoliageHashSlots - 1)) * 4, 0, a_number + 1, previous);
			if (previous == 0) {
				searching = false;
			} else {
				const uint other = previous - 1;
				const uint4 difference = records.Load4(RecordBase(other) + 4) ^ rows;
				if ((difference.x | difference.y | difference.z | difference.w | (records.Load(RecordBase(other) + kFoliageRecordBucket) ^ bucket)) == 0) {
					found = other;
					searching = false;
				}
			}
		}
		// Of the object's draws that share these posed vertices, the first the colour segment filled in poses them.
		uint poser = min(records.Load(RecordBase(a_number) + kFoliageRecordPoser), a_number);
		[loop] for (uint i = 0; i < kFoliageMaxLinks && poser < a_number && records.Load(RecordBase(poser) + kFoliageRecordBucket) == 0; ++i)++ poser;
		list = found | (poser << 16);
	}
	tables.Store4(ListBase(a_number), uint4(list, 0, 0, 0));
	tables.Store2(ListBase(a_number) + 16, uint2(0, 0));
}

struct ListedPixel
{
	uint list;   // kNoList for a pixel without one
	uint poser;  // the draw that poses its vertices
	bool bad;    // names no draw of this frame, or no vertex of its draw
	bool unlit;  // of a draw the colour segment did not record: drawn as before, or not at all
};

void NoteBadId(uint2 a_id, uint a_numbers, uint a_vertices)
{
	RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
	count.Store4(kCountFoliageBadIdWord * 4, uint4(a_id, a_numbers, a_vertices));
}

ListedPixel ReadPixel(uint2 a_pixel, uint a_numbers)
{
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	ByteAddressBuffer records = ResourceDescriptorHeap[RecordsIndex];
	Texture2D<uint2> ids = ResourceDescriptorHeap[IdsIndex];
	ListedPixel pixel;
	pixel.list = kNoList;
	pixel.poser = 0;
	pixel.bad = false;
	pixel.unlit = false;
	if (a_pixel.x >= Width || a_pixel.y >= Height)
		return pixel;
	const uint2 id = ids.Load(int3(a_pixel, 0));
	if ((id.x & kFoliageIdBit) == 0)
		return pixel;
	const uint number = FoliageNumberOf(id.x);
	if (number >= a_numbers) {
		NoteBadId(id, a_numbers, 0);
		pixel.bad = true;
		return pixel;
	}
	const uint vertices = records.Load(RecordBase(number) + kFoliageRecordVertices);
	if (max(id.x & 0xFFFFu, max(id.y >> 16, id.y & 0xFFFFu)) >= vertices) {
		NoteBadId(id, a_numbers, vertices);
		pixel.bad = true;
		return pixel;
	}
	const uint word = tables.Load(ListBase(number) + kFoliageListOf);
	if (word == kNoList) {
		pixel.unlit = true;
		return pixel;
	}
	pixel.list = word & 0xFFFFu;
	pixel.poser = word >> 16;
	return pixel;
}

// Each list's pixels, and the draws whose vertices they need. All lanes stay in the loop until the last is done: NVIDIA's Vulkan driver
// loses pixels when lanes leave it at different times.
[numthreads(8, 8, 1)] void Count(uint2 a_pixel : SV_DispatchThreadID) {
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
	const ListedPixel pixel = ReadPixel(a_pixel, DrawNumbers());
	uint scratch;
	const uint bad = WaveActiveCountBits(pixel.bad), unlit = WaveActiveCountBits(pixel.unlit);
	if (WaveIsFirstLane()) {
		if (bad != 0)
			count.InterlockedAdd(kCountFoliageBadIdsWord * 4, bad, scratch);
		if (unlit != 0)
			count.InterlockedAdd(kCountFoliageUnlitWord * 4, unlit, scratch);
	}
	if (pixel.list != kNoList && tables.Load(ListBase(pixel.poser) + kFoliageListSeen) == 0)
		tables.InterlockedOr(ListBase(pixel.poser) + kFoliageListSeen, 1, scratch);
	uint left = pixel.list;
	[loop] for (uint i = 0; i < kWaveLanes; ++i)
	{
		const uint list = WaveActiveMin(left);
		if (list == kNoList)
			break;
		const uint pixels = WaveActiveCountBits(left == list);
		if (WaveIsFirstLane())
			tables.InterlockedAdd(ListBase(list) + kFoliageListPixels, pixels, scratch);
		left = left == list ? kNoList : left;
	}
}

	// Each list's range of the pixel list, and the buckets' group counts.
	[numthreads(64, 1, 1)] void Ranges(uint a_number : SV_DispatchThreadID)
{
	if (a_number >= DrawNumbers())
		return;
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	ByteAddressBuffer records = ResourceDescriptorHeap[RecordsIndex];
	const uint4 list = tables.Load4(ListBase(a_number));  // its list, seen, pixels
	if ((list.y | list.z) == 0)
		return;
	const uint bucket = BucketBase(records.Load(RecordBase(a_number) + kFoliageRecordBucket) - 1);
	uint scratch;
	if (list.y != 0)
		tables.InterlockedAdd(bucket + kFoliageBucketPoseArgs + kFoliageDispatchCount, PoseGroups(records.Load(RecordBase(a_number) + kFoliageRecordVertices)), scratch);
	if (list.z != 0) {
		uint first;
		tables.InterlockedAdd(kFoliageTotals, list.z, first);
		tables.Store(ListBase(a_number) + kFoliageListFirst, first);
		tables.InterlockedAdd(bucket + kFoliageBucketLightArgs + kFoliageDispatchCount, LightGroups(list.z), scratch);
		RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
		count.InterlockedAdd(kCountFoliagePixelsWord * 4, list.z, scratch);
	}
}

void StoreDispatch(RWByteAddressBuffer a_tables, uint a_args, uint a_total)
{
	const uint groups = a_tables.Load(a_args + kFoliageDispatchCount);
	uint first = 0;
	if (groups != 0)
		a_tables.InterlockedAdd(a_total, groups, first);
	const bool one = groups <= kMaxGroupsPerAxis;
	a_tables.Store4(a_args, uint4(one ? groups : kMaxGroupsPerAxis, one ? min(groups, 1u) : (groups + kMaxGroupsPerAxis - 1) / kMaxGroupsPerAxis, min(groups, 1u), first));
}

[numthreads(64, 1, 1)] void Buckets(uint a_bucket : SV_DispatchThreadID) {
	if (a_bucket >= kFoliageBuckets)
		return;
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	StoreDispatch(tables, BucketBase(a_bucket) + kFoliageBucketPoseArgs, kFoliageTotals + 4);
	StoreDispatch(tables, BucketBase(a_bucket) + kFoliageBucketLightArgs, kFoliageTotals + 8);
}

	// The pose groups, and each list's first lighting group.
	[numthreads(64, 1, 1)] void Groups(uint a_number : SV_DispatchThreadID)
{
	if (a_number >= DrawNumbers())
		return;
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	ByteAddressBuffer records = ResourceDescriptorHeap[RecordsIndex];
	const uint4 list = tables.Load4(ListBase(a_number));
	if ((list.y | list.z) == 0)
		return;
	const uint bucket = BucketBase(records.Load(RecordBase(a_number) + kFoliageRecordBucket) - 1);
	uint at;
	if (list.z != 0) {
		tables.InterlockedAdd(bucket + kFoliageBucketLightCursor, LightGroups(list.z), at);
		tables.Store(ListBase(a_number) + kFoliageListGroup, tables.Load(bucket + kFoliageBucketLightArgs + kFoliageDispatchFirst) + at);
	}
	if (list.y != 0) {
		// 65,536 vertices at most.
		const uint groups = min(PoseGroups(records.Load(RecordBase(a_number) + kFoliageRecordVertices)), 1024u);
		tables.InterlockedAdd(bucket + kFoliageBucketPoseCursor, groups, at);
		at += tables.Load(bucket + kFoliageBucketPoseArgs + kFoliageDispatchFirst);
		[loop] for (uint i = 0; i < groups; ++i)
			tables.Store(kFoliagePoses + (at + i) * 4, a_number | (i << 16));
	}
}

[numthreads(8, 8, 1)] void Scatter(uint2 a_pixel : SV_DispatchThreadID) {
	RWByteAddressBuffer tables = ResourceDescriptorHeap[TablesIndex];
	RWByteAddressBuffer pixels = ResourceDescriptorHeap[PixelsIndex];
	const ListedPixel pixel = ReadPixel(a_pixel, DrawNumbers());
	uint index = 0;
	uint left = pixel.list;
	[loop] for (uint i = 0; i < kWaveLanes; ++i)
	{
		const uint list = WaveActiveMin(left);
		if (list == kNoList)
			break;
		const bool mine = left == list;
		const uint taken = WaveActiveCountBits(mine), before = WavePrefixCountBits(mine);
		uint first = 0;
		if (WaveIsFirstLane())
			tables.InterlockedAdd(ListBase(list) + kFoliageListCursor, taken, first);
		first = WaveReadLaneFirst(first);
		if (mine) {
			index = first + before;
			left = kNoList;
		}
	}
	if (pixel.list == kNoList)
		return;
	const uint3 range = tables.Load3(ListBase(pixel.list) + kFoliageListPixels);  // pixels, first pixel, first group
	pixels.Store((range.y + index) * 4, a_pixel.x | (a_pixel.y << 16));
	if ((index & 63u) == 0)
		tables.Store2(kFoliageLights + (range.z + index / 64) * 8, uint2(range.y + index, pixel.list | (min(range.x - index, 64u) << 16)));
}
