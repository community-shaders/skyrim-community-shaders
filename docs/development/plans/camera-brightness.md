# camera-brightness: does native frame brightness follow the game camera?

Lead `cambright`, 2026-12-10, branch `fix/camera-brightness` from 127acfecbc. Open-defects entry "Native frame brightness
follows the game camera, not the drawn one", found by particlecam (`plans/particle-camera.md`, "Left").

## Finding

It does not. With the drawn camera pinned and exposure settled, turning or pitching the game camera changes neither the main
target (before tonemapping) nor the frame by more than their noise, indoors and outdoors, in native Vulkan and native D3D12.
No code changed.

particle-camera's change had two causes, neither of them a camera read:

-   **Exposure still adapting.** Its `still` shot was taken 120 frames after the third-person switch that follows the `coc` and
    the torch, and the eye was still adapting: its `still` burst brightens on every frame (luma 77.2 to 77.6 in
    `pc-before3-nvk`, 79.1 to 80.0 in `pc-after2-nvk`). `turned` and `back` were taken 1-3 s later. Whole-frame luma: still
    74.1, turned 83.5, back 83.8 (`pc-before3-nvk`); 78.3, 82.7, 83.8 (`pc-after2-nvk`). Back, with the game camera turned
    back, is as bright as turned, so the step is time, not the camera.
-   **The torch's light turns with the player.** With `UnlockThirdPersonYaw` the look step turns the player too (the pinned
    shots show the body side-on), so the torch moves from the player's left to the right and relights the hall: the left wall
    darkens and the right arches, floor and stairs brighten. Game state, which every mode draws the same way.

## Method

Configs (new): `camera-brightness` (particle-camera's Dragonsreach scene) and `camera-brightness-sun` (campin's outdoor scene at
13:00, clear). Every hold waits 400-600 frames for exposure, then takes a shot and 20-frame grid bursts of the frame and of the
main target (`@main`, before tonemapping, so exposure cannot hide or cause a change). `tools/cs-test/camera_brightness.py <run>`
prints each burst's mean luma, whole frame and top third (the hall's back wall and arches, away from the body), against the
pinned burst of its round.

-   Hall, round one without a torch: pinned, 60 and 600 frames after a 90-degree yaw (1970 counts), back.
-   Hall, round two with a lit torch: the same, then the game camera pitched up and down 700 counts and level. Pitch leaves the
    player's heading and the torch where they are, so it isolates the game camera from the torch.
-   Outdoors: the game camera turned through four headings, so the sun is in front of, beside and behind it (glare, sky
    scattering and sun-facing fog are the view-dependent sun terms).

Plain D3D11 cannot pin: its drawn camera is the game camera by construction, so it has nothing to compare. Guest likewise
(`campin` is native only).

## Evidence

Burst means against the pinned burst of the round, main target and frame, whole frame and top third. The bursts' own spread
is 0.2-1% for the frame and 0.5-2.6% for the main target (the fire pit's flicker).

`camera-brightness`, `cb-final-nvk` (native Vulkan) and `cb-final-nd12` (native D3D12):

| hold | Vulkan main whole / top | Vulkan frame whole / top | D3D12 main whole / top | D3D12 frame whole / top |
| --- | --- | --- | --- | --- |
| no torch, yaw 90, 600 frames | +1.14 / +2.07% | -0.39 / -0.24% | -1.17 / -1.03% | +0.22 / +0.16% |
| no torch, back | +1.92 / +1.85% | -0.19 / -0.12% | -1.56 / -1.74% | +0.58 / +0.64% |
| torch, yaw 90, 600 frames | -2.68 / **-7.26%** | +0.56 / -1.36% | -3.15 / **-7.07%** | +0.01 / -1.74% |
| torch, back | -1.69 / -1.91% | +0.62 / +0.71% | -1.84 / -1.85% | +0.04 / +0.31% |
| torch, pitch up | -1.78 / -2.03% | +0.35 / +0.50% | -1.73 / -2.00% | +0.18 / +0.51% |
| torch, pitch down | -2.07 / -1.99% | +0.31 / +0.53% | -1.66 / -1.43% | +0.05 / +0.34% |
| torch, level | -2.05 / -2.10% | +0.93 / +1.18% | -2.70 / -2.73% | +0.18 / +0.50% |

The torch round's main-target offsets of about -2% are its pinned burst catching the flicker high: back and level, with the
game camera where it was pinned, sit at the same -2%. Only the yaw with the torch moves the top third, and a per-cell ratio map
of that pair (`cb-torch-nvk`, deleted) showed the left of the hall darker and the right brighter, around where the torch went.
Exposure partly makes up for it in the frame. The unpinned `upfree` shot at the end looks up at the roof: the pitch steps
pitch the game camera hard.

`camera-brightness-sun`, `cb-sun-nvk` and `cb-sun-nd12`: every heading within +0.8% (main) and 0.21% (frame) of pinned, the
bursts' spread 0.03-0.1%.

Runs while the configs were written (deleted) agree: no torch, yaw within 1.4%; torch, yaw -2.4 to -7% on the main target's
top third. Neither `player.unequipitem` nor `player.removeitem` from the console took the equipped torch out of the hand,
hence the round order.

## Decisions taken without the user

-   No code change: there is no game-camera input to move. The entry moves to "Checked and not a defect".
-   The configs and `camera_brightness.py` are kept as the check for any later frame input that might read the game camera.
-   The second round adds the torch rather than removing it, since the console did not remove an equipped torch.
-   No d3d11 or guest runs: neither can pin, and without a pin they have no game camera apart from the drawn one to compare.

## Left

-   particle-camera's own `still` shot comes before exposure settles; comparing its shots' brightness needs a longer wait first.
-   Once (`cb-pitch-nd12`, native D3D12, not repeated in `cb-final-nd12`) the first 700-count pitch step also turned the
    game camera's heading by about 135 degrees (the compass went from north-east to south, the player faced the pinned
    camera). Not chased: a steep third-person pitch step under late look, not frame lighting.
-   Late look sweeps (the drawn camera moving away from the game camera continuously) were not measured for brightness; the
    pinned holds cover the same camera split at rest.
