#pragma once

#include <cstddef>
#include <span>

/**
 * @brief The features' shared constants (FeatureData in SharedData.hlsli), packed. Render thread.
 * @param a_inWorld Whether the main world view renders.
 * @param a_newRender Makes every feature's block. Without it only the few that change within a render are made again.
 * @return Storage that the next call reuses.
 */
std::span<const std::byte> GetFeatureBufferData(bool a_inWorld, bool a_newRender);
