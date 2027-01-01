// Which of an epoch's recordings a frame submits, against the order they are made in: for each subset of absent hosted epochs, the epoch's own
// variants (RequestRecordings, Assemble.cpp).

#include "SceneRenderer/Render/Revision/RecordingIndex.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main()
{
	for (std::uint32_t hosted = 0; hosted < 256; ++hosted) {
		std::vector<std::uint32_t> epochs;
		for (std::uint32_t e = 0; e < 32; ++e)
			if ((hosted >> e) & 1u)
				epochs.push_back(e);
		for (std::size_t variants = 1; variants <= 3; ++variants) {
			std::size_t made = 0;
			for (std::uint32_t absent = 0; absent < (1u << epochs.size()); ++absent) {
				std::uint32_t drawn = 0;
				for (std::size_t d = 0; d < epochs.size(); ++d)
					if (!((absent >> d) & 1u))
						drawn |= 1u << epochs[d];
				for (std::size_t variant = 0; variant < variants; ++variant, ++made) {
					// An epoch drawn elsewhere changes nothing.
					for (const std::uint32_t others : { 0u, ~hosted }) {
						if (SceneRenderer::Draws::RecordingIndex(hosted, variants, variant, drawn | others) != made) {
							std::printf("hosted %02X, drawn %02X, variant %zu of %zu: not recording %zu\n", hosted, drawn, variant, variants, made);
							return EXIT_FAILURE;
						}
					}
				}
			}
		}
	}
	std::printf("The recordings' index follows the order they are made in\n");
}
