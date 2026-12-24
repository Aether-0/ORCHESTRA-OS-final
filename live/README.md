# ORCHESTRA-OS live hardware test RC6

This builds a disposable amd64 Linux environment for scheduler experiments.
It starts with sched_ext disabled and offers three opt-in kernel trials.
The target is Debian 13 with the 7.3.4+deb13-amd64 backport. The image has
no installer, persistent results, networking or signed Secure Boot loader.
Use a spare PC with 2 GiB of RAM or more and a wired keyboard. CPU cgroup
controls are unsupported. Read [the operator guide](README-live.txt)
before writing the image to a spare USB drive.

## Build from a checkout

Use an ordinary Debian 13 amd64 account and a fresh build directory.
Allow 5 GiB for the toolchain, extracted source headers and test files.
Install build-essential, git, python3, curl, xz-utils, zstd, binutils,
libllvm19, libbpf1, libelf1t64 and the usual Debian shared libraries for
Clang, QEMU, kmod, GRUB and xorriso. Run from the repository root.

```sh
set -eu
build=$(mktemp -d)
cp -a live/. "$build/"
mkdir -p "$build/src/orchestra"
git archive HEAD -- . ':!archive' ':!artifacts' | tar -xf - -C "$build/src/orchestra"
cd "$build"
bash rebuild
sha256sum out/ORCHESTRA-OS-RC6-amd64.iso
```

The standalone kit already has the build layout. Run `bash rebuild` in a
fresh extraction. The script checks each package against packages.tsv.
An absolute DEB_CACHE path can supply the original packages. If a mirror
has rotated a package, put the matching Debian snapshot in the cache
and retain the digest check. Build timestamps and filesystem identifiers
vary. Compare the kernel, initramfs contents and scheduler binaries when
checking a separate build.

## Trial lifetime and timing

The console starts the loader with --trial and a private FIFO. The loader
keeps the scheduler link open without pinning it. EOF releases the link.
Unexpected input and a 45 second poll timeout also release it and fail
the test. This bounds a responsive loader. A kernel freeze can still
require a restart. The console checks the owner and enable sequence
before and after each workload. The loader verifies its map pins before
removing them. A killed loader can leave map pins behind. In that case
stop and reboot. The separate --load and --unload commands still support
persistent attachments.

The live menu enables ORCHESTRA_TIMING=1. It records the last 64 completed
ticks and writes TIMING lines to stderr after worker shutdown. Option T
shows the last run of each mode. The peak covers one whole tick from its
scheduled wake to CSV output. Stage peaks are independent. The decision
stage includes waiting for workers, including the planned half-tick wait
in userspace mode. A late tick or incomplete trace prevents a clean PASS.
For small groups the last ready worker wakes the waiting parent, which
still checks each snapshot. The prepared bridge groups available replies
without waiting for extra requests and re-reads scheduler state and owner
through open sysfs files for every publication.

Run bash recovery-vm after the build to test normal control loss,
unexpected input, the attached timeout and forced loader exit inside
an isolated virtual machine.

## How the live stream works

Workers sleep on shared notification counters. A wakeup prompts another
check of the sequence and deadline. The parent sends up to eight ordered
records at a time. The live test uses `--prepare-bridge` to bind each
worker before starting the clock. PREPARE publishes no signal, advances
no generation and earns no credit. A prepared SLEEP shares an absolute
deadline of 80% of the sampling interval, capped at 80 ms from sampling.
The native controller can shorten this limit. Without preparation, each
SLEEP starts a new batch with a 35 ms submission deadline.
A frame receives a local acknowledgment after its replies validate. The writes in the kernel remain sequential. Earlier
records may already be visible when a later record fails. In that case
the test stops and discards any pending checkpoint.

A session binds each worker to its initial TID, process ID and boot-time
start timestamp. Where thread pidfds are supported, the bridge checks the
handle and the scheduler identity map before and after each update.
Elsewhere it repeats the procfs and map validation. Either path rejects
an identity change. The 64-worker bound also applies without telemetry.

In kernel evaluation an all-zero Q-table row has no learned preference.
The worker follows an eligible publisher hint under the current controller
state, CPU affinity and default migration and yield thresholds. A cold
SLEEP requires two consecutive idle hints. Only one worker slot is eligible
every other tick, rotating across the group. The intervening service
frame avoids switching two workers together. After SLEEP or THROTTLE,
that worker waits for at least 5 ms of its own CPU time before requesting
another cold SLEEP. This estimates the service needed to replenish the
20 ms fair deferral balance at four times actual runtime. The kernel still
checks its own balance. A learned row retains precedence. Compare each
action separately because the request distribution has changed.

The native controller counts one coordination vote per signal-bound
generation and keeps raw callback counts separately. It evaluates complete
100 ms windows and allows 200 ms for an update to settle. An observed-only
frame uses freshness and continuity for signal quality. Forecast checks
apply when a prediction was actually used. Signal retention and forecast
validity have separate deadlines.

Each new signal carries the policy and controller context for its own
frame. A change within a frame aborts the stream. An unchanged controller
update preserves the previous good bank and both generation counters.
A missing, disabled or invalid native controller fails the execution check.

An empty deferred queue is checked again after 1 ms. Pending or unknown
depth uses the 250 microsecond interval. The first arrival after an idle
sample may wait for the next check plus kernel latency. A bridge SLEEP
retains its absolute upper deadline when the controller adjusts deferral.
The display reports the most recent fallback reason per generation and
the number of matches for each requested action. It warns on unstable or
expired publications. A failed timing check stays failed even if later
kernel evidence is complete.

## Verify the result

```sh
. ./env
python3 test_checks.py
python3 test_checks.py busybox awk
python3 qtest.py uefi usb 12345ld
python3 qtest.py bios usb 12345ld
bash checks
bash analysis-check
bash san-vm
bash deadline-vm
bash soak-vm
bash action-vm
```

The QEMU runs use TCG, emulated USB media, a virtual keyboard and no
network device. Test one VM at a time for timing. Inspect tests/*.serial
and the screen captures. The keyboard driver accepts a reported timing
warning as a completed interaction and prints it separately. It rejects
missing results, false completion after cancellation and failed cleanup.
The host suite disables leak detection for restricted environments.
The sanitizer VM enables it. Check all 13 case results.

The one-vCPU soak uses an instruction-counted guest clock for 60 guest
seconds. It checks 600 frames and 2,400 observations with a 100 ms period.
Run `python3 verify_soak.py tests/soak.serial` to check the trace again.
Use the two-vCPU action probe to submit all five actions directly to each
backend under synthetic load signals. It reports each substitution and
requires migration to the requested CPU and an effective YIELD. A hint
miss fails this probe even when another callback reaches the target.
Neither diagnostic measures hardware latency or represents a real workload.

## Interpreting the evidence

- A clean run has 30 frames, four eligible workers, 120 acknowledgments
  and zero missed deadlines, rejected frames or action errors. The menu
  rejects a short or malformed trace, a changed schema, insufficient
  coverage, a bridge failure and an unexpected scheduler owner. Timing
  deviations and incomplete acknowledgments within the safety limits warn.
  Both modes measure the worker response interval from actual publication.
  The absolute timer still counts missed ticks. The first failed metric
  or evidence check is printed before the menu returns.
- Test 3 compares nice 0 with +5 and +19 on one CPU. Both tasks must
  receive CPU time. The normal-weight worker should get 65–85% and at
  least 96%, respectively. The Linux and ORCHESTRA shares must agree
  within five percentage points. These are short experiment thresholds.
- Tests 4 and 5 use a fresh attach. With ORCHESTRA_OBSERVE=1 the bridge
  samples the previous generation before replacement and the last one
  at EOF, while worker identities are still alive. At clean EOF only, a
  shared 40 ms budget lets the last callbacks finish before sampling.
  A timeout never counts as execution. The menu prints the first failed
  check, including a frame or generation number when available.
  Each OBS line contains
  the epoch, TID, start time, generation, requested action, accepted
  action mask after policy adjustment, dispatch mask, running mask,
  effective mask, fallback flag, execution error flag, most recent
  fallback reason, published wire action and migration hint miss. Each mask uses bits 0–4 for
  RUN, SLEEP, MIGRATE, THROTTLE and YIELD. A generation can see several
  actions. Credit for an effective action requires all four stages.
  The menu also compares the five request totals for each group of four
  consecutive generations with the corresponding CSV row. A different
  action mix, a missing row or an impossible callback order fails the test.
  The CSV contains counts, so it cannot distinguish two workers swapping
  actions within one frame.
  Adaptive migration is a placement hint. Running on another CPU counts
  toward running coverage and triggers WARN. It earns no migration credit.
  A hard callback error or a missing execution record fails the trial.
- A test can show full execution coverage with fewer request matches.
  Controller overrides, changed sleep requests and transient publication
  fallbacks contribute to the difference. Any unmatched request,
  a RUN-only match set, a rollback or a final controller state other
  than NORMAL triggers a warning. The callbacks cannot establish a speed benefit, a precise
  delay or long-term fairness. The kernel CSV keeps effective successes
  separate from publication acknowledgments. Read the OBS records for
  kernel execution evidence.
- The canonical runtime uses BRIDGE_STREAM_F_SESSION. A single controller
  session claims the local stream lock and translates its new sequence
  under the writer lock. An epoch or competing writer change invalidates
  it. Absolute sequence checks remain in place for other publishers.
- QEMU can verify the loader, callbacks, cleanup and menu. Physical
  firmware, keyboard support and scheduling latency still need testing.
  Stop on WARN, FAIL or STOP. Photograph each test, L, T and D before powering off.
