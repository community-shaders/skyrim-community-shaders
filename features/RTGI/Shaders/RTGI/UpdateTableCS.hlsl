StructuredBuffer<uint2> Changes : register(t0);  // Table index and its new entry: probe index + 1
RWBuffer<uint> ProbeTableRW : register(u0);

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	// The CPU pads the last group with copies of the last change
	ProbeTableRW[Changes[index].x] = Changes[index].y;
}
