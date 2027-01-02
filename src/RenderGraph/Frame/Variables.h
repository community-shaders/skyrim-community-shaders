#pragma once

#include "EnginePorts/Targets/TargetRef.h"
#include "RenderGraph/Frame/PresentationConfig.h"

#include <ORGModuleServices/Variables.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

/**
* @brief The frame-wide variables: typed, named inputs of a frame revision, the rows of kTable. A write that changes a value wakes the
* revision lane and logs a line; writing the same value does nothing, so writers may write every frame. The frame reads the values
* of the revision it adopted last, never the newest written ones.
*
* Features include this header. Of ORG and OMS it includes only OMS's Variables.h, which needs no more than the standard library.
*/
namespace RenderGraph::Frame::Vars
{
	struct Extent2D
	{
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		friend bool operator==(const Extent2D&, const Extent2D&) = default;
	};

	struct Extent3D
	{
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::uint32_t depth = 0;
		friend bool operator==(const Extent3D&, const Extent3D&) = default;
	};

	/** @brief Same values as Upscaling::UpscaleMethod. */
	enum class Upscaler : std::uint32_t
	{
		None,
		TAA,
		FSR,
		DLSS,
		XeSS,
	};

	/** @brief kSHADOWMAPS (EngineShadowMap) or kSHADOWMAPS_ESRAM (ShadowCascades). */
	struct ShadowMapShape
	{
		Extent2D size{};
		std::uint32_t format = 0;  // DXGI_FORMAT
		std::uint32_t slices = 0;
		friend bool operator==(const ShadowMapShape&, const ShadowMapShape&) = default;
	};

	/** @brief kREFLECTIONS. */
	struct CubemapShape
	{
		std::uint32_t size = 0;  // the edge of a face
		friend bool operator==(const CubemapShape&, const CubemapShape&) = default;
	};

	/** @brief What the render size is derived from, besides the display's. */
	struct UpscalerOptions
	{
		Upscaler method = Upscaler::None;
		std::uint32_t qualityMode = 0;
		friend bool operator==(const UpscalerOptions&, const UpscalerOptions&) = default;
	};

	/** @brief The loops the engine's ImageSpace effects run, and the water's textures. ImageSpace.cpp (RaiseShape) writes it at events. */
	struct ImageSpaceShape
	{
		std::uint32_t luminanceLevels = 0;   // the HDR effect's chain, from kHDR_DOWNSAMPLE0's size and two engine flags
		std::uint32_t displacementSize = 0;  // kWATER_DISPLACEMENT's width, 0 before the engine made it
		std::uint32_t effects = 0;           // those the engine has made, 0 before its ImageSpace manager exists
		std::uint32_t states = 0;            // the engine blend states made, of those the steps use
		bool taaWater = false;               // bTAAWater, or the console's ttaaw
		bool ldrSlots = false;               // the blurs draw after the tonemap (only a console command changes it)
		bool sao = false;                    // Screen Space GI's Vanilla SSAO, or the INI's setting without the feature
		bool saoHalf = false;                // the raw AO and its blur are half size (an INI setting, or the console's ConfigureSAO downscaled)
		friend bool operator==(const ImageSpaceShape&, const ImageSpaceShape&) = default;
	};

	/** @brief A frame-wide variable, as declarations, readers and writers name it. */
	template <class T>
	using Var = org::services::Variable<T>;

	namespace Detail
	{
		/** @brief Every variable starts at T{}. */
		template <class T>
		struct Row
		{
			using Type = T;
			std::string_view name;
			bool sizes = true;     // false: no texture or buffer may be sized by it
			bool derived = false;  // computed from earlier rows when a revision takes the values (Detail::Derive)
		};
	}

	/** @brief A variable's index is its row. */
	inline constexpr std::tuple kTable{
		Detail::Row<Extent2D>{ "DisplaySize" },
		Detail::Row<UpscalerOptions>{ "UpscalerOptions" },
		// These two follow from the rows above in the same revision, so a revision never mixes one upscaler setting's render size with
		// another's method.
		Detail::Row<Upscaler>{ "UpscaleMethod", true, true },
		Detail::Row<Extent2D>{ "RenderSize", true, true },
		Detail::Row<bool>{ "HdrEnabled" },
		Detail::Row<ShadowMapShape>{ "EngineShadowMap" },
		Detail::Row<ShadowMapShape>{ "ShadowCascades" },
		Detail::Row<CubemapShape>{ "ReflectionCubemap" },
		Detail::Row<ImageSpaceShape>{ "EngineImageSpace" },
		Detail::Row<FrameGen::PresentationConfig>{ "PresentationConfig" },
		Detail::Row<bool>{ "Interior" },
		Detail::Row<bool>{ "InteriorSunWindows" },
		Detail::Row<bool>{ "InteriorSunOpenings" },
		Detail::Row<bool>{ "InteriorSunOpeningsWork" },
		// A reload changes pipelines only.
		Detail::Row<std::uint64_t>{ "ShaderGeneration", false },
		// Every engine target's shape at the display size, and below it the same with the world's targets at the render size.
		Detail::Row<::RenderGraph::Engine::Targets::ShapeTable>{ "EngineTargetRecordedShapes" },
		Detail::Row<::RenderGraph::Engine::Targets::ShapeTable>{ "EngineTargetShapes", true, true },
		Detail::Row<Extent3D>{ "VolumetricLightingSize" },
		Detail::Row<std::uint32_t>{ "MemoryDemands" },
	};

	inline constexpr std::size_t kTableSize = std::tuple_size_v<std::remove_cvref_t<decltype(kTable)>>;

	namespace Detail
	{
		template <std::size_t I>
		using RowType = typename std::remove_cvref_t<decltype(std::get<I>(kTable))>::Type;

		/** @brief Does not compile for a name with no row or a row of another type. */
		template <class T, std::size_t... I>
		consteval Var<T> TableVar(std::string_view a_name, std::index_sequence<I...>)
		{
			Var<T> found;
			((std::is_same_v<T, RowType<I>> && std::get<I>(kTable).name == a_name ? void(found.index = static_cast<std::uint32_t>(I)) : void()), ...);
			if (found.index == org::services::kNoVariable)
				throw "no row of kTable has this name and type";
			return found;
		}

		template <class T>
		consteval Var<T> TableVar(std::string_view a_name)
		{
			return TableVar<T>(a_name, std::make_index_sequence<kTableSize>{});
		}
	}

	/** @brief The swap chain's back buffer and the engine's full-size targets. */
	constexpr Var<Extent2D> DisplaySize() { return Detail::TableVar<Extent2D>("DisplaySize"); }
	/** @brief The size the world renders at before upscaling. Derived. */
	constexpr Var<Extent2D> RenderSize() { return Detail::TableVar<Extent2D>("RenderSize"); }

	/** @brief The size of the world's screen targets; only those after the upscale are display-sized. */
	template <class Values>
	Extent2D WorldSize(const Values& a_values)
	{
		return a_values.Get(RenderSize());
	}

	/** @brief Derived. */
	constexpr Var<Upscaler> UpscaleMethod() { return Detail::TableVar<Upscaler>("UpscaleMethod"); }
	/** @brief Whether the frame is rendered for an HDR display. */
	constexpr Var<bool> HdrEnabled() { return Detail::TableVar<bool>("HdrEnabled"); }
	constexpr Var<ShadowMapShape> EngineShadowMap() { return Detail::TableVar<ShadowMapShape>("EngineShadowMap"); }
	/** @brief kSHADOWMAPS_ESRAM, which Volumetric Shadows reads. */
	constexpr Var<ShadowMapShape> ShadowCascades() { return Detail::TableVar<ShadowMapShape>("ShadowCascades"); }
	constexpr Var<CubemapShape> ReflectionCubemap() { return Detail::TableVar<CubemapShape>("ReflectionCubemap"); }
	/** @brief Named ...Var, since the struct has the plain name. Upscaling writes it from its settings. */
	constexpr Var<UpscalerOptions> UpscalerOptionsVar() { return Detail::TableVar<UpscalerOptions>("UpscalerOptions"); }
	constexpr Var<ImageSpaceShape> EngineImageSpace() { return Detail::TableVar<ImageSpaceShape>("EngineImageSpace"); }
	/** @brief A revision that changes it is adopted only once the swap chain has it (Native::Presentation). */
	constexpr Var<FrameGen::PresentationConfig> PresentationConfig() { return Detail::TableVar<FrameGen::PresentationConfig>("PresentationConfig"); }
	/** @brief The frame driver's engine sampler writes it at each Begin. */
	constexpr Var<bool> Interior() { return Detail::TableVar<bool>("Interior"); }
	/** @brief Whether the sun enters the interior only by mapped window panes and detected openings: the window entry maps exist only then. */
	constexpr Var<bool> InteriorSunWindows() { return Detail::TableVar<bool>("InteriorSunWindows"); }
	/** @brief Whether the cell detects openings: Interior Sun keeps those it found only then. */
	constexpr Var<bool> InteriorSunOpenings() { return Detail::TableVar<bool>("InteriorSunOpenings"); }
	/** @brief Whether an opening detection is due: its work memory exists only then. */
	constexpr Var<bool> InteriorSunOpeningsWork() { return Detail::TableVar<bool>("InteriorSunOpeningsWork"); }
	/** @brief The pipeline generation of a shader reload. Its revision is adopted once every graph is built with it (PipelineVersions.h). */
	constexpr Var<std::uint64_t> ShaderGeneration() { return Detail::TableVar<std::uint64_t>("ShaderGeneration"); }
	/** @brief Written at each target set. A change makes the changed targets' next versions. */
	constexpr Var<::RenderGraph::Engine::Targets::ShapeTable> EngineTargetRecordedShapes() { return Detail::TableVar<::RenderGraph::Engine::Targets::ShapeTable>("EngineTargetRecordedShapes"); }
	/** @brief Derived. */
	constexpr Var<::RenderGraph::Engine::Targets::ShapeTable> EngineTargetShapes() { return Detail::TableVar<::RenderGraph::Engine::Targets::ShapeTable>("EngineTargetShapes"); }
	/**
	* @brief The volume size in the engine's VL descriptor (+0x30 to +0x38), sampled at each Begin. It is set after CS's setup, and later
	* only by a quality change (the console, or CS's feature).
	*/
	constexpr Var<Extent3D> VolumetricLightingSize() { return Detail::TableVar<Extent3D>("VolumetricLightingSize"); }
	/** @brief A bit for each use whose on-demand memory exists. Only Frame/MemoryDemand.h writes and reads it. */
	constexpr Var<std::uint32_t> MemoryDemands() { return Detail::TableVar<std::uint32_t>("MemoryDemands"); }

	/** @brief TAA and none render at the display size. */
	constexpr bool UpscalesFromRenderSize(Upscaler a_method)
	{
		return a_method == Upscaler::FSR || a_method == Upscaler::DLSS || a_method == Upscaler::XeSS;
	}

	/** @brief The display size over the render size for Upscaling's qualityMode setting. */
	constexpr float UpscaleRatio(std::uint32_t a_qualityMode)
	{
		constexpr float kRatios[] = { 1.0f, 1.5f, 1.7f, 2.0f, 3.0f };  // native, quality, balanced, performance, ultra performance
		return a_qualityMode < std::size(kRatios) ? kRatios[a_qualityMode] : 1.5f;
	}

	/** @brief Rounded down. */
	constexpr Extent2D RenderSizeFor(const Extent2D& a_display, const UpscalerOptions& a_options)
	{
		if (!UpscalesFromRenderSize(a_options.method))
			return a_display;
		const float scale = 1.0f / UpscaleRatio(a_options.qualityMode);
		return { static_cast<std::uint32_t>(static_cast<float>(a_display.width) * scale), static_cast<std::uint32_t>(static_cast<float>(a_display.height) * scale) };
	}

	/**
	* @brief The set that holds the rows of kTable, the settings (CS::SettingRegistry) and what features observe (Observed). Made with its
	* rows on first use, so a feature's constructor may already bind a setting. Any thread; only the revision lane takes snapshots of it.
	*/
	org::services::VariableSet& Store();

	namespace Detail
	{
		/** @brief The value of each derived row, from a snapshot or the set. One derived row per type. */
		template <class Values>
		Upscaler Derive(Var<Upscaler>, const Values& a_values)
		{
			return a_values.Get(UpscalerOptionsVar()).method;
		}

		template <class Values>
		Extent2D Derive(Var<Extent2D>, const Values& a_values)
		{
			return RenderSizeFor(a_values.Get(DisplaySize()), a_values.Get(UpscalerOptionsVar()));
		}

		template <class Values>
		::RenderGraph::Engine::Targets::ShapeTable Derive(Var<::RenderGraph::Engine::Targets::ShapeTable>, const Values& a_values)
		{
			const auto display = a_values.Get(DisplaySize());
			const auto render = RenderSizeFor(display, a_values.Get(UpscalerOptionsVar()));
			return ::RenderGraph::Engine::Targets::WorldShapes(a_values.Get(EngineTargetRecordedShapes()), { display.width, display.height }, { render.width, render.height });
		}

		inline constexpr auto kDerivedRows = std::apply([](const auto&... a_rows) { return std::array{ a_rows.derived... }; }, kTable);

		/** @brief Counts and logs a write that changed a variable. Any thread. */
		void NoteWrite(std::uint32_t a_index, std::string_view a_change, std::string_view a_writer);

		/** @brief Null before the first adoption. Render thread. */
		const org::services::VariableSnapshot* AdoptedValues();

		/** @brief a_listener takes null for the values before the first adoption. */
		void AddListener(std::uint32_t a_row, std::function<void(const org::services::VariableSnapshot*, const org::services::VariableSnapshot&)> a_listener);
	}

	/** @brief Any thread. Returns whether the value changed. */
	template <class T>
	bool Set(Var<T> a_variable, const T& a_value, std::string_view a_writer)
	{
		const T old = Store().Get(a_variable);
		if (!Store().Set(a_variable, a_value))
			return false;
		Detail::NoteWrite(a_variable.index, std::format("{} -> {}", old, a_value), a_writer);
		return true;
	}

	/** @brief Any thread. The newest written value, for writers that change one field. */
	template <class T>
	T Written(Var<T> a_variable)
	{
		// The set holds the last revision's value of a derived row, so derive it from the newest writes.
		if constexpr (requires { Detail::Derive(a_variable, Store()); })
			if (a_variable.index < kTableSize && Detail::kDerivedRows[a_variable.index])
				return Detail::Derive(a_variable, Store());
		return Store().Get(a_variable);
	}

	/** @brief Render thread. The last adopted value, or T{}. Copy it to keep it past the frame. */
	template <class T>
	const T& Adopted(Var<T> a_variable)
	{
		static const T s_initial{};
		const auto* adopted = Detail::AdoptedValues();
		return adopted ? adopted->Get(a_variable) : s_initial;
	}

	/**
	* @brief Any thread. a_listener runs inside the adoption point of every revision that changes the variable, a row of kTable, in the order
	* added, once the variables and the settings are the frame's and before its versions are. For work outside the frame use
	* Revision::RegisterInputProducer.
	*/
	template <class T>
	void OnAdopted(Var<T> a_variable, std::function<void(const T& a_before, const T& a_now)> a_listener)
	{
		Detail::AddListener(a_variable.index, [a_variable, listener = std::move(a_listener)](const org::services::VariableSnapshot* a_before,
												  const org::services::VariableSnapshot& a_now) {
			const T before = a_before ? a_before->Get(a_variable) : T{};
			const T& now = a_now.Get(a_variable);
			if (!(before == now))
				listener(before, now);
		});
	}

	/** @brief The values' text in the log. */
	inline std::string Describe(const Extent2D& a_value) { return std::format("{}x{}", a_value.width, a_value.height); }
	inline std::string Describe(const Extent3D& a_value) { return std::format("{}x{}x{}", a_value.width, a_value.height, a_value.depth); }
	inline std::string Describe(const CubemapShape& a_value) { return std::format("{}", a_value.size); }

	inline std::string Describe(const Upscaler& a_value)
	{
		constexpr const char* kNames[] = { "None", "TAA", "FSR", "DLSS", "XeSS" };
		const auto index = static_cast<std::uint32_t>(a_value);
		return index < std::size(kNames) ? kNames[index] : "unknown";
	}

	inline std::string Describe(const ShadowMapShape& a_value)
	{
		return std::format("{} format {} slices {}", Describe(a_value.size), a_value.format, a_value.slices);
	}

	inline std::string Describe(const UpscalerOptions& a_value)
	{
		return std::format("{} quality {}", Describe(a_value.method), a_value.qualityMode);
	}

	inline std::string Describe(const ImageSpaceShape& a_value)
	{
		return std::format("luminance {} displacement {} effects {} states {}{}{}{}{}", a_value.luminanceLevels,
			a_value.displacementSize, a_value.effects, a_value.states,
			a_value.taaWater ? " TAA water" : "", a_value.ldrSlots ? " blurs after the tonemap" : "", a_value.sao ? " SAO on" : "", a_value.saoHalf ? " SAO at half size" : "");
	}

	inline std::string Describe(const ::RenderGraph::Engine::Targets::ShapeTable& a_value)
	{
		const auto known = [](const auto& a_shapes) { return std::ranges::count_if(a_shapes, [](const auto& a_shape) { return a_shape.width != 0; }); };
		const auto& main = a_value.colours[1];  // RE::RENDER_TARGET::kMAIN
		return std::format("{} targets, kMAIN {}x{}", known(a_value.colours) + known(a_value.depths) + known(a_value.cubes) + known(a_value.volumes), main.width,
			main.height);
	}

	/** @brief The types that std::format writes with Describe. */
	template <class T>
	concept Described = std::is_same_v<T, Extent2D> || std::is_same_v<T, Extent3D> || std::is_same_v<T, CubemapShape> ||
	                    std::is_same_v<T, Upscaler> || std::is_same_v<T, ShadowMapShape> || std::is_same_v<T, UpscalerOptions> ||
	                    std::is_same_v<T, ImageSpaceShape> || std::is_same_v<T, ::RenderGraph::Engine::Targets::ShapeTable>;
}

template <RenderGraph::Frame::Vars::Described T>
struct std::formatter<T, char> : std::formatter<std::string_view, char>
{
	auto format(const T& a_value, std::format_context& a_context) const
	{
		return std::formatter<std::string_view, char>::format(RenderGraph::Frame::Vars::Describe(a_value), a_context);
	}
};
