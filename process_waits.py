"""Bounded waits for the check scripts of the examples: they judge a program, never how fast the host starts it.

A wait that begins when a process is launched also counts the host starting it, and a busy Windows host has taken
17 s for a binary it had never run. So the start has a wait of its own, START_SECONDS, and the program's begins once
it has shown that it runs. A CTest entry whose script waits here keeps its TIMEOUT above the sum of the script's
waits: the script then reports what it saw before CTest ends it.
"""

import subprocess
import threading
import time

START_SECONDS = 30


class DidNotEnd(AssertionError):
    """The program was still running when its wait was over. The message says what is known, and what it wrote."""


def run_to_end(command, run_seconds, **popen):
    """Run `command` to its end: START_SECONDS for its first line, then `run_seconds` for the rest."""
    launched = time.monotonic()
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="backslashreplace", **popen)
    written = {process.stdout: [], process.stderr: []}
    heard = threading.Event()

    def follow(stream):
        for line in stream:
            written[stream].append(line)
            heard.set()

    readers = [threading.Thread(target=follow, args=(stream,), daemon=True) for stream in written]
    for reader in readers:
        reader.start()
    while not heard.wait(0.05) and process.poll() is None and time.monotonic() < launched + START_SECONDS:
        pass
    first_line = time.monotonic() - launched

    late = None
    if heard.is_set() or process.poll() is not None:
        try:
            process.wait(run_seconds)
        except subprocess.TimeoutExpired:
            late = f"it had started (first line {first_line:.1f} s after its launch) and was still running {run_seconds} s later"
    else:
        late = f"it had written nothing {START_SECONDS} s after its launch, and may not have started at all"
    if late:
        process.kill()
        process.wait()
    for reader in readers:
        reader.join(5)
    stdout, stderr = ("".join(lines) for lines in written.values())
    if late:
        raise DidNotEnd(f"{late}. It was ended; its output:\n{(stdout + stderr)[-4000:] or '(none)'}")
    return subprocess.CompletedProcess(command, process.returncode, stdout, stderr)


def wait_for(ready, process, name):
    """Call `ready` until it returns true, for START_SECONDS at most. An OSError of its own means: not yet."""
    deadline = time.monotonic() + START_SECONDS
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"{name} exited {process.returncode} before it was ready")
        try:
            if ready():
                return
        except OSError:
            pass
        time.sleep(0.05)
    raise RuntimeError(f"{name} was still running and not ready {START_SECONDS} s after its launch")
