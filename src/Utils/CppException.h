#pragma once

// What a C++ exception says, read from its Windows exception record: an unhandled one reaches a filter only as code 0xE06D7363 and
// an address. For exceptions of Microsoft's C++ ABI (cl, clang-cl) in 64-bit code, whichever module threw them.

#include <Windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>

namespace Util::CppException
{
	inline constexpr DWORD kCode = 0xE06D7363;

	namespace Detail
	{
		// The tables the compiler writes for a throw (ehdata.h). Every reference in them is an offset from the throwing module's base.
		struct ThrowInfo
		{
			std::uint32_t attributes;
			std::int32_t destructor;
			std::int32_t forwardCompatible;
			std::int32_t types;  // a CatchableTypes
		};
		struct CatchableTypes
		{
			std::int32_t count;
			std::int32_t types[1];  // CatchableType each, the thrown type first
		};
		struct CatchableType
		{
			std::uint32_t properties;
			std::int32_t descriptor;  // a TypeDescriptor
			std::int32_t memberOffset;
			std::int32_t vbtableOffset;  // negative: not a virtual base
			std::int32_t vbtableEntry;
			std::int32_t size;
			std::int32_t copy;
		};
		struct TypeDescriptor
		{
			const void* vtable;
			void* spare;
			char name[1];  // decorated
		};
	}

	struct Text
	{
		char type[160] = "";   // the thrown type's decorated name, or empty when the record doesn't say
		char what[1024] = "";  // std::exception::what(), or empty for a type that is none
	};

	/**
	 * @brief Reads what a_record's exception says into a_out. False when it is no C++ exception. It reads the exception object and
	 * calls its what(), so a caller whose process may be broken guards it. Nothing here has a destructor.
	 */
	inline bool Describe(const EXCEPTION_RECORD& a_record, Text& a_out)
	{
		using namespace Detail;
		if (a_record.ExceptionCode != kCode || a_record.NumberParameters < 4)
			return false;
		const auto* object = reinterpret_cast<const std::byte*>(a_record.ExceptionInformation[1]);
		const auto* info = reinterpret_cast<const ThrowInfo*>(a_record.ExceptionInformation[2]);
		const auto base = a_record.ExceptionInformation[3];
		// A "throw;" that found no exception to throw again has neither.
		if (!object || !info || !base)
			return true;
		const auto* types = reinterpret_cast<const CatchableTypes*>(base + info->types);
		for (std::int32_t i = 0; i < types->count; ++i) {
			const auto* type = reinterpret_cast<const CatchableType*>(base + types->types[i]);
			const char* name = reinterpret_cast<const TypeDescriptor*>(base + type->descriptor)->name;
			if (i == 0)
				std::snprintf(a_out.type, sizeof(a_out.type), "%s", name);
			if (std::strcmp(name, ".?AVexception@std@@") != 0)
				continue;
			const auto* thrown = object + type->memberOffset;
			if (type->vbtableOffset >= 0) {
				// The table's place counts from the whole object. memberOffset is the exception's place within the virtual base.
				const auto* table = object + type->vbtableOffset;
				thrown += type->vbtableOffset;
				thrown += *reinterpret_cast<const std::int32_t*>(*reinterpret_cast<const std::byte* const*>(table) + type->vbtableEntry);
			}
			const char* what = reinterpret_cast<const std::exception*>(thrown)->what();
			std::snprintf(a_out.what, sizeof(a_out.what), "%s", what ? what : "");
			break;
		}
		return true;
	}
}
