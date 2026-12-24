#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check request, dispatch, execution and CPU evidence independently."""
import re
import sys
from pathlib import Path

names = ("RUN", "SLEEP", "MIGRATE", "THROTTLE", "YIELD")
actions = (2, 4, 3, 1, 0)


def require(ok, why):
    if not ok:
        raise ValueError(why)


def verify(log):
    trials = log.split("BEGIN mode=")[1:]
    require(len(trials) == 2, "missing trial")
    failures = []
    for mode, trial in zip(("2", "0"), trials):
        lines = trial.splitlines()
        require(lines[0] == mode and lines.count("Result=0") == 1, "incomplete stream")
        require(lines.count("Unloaded 0 state=disabled") == 1, "cleanup")
        steps = [s for s in lines if s.startswith("STEP ")]
        obs = [s for s in lines if s.startswith("OBS ")]
        require(len(steps) == len(obs) == len(actions), "incomplete action set")
        identity = None
        for i, (step, ticket, action) in enumerate(zip(steps, obs, actions), 1):
            m = re.fullmatch(r"STEP (\d+) action=(\d+) before=(\d+) target=(-?\d+) after=(\d+)", step)
            require(m, "malformed CPU observation")
            index, request, before, target, after = map(int, m.groups())
            fields = list(map(int, ticket.split()[1:]))
            require(len(fields) == 14 and index == i == fields[3] and
                    action == request == fields[4], "sequence or action mismatch")
            if identity is None:
                identity = fields[:3]
            require(min(identity) > 0 and fields[:3] == identity, "identity or epoch changed")
            accepted, dispatched, ran, effective, fallback, error, reason, wire, miss = fields[5:]
            require(all(0 <= x <= 31 for x in fields[5:9]) and not ran & ~dispatched
                    and not effective & ~ran and not error, "execution error")
            match = bool(accepted & dispatched & ran & effective & (1 << action))
            require(fallback in (0, 1) and miss in (0, 1) and 0 <= reason < 20, "bad flags")
            require(wire == action and (match or fallback or miss), "unexplained substitution")
            require(not miss or (mode == "2" and action == 2 and ran & 4), "invalid hint miss")
            if action == 2:
                require(before != target and target in (0, 1), "invalid migration target")
                match = match and after == target and not miss
            print(f"mode {mode} {names[action]} {'MATCH' if match else 'UNMATCHED'} "
                  f"fallback={fallback} reason={reason} hint_miss={miss}")
            if action in (2, 4) and not match:
                failures.append(f"mode {mode} {names[action]}")
    require(not failures, "execution not established for " + ", ".join(failures))


if __name__ == "__main__":
    verify(Path(sys.argv[1]).read_text(errors="replace"))
