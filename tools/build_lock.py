"""One build per build folder, with a lock Windows holds.

The lock is an open handle to <build folder>.lock, beside the folder so that deleting or copying the folder leaves it alone. The
handle shares no writing, so a second one can't be opened. Windows closes a process's handles however it ends, so a killed
holder leaves nothing stale: the file that stays behind means nothing by itself. Its text only says who holds the lock.

lab-build.py lets the build's processes inherit the handle. The lock is then free only when the last of them has ended too.

A ninja that was started without the lock is seen by the logs it holds open (writer). It opens them at its first record, so one
that has just started is not seen.
"""

import ctypes
import json
import os
import time
from ctypes import wintypes as w

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
FILE_SHARE_READ = 1
OPEN_EXISTING = 3
OPEN_ALWAYS = 4
ERROR_FILE_NOT_FOUND = 2
ERROR_PATH_NOT_FOUND = 3
ERROR_SHARING_VIOLATION = 32
INVALID_HANDLE = ctypes.c_void_p(-1).value

LOGS = (".ninja_deps", ".ninja_log")

kernel = ctypes.WinDLL("kernel32", use_last_error=True)
kernel.CreateFileW.restype = w.HANDLE
kernel.CreateFileW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, ctypes.c_void_p, w.DWORD, w.DWORD, w.HANDLE]
kernel.CloseHandle.argtypes = [w.HANDLE]
kernel.WriteFile.argtypes = [w.HANDLE, ctypes.c_char_p, w.DWORD, ctypes.POINTER(w.DWORD), ctypes.c_void_p]
kernel.SetEndOfFile.argtypes = [w.HANDLE]


def open_handle(path, access, share, how):
    """A handle, or None when another open handle rules it out. Raises OSError for anything else."""
    handle = kernel.CreateFileW(path, access, share, None, how, 0, None)
    if handle != INVALID_HANDLE:
        return handle
    error = ctypes.get_last_error()
    if error == ERROR_SHARING_VIOLATION:
        return None
    raise ctypes.WinError(error)


def writer(build):
    """The ninja log in the folder that a process has open, or None."""
    for name in LOGS:
        try:
            handle = open_handle(os.path.join(build, name), GENERIC_READ, 0, OPEN_EXISTING)
        except FileNotFoundError:
            continue
        if handle is None:
            return name
        kernel.CloseHandle(handle)
    return None


class BuildLock:
    def __init__(self, build):
        # The same folder by any path is the same lock.
        self.build = os.path.realpath(build)
        self.path = self.build + ".lock"
        self.handle = None

    def try_acquire(self, command):
        """Takes the lock if it is free. command is what others are told about the holder."""
        os.makedirs(os.path.dirname(self.path), exist_ok=True)
        self.handle = open_handle(self.path, GENERIC_WRITE, FILE_SHARE_READ, OPEN_ALWAYS)
        if self.handle is None:
            return False
        text = json.dumps({"pid": os.getpid(), "since": time.strftime("%Y-%m-%d %H:%M:%S"), "command": command}).encode()
        kernel.WriteFile(self.handle, text, len(text), ctypes.byref(w.DWORD()), None)
        kernel.SetEndOfFile(self.handle)
        return True

    def busy(self, command):
        """Takes the lock. Returns None when it holds it and no other process writes there, else who uses the folder."""
        if self.handle is None and not self.try_acquire(command):
            return self.holder()
        name = writer(self.build)
        return f"a process outside lab-build that has {name} open" if name else None

    def acquire(self, command, log=print, poll_s=1, remind_s=60):
        """Waits until this process holds the lock and nothing else writes there."""
        reminded = None
        while who := self.busy(command):
            if reminded is None or time.monotonic() - reminded >= remind_s:
                log(f"waiting: {self.build} is in use by {who}")
                reminded = time.monotonic()
            time.sleep(poll_s)

    def holder(self):
        try:
            with open(self.path, encoding="utf-8") as f:
                info = json.load(f)
            return f"{info['command']} (PID {info['pid']}, since {info['since']}) or what it started"
        except (OSError, ValueError, KeyError):
            return "another build"

    def inherit(self):
        """Lets processes this one starts hold the lock too."""
        os.set_handle_inheritable(self.handle, True)
        return self.handle

    def release(self):
        if self.handle is not None:
            kernel.CloseHandle(self.handle)
            self.handle = None
