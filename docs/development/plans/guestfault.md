# guestfault: guest device fault on the RX 6600 (lead guestfault, 2026-12-05)

Defect 2 of [sweep6600.md](sweep6600.md): guest (DXVK) lost the device at its first world load, with VK_EXT_device_fault
reporting an invalid read at 0x10290e000, 0x5000 past the end of ORG's sampler heap. Worktree wt-c, branch
`fix/guest-sampler-fault`, stage `guestfault`, Opt build, RX 6600 (driver 32.0.21045.16010), hang markers on.

## Cause

Guest mode (DXVK's VkDevice, adopted by BasicRHI) and native Vulkan (BasicRHI's own VkDevice) shared one pipeline cache file,
one pipeline binary file and one module identifier file (`Data/ShaderCache/v3/pipelines-vulkan.bin*`). BasicRHI keys a binary
by the binding model's parameters (binding model, push constant bytes, heap capacities) and the lowered SPIR-V, and those are
the same for both devices. So each device created pipelines from binaries the other had built.

The two devices enable different extensions and features, and AMD's driver lays out a pipeline's push constants and descriptor
buffer addresses differently for each. OcclusionCopyCS (Cloud Shadows' occlusion copy) built fresh on each device:

- native: `s_load_dword s3, s[0:1], 0x1c` (the Occlusion UAV handle), then the descriptor at s2 + handle x 32;
- guest: the same handle at offset 0x24.

The ISA RGD captured at a repeat of the guest fault reads 0x1c: a native-built binary running on DXVK's device. It read the
wrong words, so set 0 (the resource heap) came from the sampler buffer: ORG's sampler heap base 0x102900000 + 32 x 1886..1891
(the occlusion copy's real UAV indices, logged in gf-idx1) lands on the fault page 0x10290e000. The "0x89800 past the resource
heap" and float-index readings in the fault report were coincidences.

It needs a stage whose binary file holds the other device's binaries. Both faults came on such stages: guest3 on sweep6600's
stage after native runs, and gf-walk1, a guest run on vkloss's stage right after its native runs. The guestfault stage had only
ever run guest and never faulted (6 first loads and 11 coc loads). vkloss's native loss (`1205-052835-...-d3d12val-vk1`, the
descriptor-buffer range's bottom + 1408 x 32) fits the same cause the other way round.

The engine draws that fell through just before the fault are unrelated. They are menu-scene draws on the loading screen's
serving thread, dropped by the guest context (nothing reaches the GPU), and every passing guest run logs the same lines.

## Fix

BasicRHI `c50a6e7` (branch `fix/vulkan-device-cache-files`, on rx6600-integration 6202168):

- `VulkanDevice::deviceConfigurationHash`, set when the device is created and when it is adopted: the sorted enabled device
  extensions, the core features, the Vulkan 1.1-1.4 feature structures, and the type of every other structure in the create
  info's chain.
- `d_openPipelineCache` opens `<stem>.dev<hash><ext>` (`pipelines-vulkan.dev0123456789abcdef.bin`), and the binary and
  identifier stores sit beside it. Each device configuration keeps its own three files. The old shared files are not read again.
- The binary file cap is 512 MB: one mode's pipelines (guest about 300 MB on AMD, native about 200 MB). crash6600's 1 GiB was
  for one file holding both modes. Per-device files also end the guest/native eviction (sweep6600 defect 3).

CS `1d57bb930` points at it. It also adds two cs-test configs: `guestfault-cocs` (ten exterior loads) and `guestfault-menu-long`
(ten minutes of main menu, then a load).

## How it was found

1. Repro attempts on the warm guestfault stage passed: quick, a cold-pipeline quick (binaries off, 655 s held load), boot, a
   10-minute main menu then a load, stall-walk, and ten coc loads.
2. A stray RGD capture (my script was overwritten by another lead's copy and ran gf-walk1 on vkloss's stage) caught the fault.
   The pass was `cs.cloud-shadows.occlusion-copy`: six DispatchIndirect in a nested command buffer of "CS stage: start", inside
   DXVK's primary. The suspect was `s_load_dwordx8` of the UAV descriptor.
3. The logged UAV indices (1886-1891) put the read at the sampler heap's base, not the resource heap's.
4. ISA dumps of OcclusionCopyCS built fresh by each device (boot runs, precompile off) differ in the push offset. The faulting ISA
   matches the native build.

## Evidence

Proof on stage guestfault (CS 1d57bb930, BasicRHI c50a6e7), in this order on one stage, each run exclusive, hang markers on:

| Run | Device's file | Loaded | Made from it / built | World loads |
| --- | --- | --- | --- | --- |
| gfp-n-boot (native) | `pipelines-vulkan.dev194e143e173b3892.bin.binaries` | empty | 4844 / 5381 | boot |
| gfp-g-boot (guest) | `pipelines-vulkan.devc4dd7aef91b5b914.bin.binaries` | empty | 2739 / 7485 | boot |
| gfp-n-q1 (native) | dev194e... | 4835 entries | 10213 / 0 | 1 |
| gfp-g-q1 (guest) | devc4dd... | 6714 entries | 10210 / 0 | 1 |
| gfp-g-cocs (guest, ten cocs) | devc4dd... | 6714 entries | 10216 / 28 | 11 |
| gfp-n-q2 (native) | dev194e... | 4835 entries | 10213 / 0 | 1 |
| gfp-g-walk (guest stall-walk) | devc4dd... | 6742 entries | 10247 / 3 | 4 |
| gfp-g-q2 (guest) | devc4dd... | 6745 entries | 10210 / 0 | 1 |

Each device opened only its own file, both directions (native then guest, guest then native), and each stayed warm across the
other's runs (0 built). The old shared files were not read. No device fault in 19 world loads (17 guest, 2 native). The guest and
native start shots match by eye. Before the fix, both faults came on stages with mixed binaries; the guestfault stage, guest-only,
passed 17 loads, so the proof's weight is the mixed native/guest order and the per-device files the logs name.

## Left

- The old shared `pipelines-vulkan.bin`, `.binaries` and `.identifiers` files stay on disk, unread (about 300 MB on AMD). A
  later cleanup could delete them.
- Debug switches that chain extra structures (device memory report, for example) give a new hash and so a cold set of files.
  That is correct, but slow the first time.
