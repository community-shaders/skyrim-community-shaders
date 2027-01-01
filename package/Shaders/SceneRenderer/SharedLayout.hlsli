#ifndef DCLF_SHARED_LAYOUT_HLSLI
#define DCLF_SHARED_LAYOUT_HLSLI

// The member types for a layout that C++ and the shaders declare once. A C++ header includes this file, then the layout inside a namespace. A
// shader loads such a struct with Load<T>. A default is for C++ only: a macro with dots takes it as its last arguments, and other members use
// SHARED_DEFAULT or SHARED_DEFAULTS.
// Every member must be aligned to its own size, up to 16 bytes, so that no compiler moves one.

#ifdef __cplusplus
#	define SHARED_UINT2(name, ...) std::array<std::uint32_t, 2> name __VA_OPT__(= { __VA_ARGS__ })
#	define SHARED_FLOAT2(name, ...) float name[2] __VA_OPT__(= { __VA_ARGS__ })
#	define SHARED_FLOAT3(name, ...) float name[3] __VA_OPT__(= { __VA_ARGS__ })
#	define SHARED_FLOAT4(name, ...) float name[4] __VA_OPT__(= { __VA_ARGS__ })
#	define SHARED_FLOAT4_ARRAY(name, count) float name[count][4]
#	define SHARED_MATRIX(name) float name[16]
#	define SHARED_BUFFER(name) RenderGraph::BufferRef name
#	define SHARED_ADDRESS(name, ...) std::uint64_t name __VA_OPT__(= __VA_ARGS__)
#	define SHARED_DESCRIPTOR(name, ...) DescriptorIndex name __VA_OPT__(= __VA_ARGS__)
#	define SHARED_DEFAULT(value) = value
#	define SHARED_DEFAULTS(...) = { __VA_ARGS__ }
// One word under a name per use.
#	define SHARED_ALIASES(a, b) \
		union                    \
		{                        \
			a;                   \
			b;                   \
		}
#	define SHARED_ALIASES3(a, b, c) \
		union                        \
		{                            \
			a;                       \
			b;                       \
			c;                       \
		}
#else
#	define SHARED_UINT2(name, ...) uint2 name
#	define SHARED_FLOAT2(name, ...) float2 name
#	define SHARED_FLOAT3(name, ...) float3 name
#	define SHARED_FLOAT4(name, ...) float4 name
#	define SHARED_FLOAT4_ARRAY(name, count) float4 name[count]
#	define SHARED_MATRIX(name) float4 name[4]
#	define SHARED_BUFFER(name) uint2 name
#	define SHARED_ADDRESS(name, ...) uint2 name
#	define SHARED_DESCRIPTOR(name, ...) uint name
#	define SHARED_DEFAULT(value)
#	define SHARED_DEFAULTS(...)
#	define SHARED_ALIASES(a, b) a
#	define SHARED_ALIASES3(a, b, c) a
#endif

#endif  // DCLF_SHARED_LAYOUT_HLSLI
