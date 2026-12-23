import json

from cstest import cursor


def write(run_dir, *entries, tail=""):
    lines = [json.dumps({"time": "12:00:00.000", "caller": "", "stack": "", **entry}) for entry in entries]
    (run_dir / cursor.RECORD).write_text("\n".join(lines) + "\n" + tail, encoding="utf-8")


def check(run_dir, background=True, contract=None, **harness):
    return cursor.check_run(contract or {}, harness, run_dir, background)


def test_no_record_is_said_not_failed(tmp_path):
    found = check(tmp_path)
    assert not found["checked"] and not found["failures"] and "rebuild" in found["reason"]


def test_a_quiet_run_passes(tmp_path):
    write(tmp_path, {"api": "SetWindowPos", "focus": False, "effect": "no foreground change"}, {"api": "ClipCursor", "focus": False, "effect": "release"},
          {"api": "ShowCursor", "focus": False, "effect": "raise"}, {"api": "ShowCursor", "focus": False, "effect": "show"}, {"api": "ClipCursor", "focus": True, "effect": "confine"}, tail='{"api": "Clip')
    found = check(tmp_path)
    assert found["checked"] and found["failures"] == [] and found["took_focus"] == found["touched_unfocused"] == 0


def test_each_unfocused_touch_fails_with_its_caller(tmp_path):
    overlay = "gameoverlayrenderer64.dll+0x9F3BE"
    clip = {"api": "ClipCursor", "focus": False, "effect": "confine", "caller": overlay, "stack": f"{overlay} SSEDisplayTweaks.dll+0x2C470 USER32.dll+0x1"}
    write(tmp_path, clip, {**clip, "count": 10}, {"api": "ShowCursor", "focus": False, "effect": "hide", "caller": "SkyrimSE.exe+0x1"},
          {"api": "SetCursorPos", "focus": False, "effect": "move"}, {"api": "SetCapture", "focus": False, "effect": "capture"},
          {"api": "Acquire", "focus": False, "effect": "mouse, clip changed"})
    found = check(tmp_path)
    assert found["touched_unfocused"] == 6 and len(found["failures"]) == 5
    assert "for SSEDisplayTweaks.dll+0x2C470" in found["failures"][0]
    assert "by SkyrimSE.exe+0x1 at" in found["failures"][1]


def test_reading_the_input_unfocused_fails(tmp_path):
    keyboard = {"api": "Acquire", "caller": "SkyrimSE.exe+0x3"}
    write(tmp_path, {**keyboard, "focus": False, "effect": "not a mouse, failed"}, {**keyboard, "focus": True, "effect": "not a mouse"})
    assert check(tmp_path)["failures"] == []
    write(tmp_path, {**keyboard, "focus": False, "effect": "not a mouse"})
    found = check(tmp_path)
    assert found["read_input_unfocused"] == 1 and "read the user's input" in found["failures"][0]


def test_taking_the_focus_fails_unless_the_user_gave_it(tmp_path):
    write(tmp_path, {"api": "foreground", "focus": True, "effect": "gained by the user"},
          {"api": "SetForegroundWindow", "focus": False, "effect": "takes the foreground for the user"})
    found = check(tmp_path)
    assert found["failures"] == [] and found["focused_by_user"]
    write(tmp_path, {"api": "ShowWindow", "focus": False, "effect": "takes the foreground", "caller": "SkyrimSE.exe+0x2"}, {"api": "foreground", "focus": True, "effect": "gained"})
    found = check(tmp_path)
    assert len(found["failures"]) == 2 and "SkyrimSE.exe+0x2" in found["failures"][0] and "no call of the game's" in found["failures"][1]


def test_a_named_window_may_take_the_focus_and_the_game_still_may_not(tmp_path):
    splash = {"api": "foreground", "focus": True, "effect": "gained", "detail": "SkyLineWindow, after Chrome_WidgetWin_1"}
    gone = {"api": "foreground", "focus": False, "effect": "lost", "detail": "Chrome_WidgetWin_1, after SkyLineWindow"}
    write(tmp_path, splash, gone)
    assert len(check(tmp_path)["failures"]) == 1
    found = check(tmp_path, focus_windows=["SkyLineWindow"])
    assert found["failures"] == [] and found["took_focus"] == 0
    game = "Skyrim Special Edition"
    write(tmp_path, splash, gone, {**splash, "detail": f"{game}, after Chrome_WidgetWin_1"})
    assert len(check(tmp_path, focus_windows=["SkyLineWindow"])["failures"]) == 1
    # The game's window follows the mod's without the focus leaving the process between them.
    write(tmp_path, splash, {**gone, "detail": f"Chrome_WidgetWin_1, after {game}"})
    assert len(check(tmp_path, focus_windows=["SkyLineWindow"])["failures"]) == 1


def test_runs_that_may_take_the_focus_are_recorded_only(tmp_path):
    write(tmp_path, {"api": "foreground", "focus": True, "effect": "gained"})
    assert check(tmp_path, background=False)["exempt"] == "a focused run"
    assert check(tmp_path, cs_off=True)["exempt"]
    assert check(tmp_path, contract={"env": {"CS_WINDOW_BACKGROUND": "0"}})["exempt"]
    found = check(tmp_path, contract={"steps": [{"do": "window", "arg": "foreground"}]})
    assert found["exempt"] and found["took_focus"] == 1 and found["failures"] == []
