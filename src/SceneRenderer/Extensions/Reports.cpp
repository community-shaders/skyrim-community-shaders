// The registered report lines' calls.

#include "SceneRenderer/Extensions/Reports.h"
#include "SceneRenderer/Extensions/Registry.h"

namespace SceneRenderer::Extensions
{
	void ReportLinesAt(Api::ReportPoint a_point, std::uint32_t a_frame)
	{
		for (const auto& lines : RegisteredReportLines())
			if (lines.point == a_point && lines.lines)
				lines.lines(a_frame);
	}

	void ReportTextAt(Api::ReportPoint a_point, std::string& a_text)
	{
		for (const auto& lines : RegisteredReportLines())
			if (lines.point == a_point && lines.text)
				lines.text(a_text);
	}
}
