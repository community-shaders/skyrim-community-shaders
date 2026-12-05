# d3d12val: D3D12 debug-layer and GPU-based validation findings (2026-12-05)

Lead `d3d12val`, branch `fix/d3d12-validation`, base org_integration c9d220dfa. The findings came from crash6600's runs with the
D3D12 debug layer (`org.validation=true`) and GPU-based validation (`env.SARP_D3D12_GPU_VALIDATION=1`): `c66-dxrsu-val1`,
`c66-dxrsu-gbv1`, `c66-dxrsu-gbv2`. None of them is the device removal crash6600 chases.

## 1. FSR's output written as a UAV in COMMON (GBV id 1358, `Upscaling::UpscaledTexture`)

Cause: the evaluate pass hands Streamline its four images in the common state (`DescribeForCommands` gives D3D12 state 0, the
tags carry it). sl.fsr's D3D12 path ignored the tag's state and told FFX the output was already in UNORDERED_ACCESS and the
inputs in a shader-read state. FFX's DX12 backend moves a user resource from the state it is given to what each pass needs, and
back to that state at the end of the dispatch, so it moved nothing, and the accumulate pass wrote the output in COMMON.

Fix (Streamline fork, `sl.fsr`): `wrapD3D12` passes FFX the tag's state, mapped from D3D12 to FFX (`fsr::stateFromD3D12`).
FFX then records COMMON -> UNORDERED_ACCESS / NON_PIXEL_SHADER_RESOURCE before its passes and back to COMMON after, so the graph
finds the images where it left them. Vulkan is unchanged: there the plugin already moves each image from its tagged layout
(GENERAL) and back.

DLSS and XeSS through Streamline take the tag's state themselves; GBV reported nothing for them (not exercised on this card for
DLSS).

## 2. Render targets zeroed on the copy queue stay uninitialized (debug layer id 1422)

Cause: the upload service zero-fills (and value-fills) new texture versions on the copy queue: a DISCARD barrier from UNDEFINED,
banded CopyTextureRegion copies, then COMMON. A placed D3D12 render target or depth texture must be initialized by a clear, a
discard or a copy before any other use, and the debug layer does not count the copy-queue discard and the banded copies. It
reported every zero-filled history texture (`ImageSpace::TAAHistory0/1`, `TAAWaterHistory0/1`, `SAORawAO*`, `Engine::kWATER_1/2`,
`kTEMPORAL_AA_UI_ACCUMULATION_*`, `kIMAGESPACE_TEMP_COPY`, ...). A copy queue cannot clear, and D3D12 discards render targets
only on direct queues.

Fix (OpenRenderGraph, `GPUTextureBacking`): on D3D12 a render target or depth texture that is not placed in an alias heap is a
committed resource. ORG's allocator makes committed resources without `CREATE_NOT_ZEROED`, and a committed resource in zeroed
memory needs no initialization, so the copy-queue fills are valid and their zeros match the memory. Placed textures in alias
pools keep the graph's DISCARD barrier on their first (direct-queue) use. Vulkan is unchanged (no such rule).

Choice recorded: committed render targets rather than moving RT/DS fills to a graphics-queue clear. A clear would need a
graphics-queue path in the upload service and could not write a value or content fill. Cost: one committed allocation per
render target (they were mostly committed already: the allocator commits anything over half a heap block), 64 KiB alignment as
before, and zeroing by the OS at creation.

## 3. A DCLF texture import read in COPY_DEST (GBV id 1358)

The resource was named `DCLF texture image ... SRV ...` because every D3D12 import renamed the ID3D12Resource it wraps. Imports
no longer rename on D3D12 (`ImportImage`), so debug-layer messages and captures name the texture's maker's name. With that, the
texture was an exempt game texture (`Native::Texture2D`, an immutable texture with contents) that the main menu writes with
UpdateSubresource after creation.

Cause: an exempt texture rests in shader-read, and Drawcall Limit Fix imports it raw, with a view that assumes that layout. The
first write promotes it to tracked; once a graph has read it, later writes go through its ledger (`RunOp`), whose CopyDest use
names the COPY_DEST layout and leaves the texture there. No graph pass moves it back, so DCLF's raw view read it in COPY_DEST
for the frames the menu kept writing it.

Fix (CS, `NativeDeviceContext.cpp` `RunOp`): on D3D12, the context's copies of a ledger-tracked image name the COMMON layout
(with the copy access). D3D12's COMMON layout takes copies and shader reads, so the image stays readable by the raw view, and
the ledger knows where it is.

Left: Vulkan has the same shape: a promoted exempt image left in TRANSFER_DST_OPTIMAL while DCLF's raw view names
SHADER_READ_ONLY_OPTIMAL. No Vulkan layout takes both. The full fix is for DCLF to make its view again through the graph
resource when an exempt texture is promoted (the `ViewFromGraph` path). Not seen in a Vulkan validation run yet.

## Other debug-layer messages (not fixed)

- id 1047, 'BasicRHI packed buffers' and 'CS described buffer' written on one queue while another queue's work on the same
  buffer is in flight. Packed buffers hold many logical buffers in one D3D12 buffer, and the debug layer cannot tell their ranges
  apart; whether any range is actually shared across queues is not established. Needs a range-level check, not chased here.
- id 820/821, clears with no or a different optimized clear value: performance warnings.
- id 926, CBVs and index buffers in heaps with aliased resources: informational.

## Runs

GPU-based validation makes AMD's compiler instrument every pipeline, and on the RX 6600 a run never gets past the first load
(the render thread sits in amdxc64 for minutes; crash6600's GBV runs ended the same way). So GBV evidence is from the main menu,
where FSR runs (method 2) and the menu writes the exempt texture; the debug layer alone covers the world.

Kept:

- `1205-052151-d3d12val-native-d3d12-quick-d3d12val-gbv3` (debug layer + GBV, main menu; the run then stops at held-frame on
  pipeline instrumentation): no error-level message. In the same menu, crash6600's `c66-dxrsu-gbv2` (base build) had 47
  UpscaledTexture UAV-in-COMMON hits, and its `gbv1` 11 id-1422 hits and the COPY_DEST read. Here FSR (method 2) runs, the
  exempt texture is promoted at the same point, the menu scene draws it, and nothing is reported.
- `1205-052739-d3d12val-native-d3d12-quick-d3d12val-val1` (debug layer, in the world, FSR on): passed, and the shot looks right.
  No id 1422 (crash6600's `val1` had 70). The only error-level messages are the id-1047 ones above.
- `1205-052835-d3d12val-native-vulkan-quick-d3d12val-vk1`: **device lost at the loading screen** (timeline read UINT64_MAX,
  fault invalid read at 0x10000b000; one in-flight list, no unfinished marker named). None of this branch's code runs on
  Vulkan (each change is gated to D3D12). The stage differs from the base AIO in one Vulkan-relevant file: `sl.fsr.dll`, built
  here from the pinned fork with the fix, where the base AIO has a Nov 19 build. Not tried again: after a device loss the card may
  refuse device creation until a reboot. Whether this is the known flaky RX 6600 Vulkan loss or the newer sl.fsr build needs
  one rerun with the base sl.fsr.dll.

Staging note: `cs_test.py stage` copies no Streamline plugins. To test the sl.fsr fix, build the fork
(`tools/build-streamline.ps1`) and copy `extern/Streamline/_artifacts/sl.fsr/Develop_x64/sl.fsr.dll` into the stage's
`SKSE/Plugins/CommunityShaders/bin`.
