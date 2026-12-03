# copygroup: D3D11 copy group fatal with a feature off (not reproduced, not chased)

Branch `fix/d3d11-copy-group-wait`, from org_integration b20be9780.

## The defect

watergap2 saw two `d3d11+river-match` runs end in the fatal "copy group: group N waits for barrier round M while group K still
waits for round L": `wg2-nodc-d3d11` (Dynamic Cubemaps off) and `wg2-nosl-d3d11` (Skylighting off). They ran on 2026-12-03
between 10:35 and 11:00 on stage dir3 (main's build of 60054c695), with env `CS_ORG=0 DXVK_DEBUG=hang`. Builds were saturating up
to 13 of 16 CPUs at the time. The run folders are deleted, so the numbers in the message are unknown.

## The code

- `StartOrAwaitLocked` (`src/Snapshot/CopyGroup.cpp`) gives an update group a barrier round when `RenderSafeRounds()` is behind
  `FrameRounds()` at its open. `State::awaiting` holds one waiting group, and a second one is fatal.
- Gated (no simulation publication), `JoinAtUpdateEnd` waits for the update's group, so its barrier has fired before the next
  update. Two waiting groups cannot happen there.
- Ungated (the publication, the default in every mode), nothing waits for a group. The next update's game half can open its group
  before the older group's barrier fires, if the serving thread's list 4 runs late. Then both wait, and the single slot makes it
  fatal. The same round twice (a main-only lane pass after a lane pass whose list 4 is late) or the next round are both possible.

## Runs (stage `copygroup`, this worktree's build at b20be9780, `C:/Modding/CS-AB/runs`, deleted afterwards)

| run | setup | result |
| --- | --- | --- |
| 1203-124606 `cg-nodc` | `features.DynamicCubemaps=false` (Disable at Boot), alone | passed |
| 1203-125042 `cg-nosl` | `features.Skylighting=false`, alone | passed |
| `cg-nodc2`, `cg-nosl2` | the two in parallel | both passed |
| 1203-130124 `cg-nodc-st`, 1203-130046 `cg-nosl-st` | in parallel, beside 15 below-normal busy processes (12.7-12.8 of 16 CPUs busy) | both passed |

In all six runs every copy group started at once: the stats lines show 0 started at the render-safe barrier. So in D3D11 the
barrier fired before `Main::DrawFrame` in every update, and not even one group waited. The stress did not change that.

## Decision

The user ruled D3D11-only issues out of scope, because the D3D11 path will be removed. No code change was kept. The entry in
`dclf-open-defects.md` (Open crashes) says D3D11 only, not chased.

If it recurs, or shows in guest or native: turn `State::awaiting` into a queue (oldest first). The barrier callback starts every
group whose round is at or below the fired round. Keep the fatal only when gated, and make a round lower than the queue's last one
fatal. A draft of that change was written and reverted unbuilt.

## Proposed decision-log line

copygroup (2026-12-03): the D3D11 copy group fatal ("group N waits for barrier round M while group K still waits") did not
reproduce in six d3d11+river-match runs with Dynamic Cubemaps or Skylighting off, including two under CPU stress (no group even
waited for its barrier). Not chased, as the D3D11 path will be removed. If it recurs or appears in guest or native, queue the
waiting groups instead of one slot.
