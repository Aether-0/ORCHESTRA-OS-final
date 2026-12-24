#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test the live menu's fail-closed rules without attaching a scheduler."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import sys

root = Path(__file__).resolve().parent
project = root.parent if (root.parent / "userspace").is_dir() else root / "src/orchestra"
source = (project / "userspace/runtime/report.c").read_text()
heading = "tick," + source.split('printf("tick,', 1)[1].split(r'\n"', 1)[0]
assert len(heading.split(",")) == 121
awk = sys.argv[1:] or ["awk"]
total = 0


def run(script, texts, want, *, reason=None, contains=(), **vars_):
    global total
    with TemporaryDirectory() as d:
        cmd = [*awk]
        for name, value in vars_.items():
            cmd.extend(["-v", f"{name}={value}"])
        cmd.extend(["-f", str(root / script)])
        for i, data in enumerate(texts):
            path = Path(d) / str(i)
            path.write_text(data)
            cmd.append(str(path))
        result = subprocess.run(cmd, text=True, capture_output=True, timeout=5)
        total += 1
        assert not result.stderr and result.returncode == want, (
            total, result.returncode, result.stdout, result.stderr, want)
        for part in contains:
            assert part in result.stdout, result.stdout
        if reason:
            assert "Check failed - " + reason in result.stdout, result.stdout


def trace(n=30, header=heading, **changes):
    rows = [header]
    for i in range(1, n + 1):
        cells = dict.fromkeys(heading.split(","), "0")
        cells.update(tick=str(i), mode="orchestra", run="4", eligible_workers="4",
                     metrics_schema="orchestra.paper_cpu.metrics/v7",
                     action_attempt_count="4", effective_action_success_count="4",
                     current_directive_valid="1")
        if i == 1:
            cells.update(changes)
        rows.append(",".join(cells.values()))
    return "\n".join(rows) + "\n"


def check_csv(want, **changes):
    run("validate.awk", [trace(**changes)], want, mode="orchestra", kernel=0)


check_csv(0)
run("validate.awk", [trace(current_directive_valid="0")], 1,
    mode="orchestra", kernel=0, reason="incomplete directive at frame 1")
run("validate.awk", [trace(n=26)], 1, mode="orchestra", kernel=0,
    reason="frame count or deadlines out of range")
check_csv(2, n=29)
check_csv(2, action_attempt_count="3", effective_action_success_count="3")
for changes in (dict(n=0), dict(n=1), dict(n=26), dict(n=32),
                dict(header=heading.replace("tick,", "time,")), dict(tick="2"),
                dict(metrics_schema="old"), dict(mode="baseline"), dict(run="3"),
                dict(missed_deadlines="29"), dict(action_error_count="NaN"),
                dict(rejected_frames="1"), dict(current_directive_valid="0"),
                dict(action_error_count="1", effective_action_success_count="3"),
                dict(eligible_workers="3"), dict(fallback_workers="1")):
    check_csv(1, **changes)
run("validate.awk", [trace().replace(",4,4,0,", ",0,0,0,")], 1, mode="orchestra", kernel=1)
status = ("abi=2 epoch=4081 generation=120\n"
          "signal sequence=30 epoch=4081\n"
          "controller_v10 state=NORMAL generation=5 rollback=0\n"
          "telemetry accepted=120 dispatched=120 running=120 deferred_release_fail=0 "
          "deferred_cpu_fail=0 bad_id=0 bad_cpu=0 map_err=0 signal_invalid=0 signal_stale=0 stale_lease=0\n")
obs = "".join(f"OBS 4081 {i%4+1} {800+i%4} {i+1} 3 8 8 8 8 0 0 0 3 0\n" for i in range(120))
throttled = trace().replace(",4,0,0,0,0,4,", ",0,0,0,4,0,4,")
hinted = throttled.replace(",0,0,0,4,0,4,", ",0,0,1,3,0,4,", 1)
run("proof.awk", [status, obs, throttled], 0, frames=30,
    contains=("THROTTLE 120/120", "unstable 0   expired 0"))
for transient in ("DEGRADED", "SATURATED", "RECOVERY", "ROLLBACK"):
    run("proof.awk", [status.replace("state=NORMAL", "state=" + transient), obs, throttled], 5, frames=30)
run("proof.awk", [status.replace("rollback=0", "rollback=1"), obs, throttled], 5, frames=30)
run("proof.awk", [status.replace(" rollback=0", ""), obs, throttled], 1, frames=30)
run("proof.awk", [status.replace("signal_stale=0", "signal_stale=1"), obs, throttled], 1, frames=30)
different = obs.replace(" 8 8 8 8 0 0 0 3", " 1 1 1 1 1 0 17 3", 1)
run("proof.awk", [status, different, throttled], 6, frames=30)
for broken_controller in ("DISABLED", "INVALID"):
    run("proof.awk", [status.replace("state=NORMAL", "state=" + broken_controller), obs, throttled],
        1, frames=30, reason="inactive or invalid controller")
run("proof.awk", [status.replace("controller_v10", "absent"), obs, throttled], 1,
    frames=30, reason="incomplete trial totals")
for code, label, rc in [(11, "unstable 1", 4), (4, "expired 1", 4), (17, "override 1", 0)]:
    sample = obs.replace(" 8 8 8 8 0 0 0 3", f" 8 8 8 8 1 0 {code} 3", 1)
    run("proof.awk", [status, sample, throttled], rc, frames=30,
        contains=(label, "THROTTLE 120/120"))
run("proof.awk", [status, obs], 1, frames=30, reason="incomplete trial totals")
run("proof.awk", [status.replace("bad_cpu=0", "bad_cpu=2"), obs, throttled],
    1, frames=30, reason="telemetry bad_cpu=2")
run("proof.awk", [status, obs.replace(" 8 8 8 8 ", " 8 8 0 0 ", 1), throttled],
    1, frames=30, reason="no execution at generation 1")
run("proof.awk", [status, obs.replace(" 0 0 0 3", " 0 1 0 3", 1), throttled],
    1, frames=30, reason="execution error at generation 1")
run("proof.awk", [status, obs, trace()], 1, frames=30, reason="request counts differ at frame 1")
run("proof.awk", [status, obs, throttled.rsplit("\n", 2)[0]], 1, frames=30)
run("proof.awk", [status, obs.replace("3 8 8 8 8 0 0 0 3", "0 1 1 1 1 0 0 0 0"), trace()], 2,
    frames=30)
miss = obs.replace("3 8 8 8 8 0 0 0 3 0", "2 4 4 4 0 0 0 0 2 1", 1)
run("proof.awk", [status, miss, hinted], 3, frames=30, trial="adaptive")
run("proof.awk", [status, miss, hinted], 1, frames=30, trial="original")
run("proof.awk", [status, miss.replace("0 0 0 0 2 1", "0 0 1 0 2 1", 1), hinted], 1,
    frames=30, trial="adaptive")
# The total number of migration requests is unchanged, but the frame is wrong.
rows = hinted.splitlines()
rows[1], rows[2] = "1," + rows[2][2:], "2," + rows[1][2:]
run("proof.awk", [status, miss, "\n".join(rows)], 1, frames=30, trial="adaptive")
for old, new in (("accepted=120", "accepted=0"), ("running=120", "running=0"),
                 ("sequence=30", "sequence=29"), ("map_err=0", "map_err=1"),
                 ("generation=120", "generation=119"), ("epoch=4081", "epoch=4082")):
    run("proof.awk", [status.replace(old, new, 1), obs, throttled], 1, frames=30)
for broken in (obs.replace(" 8 8 8 8 ", " 8 8 9 8 ", 1),
               obs.replace(" 8 8 8 8 ", " 8 8 8 9 ", 1), "", obs.split("\n", 1)[1], obs + obs.splitlines()[0] + "\n",
               obs.replace(" 800 1 ", " 800 2 ", 1), obs.replace(" 800 ", " 808 ", 1),
               obs.replace(" 8 8 8 8 ", " 8 8 0 0 ", 1), obs.replace(" 8 8 8 8 ", " 8 1 1 1 ", 1),
               obs.replace(" 0 0 0 3", " 0 1 0 3", 1), obs.replace(" 4081 ", " 4082 ", 1),
               obs.replace(" 0 0 0 3", " 0 0 0 1", 1)):
    run("proof.awk", [status, broken, throttled], 1, frames=30)
# Use the exact timing program from the console with the selected awk.
timing = (root / "lab").read_text().split("timing() {", 1)[1].split("'", 2)[1]
samples = "".join(
    f"TIMING seq={i} wake_us=1 publish_us=2 decide_us=3 bridge_us=4 collect_us=5 finish_us=6\n"
    for i in range(1, 31))
with TemporaryDirectory() as temp:
    program = Path(temp) / "timing.awk"
    program.write_text(timing)
    run(program, [samples], 0, tag="trial", contains=["30 frames", "peak 21 us", "over 100 ms 0"])
    run(program, [samples.replace("wake_us=1", "wake_us=99980", 1)], 0, tag="trial",
        contains=["peak 100000 us", "over 100 ms 0"])
    run(program, [samples.replace("wake_us=1", "wake_us=99981", 1)], 2, tag="trial",
        contains=["peak 100001 us", "over 100 ms 1"])
    run(program, [samples.replace("wake_us=1", "wake_us=90000", 1).replace(
        "seq=2 wake_us=1 publish_us=2", "seq=2 wake_us=1 publish_us=90000")],
        0, tag="trial", contains=["peak 90020 us", "publish 90000"])
    run(program, [samples.split("TIMING seq=30")[0]], 2, tag="trial")
    for malformed in ("", samples.replace("seq=2 ", "seq=1 "), samples.replace(
            "bridge_us=4", "bridge_us=-1"), samples.replace("finish_us=6", "wrong=6"),
            samples.replace("wake_us=1 ", "")):
        run(program, [malformed], 1, tag="trial", contains=["timing unavailable or invalid"])
print(f"PASS {total} live trace and execution checks using {' '.join(awk)}")
