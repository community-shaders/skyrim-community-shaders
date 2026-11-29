# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys,re; sys.path.insert(0,HERE); from phys_g import *
from capstone import *
sys.path.insert(0, GS+r"\scripts\commonlibsse")
from address_library import AddressLibrary
al=AddressLibrary(); base=GS+r"\addresslibrary\sse"
lib={"se":al.load_bin(base+r"\version-1-5-97-0.bin"),"ae":al.load_bin(base+r"\versionlib-1-6-1170-0.bin")}
rev={k:{v:i for i,v in d.items()} for k,d in lib.items()}
names={}
SP=_os.environ.get("RE_FUNCS_DIR", ".")  # holds <prog>_funcs.txt (Ghidra function list)
def loadnames(prog):
    if prog in names: return names[prog]
    d={}
    for l in open(SP+"\\"+prog+"_funcs.txt",encoding="utf-8",errors="replace"):
        m=re.match(r"(.*) at ([0-9a-f]+)$",l.strip())
        if m: d[int(m.group(2),16)]=m.group(1)
    names[prog]=d; return d
def label(t,prog):
    i=rev[prog].get(t-0x140000000); n=loadnames(prog).get(t,"")
    return "%s%s"%(n," id%d"%i if i is not None else "")
prog=sys.argv[1]; a=int(sys.argv[2],16); n=int(sys.argv[3],0) if len(sys.argv)>3 else 0x200
md=Cs(CS_ARCH_X86,CS_MODE_64)
code=mem(a,n,prog)
for ins in md.disasm(code,a):
    extra=""
    if ins.mnemonic in("call","jmp") and ins.op_str.startswith("0x"):
        extra="   ; "+label(int(ins.op_str,16),prog)
    m=re.search(r"rip \+ (0x[0-9a-f]+)",ins.op_str)
    if m: 
        t=ins.address+ins.size+int(m.group(1),16); extra+="   ; [%s] %s"%(hex(t),label(t,prog))
    print(hex(ins.address),ins.mnemonic,ins.op_str,extra)
    if ins.mnemonic in("ret","int3") : break
