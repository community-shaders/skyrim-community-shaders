# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys,re,struct,bisect
prog=sys.argv[1]; pat=bytes.fromhex(sys.argv[2]) if len(sys.argv)>2 else None
exe=GS+r"\exes\skyrim\%s\SkyrimSE.exe.unpacked.exe"%prog
d=open(exe,"rb").read()
pe=struct.unpack_from("<I",d,0x3c)[0]; ns=struct.unpack_from("<H",d,pe+6)[0]; opt=struct.unpack_from("<H",d,pe+20)[0]
secs=[]
for i in range(ns):
    o=pe+24+opt+i*40; name=d[o:o+8].rstrip(b"\0"); vs,va,rs,ra=struct.unpack_from("<IIII",d,o+8); secs.append((name,va,vs,ra,rs))
SP=_os.environ.get("RE_FUNCS_DIR", ".")  # holds <prog>_funcs.txt (Ghidra function list)
fn=[]
for l in open(SP+"\\"+prog+"_funcs.txt",encoding="utf-8",errors="replace"):
    m=re.match(r"(.*) at ([0-9a-f]+)$",l.strip())
    if m: fn.append((int(m.group(2),16),m.group(1)))
fn.sort(); fa=[x[0] for x in fn]
def owner(a):
    i=bisect.bisect_right(fa,a)-1; return fn[i] if i>=0 else (0,"?")
text=[s for s in secs if s[0]==b".text"][0]
_,va,vs,ra,rs=text; t=d[ra:ra+rs]
res={}
for m in re.finditer(re.escape(pat) if pat else b"",t):
    a=0x140000000+va+m.start(); o=owner(a); res.setdefault(o,[]).append(a)
for o,l in sorted(res.items()): print(hex(o[0]),o[1],[hex(x) for x in l])
