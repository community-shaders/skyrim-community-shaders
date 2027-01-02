# Licenses and credits

Community Shaders is GPL-3.0 (see COPYING.txt) WITH the Modding Exception and GPL-3.0 Linking Exception (see EXCEPTIONS.md), except for the third-party code below. A LICENSE file or header applies only to the code it names, not to the whole directory or to later modifications.

## Third-party code

| Code                                                                                                                                  | Author          | License    | Notice                                                                             |
| ------------------------------------------------------------------------------------------------------------------------------------- | --------------- | ---------- | ---------------------------------------------------------------------------------- |
| `Shaders/BloodSplatter.hlsl` (formatting changes only)                                                                                | Ilya Perapechka | MIT        | [LICENSE-Perapechka-MIT.txt](LICENSE-Perapechka-MIT.txt)                           |
| Original code in `Shaders/{DistantTree,Effect,Lighting,Particle,RunGrass,Sky,Water}.hlsl` (modifications are GPL-3.0 with exceptions) | Ilya Perapechka | MIT        | [LICENSE-Perapechka-MIT.txt](LICENSE-Perapechka-MIT.txt), SPDX header in each file |
| `Shaders/Common/Spherical Harmonics/SphericalHarmonics.hlsli`                                                                         | SebH            | MIT        | [LICENSE-SebH-MIT.txt](LICENSE-SebH-MIT.txt)                                       |
| `Shaders/Common/FastMath.hlsli`                                                                                                       | Michal Drobot   | MIT        | Header in file                                                                     |
| `Shaders/Common/Color.hlsli` (color conversion section)                                                                               | Google LLC      | Apache-2.0 | Header in file                                                                     |
| `Shaders/Common/Color.hlsli` (Luma Framework adaptation)                                                                              | Filippo Tarpini | MIT        | Comment in file                                                                    |
| `SKSE/Plugins/CommunityShaders/bin/RadeonDeveloperPanel/` (Radeon Developer Panel CLI, Radeon GPU Detective)                          | AMD             | MIT        | [LICENSE-RadeonDeveloperPanel-MIT.txt](LICENSE-RadeonDeveloperPanel-MIT.txt)       |
| Third-party code in the Radeon Developer Panel CLI                                                                                    | Various         | Various    | [NOTICES-RadeonDeveloperPanel.txt](NOTICES-RadeonDeveloperPanel.txt)               |
| Third-party code in Radeon GPU Detective (`rgd.exe`)                                                                                  | Various         | Various    | [NOTICES-RadeonGPUDetective.txt](NOTICES-RadeonGPUDetective.txt)                   |

## Vendor libraries

These files in `SKSE/Plugins/CommunityShaders/bin/` are the vendors' own builds, unchanged. The license texts are in the same folder. The build adds `sl.interposer`,
`sl.fsr`, `sl.fsr_g`, `sl.xess`, DXVK and the DirectX and shader compiler runtimes, which are not in the repository.

| File                                      | Version         | Source and license                                                | License text                                                  | SHA-256                                                            |
| ----------------------------------------- | --------------- | ----------------------------------------------------------------- | ------------------------------------------------------------- | ------------------------------------------------------------------ |
| `nvngx_dlss.dll`                          | 310.7.0         | NVIDIA DLSS SDK, NVIDIA RTX SDKs License                          | `nvngx_dlss.license.txt`                                      | `be6e434a94ca32499515eb62ca0e6c274526055d568d0426e4c652dcdfb6ee6e` |
| `nvngx_dlssg.dll`                         | 310.7.0         | NVIDIA DLSS SDK, NVIDIA RTX SDKs License                          | `nvngx_dlss.license.txt`                                      | `135eaf0733c1e37381a8c28abcf7a862404a54132b81787c04e35d09efc5e36f` |
| `sl.common.dll`                           | 2.12.0          | NVIDIA Streamline SDK, production build                           | `streamline.license.txt`                                      | `c57930ef5a8a3fe9be85efdf71a61d8107c1148e8a6aed456464547128f7f4ae` |
| `sl.dlss.dll`                             | 2.12.0          | NVIDIA Streamline SDK, production build                           | `streamline.license.txt`                                      | `a997022d2b93601e0eefc3ddb3067c36df386dd3163ae71e11095191fb14f8e4` |
| `sl.dlss_g.dll`                           | 2.12.0          | NVIDIA Streamline SDK, production build                           | `streamline.license.txt`                                      | `1fec3f8fdfc59d78c4445c276c1a0fb798bf251985f348597dc2b44d0c995e52` |
| `sl.pcl.dll`                              | 2.12.0          | NVIDIA Streamline SDK, production build                           | `streamline.license.txt`                                      | `699ab461e64e95189a7fe6a21c79ad237cf56b60ea748cb6c840cd5431ba91d1` |
| `sl.reflex.dll`                           | 2.12.0          | NVIDIA Streamline SDK, production build                           | `streamline.license.txt`                                      | `7e6e4ccc4b561bd449fb0da90709d9b96b08c3f6f4697362caaa359e72a58a67` |
| `NvLowLatencyVk.dll`                      | not in the file | NVIDIA Reflex SDK for Vulkan                                      | `reflex.license.txt`                                          | `2a77dc3e1c724b7eea5755be0ae7423752e79a2459fae72181a9f00e3507e5d6` |
| `amd_fidelityfx_framegeneration_dx12.dll` | 4.0.2.4555      | AMD FSR SDK 2.4.0 (GitHub tag v2.4.0), signed by AMD, AMD license | `fidelityfx.license.txt`, `fidelityfx.third-party-notice.txt` | `e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6` |
| `amd_fidelityfx_framegeneration_vk.dll`   | 4.0.2.4555      | AMD FSR SDK 2.4.0 (GitHub tag v2.4.0), signed by AMD, AMD license | `fidelityfx.license.txt`, `fidelityfx.third-party-notice.txt` | `d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4` |
| `amd_fidelityfx_loader_dx12.dll`          | 2.3.0.4555      | AMD FSR SDK 2.4.0 (GitHub tag v2.4.0), signed by AMD, AMD license | `fidelityfx.license.txt`, `fidelityfx.third-party-notice.txt` | `e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb` |
| `amd_fidelityfx_loader_vk.dll`            | 1.0.2.4555      | AMD FSR SDK 2.4.0 (GitHub tag v2.4.0), signed by AMD, AMD license | `fidelityfx.license.txt`, `fidelityfx.third-party-notice.txt` | `38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9` |
| `amd_fidelityfx_upscaler_dx12.dll`        | 4.1.2.4555      | AMD FSR SDK 2.4.0 (GitHub tag v2.4.0), signed by AMD, AMD license | `fidelityfx.license.txt`, `fidelityfx.third-party-notice.txt` | `aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace` |
| `amd_fidelityfx_upscaler_vk.dll`          | 4.1.2.4555      | AMD FSR SDK 2.4.0 (GitHub tag v2.4.0), signed by AMD, AMD license | `fidelityfx.license.txt`, `fidelityfx.third-party-notice.txt` | `4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7` |
| `libxess.dll`                             | 2.0.2.68        | Intel XeSS SDK                                                    | `xess.license.txt`                                            | `251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7` |
| `renderdoc.dll`                           | 1.43            | RenderDoc, MIT                                                    | LICENSE.md of the Developer Tools feature                     | `e742e451d0769ea1948cca98d75e70d7c16c45b48c271099142cc7741f7eb008` |

## Inspired by

| Community Shaders code                                                | Mod                                                                               | Author |
| --------------------------------------------------------------------- | --------------------------------------------------------------------------------- | ------ |
| `src/Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.cpp` | [Shadow Fixes - SKSE](https://www.nexusmods.com/skyrimspecialedition/mods/195345) | Zzyxzz |
