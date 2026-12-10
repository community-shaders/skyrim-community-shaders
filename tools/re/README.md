# Reverse-engineering helpers

Small scripts used to map Skyrim SE 1.5.97 and AE 1.6.1170 for the engine threading maps
(`docs/development/engine-threading/`). They talk to Ghidra over HTTP (GhidraMCP at 127.0.0.1:8089, with the SE and AE programs
open as `/skyrim/se/SkyrimSE.exe.unpacked.exe` and `/skyrim/ae/SkyrimSE.exe.unpacked.exe`) and read the Address Library bins
through BethesdaGhidraScripts. Set `GHIDRA_SCRIPTS` to that checkout (default `~/source/repos/BethesdaGhidraScripts`). From Git
Bash set `MSYS_NO_PATHCONV=1` before passing program paths.

| Script | What |
|---|---|
| `sgids.py` | address to Address Library id and back, both runtimes |
| `address_audit.py` | every Address Library id the source uses, checked against SE, AE and AE 1.7.104's libraries ([testing.md](../../docs/development/testing.md#address-library-audit)) |
| `ghidra/rw_gh.py` | `read_memory`, `decompile_function` and C string helpers (used by the `rw_` scripts) |
| `ghidra/rw_jobtab.py ae 0x142011920 74` | dump the serving thread's `{function, name}` job table (SE: `se 0x141dee210 74`) |
| `ghidra/rw_dec.py ae <addr>...` | decompile functions |
| `ghidra/rw_ghdis.py ae <bytes> <addr>...` | disassemble with capstone from read_memory (for code Ghidra has no function for) |
| `ghidra/rw_overlap.py <run dir>` | per update: which engine frame jobs end after CS's capture and after the window's sampling start (stall-hops.csv) |
| `ghidra/rw_barrier.py <run dir>` | per update: when list 3 and list 4's pre-shadow jobs end, against the capture and the sampling |
| `ghidra/phys_*.py` | map-physics' helpers: `phys_g` (HTTP), `phys_d` (decompile or xrefs), `phys_dsm` (annotated disassembly; needs `RE_FUNCS_DIR` with `<prog>_funcs.txt`), `phys_evmap` (stage event numbers at every call of a setter or waiter), `phys_jobs` (job table), `phys_seid`, `phys_sett` (INI setting values), `phys_scan` and `phys_findptr` (byte scans of the unpacked exe under `GHIDRA_SCRIPTS/exes`) |

The run-data scripts need a cs-test run made with `CS_STALL_PROBE=1` (its `stall-hops.csv` and `stall-updates.csv`).

Ghidra trap: the AE program sometimes reports a function about 0x20 bytes from its Address Library entry, because it decompiles
the containing function. Trust the ids from `sgids.py`.
