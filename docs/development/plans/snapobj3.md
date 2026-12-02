# snapobj3: the object family's open items (phase 3, queue item B2)

Lead `snapobj3`, branch `fix/snap-objects2` (org_integration 367c7409d), worktree `org-port-worktrees/snapobj3`. Continues
[snapobj.md](snapobj.md)'s "What is left", after [snapevent.md](snapevent.md) and [snapevent2.md](snapevent2.md). Everything is
behind `CS_SIM_SNAPSHOT`, off by default. Ids are Address Library ids, SE / AE. No SceneWriterFramework change was needed: the
hooks used are families SWF already has (pin stays 6b9859f).

## 1. The writer ahead of graph animation: found, published

snapobj's world-pass mismatches (165-485 a run, each republished unchanged by graph animation 5-20 ms later: the windmill's wheel,
snow drifts, skinned salmon and banners' bounds) come from the animated reference roots' world updates, `UpdateCellNode`
(SE 36019 / AE 36995). Animated cell object update queues one job per such root (flags 0x2000); each writes the root's subtree
transforms and bounds after the cells' world pass. snapevent found this writer with a hardware write watch for the scene family's
bounds and made it `SWF_HOOK_UPDATE_CELL_NODE` (66); the object family did not subscribe it.

Now `WriterPublish` subscribes its PRE/POST: PRE holds a reference when the root or its reference is a mover key, POST publishes
both keys as the new source `cell-node`. Result (observe, below): world-pass mismatches 0 in every config (native-river was 165);
cell-node 0 mismatches; "published later by graph animation" 0.

## 2. Texcoord records: ShadowBuild's UV-scroll index and TextureTransformsPool

The float controllers write one TexcoordOffset component into buffer `index ^ flipMode` (Ghidra: Lighting float AE 0x14150dde0
types above 0x13, effect float AE 0x14150f090 types from 6, both `(DAT_142033180 ^ DAT_142033184) * 2`). Readers read buffer
`index`. The problem (rc.md) was that the shadow build, on DCLF's scene pass, read the live index, because the ticket's captured
index names the buffer the next step writes while the pass runs.

- `Simulation::Lane::TextureFlips()` counts every flip of the buffer, lockstep and decoupled (`BeginPass`).
- At each float controller's POST for a texture transform type, `WriterPublish::PublishTexcoords` records the material's two
  buffers and the flip count. A material keeps its newest and previous record; several controllers of one material in one step
  merge into one record; a controller at rest (both buffers equal, unchanged) publishes nothing.
- `VanillaFrame` captures `textureFlips` beside `textureTransformBuffer` (main thread, the same moment).
- Readers ask `TexcoordsAt(material, buffer, flips)`: the newest record stamped at or before the reader's flip, its `buffer`. That
  record's buffer holds exactly what the live index named at the capture, even while the next step's controllers write the other
  record. No record, or one more than 4 flips old (the controller stopped: both buffers equal and no writer, or the material was
  freed and its address reused), reads the material as before.
- `TextureTransformsPool::FrameStart` reads records under `read`; under `observe` it compares its live read (inside the copy group)
  with the records. `ShadowEpochs::PrepareShadowInputs` passes the frame capture's buffer and flips (`FrameGlobals::Current()` on the
  render owner) in `ShadowInputs`; the kept and plain shadow builds read rows from records, and the transform watch keeps a slot
  while the newest record's buffers differ.

## 3. Material captures: already at the writer; the live paths left are the structure delta's

`MaterialWrites::NoteWritten` -> `MaterialPort::PushCapture` runs inside the writers' SWF events (the controllers' POST, the material
classes' rewrite slots, `SetMaterial`), on the writer's thread right after the write: it is already a writer publication, not a scene
pass read. Two capture paths still read a material that is not their own write:

- **Requests** (`FrameView::ServeMaterialRequests`: the scene work asks for a material it holds no capture of). Native answers on the
  game side at the frame start (`FrameDriver.cpp:519`), guest at `EarlyPrepass`, under the material database's lock.
- **Attach captures** (`SceneCapture.cpp:740`, `TakeMaterial` + `PushHeldCapture` while a new or changed subtree is captured).

Both are the structure delta's (snapsim item 3, lead snapevent3: captures taken on the editing thread at the edit), not the object
family's, so they are left. What a lane writer can change in them under `free` is small: the texcoord bytes are frame-owned spans that
TextureTransforms rewrites every frame (from records now), and the controllers' other destinations are single aligned floats.

## 4. Emissive colours and temp effects: main-thread writers, no lane race

- **Emissive colours.** A Lighting property's `emissiveColor` points at its own colour or, through `SetExternalEmittance`
  (AE 0x141480fc0, already `SWF_HOOK_SET_EXTERNAL_EMITTANCE`), at a shared colour. Ghidra: the only code caller is
  `TESObjectCELL::AttachReference3D`'s emittance step (AE 19424, 0x1402d2f60), which points the reference's 3D at its light base's
  colour (LIGH +0x118), its region's (REGN +0x40) or the sky's (`Sky` +0x144, kept by `Sky::SetColor`, `SWF_HOOK_SKY_SET_COLOR`, main
  thread); the other references are visitor tables (the magic hands' re-point). The values change on the main thread (sky, magic
  casters in Main::Update) or never (LIGH, REGN). The copy group reads them while the main thread is in the capture, so they are
  main-thread state read at the capture, which the contract keeps (snapsim-design 1.1, "the other 20 captures"). Not published.
- **Temp effects** (SE 40376 / AE 41390, main thread). They rewrite `ShaderReferenceEffect`'s `BSEffectShaderData` (0x88 bytes) in
  place. Their only reader is the world membranes draw (membrane.md), which is off by default in native and reads on the game thread in
  guest. Publishing needs that draw's native capture (membrane.md's "Native capture", a per-capture copy after 41390 plus the root
  list), so it waits for it: there is no reader to move today.

## 5. Items 5-7 of snapobj's list

- **5, particles' newest-snapshot pairing**: stays. `ParticleSnapshots` takes the newest system snapshot, the same latest-wins rule
  as properties (a sealed value beside the live structure mixed steps in one row, snapobj). It moves with the properties once the
  structure is sealed with the step (snapevent3's structure delta). Master particle systems likewise.
- **6, property record lifetime**: stays. Records are keyed by address and cleared at a cell clear; readers take a record only while
  its material is the property's, so a reused address with another material reads live. A free hook for properties would need a new SWF
  family on the property destructors; not worth it for that guard. The new texcoord records age out instead (4 flips), which covers
  freed materials too.
- **7, `CS_WRITER_OBSERVE`**: stays. It is a diagnostic census by caller return address (SWF call events carry none); observe of
  the publication covers the same writers for objects.

## Results (/O2 `build/Opt`, `CS_TEST_BACKGROUND=1`, all families)

### Observe (native-vulkan)

Object rows by the newest record's source, rows / mismatches (transform or flags). Texcoords: frame-start TexcoordOffset entries
compared with the record at the captured flip (rows / mismatches; "no record": materials no controller writes, read live).

| Config | graph-animation | world-pass | cell-node (new) | havok-job | projectile | texcoords | no record |
|---|---|---|---|---|---|---|---|
| quick | 69,947 / 0 | 0 / 0 | 0 / 0 | 4,418 / 0 | 141 / 0 | 116,088 / 0 | 239,919 |
| native-river | 912,644 / 0 | 0 / 0 (was 1,257 / 165) | 1,253 / 0 | 11,342 / 0 | - | 1,384,431 / 0 | 3,186,733 |
| lane-combat | 1,174,862 / 0 | 0 / 0 (was 782 / 325) | 667 / 0 | 70,437 / 0 | 1,836 / 4 | 1,953,429 / 0 | 4,031,197 |
| lane-tour2 | 1,403,346 / 0 | 100,617 / 0 | 2,626,592 / 0 | 14,048 / 0 | - | 2,306,977 / 0 | 5,281,705 |
| lod-view | 1,694,729 / 0 | 0 / 0 | 7 / 0 | 13,103 / 0 | - | 3,660,795 / 0 | 5,447,901 |

"Published later by graph animation": 0 in every run (snapobj: 169-489). Properties: 0 mismatches. Reference-3d, dynamic-pass and
feature-move: 0. lane-combat's 4 projectile mismatches are the arrows snapobj counted (43 of 744 then).

### Read

| Config | Result | texcoord reads from records (stale: read live) | object rows from records |
|---|---|---|---|
| quick, native-vulkan | passed (refs) | 110,829 (11,900) | 38,337 |
| quick, guest | passed (refs) | 110,507 (16,587) | 38,482 |
| quick, native-d3d12 | passed (refs) | 109,011 (11,424) | 37,581 |
| native-river | passed; river shots match observe's and off's (water scroll, mill wheel) | 1,374,410 (420,465) | 487,505 |
| lane-combat | passed | 1,948,465 (224,956) | 939,167 |
| lane-tour2 | passed | 2,336,015 (721,704) | 1,145,250 |
| lod-view | passed (twice) | 3,667,362 (472,552) | 434,131 |

No reader needed the older record ("older record" and "behind both" 0 in every run): readers' flips never trailed the controllers'
newest record by a step in these runs; the older record is the guarantee for when they do.

### Cost

Texcoord publishes are many (one per controller call: lod-view 2,832 a lane step, effect float controllers mostly) and cheap: 0.08 us
a call (lod-view), about 0.23 ms of job-thread time a lane step spread over the Cell animations workers. Readers take one shard lock
per entry.

### Off

quick in d3d11, guest, native-vulkan and native-d3d12 with the switch off passed against the references (`o3-q*`); native-river off
(`o2-rf`) passed, shots looked at beside read's.

The changed `.cpp` files compile in the unity build (`build\Opt`); there is no non-unity tree in this worktree, so they were not
compiled alone.

## Decisions (to confirm)

- **The UV-scroll index moves with the texcoords as a flip count**: readers carry the captured (buffer, flip count) pair and take the
  newest texcoord record at or before it. No step field: the index flips at the pass after the seal, so a step does not name it.
- **Texcoord records age out after 4 flips** and the material is read as before (its controller stopped, so no writer races it).
  That also covers freed materials, with no destructor hook.
- **Emissive colours and temp effects are not published**: their writers are main-thread (captures under the contract), and temp
  effects have no off-thread reader until native world membranes get their capture.
- **The material capture paths left (requests, attaches) belong to the structure delta.**

## What needs pushing

Nothing in SceneWriterFramework. CS `fix/snap-objects2`: the commits below.

## Proposed decision-log line

(next). **snapobj3: the object family's open items** ([snapobj3.md](snapobj3.md)). The writer ahead of graph animation was
`UpdateCellNode` (the animated roots' world updates Animated cell object update queues, `SWF_HOOK_UPDATE_CELL_NODE`); the object
family now publishes there and world-pass mismatches are 0 in five configs (native-river was 165, lane-combat 325). The float
controllers publish texcoord records (both TexcoordOffset buffers and the flip count, `Lane::TextureFlips`); TextureTransforms'
frame start and the shadow build read the frame's buffer from the newest record at its captured flip, so ShadowBuild no longer reads
the live UV-scroll index (observe: 0 texcoord mismatches over 9.4M rows). Material captures already run at the writers; the request
and attach captures go with the structure delta. Emissive colours and temp effects have main-thread writers and stay captures.
Particles' latest-wins pairing, property record lifetime and `CS_WRITER_OBSERVE` stay. Read passes in three modes, lane-combat,
lane-tour2, lod-view, native-river. No SWF change. Default stays `off`.

## Runs

Stage `snapobj3` (deleted at the end). `o1-*`: quick and native-river observe and read (first build). `o2-*`: guest and native-d3d12
quick read, native-river off, lane-combat, lane-tour2 and lod-view observe and read. `o3-*`: lod-view read with the publish timing
(second build, the commit below), quick off in four modes. All passed. No crash or hang.
