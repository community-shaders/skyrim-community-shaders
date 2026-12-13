# Menu control API

Other SKSE plugins can use the menu and effect controls without sending keyboard
input. Include `src/Menu/ControlAPI.h` and use `GetProcAddress` with
`CSMenuAPI::kExportName` on the loaded shader DLL. Cast the export to
`CSMenuAPI::GetInterface` and call it with `CSMenuAPI::kRevision`. Check for a
missing export or a null interface before using it.

| Action | Active state |
| --- | --- |
| `MainMenu` | Main shader menu is open |
| `Editor` | CS Editor is open |
| `Overlay` | Performance overlay is enabled |
| `Effects` | Global shader effects are enabled |
| `Effects11` | Effects 11 is the selected post-processing pipeline |
| `Effects11Editor` | Standalone Effects 11 editor is open |

`GetState` reports the last render frame's state. `Unavailable` means the
first frame has not been processed or the action is not available. Use
`RequestActive` to open, close, enable, or disable an action. A true result
means the request was queued, not that the UI has already changed. Check
`GetState` on a later frame; normal setup and editor guards still apply.

`SetHotkeyEnabled` changes the native input gate for that action immediately
without changing its saved binding. Restore the gate when handing the shortcut
back. `IsHotkeyEnabled` reads the gate, not whether a key is assigned. The
gate does not change Escape behavior, command palette actions, or API requests.
