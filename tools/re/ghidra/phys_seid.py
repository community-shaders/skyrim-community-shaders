# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys,re; sys.path.insert(0,HERE); from phys_g import *
sys.path.insert(0, GS+r"\scripts\commonlibsse")
from address_library import AddressLibrary
al=AddressLibrary(); base=GS+r"\addresslibrary\sse"
se=al.load_bin(base+r"\version-1-5-97-0.bin"); ae=al.load_bin(base+r"\versionlib-1-6-1170-0.bin")
rae={v:k for k,v in ae.items()}
for a in sys.argv[1:]:
    A=int(a,16)
    try: t=get("disassemble_function","ae",address=hex(A)).splitlines()[:2]
    except Exception as e: t=[str(e)]
    m=re.search(r"RELOCATION_ID\((\d+), (\d+)\)"," ".join(t))
    aeid=rae.get(A-0x140000000)
    if m:
        s=int(m.group(1)); print(a,"AE",aeid,"SE",s,hex(0x140000000+se[s]) if s in se else "?")
    else: print(a,"AE",aeid,"SE ?", t[0][:80] if t else "")
