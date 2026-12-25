StructuredBuffer<uint2> Changes : register(t0);  // Places in the ring, and the probe each now has, counted from 1
RWBuffer<uint> ProbeTableRW : register(u0);

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	// The last change fills up the last group
	ProbeTableRW[Changes[index].x] = Changes[index].y;
}
