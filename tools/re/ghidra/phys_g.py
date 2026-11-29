# map-physics helper (2026-11-29), copied from the session scratchpad. Ghidra over HTTP at 127.0.0.1:8089.
import os as _os
GS = _os.environ.get("GHIDRA_SCRIPTS", _os.path.join(_os.path.expanduser("~"), "source", "repos", "BethesdaGhidraScripts"))
HERE = _os.path.dirname(_os.path.abspath(__file__))
import json,sys,urllib.request,urllib.parse,struct
G="http://127.0.0.1:8089"
P={"ae":"/skyrim/ae/SkyrimSE.exe.unpacked.exe","se":"/skyrim/se/SkyrimSE.exe.unpacked.exe"}
def get(ep,prog="ae",**kw):
    kw["program"]=P[prog]
    u=G+"/"+ep+"?"+urllib.parse.urlencode(kw)
    return urllib.request.urlopen(u,timeout=120).read().decode("utf-8","replace")
def mem(a,n,prog="ae"):
    return bytes(json.loads(get("read_memory",prog,address=hex(a),length=n))["data"])
def cstr(a,prog="ae"):
    b=mem(a,96,prog); return b.split(b"\0")[0].decode("latin1")
def q(a,prog="ae"): return struct.unpack("<Q",mem(a,8,prog))[0]
def dec(a,prog="ae"): return get("decompile_function",prog,address=hex(a) if isinstance(a,int) else a)
def xr(a,prog="ae"): return get("get_xrefs_to",prog,address=hex(a) if isinstance(a,int) else a)
