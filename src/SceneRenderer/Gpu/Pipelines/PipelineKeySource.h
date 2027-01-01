#pragma once

#include "SceneRenderer/Gpu/KeyLists.h"

// The startup step's pipeline keys: the local manifest of keys that sessions built, and a shipped copy.
//
// A line is <tag>\t<words>, in decimal. The pipeline lane decodes the words (DrawPipelines::Impl), and lines that don't parse are skipped.
// The first line names the version the file was written for: PipelineKeyLayout() for a manifest, plus the shader sources and the driver for
// the unbuildable list. A file of another version is ignored and written anew.

namespace SceneRenderer
{
	using PipelineWords = org::services::KeyWords;
	using PipelineManifestLines = org::services::KeyLines;

	// The tags. A main key's is "lighting" or its program family's key name, after the deferred prefix for a deferred range's.
	inline constexpr std::string_view kShadowPipelineTag = "shadow";
	inline constexpr std::string_view kForwardPipelineTag = "forward";
	inline constexpr std::string_view kRefractionPipelineTag = "refraction";
	inline constexpr std::string_view kDrawFamilyPipelineTagPrefix = "draw-family-";
	inline constexpr std::string_view kDeferredPipelineTagPrefix = "deferred-";

	/** @brief Lighting or a program family, also one of a deferred range. */
	inline bool IsMainPipelineTag(std::string_view a_tag)
	{
		return a_tag != kShadowPipelineTag && a_tag != kForwardPipelineTag && a_tag != kRefractionPipelineTag && !a_tag.starts_with(kDrawFamilyPipelineTagPrefix);
	}

	// The key (VS, PS, raster, pass, layout low and high, runtime VS and PS), the main targets (count, 8 formats, depth) and the winding.
	inline constexpr std::size_t kMainManifestKeyWords = 8;
	inline constexpr std::size_t kMainManifestIdentityWords = kMainManifestKeyWords + 10 + 1;
	// The key without its view state (technique, raster, layout low and high), the shadow map format and the rasterizer state (6).
	inline constexpr std::size_t kShadowManifestIdentityWords = 4 + 1 + 6;
	// The key (VS, PS, flags, runtime VS and PS), its view's targets (colour, depth, colour 2) and the winding.
	inline constexpr std::size_t kForwardManifestIdentityWords = 5 + 3 + 1;

	/** @brief A hash of what the words of every line mean, so a file written with other meanings is not read. */
	std::uint64_t PipelineKeyLayout();

	/** @brief Data/ShaderCacheORG/v3/dclf-pipelines-<backend>.txt. Any thread. Holds the keys whose last build succeeded. */
	org::services::KeyList& PipelineManifest();
	/** @brief The keys whose startup build failed, so they are not tried at each start. Other shader sources or another driver try them again. */
	org::services::KeyList& UnbuildablePipelines();

	/**
	 * @brief Any thread. The startup step's lines: the local manifest's, then those of the shipped one
	 * (Data/ShaderCacheORG/pack/dclf-pipelines-<backend>.txt, read-only) that are not listed as unbuildable. a_sources tells the log how many each gave.
	 */
	PipelineManifestLines StartupPipelineLines(std::string& a_sources);
}
