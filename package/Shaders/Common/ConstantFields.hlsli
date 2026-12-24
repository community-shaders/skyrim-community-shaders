// Constant buffers whose fields C++ and HLSL take from one list, so the two sides cannot name or order them differently.
//
// The list is a macro in a header of its own, which both sides include: M(type, name) for a value and A(type, name, count)
// for an array. Types are float, float2-4, uint, uint2-4 and RowMatrix (a float4x4 stored by rows, as C++ holds one).
//
//   #define MY_CONSTANTS(M, A) \
//   	M(float2, Size) \
//   	A(float4, Weights, 3)
//   struct MyConstants { MY_CONSTANTS(CONSTANT_FIELD, CONSTANT_FIELD_ARRAY) };
//
// C++ makes its struct with the same two macros and checks at compile time that every field lies where cbuffer packing puts
// it (src/RenderGraph/ConstantFields.h).
#ifndef CONSTANT_FIELDS_HLSLI
#define CONSTANT_FIELDS_HLSLI

typedef row_major float4x4 RowMatrix;

#define CONSTANT_FIELD(T, N) T N;
#define CONSTANT_FIELD_ARRAY(T, N, C) T N[C];

#endif  // CONSTANT_FIELDS_HLSLI
