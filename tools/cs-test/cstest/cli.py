"""The command line: python tools/cs-test/cs_test.py <command> ..."""

import argparse
import sys

from . import commands, holds, locks
from .paths import default_paths
from .schema import ConfigError


def _common(parser):
    parser.add_argument("--set", dest="sets", action="append", default=[], metavar="KEY=VALUE",
                        help="a config value that wins over the files (repeatable): dclf.cull=frustum, run.timeout_s=120")
    parser.add_argument("--label", help="a label for the run folder and summary")
    parser.add_argument("--stage", help="the staged build to run (same as --set build.stage=NAME)")
    parser.add_argument("--dry-run", action="store_true", help="resolve and print the config and its difference from base; touch nothing")
    parser.add_argument("--wait", type=int, default=0, metavar="S", help="wait up to S seconds for a free lab slot (default: refuse)")
    parser.add_argument("--slots", type=int, metavar="N", help="how many lab slots runs share (default: CS_TEST_SLOTS, else <root>/lab/settings.json, else 3)")
    parser.add_argument("--hold-owner", metavar="NAME", help="a timing run's hold owner (default: CS_TEST_HOLD_OWNER, else the stage name)")
    parser.add_argument("--no-hold", action="store_true", help="a timing run takes no timing hold")


def build_parser():
    parser = argparse.ArgumentParser(prog="cs-test", description="Automated Community Shaders game runs, several at once, in lab copies of the game.")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("stage", help="stage a worktree's build (or an AIO folder) as MO2 mod 'CS AB <name>'")
    p.add_argument("source", help="a worktree (build/<preset>, package, features) or an AIO folder")
    p.add_argument("--name", required=True)
    p.add_argument("--preset", default="Dev-Fast", help="the build folder under build/ (default Dev-Fast)")
    p.add_argument("--base-aio", help="an AIO folder for the files a DLL build lacks, the first time a name is staged")
    p.add_argument("--pad", type=int, default=0, help="empty files that make usvfs grow its table before the game starts")
    p.add_argument("--pdb", action="store_true", help="AIO mode: copy PDBs too")
    p.add_argument("--no-address-audit", action="store_true",
                   help="worktree mode: stage without checking the source's Address Library ids against the instance's libraries")
    p.add_argument("--wait", type=int, default=0, metavar="S", help="wait up to S seconds while a run copies this stage (default: refuse)")

    p = sub.add_parser("run", help="one game run of a config ('a+b' composes)")
    p.add_argument("config")
    _common(p)

    p = sub.add_parser("sweep", help="a base run, then one run per varied key")
    p.add_argument("config")
    p.add_argument("--base", action="append", default=[], help="assignments for every run, comma-separated: \"features.*=false\"")
    p.add_argument("--vary", action="append", required=True, help="keys or globs, comma-separated: features.Skylighting,features.ScreenSpaceGI or features.*")
    p.add_argument("--mode", choices=["on-one", "off-one"], default="on-one", help="on-one: each run turns one key on; off-one: one key off")
    _common(p)

    p = sub.add_parser("rate", help="how often an outcome happens with a condition and without: alternating runs, Fisher's exact p")
    p.add_argument("config")
    p.add_argument("--condition", required=True, metavar="ASSIGNMENTS",
                   help="assignments for the condition's runs, comma- or space-separated: an UPPER_CASE switch "
                        "(ORG_FRAME_PLACEMENT_PAD=64) or a config key (org.frame_placement=false)")
    p.add_argument("--control", default="", metavar="ASSIGNMENTS", help="assignments for the control's runs (default: none)")
    p.add_argument("-n", type=int, default=10, help="runs per side (default 10): 2n in all")
    p.add_argument("--first", choices=["condition", "control"], default="condition", help="the side of the first run (default condition)")
    p.add_argument("--outcome", default="hang", help="what a run is scored for: hang (default), fail (any outcome but passed) "
                                                     "or line:<regex> (a line of the run's CommunityShaders.log)")
    p.add_argument("--stop-at-p", type=float, metavar="P", help="stop once p < P, with at least 2 counted runs per side")
    p.add_argument("--busy-s", type=float, default=0.5, metavar="S",
                   help="hang outcome: a run whose CPUs other processes saturated for S seconds or more is left out and run again "
                        "(default 0.5; a negative value counts every run)")
    _common(p)

    p = sub.add_parser("compare", help="two runs: outcome, config, milestones, error kinds, shots, memory")
    p.add_argument("a")
    p.add_argument("b")
    p.add_argument("--no-shots", action="store_true")
    p.add_argument("--no-memory", action="store_true")

    sub.add_parser("status", help="the lab's slots, locks and runs")

    p = sub.add_parser("restore", help="put back the MO2 CS mod the old MO2 harness swapped out (lab runs change nothing)")
    p.add_argument("--journal-only", action="store_true", help="kept for old callers: does the same")

    p = sub.add_parser("schema", help="copy the game's switch dump to switches.json, the schema (after 'run list-switches')")
    p.add_argument("dump", nargs="?", help="the dump (default: the newest run folder's CommunityShaders-Switches.json)")
    p.add_argument("--out", help="where to write it (default: tools/cs-test/switches.json)")

    p = sub.add_parser("ref", help="reference shots: accept a run's shots, check shots against references, list them")
    refs = p.add_subparsers(dest="ref_command", required=True)
    r = refs.add_parser("accept", help="make a passed run's shots the references for its config (refs.json and <root>/refs)")
    r.add_argument("run")
    r.add_argument("--shot", action="append", help="only this shot (repeatable; default: the config's expect.shot_refs, else every shot)")
    r = refs.add_parser("check", help="compare shots with references, as a run's check does")
    r.add_argument("shot", help="a run (its shots against refs.json) or a PNG")
    r.add_argument("--against", help="a PNG, a run (its shot of the same name) or a refs.json key such as native-vulkan+quick/start")
    refs.add_parser("list", help="the references in refs.json")

    p = sub.add_parser("hold", help="the lab's timing hold: lab builds wait while a timing run holds it")
    hold = p.add_subparsers(dest="hold_command", required=True)
    h = hold.add_parser("take", help="take the hold (refused while another owner holds it)")
    h.add_argument("--owner", required=True)
    h.add_argument("--minutes", type=int, required=True, help=f"how long, at most {holds.MAX_MINUTES}")
    h.add_argument("--reason", default="")
    h.add_argument("--pid", type=int, help="a process the hold lives with: the hold ends when it ends (default: none)")
    h = hold.add_parser("release", help="release the owner's hold")
    h.add_argument("--owner", required=True)
    hold.add_parser("status", help="the current hold and who waits for it")
    h = hold.add_parser("wait", help="block until no other owner holds the lab")
    h.add_argument("--owner", default="", help="the waiter's name, shown in the queue (its own hold does not block it)")
    h.add_argument("--why", default="wait", help="shown in the queue: build, run, ...")

    p = sub.add_parser("roster", help="the director's list of leads (<root>/lab/active-leads.txt)")
    roster = p.add_subparsers(dest="roster_command")
    r = roster.add_parser("set", help="add or change a lead")
    r.add_argument("name")
    r.add_argument("state", choices=holds.ROSTER_STATES)
    r.add_argument("note", nargs="?", default="")

    p = sub.add_parser("check-schema", help="compare switches.json with the game's switch dump")
    p.add_argument("dump", nargs="?", help="the dump (default: the newest run folder's CommunityShaders-Switches.json)")
    return parser


def main(argv=None):
    args = build_parser().parse_args(argv)
    paths = default_paths()
    try:
        if args.command == "stage":
            from .stage import stage

            # A run copies a stage into its slot under the same lock, so it never copies half a stage.
            lock = locks.Lock(paths.locks / f"stage-{args.name}.lock", f"stage {args.name}")
            lock.acquire(args.wait)
            try:
                manifest = stage(paths, args.source, args.name, args.preset, args.base_aio, args.pad, args.pdb,
                                 audit=not args.no_address_audit)
            finally:
                lock.release()
            cs = (manifest.get("git") or {}).get("cs") or {}
            print(f"Staged {args.name} from {manifest['source']} ({manifest['mode']}): DLL {manifest['dll']['mtime']} "
                  f"sha256 {manifest['dll']['sha256'][:12]}" + (f", git {cs.get('sha', '')[:10]}{' dirty' if cs.get('dirty') else ''}" if cs else "")
                  + (f", shaders +{manifest['shaders']['copied']} -{manifest['shaders']['deleted']}" if "shaders" in manifest else ""))
            return 0
        if args.command == "run":
            from .runner import run

            result = run(paths, args.config, args.sets, args.label, args.stage, args.dry_run, wait_lock=args.wait, slots=args.slots,
                         hold_owner=args.hold_owner, use_hold=not args.no_hold)
            return 0 if result.get("outcome") in ("passed", "dry-run") else 1
        if args.command == "sweep":
            rows = commands.sweep(paths, args.config, args.base, args.vary, args.mode, args.sets, args.label, args.stage, args.dry_run, args.wait, args.slots,
                                  hold_owner=args.hold_owner, use_hold=not args.no_hold)
            return 0 if all(r.get("outcome") in ("passed", "dry-run") for _, r in rows) else 1
        if args.command == "rate":
            summary = commands.rate(paths, args.config, args.condition, args.control, args.n, args.outcome, args.first, args.stop_at_p,
                                    args.sets, args.label, args.stage, args.dry_run, args.wait, args.slots,
                                    hold_owner=args.hold_owner, use_hold=not args.no_hold,
                                    busy_s=None if args.busy_s < 0 else args.busy_s)
            return 0 if summary.get("dry_run") or not summary.get("stopped", "").startswith("run ") else 1
        if args.command == "compare":
            commands.compare(paths, args.a, args.b, shots=not args.no_shots, memory=not args.no_memory)
            return 0
        if args.command == "status":
            commands.status(paths)
            return 0
        if args.command == "restore":
            return 0 if commands.restore(paths) else 1
        if args.command == "schema":
            return 0 if commands.write_schema(paths, args.dump, args.out) else 1
        if args.command == "ref":
            return commands.ref(paths, args)
        if args.command == "hold":
            return commands.hold(paths, args)
        if args.command == "roster":
            return commands.roster(paths, args)
        if args.command == "check-schema":
            return 0 if commands.check_schema(paths, args.dump) == 0 else 1
    except (ConfigError, locks.LockError, holds.HoldError) as error:
        print(f"error: {error}")
        return 2
    except Exception as error:  # noqa: BLE001 - one readable line for the expected failures below
        from .lab import LabError
        from .mo2 import Mo2Error
        from .stage import StageError

        if isinstance(error, (StageError, Mo2Error, LabError)):
            print(f"error: {error}")
            return 2
        raise
    return 0


if __name__ == "__main__":
    sys.exit(main())
