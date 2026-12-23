#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise loss of a local worker, CSV sink, or bridge acknowledgment."""
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile


def bridge():
    # Small local stream peer with a non-zero generation left by a prior session.
    mode = os.environ["ORCHESTRA_TEST_REPLY"]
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
        if mode in ("good", "duplicate", "gap", "no-stdin"):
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
                    _, err = p.communicate(timeout=8)
                finally:
                    if p.poll() is None:
                        os.killpg(p.pid, signal.SIGKILL)
                        p.wait()
        expected = mode in ("good", "no-stdin")
        ok = (p.returncode == (0 if expected else 1) and policy.exists() == expected)
        print("PASS" if ok else "FAIL", mode, f"status={p.returncode}",
              f"checkpoint={policy.exists()}", flush=True)
        if not ok:
            print(err.decode(errors="replace")[-400:])
        return ok


if __name__ == "__main__":
    if sys.argv[1:] == ["--stream"]:
        sys.exit(bridge())
    sys.exit(0 if all([trial(sys.argv[1], mode) for mode in
                       ("worker", "full", "duplicate", "gap", "good", "no-stdin")]) else 1)
