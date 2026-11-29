# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys,re; sys.path.insert(0,HERE); from phys_g import *
from capstone import *
md=Cs(CS_ARCH_X86,CS_MODE_64)
prog=sys.argv[1]; target=int(sys.argv[2],16)
lines=xr(target,prog).splitlines()
for l in lines:
    m=re.match(r"From ([0-9a-f]+)(?: in (\S+))? \[(\w+)\]",l)
    if not m or "CALL" not in m.group(3) and "JUMP" not in m.group(3): continue
    a=int(m.group(1),16)
    code=mem(a-0x20,0x25,prog)
    ecx=edx=None
    # scan instructions ending exactly at a
    for start in range(0,0x20):
        ins=list(md.disasm(code[start:],a-0x20+start))
        if ins and any(i.address==a for i in ins):
            for i in ins:
                if i.address>=a: break
                if i.mnemonic=="mov" and i.op_str.startswith("ecx, "): ecx=i.op_str[5:]
                if i.mnemonic=="mov" and i.op_str.startswith("edx, "): edx=i.op_str[5:]
                if i.mnemonic=="lea" and i.op_str.startswith("ecx, "): ecx=i.op_str[5:]
                if i.mnemonic=="xor" and i.op_str=="ecx, ecx": ecx="0"
                if i.mnemonic=="xor" and i.op_str=="edx, edx": edx="0"
            break
    print(hex(a),m.group(2),"ecx=",ecx,"edx=",edx)
