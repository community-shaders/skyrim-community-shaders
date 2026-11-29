import sys, struct
from rw_gh import *
which = sys.argv[1]; start = int(sys.argv[2], 16); count = int(sys.argv[3])
b = mem(which, start, 16 * count)
for i in range(count):
    fn, nm = struct.unpack_from("<QQ", b, 16 * i)
    name = cstr(which, nm) if 0x140000000 <= nm < 0x150000000 else f"<{nm:#x}>"
    print(f"{start + 16*i:#x} {fn:#x} {name}")
