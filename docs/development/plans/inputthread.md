# Input thread (presentation interpolation, phase 1)

Lead notes for phase 1 of [presentation-interpolation.md](presentation-interpolation.md) section 1. Branch `feat/input-thread`.

## Raw Input against stock DirectInput (the plan's open question)

Tested first, without focus, with a standalone DirectInput 8 program (source:
`<session scratchpad>/inputthread/ritest/ritest.cpp`, 2026-12-02, Windows 11 26300). It creates a DI8 mouse, acquires it,
and prints `GetRegisteredRawInputDevices` after each step.

| Step | Mouse (page 1, usage 2) Raw Input target |
|---|---|
| DI8 mouse created, cooperative level set | none |
| `Acquire` (non-exclusive, background) | DirectInput's hidden window, class `DIEmWin`, flags `RIDEV_INPUTSINK` |
| our `RegisterRawInputDevices` (message-only window, `RIDEV_INPUTSINK`) | ours: DirectInput's registration is replaced |
| `Acquire` again while acquired (returns `S_FALSE`) | still ours |
| `Unacquire` | **none**: DirectInput removes the mouse registration, ours included |
| `Acquire` again | `DIEmWin` again: DirectInput takes it back |
| our registration, then `Unacquire` + `Release` of a never-acquired device | still ours |

DirectInput reads the mouse from `WM_INPUT` on `DIEmWin`, and a process has one target per device class, so our
registration silences DirectInput's mouse. The exclusive-foreground mode the game uses (`SetCooperativeLevel(..., 5)`)
cannot be acquired without focus, so its flags were not seen. `dinput8.dll` has one Raw Input path (`DIEmWin`), and
this note assumes exclusive mode uses it too.

Where the stock game acquires the mouse (Ghidra, SE): `BSDirectInputManager::GetDeviceState` (SE 0x140c16650) calls
`Acquire`, then `Poll`, then `GetDeviceState`. It has one caller, `BSWin32MouseDevice::Poll` +0x5F, which is the tap's call site.
`Initialize` creates the device and sets the cooperative level without acquiring. `Shutdown` goes through `ReleaseDevice`
(`Unacquire`, `Release`). `ClearInputState` (vtable slot 8) only zeroes the states. Reinitialize is Shutdown plus Initialize.
No focus or menu path acquires the mouse.

**Which case the stock game lands in:** with the game's read served from the input thread, the game never acquires the
mouse. DirectInput never registers, so it never takes the registration, and `Unacquire` at release is harmless. If the game
did read the device itself (the old tap), every focus regain would acquire again and take the registration. The thread
still checks once a second for other registrants (another mod).

## Design as built

- `src/Input/InputThread.{h,cpp}`: one above-normal thread with a message-only window, mouse Raw Input (`RIDEV_INPUTSINK`,
  never `RIDEV_NOLEGACY`). 64-bit totals for x, y and wheel. Buttons come from the report's transitions. Counts are taken
  only while a window of this process is in the foreground. Absolute-mode reports become deltas, with the fraction carried
  over. Gamepad: `XInputGetState` (xinput1_4, then 1_3, then 9_1_0, loaded at run time) every 1 ms while a pad is connected,
  and a scan of empty slots once a second. The thread keeps the right stick and its time-integral, held constant between
  polls. A high-resolution waitable timer paces the 1 ms polls; mouse reports wake the thread at once.
- `src/Input/Seqlock.h`: one writer, any number of readers that never block.
- Registration check once a second. A lost or taken registration is logged once per taker class and taken back. After 3
  losses in 60 s, or if re-registering fails, the thread switches to reading the game's DirectInput mouse itself at 1 kHz
  (logged once, shown in the Debug section).
- Cursor confinement copies DirectInput's exclusive mode with `ClipCursor` to the game window's client rect. It is on only
  while the game's window is in the foreground, the OS cursor is hidden (`GetCursorInfo`), the game is not paused or frozen,
  and `bBackgroundMouse` is off. It is released otherwise, on focus loss, and at exit (`atexit`). Counts are shown in the
  Debug section.
- `InputTap`: the `MouseRead` thunk fills `DIMOUSESTATE2` from the thread's totals (counts since the game's last read,
  wheel in z, buttons while in the foreground) and makes no device call. The menu's wheel (`Hooks.cpp`
  `RecordDirectInputWheelDelta`, reading `dInputNextState.z`) keeps working. `Read()` is lock-free: the thread's totals plus
  a seqlock block written at the game's poll (counts given, virtual counts, pad gain). The mutex and the render thread's
  device read are gone.
- Gamepad look between polls: at each poll, `LateLook::OnPollDispatched` calls `InputTap::ConsumePad` with the counts the
  game applied (zero when the stick gave none). The gain is those counts over the stick's integral since the previous poll.
  `Read()` adds gain times the integral since the last poll. A dead-zone stick applies nothing, so its gain is 0 and nothing
  drifts. The residual monitor covers the response-curve error.
- `ConsumeVirtual` stays separate (the "look" command). The new test command `mouse <x>[,<y>]` / `mouse rate:<x>[,<y>]`
  injects counts into the thread's totals, past the foreground gate, so unconsumed counts exist between polls without focus.
  New config `camfix-device`.

## Runs (stage inputthread, background, Whiterun save)

| Run | Config | Result |
|---|---|---|
| 1202-221739 dev1 | native-vulkan+camfix-device+camfix | passed; counts reach the game through its mouse read; late look corrected 2800 renders, mean 1.18 deg; residual 0.000 mean, 0.001 max over 1232 updates |
| 1202-222211 v1 | native-vulkan+camfix-turn+camfix | passed; residual 0.000 / 0.001 over 967 updates |
| 1202-222336 v1 | native-vulkan+latency-look+camfix, probe | passed; residual 0.000 / 0.001; drawn camera 10.3 ms p50 (load from other leads' builds) |
| 1202-223002 / 223108 ab | the same, base (inputthread-base: the base's tap, same DLL otherwise) / input thread | drawn camera p50 (min-max) **7.3 (2.7-22.0)** base, **5.0 (1.3-9.1)** input thread; the base run saw CPUs saturated by builds |
| 1202-222437 v1 | native-vulkan+first-person-switch | passed |
| 1202-222619 / 222721 v1 | native-vulkan+update-cap30 / update-cap240 | passed |
| 1202-223239 / 223356 v1 | guest-quick, d3d11+quick | passed; no input thread or tap in either log |

No run logged a lost registration or a fallback. Nothing in the process had registered Raw Input when the thread started.
The 4.1 ms reference (rel-camfix.md) was measured on a quiet machine. This round's machine is shared, so compare against
the same-base A/B, not against the reference.

## Left

- Real devices, focus, alt-tab and the menu wheel need a hand check (below).
- Exclusive mode's Raw Input flags were not seen (that needs focus). The code does not depend on them.
- The gamepad's between-poll turn is untested without a pad. Its gain is 0 with no pad, so it does nothing then.

## For the user (by hand, focused, real devices; native mode, Camera Latency Fix with Late Look on)

1. Mouse look in first and third person: slow turns, fast flicks, stops. It should feel the same or smoother, with no
   jumps and no snap-back.
2. Mouse buttons (attack, block, side buttons if bound) and the wheel: zoom in third person, scroll in the inventory.
3. The CS menu: the cursor moves and clicks; the wheel scrolls lists and sliders.
4. Game menus (inventory, map, console): the cursor and clicks work; drag and zoom the map.
5. Alt-tab out and back at least four times within a minute. The mouse must work every time. The CS menu's Camera Latency
   Fix Debug section should still say "Mouse source: Raw Input" with "registration lost: 0", and the log should have no
   "falls back to DirectInput" line.
6. With two monitors: in game, push the mouse hard toward the other monitor and click. The game keeps focus, because the
   cursor is confined. Open a pause menu or alt-tab: the cursor is released ("released" count in the Debug section).
7. Gamepad: right-stick look in both views, including releases and direction changes. There should be no overshoot. Late
   look must not turn itself off, and the residual should stay near 0. The Debug section shows "Gamepad: connected" and
   a rising "polls with a gamepad gain" count.
8. Switch between the mouse and the pad mid-turn.

## Proposed decision-log line

Input thread (phase 1): mouse by Raw Input on a message-only window, the game's mouse read served from it with no device
call (the engine's only mouse Acquire is in that read, so DirectInput never takes the registration). Retake on loss, with
the DirectInput 1 kHz fallback after 3 losses a minute. Cursor confined with ClipCursor in place of exclusive mode. XInput
polled every 1 ms; gamepad look between polls = last poll's gain x stick integral.
