#pragma once

#include <cstdint>
#include <format>
#include <string_view>

namespace FrameGen
{
	enum class Method : uint8_t
	{
		kNone,
		kFSR,
		kDLSSG,
	};

	/** @brief For logs. */
	constexpr std::string_view Name(Method a_method)
	{
		switch (a_method) {
		case Method::kFSR:
			return "FSR-FG";
		case Method::kDLSSG:
			return "DLSS-G";
		default:
			return "off";
		}
	}

	/** @brief What the swap chain presents with. A change replaces the swap chain at a present boundary, and the frame revision that carries
	*  it waits until then (RenderGraph::Engine::Native::Presentation). */
	struct PresentationConfig
	{
		Method method = Method::kNone;
		bool hdr = false;
		// The vsync that a presentation layer is made with. False without a method: each present then brings its own.
		bool vsync = false;
		// Counts the writes, so a config that comes back to an earlier one is still a change.
		std::uint32_t request = 0;

		friend bool operator==(const PresentationConfig&, const PresentationConfig&) = default;
	};
}

template <>
struct std::formatter<FrameGen::PresentationConfig> : std::formatter<std::string_view>
{
	auto format(const FrameGen::PresentationConfig& a_value, std::format_context& a_context) const
	{
		return std::format_to(a_context.out(), "frame generation {}, {}, vsync {}, request {}", FrameGen::Name(a_value.method), a_value.hdr ? "HDR" : "SDR", a_value.vsync,
			a_value.request);
	}
};
