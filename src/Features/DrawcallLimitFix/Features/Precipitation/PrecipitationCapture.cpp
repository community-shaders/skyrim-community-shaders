// The headers a precipitation run binds, read from what CS bound. Render thread.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"

#include "Utils/Logging.h"

#include <format>

namespace DCLF::Features::Precipitation
{
	namespace
	{
		using Kind = GpuTextures::ViewKind;

		/** @brief The inherent refusals, each logged once per reason. */
		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] precipitation: the rain and snow are not drawn");
			return log;
		}
	}

	const char* ResolveRunHeaders(Run& a_run, DrawConstants& a_constants)
	{
		for (std::size_t h = 0; h <= Water::kHeaderRegisters.size(); ++h) {
			const bool raindrop = h == Water::kHeaderRegisters.size();
			const std::uint32_t reg = raindrop ? kRaindropRegister : Water::kHeaderRegisters[h];
			const Kind kind = raindrop ? Kind::Texture2D : Water::kHeaderKinds[h];
			Family::Header header;
			GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
			ID3D11ShaderResourceView* view = nullptr;
			const auto result = Family::ResolveHeader(reg, kind, GpuTextures::Tag(GpuTextures::Source::FamilyHeader, static_cast<std::uint32_t>(h)), header, a_run.owners,
				&failure, &view);
			if (result == Family::HeaderResult::Buffer) {
				// A D3D11 buffer, as on Light Limit Fix's D3D11 path, cannot be imported, so nothing is drawn.
				Refusals().Report(std::format("t{} is a D3D11 buffer the graph cannot read", reg), "turn on its feature's ORG path");
				return "a header is a D3D11 buffer";
			}
			if (result != Family::HeaderResult::Ok) {
				Refusals().Report(std::format("t{} could not be imported", reg), GpuTextures::DescribeFailure(view, reg, failure));
				return "a header could not be imported";
			}
			std::uint32_t index = header.index;
			if (!header.publishedId.empty()) {
				const auto read = PrecipitationDraws::ReadPublished(header.publishedId, index);
				if (read != Family::InputResult::Graph) {
					Refusals().Report(std::format("t{} holds '{}'", reg, header.publishedId), Family::ReasonOf(read));
					return "a header holds a published resource its client cannot read";
				}
			}
			if (raindrop)
				a_constants.raindropNormals = index;
			else
				a_run.headerIndices[h] = index;
		}
		return nullptr;
	}

	void InstallSetup()
	{
		Family::AddSetup("precipitation", [] { return PrecipitationDraws::Setup(); });
	}
}
