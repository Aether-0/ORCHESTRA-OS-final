#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify the one-minute guest trace and reconcile each CSV frame with its tickets."""
from collections import Counter, defaultdict
from pathlib import Path
import sys

ACTIONS = ("RUN", "SLEEP", "MIGRATE", "THROTTLE", "YIELD")
FRAMES, WORKERS = 600, 4


def check(condition, reason):
    if not condition:
        raise ValueError(reason)


def status(lines, tag):
    entries = [s for s in lines if s.startswith(tag)]
    check(len(entries) == 1, f"missing or duplicate {tag}")
    pairs = [s.split("=", 1) for s in entries[0].split() if "=" in s]
    fields = dict(pairs)
    check(len(fields) == len(pairs), f"duplicate field in {tag}")
    return fields


def verify(log):
    lines = log.splitlines()
    for marker in ("BEGIN SOAK", "SOAK RC=0", "UNLOAD 0 disabled", "ROWS", "END SOAK"):
        check(lines.count(marker) == 1, f"missing or duplicate marker {marker}")
    ctl = status(lines, "controller_v10 ")
    abi = status(lines, "abi=")
    telemetry = status(lines, "telemetry ")
    signal = status(lines, "signal ")
    obs = [list(map(int, s.split()[1:])) for s in lines if s.startswith("OBS ")]
    rows = lines[lines.index("ROWS") + 2:lines.index("END SOAK")]
    print("controller", ctl["state"], "generation", ctl["generation"], "rollbacks", ctl["rollback"])
    print("frames", len(rows), "observations", len(obs))
    check(int(signal["sequence"]) == len(rows) == FRAMES, "frame count")
    check(int(abi["generation"]) == len(obs) == WORKERS * FRAMES, "ticket count")
    epoch = int(abi["epoch"])
    check(epoch > 0 and epoch == int(signal["epoch"]), "epoch mismatch")

    workers, generations = {}, set()
    requested, matched, reasons = Counter(), Counter(), Counter()
    per_frame = defaultdict(dict)
    executed = errors = misses = changed = 0
    for ticket in obs:
        (stamp, tid, start, gen, action, accepted, dispatched, running,
         effective, fallback, error, reason, wire, miss) = ticket
        check(stamp == epoch and 1 <= gen <= len(obs) and gen not in generations, "ticket")
        generations.add(gen)
        check(start > 0 and tid > 0 and workers.setdefault(tid, start) == start, "identity")
        slot = per_frame[(gen - 1) // WORKERS + 1]
        check(tid not in slot, f"duplicate worker at generation {gen}")
        slot[tid] = action
        check(0 <= action < len(ACTIONS) and (wire == action or (action == 1 and wire == 0)), "wire")
        check(all(0 <= m <= 31 for m in ticket[5:9]) and not effective & ~running
              and not running & ~dispatched, "callback order")
        check(all(flag in (0, 1) for flag in (error, miss, fallback)) and 0 <= reason < 20, "flags")
        mask = accepted & dispatched & running & effective
        executed += bool(mask)
        requested[action] += 1
        if wire == action and mask & (1 << action):
            matched[action] += 1
        if fallback:
            reasons[reason] += 1
        errors += error
        misses += miss
        changed += wire != action
    check(len(workers) == WORKERS, "worker count")

    attempts = rejected = missed = worker_errors = 0
    for i, line in enumerate(rows, 1):
        fields = line.split(",")
        check(len(fields) == 15 and fields[:2] == [str(i), "orchestra"], f"CSV schema at {i}")
        values = list(map(int, fields[2:]))
        counts = Counter(per_frame[i].values())
        check(values[:5] == [counts[j] for j in range(5)] and sum(values[:5]) == WORKERS,
              f"CSV and OBS disagree at {i}")
        eligible, local_fallback, bad, late, acks, successes, fail, valid = values[5:]
        check(eligible == WORKERS and valid == 1 and not local_fallback, f"invalid frame {i}")
        check(0 <= successes <= acks <= WORKERS and min(bad, fail) >= 0, f"counts at {i}")
        check(late >= missed, "deadline count decreased")
        missed = late
        attempts += acks
        rejected += bad
        worker_errors += fail

    print("acks", attempts, "rejected", rejected, "missed", missed, "worker errors", worker_errors)
    print("effective generations", executed, "callback errors", errors,
          "hint misses", misses, "changed at bridge", changed)
    print("matched", sum(matched.values()), "of", len(obs),
          ", ".join(f"{name} {matched[j]}/{requested[j]}" for j, name in enumerate(ACTIONS)))
    print("generations with any fallback", sum(reasons.values()), "last reasons", dict(reasons))
    for field in ("signal_invalid", "signal_stale", "deferred_release_fail", "deferred_cpu_fail",
                  "bad_id", "bad_cpu", "map_err", "stale_lease"):
        check(int(telemetry[field]) == 0, field)
    check(attempts == len(obs) == executed and
          not (rejected or missed or worker_errors or errors or misses or changed), "incomplete run")
    check(sum(matched[j] for j in range(1, 5)) > 0, "no matching non-RUN")
    check(ctl["state"] == "NORMAL" and int(ctl["generation"]) > 0 and
          int(ctl["rollback"]) == 0, "native controller state or rollback")
    check(sum(matched.values()) == len(obs) and not reasons, "substitution or fallback")
    print("PASS 60 s controlled-clock functional run")


if __name__ == "__main__":
    verify(Path(sys.argv[1]).read_text(errors="replace"))
