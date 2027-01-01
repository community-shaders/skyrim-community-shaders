// Constant buffers whose fields C++ and HLSL take from one list of M(type, name) and A(type, name, count), as
//   struct MyConstants { MY_CONSTANTS(CONSTANT_FIELD, CONSTANT_FIELD_ARRAY) };
// src/RenderGraph/ConstantFields.h has the types and checks that every field lies where cbuffer packing puts it.
#ifndef CONSTANT_FIELDS_HLSLI
#define CONSTANT_FIELDS_HLSLI

typedef row_major float4x4 RowMatrix;

#define CONSTANT_FIELD(T, N) T N;
#define CONSTANT_FIELD_ARRAY(T, N, C) T N[C];

#endif  // CONSTANT_FIELDS_HLSLI
