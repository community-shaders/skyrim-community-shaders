# featgate: stop at startup when the GPU lacks a required feature (2026-12-05)

Lead `featgate`, branch `feat/required-features` in `org-port-worktrees/wt-b`, base org_integration 5a520db25. The user asked
that startup exit with a clear message when necessary features are missing. BasicRHI's Vulkan backend turned dynamic
rendering on only where offered, and without it graphics pipeline creation failed Unsupported, BeginPass recorded nothing
and secondary lists failed, so a device without it would start and draw nothing.

## What it does now

- BasicRHI: `Device::MissingRequiredFeatures(DeviceRequirements, out)` (DeviceVTable abi 19) returns every feature the device
  lacks that has no other path, one readable entry each, and logs one line of checks. `DeviceRequirements` carries what the host's
  own shaders need (`int64ShaderOps`, `depthClipDisable`).
- CS: `RenderGraph::RequireDeviceFeatures` (`src/RenderGraph/DeviceFeatures.cpp`) runs it once per device: native mode right
  after `CreateBasicRhiDevice`, before ORG's runtime or the swap chain exist; guest mode right after `AdoptVulkanDevice`, before
  the graph host. A miss goes through `RenderGraph::Fatal` (log line `[ORG] fatal: GPU features: ...`, `Testing::ReportFatal`,
  `stl::report_and_fail`'s message box). The text is translated (`ui.gpu_features.*`; I18n is initialized at plugin load, before
  any device): the mode as the Graphics API menu names it, the GPU, each missing feature, then: update the driver, else choose
  another graphics API (DXVK from a native mode, System Direct3D 11 from DXVK) in the menu or with `[Override] Mode = <key>` in
  GraphicsAPI.ini, whose full path the message gives.
- A native device that cannot be created at all now stops with the same advice (`DeviceCreationFailed`), instead of the
  "still needs DXVK" text of `Native::Fail`, which did not fit.
- Passing devices log `[ORG] Required GPU features: <gpu> has all of them (<mode>)` and BasicRHI's
  `Vulkan required features on '<gpu>': ...` or `D3D12 required features on '<gpu>': ...` line.

## The required set, and why

"Required" means the code has no other path. Each item was traced to the code that has none.

### BasicRHI Vulkan (native Vulkan and guest)

| Feature | Why it is required |
| --- | --- |
| Vulkan 1.3 (device API version) | `BeginPass` calls `vkCmdBeginRendering`, the 1.3 core entry point; volk loads no KHR alias and there is no `VkRenderPass` path. |
| dynamicRendering | Graphics pipelines are made with `VkPipelineRenderingCreateInfo`, passes are `vkCmdBeginRendering`, secondaries inherit rendering info. Those paths no longer check it per call: the startup check is the gate. |
| timelineSemaphore | `CreateTimeline` fails without it; every graph submission waits and signals timelines; CS creates its first timeline right after the device. |
| a binding model | Pipeline layouts and descriptor heaps need the descriptor heap, descriptor buffer or descriptor sets model (`VkEvaluateBindingModels`). Native CS allows buffer and sets (`ci.vulkanBindingModels`), guest whichever DXVK's device enabled. The message lists the failed checks of each allowed model (BDA, scalarBlockLayout, runtimeDescriptorArray, non-uniform indexing, update-after-bind, nullDescriptor and the limits are all inside these). |

### BasicRHI D3D12 (native D3D12)

| Feature | Why it is required |
| --- | --- |
| feature level 12_0, ID3D12Device10 | Device creation itself (unchanged): it fails without them. |
| enhanced barriers | Every barrier is `ID3D12GraphicsCommandList7::Barrier`; there is no `ResourceBarrier` path. |
| Shader Model 6.6 | Every root signature sets `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` and `SAMPLER_HEAP_DIRECTLY_INDEXED`, and the shaders index `ResourceDescriptorHeap`. |
| resource binding tier 3 | Directly indexed heaps need it. |

### CS's own (DeviceRequirements)

| Feature | Why it is required |
| --- | --- |
| shaderInt64 / Int64ShaderOps | DCLF's shaders do 64-bit address arithmetic (`DCLFInBacking` in `DCLFFrameRecord.hlsli`, reached from `DCLFSequenceRows` and Lighting's texture feedback). DCLF has no path without its shaders. |
| depthClamp (Vulkan) | DCLF's shadow views draw with depth clip off. DCLF's own fatal check at `DrawPipelines::Initialize` is removed: the startup check covers it. Core on D3D12. |

### Guest beyond what DXVK guarantees

DXVK 2.x requires Vulkan 1.3, dynamicRendering, timelineSemaphore and synchronization2, so in guest the real extra requirements
are a binding model BasicRHI can use beside DXVK's, shaderInt64 and depthClamp (both enabled by DXVK where supported).
synchronization2 is needed for the host submit hook; `AdoptVulkanDevice` already refuses a device without it, and DXVK always
enables it. The guest check `ResolveGuestDevice` made before adoption ("DXVK granted neither ...") is folded into the new check;
its RenderDoc case stays, since the new check cannot see RenderDoc.

## Rejected as not required (a fallback exists, or nothing uses it)

- synchronization2 (native): barriers are `vkCmdPipelineBarrier` and submits `vkQueueSubmit`; only the guest's submit hook needs it.
- shaderDemoteToHelperInvocation: enabled where offered and read nowhere. DXC builds SPIR-V without `-fspv-target-env`, so
  `discard` is OpKill.
- drawIndirectCount: without it DCLF draws every cell CPU-driven (`DrawPipelines`: "Counted indirect draws unavailable").
- mutableDescriptorType, descriptorBuffer, descriptorHeap: the descriptor-sets model runs without them (Pascal, Maxwell).
- VK_KHR_push_descriptor: without it, constant buffers are heap storage buffers (slower on Maxwell, correct).
- maintenance5: pipeline flags go in the legacy flags (AMD's Polaris driver).
- device-generated commands, pipeline binaries, module identifiers, pipeline robustness, memory budget: optional paths.
- nullDescriptor on the descriptor-buffer model: DCLF falls back when null views are refused (`GpuTextures::NullIndex`).
  The descriptor-sets model requires it, inside its model check.
- D3D12 root signature 1.1: BasicRHI retries a failed 1.1 root signature as 1.0.
- D3D12 shader-visible heap size: CS's own check compared against BasicRHI's report, which is the constant
  `1000000 - BUFFER_VIEW_REF_SLOTS` on every tier: it could never fail. Removed with the rest of `D3D12Device.cpp`'s
  `MissingFeatures`; the log line and the start-instance detection (ExtendedCommandInfoSupported, optional) stay.
- D3D12 resource heap tier 2, GPU upload heaps: tier 1 pools and device-local uploads exist (Pascal work).

Not checked (no evidence of a device that would fail them and pass the rest): subgroup operations in fragment stages
(Wave intrinsics in a few shaders), typed UAV load formats beyond FL 12_0's (CS already probes typed UAV loads in
`State::CheckTypedUAVLoadSupport`), Vulkan limits outside the binding models.

## Other changes

- D3D12: with a host-named adapter (`requireAdapterLuid`, always in CS) BasicRHI no longer drops an adapter without enhanced
  barriers before creating the device, so the check can name enhanced barriers instead of "no feature level 12_0 adapter".
  When BasicRHI picks the adapter itself it still skips such adapters.

## Evidence

Runs in C:\Modding\CS-AB\runs, RTX 5080, stage featgate:

- 1205-180337-featgate-native-vulkan-quick-featgate-vk: passed. The check
  line lists every item as yes, with the descriptor buffer model.
- 1205-180827-featgate-native-d3d12-quick-featgate-native-d3d12: passed.
  Enhanced barriers, SM 6.6, binding tier 3 and Int64ShaderOps all yes.
- 1205-181222-featgate-guest-quick-featgate-guest2: passed, descriptor
  buffer model.
- 1205-181627-featgate-native-vulkan-quick-featgate-fail2: failure path,
  using the existing switch env.BASICRHI_VK_MAX_DESCRIPTORS=1024. Both
  binding models fail their 65535 minimum, the fatal names the GPU, the
  mode, the missing model with each model's reason, and the advice (DXVK,
  ini path, Mode = dxvk). Outcome failed by the game at 10 s, no crash.
  No new test switch was needed.

env.BASICRHI_VK_LIMITS=base is not a usable failure test: the sets model
still passes and the game then dies on a menu-scene buffer import.

## Left

- Fragment-stage wave ops and typed UAV formats are not checked. Nothing
  showed they are missing on any GPU we support.
- The message goes through stl::report_and_fail, so the user sees it in
  the fatal dialog and the log.
