# idaudit: an Address Library id audit before the game runs

Lead idaudit, 2026-12-10, base 7d3dc3d4c0 (feat/render-camera), branch test/address-audit.

## Why

Decision 492: `BloodSplatter::kFlarePoint` gave only an AE id, `Engine::Offset` gave it to 1.7.104 too, and the 1.7.104 Address
Library lacks it, so CommonLib stopped the game at the first world frame. ae17 found it by a hand scan. Nothing checked ids before
a game run.

## What

- `tools/re/address_audit.py` extracts every id the source uses, per runtime, and checks it against SE 1.5.97's, AE 1.6.1170's
  and AE 1.7.104's libraries (formats 1, 2 and 5; the header version must match the runtime). Forms, fallback rules and the
  unread-use rule are in its docstring and in `docs/development/testing.md`, "Address Library audit".
- Library paths come from `--library-dir`, `--se/--ae/--ae17` or `CS_ADDRESS_LIBRARY`; with none it says where to point it and
  exits 2 (`--skip-missing` checks the forms only).
- Wired: `cs-test stage` (worktree mode) runs the staged worktree's audit against the instance's `Address Library for SKSE
  Plugins` mod and refuses the stage on a miss (`--no-address-audit` skips); the `address-audit` pre-commit hook; and
  `tests/test_address_audit.py` in PR Python tests (forms on every PR, the ids where `CS_ADDRESS_LIBRARY` is set).

## Decisions

- Fail closed: a lookup whose id the tool cannot read is an error ("unread"), so a new form gets added to the tool rather than
  slipping past it. The few bare `REL::ID(n)` and struct tables are listed by hand (`BARE_IDS`, `TABLES`), each with the branch
  or gate that picks its runtimes.
- Helpers are found by parameter names (`a_se`, `a_ae`, `a_ae1799`, template `Se`/`Ae`) and must reach an id lookup: this
  catches `Global`, `At`, `Fn`, `Resolve`, `ResolveID` and the rest, and leaves out RenderScene's `Point(a_se, a_ae, a_ae17)`,
  whose arguments are offsets. Helper calls with non-literal ids are not read (Engine::At and others share the names).
- SWF's tables are checked per runtime; the 1.7.104 table keeps AE's members except those it replaces (`i.callSites[...]`). A
  SWF miss only leaves a family off, but it is reported like any other.
- CommonLib's own ids are reported with `--commonlib` only: 1276 of its ids are missing from AE 1.6.1170's library as well as
  from 1.7.104's, so they are functions nobody calls; a call-graph check is out of scope.
- The stage refuses on a miss rather than warning: an AE instance staging a build with a 1.7.104-only miss still fails, which is
  the point (the lab sees it before the 1.7.104 instance runs it).
- CI has no libraries (not in the repo, not redistributable), so CI checks forms only.

## Results on 7d3dc3d4c0

2898 id uses, 6298 runtime lookups (src, include and SWF's tables), 0 missing, 0 unread. On e38c0396e1~1 (before decision 492)
the audit reports `BloodSplatter.h:31: AE 1.7.104 has no id 106384 (Engine::Offset)` and the stage hook refuses it. A naive scan
of every 5-6 digit number in src found no id the audit does not read, apart from AE_CHECK's pre-1.6.1130 id.

## Left

- Helper calls whose ids are variables or named constants are not read; neither are ids built at run time.
- CommonLib ids the source reaches through RE:: calls are not attributed (would need a call graph).
- No game run: tool and harness change only.
