"""run.presents: every present of the game, from Intel's console PresentMon, beside the run (frame-timing.md).

The recorder starts when the watch first sees the game and ends with it. It writes presents.csv in the run folder: one row a
present, with the CPU start time as a date and time (the game's log uses the same local clock), the interval since the last
present (MsBetweenPresents) and since the last change on the display (MsBetweenDisplayChange). tools/cs-test/pacing.py reads
it per test segment. The console PresentMon sees presents of the user's own processes without elevation, but cannot follow the
process's exit without it (--terminate_on_proc_exit), so the recorder stops it with Ctrl+Break once the game is gone.
"""

import signal
import subprocess
from pathlib import Path

PRESENTMON = Path(r"C:\Program Files\Intel\PresentMon\PresentMonConsoleApplication\PresentMon-2.4.1-x64.exe")
PRESENTS_FILE = "presents.csv"
LOG_FILE = "presents.log"
FINISH_S = 30


class Recorder:
    """The console PresentMon for one game process, writing into the run folder."""

    def __init__(self, pid, run_dir, popen=subprocess.Popen):
        self.pid = pid
        if not PRESENTMON.exists():
            raise FileNotFoundError(f"no console PresentMon at {PRESENTMON}")
        self.log = open(Path(run_dir) / LOG_FILE, "w", encoding="utf-8")
        self.session = f"cstest-presents-{pid}"
        self.process = popen([str(PRESENTMON), "--process_id", str(pid), "--output_file", str(Path(run_dir) / PRESENTS_FILE),
                              "--date_time", "--no_console_stats", "--session_name", self.session, "--stop_existing_session"],
                             stdout=self.log, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)

    def finish(self, timeout_s=FINISH_S):
        """Stops PresentMon (Ctrl+Break, which flushes the file). Returns its exit code (None: it had to be killed)."""
        try:
            if self.process.poll() is None:
                self.process.send_signal(signal.CTRL_BREAK_EVENT)
            return self.process.wait(timeout=timeout_s)
        except (subprocess.TimeoutExpired, OSError):
            self.process.kill()
            self.process.wait()
            # A killed PresentMon leaves its trace session behind.
            subprocess.run([str(PRESENTMON), "--session_name", self.session, "--terminate_existing_session"], capture_output=True, timeout=30)
            return None
        finally:
            self.log.close()
