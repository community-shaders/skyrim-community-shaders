#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

/**
 * @brief The C++ side of constant buffers declared from one field list (package/Shaders/Common/ConstantFields.hlsli).
 *
 *     struct MyConstants { MY_CONSTANTS(CONSTANT_FIELD, CONSTANT_FIELD_ARRAY) };
 *     CS_ASSERT_CONSTANT_LAYOUT(MyConstants, MY_CONSTANTS);
 *
 * The list gives both sides the same names, types and order. The assertion compares each field's C++ offset with the
 * offset HLSL's cbuffer packing gives it, so a field that would cross a 16-byte row does not compile.
 */
namespace ConstantFields
{
	/** @brief HLSL's size of a type a list may use. Other types do not compile. */
	template <class T>
	inline constexpr std::size_t kHlslBytes = 0;
	template <>
	inline constexpr std::size_t kHlslBytes<float> = 4;
	template <>
	inline constexpr std::size_t kHlslBytes<float2> = 8;
	template <>
	inline constexpr std::size_t kHlslBytes<float3> = 12;
	template <>
	inline constexpr std::size_t kHlslBytes<float4> = 16;
	template <>
	inline constexpr std::size_t kHlslBytes<std::uint32_t> = 4;
	template <>
	inline constexpr std::size_t kHlslBytes<float4x4> = 64;

	struct Field
	{
		std::size_t offset;
		std::size_t bytes;  // of one element
		std::size_t count;  // 0: not an array
	};

	template <class T>
	consteval Field Of(std::size_t a_offset, std::size_t a_count)
	{
		static_assert(kHlslBytes<T> != 0 && kHlslBytes<T> == sizeof(T), "a constant field's type has no HLSL counterpart of its size");
		return { a_offset, sizeof(T), a_count };
	}

	/** @brief Whether every field lies where cbuffer packing puts it, and the struct ends with the last field's row. */
	consteval bool MatchCbuffer(std::initializer_list<Field> a_fields, std::size_t a_structBytes)
	{
		std::size_t end = 0;
		for (const auto& field : a_fields) {
			// Arrays and matrices start on a row. Any other field moves to the next row when it would cross one.
			const bool rows = field.count != 0 || field.bytes > 16;
			if (rows || end % 16 + field.bytes > 16)
				end = (end + 15) / 16 * 16;
			if (field.offset != end)
				return false;
			// An array's elements each start on a row, so only whole-row elements lie as C++ packs them.
			if (field.count != 0 && field.bytes % 16 != 0)
				return false;
			end += field.bytes * (field.count != 0 ? field.count : 1);
		}
		return (end + 15) / 16 * 16 == a_structBytes;
	}
}

using RowMatrix = float4x4;

#define CONSTANT_FIELD(T, N) T N;
#define CONSTANT_FIELD_ARRAY(T, N, C) std::array<T, C> N;

#define CONSTANT_FIELD_CHECK(T, N) ConstantFields::Of<T>(offsetof(Constants, N), 0),
#define CONSTANT_FIELD_ARRAY_CHECK(T, N, C) ConstantFields::Of<T>(offsetof(Constants, N), C),

/** @brief A compile error unless STRUCT, made from the field list FIELDS, has the layout HLSL gives a cbuffer of that list. */
#define CS_ASSERT_CONSTANT_LAYOUT(STRUCT, FIELDS)                                                                             \
	static_assert([]() consteval {                                                                                            \
		using Constants = STRUCT;                                                                                             \
		return ConstantFields::MatchCbuffer({ FIELDS(CONSTANT_FIELD_CHECK, CONSTANT_FIELD_ARRAY_CHECK) }, sizeof(Constants)); \
	}(),                                                                                                                      \
		#STRUCT " is not laid out as the cbuffer its field list makes in HLSL")
