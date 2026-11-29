# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys; sys.path.insert(0,HERE); from phys_g import *
prog=sys.argv[1]
for a in sys.argv[2:]:
    a=int(a,16); n=q(a+8,prog); raw=mem(a,8,prog)
    nm=cstr(n,prog) if 0x140000000<n<0x150000000 else "?"
    print(hex(a), nm, "f=%g"%struct.unpack("<f",raw[:4])[0], "i=%d"%struct.unpack("<i",raw[:4])[0], "b=%d"%raw[0])
