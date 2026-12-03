# edgespike: the camfix-turn third-turn burst at lane 40

Lead notes. Branch `fix/lane40-edge-spike`, from org_integration 6d83ed063. No code change.

## Item

`native-vulkan+camfix-turn --set cs.sim_lane_rate=40` (update cap 60) scored a third-turn spike of ~29 at tile (0,200) with
73-104 flickering tiles in 3 of 3 runs, the same with interpolation on and off, against 4-8 at cap 30 + lane 20.

## Cause: a wagon wheel's rim moving through the edge tiles. Not lane 40, not a rendering fault.

- The burst frames (1203-004645 ct-l40, f011-f025) show a cart wheel at the left edge leaving the view as the camera turns.
  Its dark rim, about 10 px wide, is near the camera and moves 24 px a snapshot (the background moves 14 px; parallax of the
  third-person orbit). Measured rim x at y 150-230: 84, 60, 36, 12, gone, for snapshots 285-289: even steps, nothing
  appears, vanishes or steps back. Repeated renders of a snapshot are identical (shift 0), so late look adds nothing here
  (residual 0.000).
- flicker.py scores a one-frame value that is above or below both neighbours. A thin dark edge that moves more than its own
  width each snapshot puts each 8x8 cell dark for exactly one snapshot, which scores as a spike. The worst tile's luma reads
  131, 131, 89, 90, 106, 105, 122: the rim passing.
- The same wheel scores the same way at the default lane: 1202-222211 inputthread (lane 60, cap 60) 28.5 with 322 tiles at
  (40,200), luma 95, 139, 101 at frames 1-3, the same rim in its frames; 1129 rel-camfix/dir/relbuild runs 19.2-19.9 at
  (40,200) or (160,200).
- Why cap 30 reads 4-8: a 40-render burst there covers 9-10 snapshots (4-5 renders each), so the camera has not turned far
  enough for the rim to reach the edge tiles. At cap 60 the burst covers 17-36 snapshots and the rim crosses. The comparison
  was between different stretches of the turn, not between lane rates. The "~5 at default lane" figure was a cap 30 run
  (ct60 12.6, m-ct 4.3).

## What is left

Nothing in the renderer. If the third-turn burst should guard against regressions at cap 60, its limit needs to allow this
rim (~30), or the turn should start where no thin near object crosses the frame. Left to the tooling owner.

## Runs

None new; analysis of 1203-004645, 1203-004845, 1203-005010 (lane 40), 1203-004513 (lane 20 cap 30), 1202-222211 and the
1129 camfix-turn runs (default lane). Scripts in the session scratchpad (edgespike/).

## Proposed decision line

edgespike: the camfix-turn third-turn spike at cap 60 + lane 40 (~29, left edge) is a cart wheel's thin rim moving 24 px a
snapshot through the edge tiles, with even steps; the default lane scores the same (19-28.5) and cap 30 bursts end before the
rim arrives. No code change.
