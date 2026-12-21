"""Run a command with a worktree mounted as W:\\, on a drive letter only that command and its children can see.

    python tools/build-root.py <worktree> <command> [args...]

The compiler writes absolute paths into precompiled headers, objects and ninja's records, so a build folder only stays valid
where it was made. Builds that all see their worktree as W:\\ can be copied from one worktree to another (tools/seed-build.py).

Windows keeps drive letters per logon session. The command runs in a logon session of its own, so builds of different
worktrees can run at the same time. The session is the network-only kind, as `runas /netonly` makes it: the same user and
rights, with placeholder credentials that would only be used to reach other machines.

From Git Bash, set MSYS_NO_PATHCONV=1 or it rewrites arguments that contain W:/.
"""

import ctypes
import msvcrt
import os
import subprocess
import sys
from ctypes import wintypes as w

DRIVE = "W:"

LOGON_NETCREDENTIALS_ONLY = 2
CREATE_SUSPENDED = 0x4
CREATE_UNICODE_ENVIRONMENT = 0x400
CREATE_NO_WINDOW = 0x08000000
STARTF_USESHOWWINDOW = 0x1
STARTF_USESTDHANDLES = 0x100
JOB_LIMIT_KILL_ON_CLOSE = 0x2000
JOB_EXTENDED_LIMIT_INFORMATION = 9
INFINITE = 0xFFFFFFFF
DUPLICATE_SAME_ACCESS = 2


class StartupInfo(ctypes.Structure):
    _fields_ = [
        ("cb", w.DWORD),
        ("reserved", w.LPWSTR),
        ("desktop", w.LPWSTR),
        ("title", w.LPWSTR),
        ("placement", w.DWORD * 7),
        ("flags", w.DWORD),
        ("show", w.WORD),
        ("reserved2Size", w.WORD),
        ("reserved2", ctypes.c_void_p),
        ("stdin", w.HANDLE),
        ("stdout", w.HANDLE),
        ("stderr", w.HANDLE),
    ]


class ProcessInfo(ctypes.Structure):
    _fields_ = [("process", w.HANDLE), ("thread", w.HANDLE), ("pid", w.DWORD), ("tid", w.DWORD)]


class JobLimits(ctypes.Structure):
    _fields_ = [
        ("times", ctypes.c_int64 * 2),
        ("flags", w.DWORD),
        ("workingSet", ctypes.c_size_t * 2),
        ("activeProcesses", w.DWORD),
        ("affinity", ctypes.c_size_t),
        ("classes", w.DWORD * 2),
        ("io", ctypes.c_uint64 * 6),
        ("memory", ctypes.c_size_t * 4),
    ]


def inner(worktree, command):
    subprocess.check_call(["subst", DRIVE, worktree])
    os.chdir(DRIVE + "\\")
    # The command inherits the handles that run() gave this process.
    return subprocess.call(command, close_fds=False)


def make_job(kernel):
    """A job that ends its processes when its last handle closes, which Windows does when this process ends in any way."""
    kernel.CreateJobObjectW.restype = w.HANDLE
    kernel.SetInformationJobObject.argtypes = [w.HANDLE, ctypes.c_int, ctypes.c_void_p, w.DWORD]
    kernel.AssignProcessToJobObject.argtypes = [w.HANDLE, w.HANDLE]
    kernel.GetCurrentProcess.restype = w.HANDLE
    kernel.CloseHandle.argtypes = [w.HANDLE]
    job = kernel.CreateJobObjectW(None, None)
    check(job)
    limits = JobLimits(flags=JOB_LIMIT_KILL_ON_CLOSE)
    check(kernel.SetInformationJobObject(job, JOB_EXTENDED_LIMIT_INFORMATION, ctypes.byref(limits), ctypes.sizeof(limits)))
    return job


def check(ok):
    if not ok:
        raise ctypes.WinError(ctypes.get_last_error())


def end_children_with_this_process():
    """Puts this process in such a job, for the processes it starts from now on. The job's handle stays open on purpose."""
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    job = make_job(kernel)
    check(kernel.AssignProcessToJobObject(job, kernel.GetCurrentProcess()))


def run(worktree, command, inherit=()):
    """Runs the command with the worktree at W:\\ and returns its exit code. The command and its children also hold the handles in
    inherit, open, until they end."""
    if not os.path.isdir(worktree):
        print(f"build-root: no folder {worktree}", file=sys.stderr)
        return 2
    if os.path.exists(DRIVE + "\\"):
        print(f"build-root: {DRIVE} is already a drive on this PC", file=sys.stderr)
        return 2

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    advapi = ctypes.WinDLL("advapi32", use_last_error=True)
    kernel.TerminateProcess.argtypes = [w.HANDLE, w.UINT]
    kernel.ResumeThread.argtypes = [w.HANDLE]
    kernel.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
    kernel.GetExitCodeProcess.argtypes = [w.HANDLE, ctypes.POINTER(w.DWORD)]
    kernel.DuplicateHandle.argtypes = [w.HANDLE, w.HANDLE, w.HANDLE, ctypes.POINTER(w.HANDLE), w.DWORD, w.BOOL, w.DWORD]
    kernel.GetPriorityClass.argtypes = [w.HANDLE]
    advapi.CreateProcessWithLogonW.argtypes = [
        w.LPCWSTR, w.LPCWSTR, w.LPCWSTR, w.DWORD, w.LPCWSTR, w.LPWSTR, w.DWORD,
        ctypes.c_void_p, w.LPCWSTR, ctypes.POINTER(StartupInfo), ctypes.POINTER(ProcessInfo),
    ]  # fmt: skip

    # Stopping this process stops the whole build.
    job = make_job(kernel)

    # A process made for another logon session gets a console of its own, which must not open a window: the show value stays 0, hidden.
    startup = StartupInfo(cb=ctypes.sizeof(StartupInfo), flags=STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW)
    startup.stdin, startup.stdout, startup.stderr = (msvcrt.get_osfhandle(fd) for fd in (0, 1, 2))
    for handle in (startup.stdin, startup.stdout, startup.stderr):
        os.set_handle_inheritable(handle, True)

    # cl and link share a PDB server between processes; one started under another worktree's W: would open the wrong files.
    variables = dict(os.environ, _MSPDBSRV_ENDPOINT_=f"build-root-{os.getpid()}")
    environment = ctypes.create_unicode_buffer("".join(f"{k}={v}\0" for k, v in variables.items()) + "\0")
    line = subprocess.list2cmdline([sys.executable, os.path.abspath(__file__), "--inner", worktree, *command])
    # A process made for another logon session does not inherit the priority.
    flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | kernel.GetPriorityClass(kernel.GetCurrentProcess())
    process = ProcessInfo()
    check(
        advapi.CreateProcessWithLogonW(
            "build", "local", "unused", LOGON_NETCREDENTIALS_ONLY, sys.executable, ctypes.create_unicode_buffer(line),
            flags, environment, os.getcwd(), ctypes.byref(startup), ctypes.byref(process),
        )
    )  # fmt: skip
    if not kernel.AssignProcessToJobObject(job, process.process):
        error = ctypes.get_last_error()
        kernel.TerminateProcess(process.process, 1)
        raise ctypes.WinError(error)
    # A process made for another logon session inherits no handles, so they are put into it before it runs.
    this = kernel.GetCurrentProcess()
    for handle in inherit:
        check(kernel.DuplicateHandle(this, handle, process.process, ctypes.byref(w.HANDLE()), 0, True, DUPLICATE_SAME_ACCESS))
    kernel.ResumeThread(process.thread)
    kernel.WaitForSingleObject(process.process, INFINITE)
    code = w.DWORD()
    check(kernel.GetExitCodeProcess(process.process, ctypes.byref(code)))
    # Ends what the command left running, such as a PDB server.
    kernel.CloseHandle(job)
    return code.value


def main():
    if len(sys.argv) > 3 and sys.argv[1] == "--inner":
        return inner(sys.argv[2], sys.argv[3:])
    if len(sys.argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    return run(os.path.abspath(sys.argv[1]), sys.argv[2:])


if __name__ == "__main__":
    sys.exit(main())
