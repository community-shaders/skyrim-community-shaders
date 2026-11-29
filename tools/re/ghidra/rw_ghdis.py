import sys, capstone
from rw_gh import *
which = sys.argv[1]; n = int(sys.argv[2])
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
for a in sys.argv[3:]:
    a = int(a, 16); print("=====", hex(a))
    for i in md.disasm(mem(which, a, n), a):
        print(f"{i.address:x}: {i.mnemonic} {i.op_str}")
        if i.mnemonic in ("ret", "int3") or (i.mnemonic == "jmp" and n < 200): break
