# Licenses and credits

Community Shaders is GPL-3.0 (see COPYING.txt) WITH the Modding Exception and GPL-3.0 Linking Exception (see EXCEPTIONS.md), except for the third-party code below. A LICENSE file or header applies only to the code it names, not to the whole directory or to later modifications.

## Third-party code

| Code                                                                                                                                  | Author                       | License    | Notice                                                                             |
| ------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------- | ---------- | ---------------------------------------------------------------------------------- |
| `Shaders/BloodSplatter.hlsl` (formatting changes only)                                                                                | Ilya Perapechka              | MIT        | [LICENSE-Perapechka-MIT.txt](LICENSE-Perapechka-MIT.txt)                           |
| Original code in `Shaders/{DistantTree,Effect,Lighting,Particle,RunGrass,Sky,Water}.hlsl` (modifications are GPL-3.0 with exceptions) | Ilya Perapechka              | MIT        | [LICENSE-Perapechka-MIT.txt](LICENSE-Perapechka-MIT.txt), SPDX header in each file |
| `Shaders/Common/Spherical Harmonics/SphericalHarmonics.hlsli`                                                                         | SebH                         | MIT        | [LICENSE-SebH-MIT.txt](LICENSE-SebH-MIT.txt)                                       |
| `Shaders/Common/FastMath.hlsli`                                                                                                       | Michal Drobot                | MIT        | Header in file                                                                     |
| `Shaders/Common/Color.hlsli` (color conversion section)                                                                               | Google LLC                   | Apache-2.0 | Header in file                                                                     |
| `Shaders/Common/Color.hlsli` (Luma Framework adaptation)                                                                              | Filippo Tarpini              | MIT        | Comment in file                                                                    |
| `Shaders/RTGI/CORTAO/`                                                                                                                | Fenris Creations             | MIT        | `LICENSE.md` in the folder                                                         |
| `Shaders/RTGI/RadianceCache.hlsli` (ported from AMD Capsaicin)                                                                        | Advanced Micro Devices, Inc. | MIT        | Header in file                                                                     |
| [tinybvh](https://github.com/jbikker/tinybvh), compiled into the plugin                                                               | Jacco Bikker                 | MIT        | [LICENSE-tinybvh-MIT.txt](LICENSE-tinybvh-MIT.txt)                                 |
| [meshoptimizer](https://github.com/zeux/meshoptimizer), compiled into the plugin                                                      | Arseny Kapoulkine            | MIT        | [LICENSE-meshoptimizer-MIT.txt](LICENSE-meshoptimizer-MIT.txt)                     |

## Inspired by

| Community Shaders code                           | Mod                                                                                         | Author |
| ------------------------------------------------ | ------------------------------------------------------------------------------------------- | ------ |
| `src/EngineFixes/SunOcclusionPollFix.cpp`        | [Hitch Hunter and Fixes - SKSE](https://www.nexusmods.com/skyrimspecialedition/mods/194231) | Zzyxzz |
| `src/EngineFixes/ShadowmapCascadeCullingFix.cpp` | [Shadow Fixes - SKSE](https://www.nexusmods.com/skyrimspecialedition/mods/195345)           | Zzyxzz |
