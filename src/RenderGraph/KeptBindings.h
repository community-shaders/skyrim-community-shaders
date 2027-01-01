#pragma once

#include <cstdint>
#include <memory>
#include <source_location>
#include <vector>

#include "Utils/Resolved.h"

struct ID3D11ShaderResourceView;

namespace RenderGraph
{
	/** @brief D3D11 views' descriptor bindings kept across frames, for a client whose views repeat. While the undeclared access check is on,
	*  every call resolves again, so the check sees each read. Render thread. */
	class KeptBindings
	{
	public:
		struct Kept
		{
			std::uint32_t index = 0;
			std::shared_ptr<const void> owner;
			std::shared_ptr<const void> view;
		};

		/** @brief The kept binding, else GpuTextures::ResolveBinding's, kept when it is ready. Valid until the next call. For a Texture2D
		 *  slot: a view of another kind reads zero. */
		Util::Resolved<const Kept*> Resolve(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where = std::source_location::current());

		void Clear() { entries.clear(); }

	private:
		struct Entry
		{
			Kept kept;  // holds the view, so its address names it while kept
			std::uint64_t lastFrame = 0;
		};

		std::vector<Entry> entries;
		std::uint64_t prunedFrame = 0;
	};
}
