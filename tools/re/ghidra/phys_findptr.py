# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import sys,struct
prog=sys.argv[1]
exe=GS+r"\exes\skyrim\%s\SkyrimSE.exe.unpacked.exe"%prog
d=open(exe,"rb").read()
pe=struct.unpack_from("<I",d,0x3c)[0]; ns=struct.unpack_from("<H",d,pe+6)[0]; opt=struct.unpack_from("<H",d,pe+20)[0]
secs=[]
for i in range(ns):
    o=pe+24+opt+i*40; name=d[o:o+8].rstrip(b"\0"); vs,va,rs,ra=struct.unpack_from("<IIII",d,o+8); secs.append((name,va,vs,ra,rs))
def va2off(v):
    r=v-0x140000000
    for n,va,vs,ra,rs in secs:
        if va<=r<va+rs: return ra+r-va
def off2va(o):
    for n,va,vs,ra,rs in secs:
        if ra<=o<ra+rs: return 0x140000000+va+o-ra
mode=sys.argv[2]
if mode=="str":
    s=sys.argv[3].encode()+b"\0"; i=d.find(s)
    while i>=0:
        sva=off2va(i); print("string",hex(sva))
        p=struct.pack("<Q",sva); j=d.find(p)
        while j>=0:
            v=off2va(j); val=d[j-8:j]
            print("  ptr at",hex(v),"setting value at",hex(v-8),"bytes",val.hex(), "i=",struct.unpack("<i",val[:4])[0],"f=",struct.unpack("<f",val[:4])[0])
            j=d.find(p,j+1)
        i=d.find(s,i+1)
