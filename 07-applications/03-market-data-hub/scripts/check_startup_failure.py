#!/usr/bin/env python3
"""Market-data-hub must exit when either end of its local wire cannot run."""

import argparse
import os
import pathlib
import socket
import sys
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3]))
from process_waits import START_SECONDS, DidNotEnd, run_to_end  # noqa: E402

# The program's own time, from its first line -- main() prints it before the engine starts -- to its end: a refused
# bind, a failed connect (bounded at 2 s) or a closed peer ends it at once. It stays under kShardDrainTimeout (20 s,
# include/market_data/model.h): a run that only that timeout ended missed its stop, and fails here.
RUN_SECONDS = 15


def reserved_port(port: int, listen: bool = False) -> socket.socket:
    blocker = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        if sys.platform == "win32":
            blocker.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        else:
            blocker.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        blocker.bind(("127.0.0.1", port))
        if listen:
            blocker.listen(1)
        return blocker
    except OSError:
        blocker.close()
        raise


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", help="built market-data-hub example")
    args = parser.parse_args()

    with reserved_port(18432, listen=True):
        try:
            result = run_to_end([args.binary], RUN_SECONDS)
        except DidNotEnd as late:
            print(f"FAIL: with the publisher's port 18432 held, the program did not end: {late}")
            return 1

    output = result.stdout + result.stderr
    if result.returncode == 0:
        print("FAIL: publisher bind failure returned success")
        return 1
    if "could not bind 127.0.0.1:18432" not in output or "Core Init Failed" not in output:
        print("FAIL: the blocked port did not exercise publisher startup failure")
        print(output[-1000:])
        return 1
    if "=== market-data-hub complete: FAILED" not in output:
        print("FAIL: the program did not report its failed pipeline verdict")
        print(output[-1000:])
        return 1

    print("PASS: publisher bind failure exited nonzero after joining the feed")

    # A bound socket with no listener reserves the subscriber's target port while
    # making connect() fail. The publisher still starts successfully on 18432.
    with reserved_port(18433):
        env = os.environ.copy()
        env["QB_MARKET_DATA_TEST_SUBSCRIBER_PORT"] = "1"
        try:
            result = run_to_end([args.binary], RUN_SECONDS, env=env)
        except DidNotEnd as late:
            print(f"FAIL: with nothing listening on the subscriber's port 18433, the program did not end: {late}")
            return 1

    output = result.stdout + result.stderr
    if result.returncode == 0 or "[subscriber] could not connect" not in output:
        print("FAIL: subscriber connect failure did not produce a failed verdict")
        print(output[-1000:])
        return 1
    if "=== market-data-hub complete: FAILED" not in output:
        print("FAIL: subscriber connect failure did not reach the final verdict")
        print(output[-1000:])
        return 1

    print("PASS: subscriber connect failure stopped the engine and joined the feed")

    # The TCP connect succeeds to this temporary peer, which then closes before
    # sending the wire sentinel. The subscriber's disconnected event must stop
    # the engine once; a connect failure would not exercise this callback.
    with reserved_port(18433, listen=True) as peer:
        peer.settimeout(START_SECONDS + RUN_SECONDS)  # it counts the program's start too
        accepted = threading.Event()
        peer_errors: list[str] = []

        def close_after_accept() -> None:
            try:
                conn, _ = peer.accept()
                accepted.set()
                time.sleep(1.5)
                conn.close()
            except OSError as error:
                peer_errors.append(str(error))

        worker = threading.Thread(target=close_after_accept, daemon=True)
        worker.start()
        try:
            result = run_to_end([args.binary], RUN_SECONDS, env=env)
        except DidNotEnd as late:
            seen = "accepted its connection, to close it before the sentinel," if accepted.is_set() else "saw no connection,"
            print(f"FAIL: the subscriber's peer {seen} and the program did not end: {late}")
            return 1
        worker.join(timeout=2)

    output = result.stdout + result.stderr
    if peer_errors or not accepted.is_set() or "[subscriber] could not connect" in output:
        print("FAIL: the early-disconnect control did not establish a subscriber connection")
        print(peer_errors, output[-1000:])
        return 1
    if result.returncode == 0 or "[subscriber] disconnected before end-of-stream" not in output:
        print("FAIL: early disconnect did not stop the engine with a failed verdict")
        print(output[-1000:])
        return 1
    if "=== market-data-hub complete: FAILED" not in output:
        print("FAIL: early disconnect did not reach the final verdict")
        return 1

    print("PASS: early subscriber disconnect stopped the engine and joined the feed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
