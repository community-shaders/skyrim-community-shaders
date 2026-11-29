# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys; sys.path.insert(0,HERE); from phys_g import *
start=int(sys.argv[1],16); end=int(sys.argv[2],16); prog=sys.argv[3]
b=mem(start,end-start,prog)
for i in range(0,len(b),16):
    f,n=struct.unpack("<QQ",b[i:i+16])
    nm=cstr(n,prog) if 0x140000000<n<0x150000000 else hex(n)
    print(hex(start+i),hex(f),nm)
