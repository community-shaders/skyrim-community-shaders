// The pipeline builds' notes for the DCLF pass capture's dump.
#include "SceneRenderer/Observe/ReplayNotes.h"

#include "RenderGraph/Backend.h"
#include "Utils/Switches.h"

#include <mutex>
#include <unordered_map>

namespace DCLF::ReplayCapture
{
	namespace
	{
		std::mutex notesMutex;
		std::unordered_map<std::uint64_t, PipelineNote> pipelineNotes;  // by HandleKey
		std::unordered_map<std::string, std::string> stageLines;
		std::string optionsLine;
	}

	std::string Directory()
	{
		// Switches caches the value, so this is a map lookup.
		return ::Switches::Value("CS_DCLF_CAPTURE");
	}

	bool Enabled()
	{
		// The backend is chosen after the first callers ask, so only the directory is cached.
		return !Directory().empty() && ::RenderGraph::Backend::IsD3D12();
	}

	std::string StageKey(bool a_pixel, bool a_depth, bool a_pulled, bool a_family, std::uint32_t a_descriptor, std::uint8_t a_literals, std::uint32_t a_runtimeVertex,
		std::uint32_t a_runtimePixel, bool a_depthTex, bool a_lateDepth, bool a_depthAlpha, std::uint8_t a_pixelView)
	{
		const std::string key =
			fmt::format("{:d}{:d}{:d}{:d}{}{}{}{}.{:08X}", a_pixel, a_depth, a_pulled, a_family, a_depthTex ? "t" : "", a_lateDepth ? "l" : "", a_depthAlpha ? "a" : "",
				a_pixelView ? fmt::format("v{}", a_pixelView) : std::string(),
				a_descriptor);
		if (!a_literals)
			return key;
		// Only the words the stage takes, so equal stages share a key.
		return fmt::format("{}.{:d}.{:08X}.{:08X}", key, a_literals, (a_literals & 1) ? a_runtimeVertex : 0u, (a_literals & 2) ? a_runtimePixel : 0u);
	}

	void NotePipeline(rhi::PipelineHandle a_pipeline, PipelineNote a_note)
	{
		if (!Enabled() || !a_pipeline.valid())
			return;
		std::lock_guard lock(notesMutex);
		pipelineNotes[HandleKey(a_pipeline)] = std::move(a_note);
	}

	void NoteStageLine(const std::string& a_key, std::string a_line)
	{
		if (!Enabled())
			return;
		std::lock_guard lock(notesMutex);
		if (a_key.empty())
			optionsLine = std::move(a_line);
		else
			stageLines[a_key] = std::move(a_line);
	}

	NotedPipeline NotesOf(std::uint64_t a_key)
	{
		NotedPipeline noted;
		std::lock_guard lock(notesMutex);
		if (const auto found = pipelineNotes.find(a_key); found != pipelineNotes.end())
			noted.note = found->second;
		if (const auto found = stageLines.find(noted.note.vertexStage); !noted.note.vertexStage.empty() && found != stageLines.end())
			noted.vertexLine = found->second;
		if (const auto found = stageLines.find(noted.note.pixelStage); !noted.note.pixelStage.empty() && found != stageLines.end())
			noted.pixelLine = found->second;
		return noted;
	}

	std::string OptionsLine()
	{
		std::lock_guard lock(notesMutex);
		return optionsLine;
	}
}
