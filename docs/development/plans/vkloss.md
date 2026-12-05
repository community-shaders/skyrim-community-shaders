# vkloss: native Vulkan device losses on the RX 6600, and the promoted exempt texture on Vulkan (2026-12-05)

Lead `vkloss`, branch `fix/vulkan-device-loss`, base org_integration c3f29cff9. RX 6600 (driver 32.0.21045.16010).

## 1. The loss at the loading screen (`1205-052835-d3d12val-native-vulkan-quick-d3d12val-vk1`)

What the run shows:

- The loss came on the world's first frame, under the kept loading menu. It followed a cold pipeline precompile of 156 s:
  4726 pipelines came from the binary store and 5487 were built, because guest runs had evicted native entries from the shared
  256 MB binary file.
- VK_EXT_device_fault reported an invalid read at 0x10000b000. The device runs the descriptor-buffer model (no
  VK_EXT_descriptor_heap), and every descriptor heap sits in the 0x1_0000_0000 range (heap 0 at 0x100200000). The fault page is
  the bottom of that range plus 0xb000, which is resource descriptors 1408 to 1535 at stride 32. That is what a shader reads
  when its descriptor-buffer offset is zero, i.e. a draw or dispatch with no descriptor buffers set. No live or freed buffer,
  view-ref pair or binding event covers the address.
- The guest fault in `1205-025123-...-guest3` (a read 0x5000 past the sampler heap) also came right after a cold precompile.

sl.fsr.dll ruled out (as far as runs can rule it out; the change itself is D3D12-only):

| run | sl.fsr | pipelines | result |
| --- | --- | --- | --- |
| vkloss-base1 | base (Nov 19) | warm | passed |
| vkloss-cold-base | base | warm (moving the stage's file aside does nothing: the slot copy comes back) | passed |
| vkloss-nobin-base | base | cold: `BASICRHI_VK_PIPELINE_BINARY=0`, precompile 170 s | passed |
| vkloss-nobin-new | rebuilt (b142d46) | warm (the pipeline cache filled by the previous run) | passed |
| vkloss-cold-new | rebuilt | warm | passed |
| vkloss-cold-new2 | rebuilt | `BASICRHI_VK_PIPELINE_BINARY=0` + `org.pipeline_cache=false`, precompile 13.6 s (driver cache) | passed |

The loss did not come back, in a cold run or a warm one. The main AIO can take the rebuilt sl.fsr.dll for decision 441's FSR
fix: these runs found nothing against it on Vulkan.

Check added (BasicRHI `VkNoteUnboundHeaps`, switch `org.unbound_heaps_check` / `BASICRHI_UNBOUND_HEAPS_CHECK=1`): in the
descriptor-buffer model, a draw or dispatch on a list with no descriptor heaps set since the list began, or since
ExecuteCommands or generated commands made them undefined, logs an error naming the pass (the first 16). This is the CPU-side
shape of a zero descriptor-buffer offset, and it does not need the GPU to fault. The check was on unconditionally in all 15 of
this round's native Vulkan runs and never fired, so the CPU side sets the heaps everywhere these configs reach.

The leading explanation (guestfault's, which guestfault owns): BasicRHI's Vulkan pipeline binary store keys entries only by
the binding-model parameters. Those are the same for the native device and DXVK's (guest), so each device loads binaries the
other built. If AMD bakes a device-dependent user-data layout into a binary (DXVK's device enables other features), the
pipeline reads its set offsets from the wrong place. A zero set-0 offset gives exactly this address. It fits:

- vk1 ran on the d3d12val stage. Its shared binary file (296 MB, 6708 entries, written by earlier runs of several modes)
  supplied 4726 of the pipelines.
- The guest fault read ORG's sampler heap where set 0 belonged (guestfault).
- Native runs with binaries off passed (vkloss-nobin-base, cold 170 s build), as did every run on my stage. Those loaded
  about 10.2k pipelines, almost all built by native runs on that stage. The one guest run on it (an accidental gf-walk1) added
  few entries, so this round never cleanly tested cross-device binaries.

The fix (keying binaries by device identity and enabled features) is guestfault's.

Not found: the code path. ORG binds heaps at the top of every owned recording (RecordOwnedRecordingCommands) and before each
executed secondary set (ExternalEpochExecution). Deferred late batches bind their own. DCLF's direct sites rebind after each
ExecuteCommands.

## 2. The loss 780 frames into the world (`1204-235046-recinline-native-vulkan-recinline-rv1`)

Frames ran normally at 145 fps up to 23:51:35.7. Then the render thread's host wait sat for 4.3 s and returned device lost:
first the copy-queue uploader's wait failed, then a texture wrap. There is no VK_EXT_device_fault record, and every
crash-marker list was idle. That shape is a GPU hang ended by a TDR, not a page fault, so it is not the same as 1. It is
consistent with a misread pipeline looping rather than faulting, but nothing in the run names a pass. It did not repeat in 3
runs then, or in this round's two forest walks and seven other runs.

## 3. A promoted exempt texture left in TRANSFER_DST on Vulkan (decision 441's "Left")

Cause: an exempt texture (`Native::Texture2D`, the main menu's) rests in shader-read, and Drawcall Limit Fix imports it raw
with a view in SHADER_READ_ONLY_OPTIMAL. A context write promotes it to tracked. After the first graph read (ImmutableTextureOf
imports it tracked), later writes go through its ledger (RunOp), and the ledger's CopyDest leaves it in TRANSFER_DST_OPTIMAL.
No graph pass moves it back. D3D12 names COMMON for these copies (decision 441). No Vulkan layout allows both copies and shader reads.

Fix (CS, `NativeDeviceContext.cpp` `RunOp`): on Vulkan, after an operation that left a promoted exempt texture in another
layout, a second external-client submission with no commands names ShaderResource over the whole image. The client's barriers
move it back, and the ledger knows where it is. DCLF's raw view stays valid, and a graph pass that declares the read finds it
already there. The first time this runs it is logged ("a second submission moves it back ... (logged once)").

Choice recorded: the image goes back to its resting layout, rather than DCLF rebuilding its view through the graph. DCLF reads
material textures through bindless views that no pass declares, so a view on the graph resource would still have no pass
holding it in the read-only layout. The cost is one empty submission per menu texture write.

Evidence: `vkloss-menu1` (native-vulkan+menu-main-load) logs the promotion and the move back. Its main-menu and world shots
look right.

One Vulkan validation run (`vkloss-menuval`, `org.validation=true`, menu-main-load) lost the device at shaders-ready. The fault
was a read at 0xf0110011000 (no heap or buffer near it), on timeline 10, which is not a graph queue's. The layer's own
messages before the loss came through Streamline's messenger: clears of images in TRANSFER_DST and unknown layouts (VUID
00004/00011), and timestamp writes. Validation is not used further on this card. The launches after it created the device
normally.

## Runs (kept)

Final stage `vkloss` (this branch, rebuilt sl.fsr.dll in its bin). All native Vulkan, all passed, no device loss:

- `1205-060426-...-vkloss-menu1`, `1205-061417-...-vkloss-menu2` (menu-main-load: main-menu and world shots right; the
  move back to shader-read logged)
- `1205-060528-...-vkloss-q2`, `-q3`, `1205-061021-...-q4` (quick)
- `1205-061124-...-vkloss-walk1`, `1205-061555-...-vkloss-walk2` (forest-walk; the bursts' flicker numbers match earlier
  native runs of that config)

Deleted: the sl.fsr A/B runs above, a check run and the validation run.

Process note: leads share one scratchpad folder. Two leads' wrappers called `rgdrun.sh` overwrote each other while one was
running. Keep lead files in a named subfolder.

## Left

- The pipeline binary key (guestfault).
- rv1's hang: nothing to act on until it repeats. Arm RGD only with main's say-so (the D3D12 lock-up rule).
