# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys; sys.path.insert(0,HERE); from phys_g import *
prog=sys.argv[1]; mode=sys.argv[2]
for a in sys.argv[3:]:
    print("=====",mode,a)
    print(dec(int(a,16),prog) if mode=="d" else xr(int(a,16),prog))
