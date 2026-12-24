ORCHESTRA-OS  /  Live hardware test RC 06  /  amd64  /  2026-12-25
==================================================================

Offline test environment based on Debian 13 packages, Linux 7.3.4
from Debian backports, BusyBox and GRUB. This is a custom test image.
ORCHESTRA-OS-final main 27de129afef1dc23c502eb12002a6ffe45295012
plus the RC6 changes in src/orchestra/.

Use a spare 64-bit Intel or AMD PC with at least 2 GiB of RAM and a wired
keyboard. Write the complete ISO as a raw disk image to a disposable USB
stick. This erases the target stick. Verify the target first. Use the
one-time boot menu. The EFI loader is unsigned. Secure Boot is unsupported.
Do not change firmware or encryption settings on a machine you do not
control. Have the encrypted system's recovery key before firmware changes.

The default GRUB entry starts the Linux console with sched_ext disabled.
There is no installer, persistent storage or network service. The test
environment uses RAM. No storage drivers are loaded by the startup script.
There is no login prompt. Keep physical access to this test machine limited.

1  Verify the CPU, RAM, keyboard and scheduler state.
2  Compare the two userspace modes. Neither attaches a kernel scheduler.
3  Compare nice 0 against +5 and +19 on one CPU for three seconds per pair.
   Both tasks must run. The nice 0 shares should be near 75% and 99%.
   The two schedulers must agree within five percentage points.
4  Experimental. Run ORCHESTRA adaptive with a four-worker signal stream.
5  Experimental. Run the original ORCHESTRA dispatch mode with the same workload.
   Options 3 to 5 require typing yes. Each temporarily switches the entire
   live system. The console checks scheduler ownership, runs a short test,
   unloads it and checks disabled state and pin cleanup. A kernel fault
   can still freeze or restart the computer. Stop on WARN, FAIL or STOP.
   Closing the control pipe releases the scheduler. The loader also
   limits the attached test to 45 seconds after it reports ready.
   If the loader dies, leftover map pins can block testing until reboot.
   On a first hardware run, stop after option 3. Options 4 and 5 still
   have open timing failures in emulation. Record any rollback, controller
   state and per-action match counts along with the frame totals.

T  Latest timing report. Look for 30 frames and zero ticks over 100 ms.
   The six stage peaks can come from different ticks. Do not add them.
   A late tick can warn even when all worker acknowledgments arrived.
L  Show recent measurements. Photograph the results for later review.
D  Review kernel and loader diagnostics.
Q  Power off. Remove the stick after shutdown. Results disappear.
R  Reboot. The USB may boot again if it is ahead of your internal disk.

A completed short test does not measure long-term stability or prove a
speed advantage. Missed ticks are shown separately from action failures.
A WARN about an elapsed SLEEP means the signal stream published a safe
RUN instead. This is not a completed sleep. Repeat for timing evaluation.
Kernel ran counts generations with accept, dispatch and running evidence.
Each signal's four requests are checked against the CSV action counts.
Adaptive migration is a hint. A missed target warns and earns no migration
credit. Effective results require the corresponding callback outcome. Request matched counts the subset
where the action matched the bridge request. Overrides and fallback can
cause a difference. Each match fraction uses requests for that action.
A zero denominator means the action was untested. Unstable or expired
publication warnings require a repeat. A failed CSV stays failed even
when the kernel shows execution. One generation can show several actions.
A PASS checks the lifecycle only. It cannot prove an exact delay, a migration
for every request or a sustained service guarantee. If timing or worker
acks are incomplete, repeat the test. A run matching only RUN also warns. Capture L, T and D before shutdown.
No cgroup CPU control, hard real-time or suspend/resume validation.
Use the second GRUB entry for verbose kernel messages and the third for
a 115200 8N1 serial terminal. No graphics acceleration or Wi-Fi is needed.

Component copyright files are in licenses/. Matching Debian binary names,
hashes and source package identifiers are in source/packages.tsv.
Source packages are distributed in the same Debian pool directories as
the corresponding binary packages and via https://snapshot.debian.org/.
See https://www.debian.org/distrib/packages for package source access.
