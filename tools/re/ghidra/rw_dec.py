import sys
from rw_gh import *
which = sys.argv[1]
for a in sys.argv[2:]:
    print("=====", a)
    print(get(which, "decompile_function", address=a)[:int(__import__("os").environ.get("DECN","3000"))])
