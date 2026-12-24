#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise loss of a local worker, CSV sink, or bridge acknowledgment."""
import csv
import os
import re
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile


def bridge():
    # Small local stream peer with a non-zero generation left by a prior session.
    mode = os.environ["ORCHESTRA_TEST_REPLY"]
    if mode in ("batch", "short", "wrong-last"):
        # Each write fits PIPE_BUF. Hold all replies until a complete write
        # arrives. A SLEEP starts a new write so its deadline cannot age
        # behind earlier map updates. Worker 12 is in a later write.
        combined = False
        last_seq = 0
        while data := os.read(0, 8 * 176):
            if len(data) % 176:
                return 2
            combined |= len(data) > 176
            replies = bytearray()
            for start in range(0, len(data), 176):
                magic, abi, size, action, seq = struct.unpack_from("=IIIIQ", data, start)
                if size != 176 or seq != last_seq + 1 or (start and action == 1):
                    return 2
                last_seq = seq
                sent = seq - 1 if mode == "wrong-last" and seq == 12 else seq
                replies.extend(struct.pack("=IIIiQQ", magic, abi, 32, 0, sent, 200 + seq))
            if mode == "short" and last_seq == 12:
                sys.stdout.buffer.write(replies[:-1])
                return 0
            sys.stdout.buffer.write(replies)
            sys.stdout.buffer.flush()
        return 0 if combined and last_seq and last_seq % 12 == 0 else 2
    while data := sys.stdin.buffer.read(176):
        if len(data) != 176:
            return 2
        magic, abi, size, _, seq = struct.unpack_from("=IIIIQ", data)
        if size != 176:
            return 2
        generation = 200 + seq
        if seq == 2 and mode == "duplicate":
            generation -= 1
        if seq == 2 and mode == "gap":
            generation += 1
        sys.stdout.buffer.write(struct.pack("=IIIiQQ", magic, abi, 32, 0, seq, generation))
        sys.stdout.buffer.flush()
    return 0


def trial(binary, mode):
    with tempfile.TemporaryDirectory() as d:
        policy = Path(d) / "checkpoint.bin"
        cmd = [binary, "--calibration", "1", "--workers", "4", "--rt-exempt", "0",
               "--duration", "1", "--mode", "orchestra", "--seed", "42",
               "--policy-out", str(policy)]
        if mode in ("batch", "short", "wrong-last"):
            cmd[cmd.index("--workers") + 1] = "12"
            cmd.extend(["--interval-ms", "200"])
        if mode in ("good", "duplicate", "gap", "no-stdin", "batch", "short", "wrong-last"):
            cmd += ["--kernel-bridge", str(Path(__file__).resolve())]
        with open("/dev/full", "wb") as full:
            with subprocess.Popen(cmd, stdout=full if mode == "full" else subprocess.PIPE,
                                  stderr=subprocess.PIPE, start_new_session=True,
                                  preexec_fn=(lambda: os.closerange(0, 1)) if mode == "no-stdin" else None,
                                  env=dict(os.environ, ORCHESTRA_TEST_REPLY=mode)) as p:
                try:
                    if mode == "worker":
                        assert p.stdout.readline().startswith(b"tick,")
                        # The isolated session contains only this runtime and its four workers.
                        children = []
                        for entry in Path("/proc").iterdir():
                            if not entry.name.isdigit() or int(entry.name) == p.pid:
                                continue
                            try:
                                if os.getpgid(int(entry.name)) == p.pid:
                                    children.append(int(entry.name))
                            except ProcessLookupError:
                                continue
                        assert len(children) == 4, children
                        os.kill(children[0], signal.SIGKILL)
                    out, err = p.communicate(timeout=8)
                finally:
                    if p.poll() is None:
                        os.killpg(p.pid, signal.SIGKILL)
                        p.wait()
        expected = mode in ("good", "no-stdin", "batch")
        ok = (p.returncode == (0 if expected else 1) and policy.exists() == expected)
        if ok and mode == "batch":
            rows = list(csv.DictReader(out.decode().splitlines()))
            verified = re.search(rb" verified=(\d+) ", err)
            ok = bool(rows and verified and int(verified[1]) == len(rows) * 12
                      and all(row["action_error_count"] == "0" for row in rows)
                      and any(row["action_attempt_count"] == "12" for row in rows))
        if ok and mode in ("short", "wrong-last"):
            ok = len(out.splitlines()) == 1 and b"Kernel bridge stream failed" in err
        print("PASS" if ok else "FAIL", mode, f"status={p.returncode}",
              f"checkpoint={policy.exists()}", flush=True)
        if not ok:
            print(err.decode(errors="replace")[-400:])
        return ok


if __name__ == "__main__":
    if sys.argv[1:] == ["--stream"]:
        sys.exit(bridge())
    sys.exit(0 if all([trial(sys.argv[1], mode) for mode in
                       ("worker", "full", "duplicate", "gap", "good", "no-stdin",
                        "batch", "short", "wrong-last")]) else 1)
