#pragma once

// A feature's GPU settings block, filled from its CPU settings through a field map. A CS::Setting field is read at its adopted value, so
// the constants follow the same revision as the frame's shape. A plain field does not shape the frame and is read as it is.
// No ORG or feature includes here. Feature headers may include this file.

#include "Utils/Setting.h"

#include <cstddef>
#include <type_traits>

namespace CS
{
	/** @brief How a mapped field is converted on its way to the GPU block. */
	enum class GpuConvert
	{
		Copy,           // the value as it is
		SRGBToWorking,  // a colour: the block's colour hook converts its RGB from sRGB to the working space
	};

	namespace Detail
	{
		/** @brief A setting's adopted value, or a plain field's value. */
		template <class T>
		decltype(auto) GpuSource(const T& a_value)
		{
			if constexpr (requires { a_value.Adopted(); })
				return a_value.Adopted();
			else
				return (a_value);
		}

		template <class Owner, class Member>
		constexpr std::size_t MemberBytes(Member Owner::*)
		{
			return sizeof(Member);
		}
	}

	/** @brief One entry of a GpuBlock map: the settings member a_Source goes to the GPU member a_Target. */
	template <auto a_Source, auto a_Target, GpuConvert a_Convert = GpuConvert::Copy>
	struct GpuField
	{
		static constexpr std::size_t kTargetBytes = Detail::MemberBytes(a_Target);
		static constexpr bool kColour = a_Convert == GpuConvert::SRGBToWorking;
	};

	/** @brief A colour entry: copied, then converted from sRGB to the working space by the block's colour hook. */
	template <auto a_Source, auto a_Target>
	using GpuColour = GpuField<a_Source, a_Target, GpuConvert::SRGBToWorking>;

	/**
	 * @brief The GPU block Gpu, built from a feature's settings by the map Fields (GpuField entries). Members not in the map keep their
	 * default. A colour hook converts the RGB at a float pointer in place (LinearLighting::SRGBToWorking). Fill it on the thread that owns
	 * rendering: revisions are adopted there, so every setting in the block is of one revision.
	 */
	template <class Gpu, class... Fields>
	struct GpuBlock
	{
		/** @brief The size of the mapped GPU fields together. Compared with sizeof(Gpu) less its padding, it shows a field without an entry. */
		static constexpr std::size_t kMappedBytes = (Fields::kTargetBytes + ...);

		template <class Settings, class ColourHook>
		static Gpu Fill(const Settings& a_settings, ColourHook&& a_colour)
		{
			Gpu block{};
			(Apply(Fields{}, a_settings, block, a_colour), ...);
			return block;
		}

		/** @brief For a map with no colour entries. */
		template <class Settings>
		static Gpu Fill(const Settings& a_settings)
		{
			static_assert(!(Fields::kColour || ...), "a map with colour entries needs a colour hook");
			return Fill(a_settings, [](float*) {});
		}

	private:
		template <auto a_Source, auto a_Target, GpuConvert a_Convert, class Settings, class ColourHook>
		static void Apply(GpuField<a_Source, a_Target, a_Convert>, const Settings& a_settings, Gpu& a_block, ColourHook& a_colour)
		{
			auto& target = a_block.*a_Target;
			using Target = std::remove_cvref_t<decltype(target)>;
			target = static_cast<Target>(Detail::GpuSource(a_settings.*a_Source));
			if constexpr (a_Convert == GpuConvert::SRGBToWorking)
				a_colour(&target.x);
		}
	};
}
