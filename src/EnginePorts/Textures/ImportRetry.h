#pragma once

#include <cstdint>

#include "Utils/Resolved.h"

namespace DCLF
{
	/** @brief What can make the failed import of a game texture work later. */
	enum class ImportRetry : std::uint8_t
	{
		Never,
		Contents,  // its file, or another plugin's next write
		Room       // a descriptor that anything frees, or memory that another import lets go of
	};

	/**
	 * @brief What the askers of a texture whose import failed are told. Failed keeps an object out of the scene until the texture is there.
	 * Never means the import is given up: the object is drawn with the empty texture.
	 * @param a_fileTriedAgain TextureStreaming::TriesAgain. False for a broken file, and for what is not a streamed file.
	 */
	constexpr Util::Answer FailedImportAnswer(ImportRetry a_retry, bool a_fileTriedAgain)
	{
		return a_retry == ImportRetry::Room || (a_retry == ImportRetry::Contents && a_fileTriedAgain) ? Util::Answer::Failed : Util::Answer::Never;
	}
}
