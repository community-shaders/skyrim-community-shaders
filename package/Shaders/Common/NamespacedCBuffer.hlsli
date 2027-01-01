#ifndef __NAMESPACED_CBUFFER_DEPENDENCY_HLSL__
#define __NAMESPACED_CBUFFER_DEPENDENCY_HLSL__

// DXC puts the members of a cbuffer declared inside a namespace at global scope. So they are declared as NSCB(NS, name), with the namespace
// as a prefix, and NSCB_ALIAS / NSCB_ARRAY_ALIAS after the cbuffer give them their names in the namespace.
#define NSCB(ns, name) ns##_##name
#define NSCB_ALIAS(ns, type, name) static const type name = ns##_##name;
#define NSCB_ARRAY_ALIAS(ns, type, name, count) static const type name[count] = ns##_##name;

// CS's shared constant buffers (FrameBuffer b12, SharedData b5, FeatureData b6) are cbuffers as above. A shader that defines
// ORG_SHARED_CONSTANTS reads each as a ConstantBuffer from the descriptor heap instead, through its SHARED entry's handles
// (Common/OrgResources.hlsli). ORG_SHARED_BOOL is a uint there: DXC 1.9 emits invalid SPIR-V for a bool read from a ConstantBuffer<T>.
#if defined(CS_ORG_BINDLESS) && defined(ORG_SHARED_CONSTANTS)
// A D3D12 program build reads each block as a bound constant buffer in space 11, at the register of the push word holding its handle. Its
// values are free operands on NVIDIA, where a heap-indexed one's cost a register each.
#	if defined(ORG_BOUND_PUSH_TABLES)
#		define ORG_SHARED_HEAP_VIEW(view) ConstantBuffer<OrgSharedValues_##view> OrgSharedView_##view : register(ORG_SHARED_REGISTER_##view, space11);
#		define ORG_SHARED_REGISTER_FrameBuffer b0
#		define ORG_SHARED_REGISTER_SharedData b1
#		define ORG_SHARED_REGISTER_FeatureData b2
#	else
#		define ORG_SHARED_HEAP_VIEW(view) static ConstantBuffer<OrgSharedValues_##view> OrgSharedView_##view = ResourceDescriptorHeap[OrgHandle_##view];
#	endif
#	define ORG_SHARED_CBUFFER(cb, view, reg) struct OrgSharedValues_##view
#	define ORG_SHARED_PACKOFFSET(c)
#	define ORG_SHARED_BOOL uint
#	if defined(ORG_SHARED_FRAMEBUFFER_AT)
// FrameBuffer is the bytes an engine draw had bound at b12: ORG_SHARED_FRAMEBUFFER_AT names the shader's latched OrgEngineConstantsAt. DXC's
// SPIR-V reads a matrix of a templated raw load column by column, so there the aliases transpose it back.
float4 OrgSharedRawValue(float4 a_value) { return a_value; }
float4x4 OrgSharedRawValue(float4x4 a_value)
{
#		if defined(__spirv__)
	return transpose(a_value);
#		else
	return a_value;
#		endif
}
#		define ORG_SHARED_FIX_FrameBuffer(value) OrgSharedRawValue(value)
#		define ORG_SHARED_VIEW(view) ORG_SHARED_VIEW_##view
#		if defined(ORG_ENGINE_CONSTANT_VIEWS) && !defined(ORG_SHARED_FRAMEBUFFER_RAW)
// D3D12 reads the same bytes faster through their constant buffer view (Common/OrgEngineConstants.hlsli).
#			define ORG_SHARED_VIEW_FrameBuffer static ConstantBuffer<OrgSharedValues_FrameBuffer> OrgSharedView_FrameBuffer = ResourceDescriptorHeap[ORG_SHARED_FRAMEBUFFER_AT.FrameView];
#		else
#			define ORG_SHARED_VIEW_FrameBuffer                                                                                  \
				static ByteAddressBuffer OrgSharedRing_FrameBuffer = ResourceDescriptorHeap[ORG_SHARED_FRAMEBUFFER_AT.FrameSrv]; \
				static OrgSharedValues_FrameBuffer OrgSharedView_FrameBuffer = OrgSharedRing_FrameBuffer.Load<OrgSharedValues_FrameBuffer>(ORG_SHARED_FRAMEBUFFER_AT.FrameOffset);
#		endif
#		define ORG_SHARED_VIEW_SharedData ORG_SHARED_HEAP_VIEW(SharedData)
#		define ORG_SHARED_VIEW_FeatureData ORG_SHARED_HEAP_VIEW(FeatureData)
#	else
#		define ORG_SHARED_VIEW(view) ORG_SHARED_HEAP_VIEW(view)
#		define ORG_SHARED_FIX_FrameBuffer(value) value
#	endif
#	define ORG_SHARED_FIX_SharedData(value) value
#	define ORG_SHARED_FIX_FeatureData(value) value
#	define ORG_SHARED_ALIAS(view, ns, type, name) static const type name = ORG_SHARED_FIX_##view(OrgSharedView_##view.ns##_##name);
#	define ORG_SHARED_ARRAY_ALIAS(view, ns, type, name, count) static const type name[count] = OrgSharedView_##view.ns##_##name;
#else
#	define ORG_SHARED_CBUFFER(cb, view, reg) cbuffer cb : register(b##reg)
#	define ORG_SHARED_PACKOFFSET(c) : packoffset(c)
#	define ORG_SHARED_BOOL bool
#	define ORG_SHARED_VIEW(view)
#	define ORG_SHARED_ALIAS(view, ns, type, name) NSCB_ALIAS(ns, type, name)
#	define ORG_SHARED_ARRAY_ALIAS(view, ns, type, name, count) NSCB_ARRAY_ALIAS(ns, type, name, count)
#endif

#endif  // __NAMESPACED_CBUFFER_DEPENDENCY_HLSL__
