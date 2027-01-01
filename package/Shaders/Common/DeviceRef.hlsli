#ifndef __DEVICE_REF_DEPENDENCY_HLSL__
#define __DEVICE_REF_DEPENDENCY_HLSL__

// Loads and stores through a buffer view ref (BasicRHI's Device::GetBufferViewRef, rhi_shader_abi.h): x is the heap slot of the buffer's
// raw SRV, y a byte offset. The raw UAV is at slot x + 1, a null one for a buffer without UAV access. A load through a ref with x 0 is not
// safe: test it first (DeviceRefIsNull). The macros evaluate the ref more than once and ignore an alignment argument.

#define DeviceRef uint2

DeviceRef DeviceRefAdd(DeviceRef a_ref, uint a_bytes) { return DeviceRef(a_ref.x, a_ref.y + a_bytes); }
bool DeviceRefIsNull(DeviceRef a_ref) { return a_ref.x == 0; }

// The ref of device address a_va in the buffer at a_base, whose address is a_baseVA. Addresses are two words, low first. A buffer is under
// 4 GiB, so the low words' difference is the offset.
DeviceRef DeviceRefFromVA(DeviceRef a_base, uint2 a_baseVA, uint2 a_va)
{
	return all(a_va == 0) ? DeviceRef(0, 0) : DeviceRef(a_base.x, a_base.y + (a_va.x - a_baseVA.x));
}

// D3D12 drivers compile a non-uniform buffer into a loop around every load. DCLF's refs are uniform within a draw, so its D3D12 builds define
// DEVICE_REF_ASSUME_UNIFORM.
ByteAddressBuffer DeviceRefBuffer(DeviceRef a_ref)
{
#if defined(DEVICE_REF_ASSUME_UNIFORM)
	return ResourceDescriptorHeap[a_ref.x];
#else
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_ref.x)];
#endif
}

// For a ref the whole draw or pass shares (pushed, or read from such a ref).
ByteAddressBuffer DeviceRefUniformBuffer(DeviceRef a_ref)
{
	return ResourceDescriptorHeap[a_ref.x];
}

RWByteAddressBuffer DeviceRefRWBuffer(DeviceRef a_ref)
{
	return ResourceDescriptorHeap[NonUniformResourceIndex(a_ref.x + 1)];
}

// For a ref every active lane shares. A pixel stage stores through it: AMD's GCN Vulkan driver's loop over the lanes' descriptors never ends
// when its first lane is a helper lane that the driver's test misses.
RWByteAddressBuffer DeviceRefUniformRWBuffer(DeviceRef a_ref)
{
	return ResourceDescriptorHeap[WaveReadLaneFirst(a_ref.x) + 1];
}

#define DeviceLoad(T, a_ref, ...) DeviceRefBuffer(a_ref).Load<T>((a_ref).y)
#define DeviceStore(T, a_ref, a_value, ...) DeviceRefRWBuffer(a_ref).Store<T>((a_ref).y, a_value)
#define DeviceLoadUniform(T, a_ref) DeviceRefUniformBuffer(a_ref).Load<T>((a_ref).y)
// The offsets may differ between lanes.
#define DeviceStoreUniform(T, a_ref, a_value) DeviceRefUniformRWBuffer(a_ref).Store<T>((a_ref).y, a_value)

#endif  // __DEVICE_REF_DEPENDENCY_HLSL__
