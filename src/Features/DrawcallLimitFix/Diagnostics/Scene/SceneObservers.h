#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"

#include <cstdint>
#include <string>

namespace DCLF::Diagnostics
{
#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline void InstallMirrorParity() {}
	inline std::string TakeMirrorParityLines() { return {}; }
#else
	void InstallMirrorParity();
	/** @brief Since the last call, newline-terminated, or empty. */
	std::string TakeMirrorParityLines();
#endif

	/** @brief The names of a_fields in a record of a_type. */
	inline std::string MirrorFieldNames(std::size_t a_type, std::uint32_t a_fields)
	{
		return a_type == 0 ? SceneMirror::Fields<SceneCapture::NodeRecord>(a_fields) :
		       a_type == 1 ? SceneMirror::Fields<SceneCapture::GeometryRecord>(a_fields) :
		       a_type == 2 ? SceneMirror::Fields<SceneCapture::PropertyRecord>(a_fields) :
		                     SceneMirror::Fields<SceneCapture::AlphaRecord>(a_fields);
	}
}
