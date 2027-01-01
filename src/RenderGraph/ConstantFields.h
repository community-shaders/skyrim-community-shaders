#pragma once

#include <ORGModuleServices/Passes/ConstantLayout.h>

#include <array>
#include <cstddef>
#include <cstdint>

/**
 * @brief The C++ side of constant buffers declared from one field list (package/Shaders/Common/ConstantFields.hlsli).
 *
 *     struct MyConstants { MY_CONSTANTS(CONSTANT_FIELD, CONSTANT_FIELD_ARRAY) };
 *     CS_ASSERT_CONSTANT_LAYOUT(MyConstants, MY_CONSTANTS);
 *
 * The assertion compares each field's C++ offset with HLSL's cbuffer packing, so a field that would cross a 16-byte row does not compile.
 * The checks are OMS's (constant_layout). This adds CS's vector types to them.
 */
namespace ConstantFields = org::services::constant_layout;

template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<float2> = 8;
template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<float3> = 12;
template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<float4> = 16;
template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<DirectX::XMINT2> = 8;
template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<DirectX::XMUINT2> = 8;
template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<DirectX::XMUINT4> = 16;
template <>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<float4x4> = 64;

using RowMatrix = float4x4;
// HLSL's names, for the structs that both languages include.
using int2 = DirectX::XMINT2;
using uint2 = DirectX::XMUINT2;
using uint4 = DirectX::XMUINT4;

#define CONSTANT_FIELD(T, N) T N;
#define CONSTANT_FIELD_ARRAY(T, N, C) std::array<T, C> N;

#define CONSTANT_FIELD_CHECK(T, N) ConstantFields::Of<T>(offsetof(Constants, N), 0),
#define CONSTANT_FIELD_ARRAY_CHECK(T, N, C) ConstantFields::Of<T>(offsetof(Constants, N), C),

#define CS_ASSERT_CONSTANT_LAYOUT(STRUCT, FIELDS)                                                                             \
	static_assert([]() consteval {                                                                                            \
		using Constants = STRUCT;                                                                                             \
		return ConstantFields::MatchCbuffer({ FIELDS(CONSTANT_FIELD_CHECK, CONSTANT_FIELD_ARRAY_CHECK) }, sizeof(Constants)); \
	}(),                                                                                                                      \
		#STRUCT " is not laid out as the cbuffer its field list makes in HLSL")
