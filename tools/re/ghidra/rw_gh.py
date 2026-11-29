import urllib.request, json, sys, struct
PROG = {"ae": "/skyrim/ae/SkyrimSE.exe.unpacked.exe", "se": "/skyrim/se/SkyrimSE.exe.unpacked.exe"}
def get(which, ep, **kw):
    q = "&".join(f"{k}={v}" for k, v in kw.items())
    return urllib.request.urlopen(f"http://127.0.0.1:8089/{ep}?{q}&program={PROG[which]}", timeout=60).read().decode()
def mem(which, addr, n):
    j = json.loads(get(which, "read_memory", address=hex(addr), length=n))
    return bytes(j["data"])
def cstr(which, addr):
    b = mem(which, addr, 96)
    return b.split(b"\0")[0].decode("latin1")
def fname(which, a):
    try:
        return get(which, "get_function_by_address", address=hex(a)).splitlines()[0].replace("Function: ", "").split(" at ")[0]
    except Exception as e:
        return "?"
