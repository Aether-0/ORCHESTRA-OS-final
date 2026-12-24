#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_DIR=$(cd -- "$SCRIPT_DIR/../.." && pwd)
TEST_DIR=$(mktemp -d /tmp/orchestra-integration.XXXXXX)
ARTIFACT_DIR=${ORCHESTRA_INTEGRATION_ARTIFACT_DIR:-}

if [[ -n "$ARTIFACT_DIR" ]]; then
    if [[ -e "$ARTIFACT_DIR" ]]; then
        echo "FAIL integration artifact directory already exists: $ARTIFACT_DIR" >&2
        rm -rf -- "$TEST_DIR"
        exit 1
    fi
    mkdir -p -- "$ARTIFACT_DIR"
fi

cleanup() {
    if [[ -n "$ARTIFACT_DIR" ]]; then
        shopt -s nullglob
        local result_files=("$TEST_DIR"/*.csv "$TEST_DIR"/*.log)
        if ((${#result_files[@]} > 0)); then
            cp -a -- "${result_files[@]}" "$ARTIFACT_DIR"/
        fi
    fi
    rm -rf -- "$TEST_DIR"
}

trap cleanup EXIT

BIN="$TEST_DIR/orchestra_paper_cpu"
RUNTIME="$REPO_DIR/userspace/runtime"
VALIDATE="$SCRIPT_DIR/validate_paper_cpu_csv.py"
SCHEMA_V7="orchestra.paper_cpu.metrics/v7"
PUBLICATION_INTEGRATION_SOURCE="$SCRIPT_DIR/test_signal_publication_integration.c"
PUBLICATION_INTEGRATION_BIN="$TEST_DIR/test_signal_publication_integration"

gcc -O2 -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
    -Wformat=2 -Werror -o "$BIN" "$RUNTIME"/*.c -lm

gcc -O1 -g -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
    -Wformat=2 -Werror -o "$PUBLICATION_INTEGRATION_BIN" \
    "$PUBLICATION_INTEGRATION_SOURCE" -lm
timeout 15s "$PUBLICATION_INTEGRATION_BIN"
timeout 50s python3 "$SCRIPT_DIR/test_runtime_failures.py" "$BIN"

# A missed publication deadline must remain visible without instantly
# sampling the newly published frame before any worker can accept it.
gcc -O2 -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
    -Wformat=2 -Werror -Wl,--wrap=clock_nanosleep -o "$TEST_DIR/delayed" \
    "$RUNTIME"/*.c "$SCRIPT_DIR/test_delayed_tick.c" -lm
timeout 10s "$TEST_DIR/delayed" --workers 4 --rt-exempt 0 --calibration 1 \
    --duration 1 --mode orchestra --interval-ms 200 --seed 42 \
    >"$TEST_DIR/delayed.csv" 2>"$TEST_DIR/delayed.log"
awk -F, 'NR==2 {ok=($1==1 && $9>=99 && $40>=1 && $46==4 && $79==1)}
          END {exit !ok}' "$TEST_DIR/delayed.csv"
echo "PASS delayed tick reported with all four worker acknowledgments"

PYTHONPYCACHEPREFIX="$TEST_DIR/pycache" \
    python3 "$SCRIPT_DIR/test_validate_paper_cpu_csv.py"

set +e
timeout --signal=INT --kill-after=2s 3s "$BIN" --duration nonsense \
    >"$TEST_DIR/invalid.csv" 2>"$TEST_DIR/invalid.log"
INVALID_RC=$?
set -e
if [[ $INVALID_RC -ne 2 ]]; then
    echo "FAIL invalid numeric option returned $INVALID_RC, expected 2" >&2
    exit 1
fi

timeout --signal=INT --kill-after=2s 8s nice -n 10 "$BIN" \
    --workers 4 --rt-exempt 0 --duration 1 --interval-ms 100 \
    --calibration 1 --mode baseline --seed 101 \
    >"$TEST_DIR/baseline.csv" 2>"$TEST_DIR/baseline.log"
python3 "$VALIDATE" "$TEST_DIR/baseline.csv" --mode baseline --schema "$SCHEMA_V7" \
    --min-rows 8 --max-rows 12

timeout --signal=INT --kill-after=2s 10s nice -n 10 "$BIN" \
    --workers 4 --rt-exempt 0 --duration 3 --interval-ms 100 \
    --calibration 1 --mode orchestra --seed 202 --policy-out "$TEST_DIR/session.bin" \
    >"$TEST_DIR/orchestra.csv" 2>"$TEST_DIR/orchestra.log"
python3 "$VALIDATE" "$TEST_DIR/orchestra.csv" --mode orchestra --schema "$SCHEMA_V7" \
    --min-rows 25 --max-rows 32

# The reported prefix must identify the validated policy payload. Exercise
# the real process boundary and the CSV formatter independently of C helpers.
timeout --signal=INT --kill-after=2s 8s nice -n 10 "$BIN" \
    --workers 4 --rt-exempt 0 --duration 1 --interval-ms 100 \
    --calibration 1 --mode orchestra --policy-mode evaluate --seed 203 \
    --policy-in "$TEST_DIR/session.bin" \
    >"$TEST_DIR/restore.csv" 2>"$TEST_DIR/restore.log"
python3 - "$TEST_DIR/session.bin" "$TEST_DIR/restore.csv" <<'PY'
import csv
import hashlib
import sys
from pathlib import Path

checkpoint = Path(sys.argv[1]).read_bytes()
prefix = hashlib.sha256(checkpoint[64:-32]).hexdigest()[:16]
with open(sys.argv[2], newline="", encoding="utf-8") as stream:
    rows = list(csv.DictReader(stream))
if not rows or any(row["policy_digest_prefix"] != prefix for row in rows):
    raise SystemExit("wrong policy digest prefix after restore")
print("PASS policy restore and CSV digest prefix")
PY

timeout --signal=INT --kill-after=2s 9s nice -n 10 "$BIN" \
    --workers 4 --rt-exempt 0 --duration 2 --interval-ms 100 \
    --calibration 1 --mode orchestra --seed 303 --tamper-every 3 \
    >"$TEST_DIR/tamper.csv" 2>"$TEST_DIR/tamper.log"
python3 "$VALIDATE" "$TEST_DIR/tamper.csv" --mode orchestra --schema "$SCHEMA_V7" \
    --min-rows 16 --max-rows 22 --expect-rejections

timeout --signal=INT --kill-after=2s 10s nice -n 10 "$BIN" \
    --workers 4 --rt-exempt 0 --duration 3 --interval-ms 100 \
    --calibration 1 --mode orchestra --seed 353 --tamper-every 20 \
    >"$TEST_DIR/controller-tamper.csv" 2>"$TEST_DIR/controller-tamper.log"
python3 "$VALIDATE" "$TEST_DIR/controller-tamper.csv" --mode orchestra --schema "$SCHEMA_V7" \
    --min-rows 25 --max-rows 32 --expect-rejections \
    --expect-controller-skip 20

# The program's bounded worker cleanup includes a TERM grace period followed
# by a KILL/reap grace period.  The external timeout must outlive that cleanup
# window or it can kill the parent while it is still reaping children.
timeout --preserve-status --signal=INT --kill-after=5s 3s nice -n 10 "$BIN" \
    --workers 4 --rt-exempt 0 --duration 0 --interval-ms 100 \
    --calibration 1 --mode orchestra --seed 404 \
    >"$TEST_DIR/signal-stop.csv" 2>"$TEST_DIR/signal-stop.log"
python3 "$VALIDATE" "$TEST_DIR/signal-stop.csv" --mode orchestra --schema "$SCHEMA_V7" --min-rows 5

if ps -eo args= | awk -v binary="$BIN" '$1 == binary { found=1 } END { exit found ? 0 : 1 }'; then
    echo "FAIL child process survived integration teardown" >&2
    exit 1
fi

echo "PASS integration: MAP_SHARED signal-publication contention/retry/death and high-frequency multiprocess coverage, v2-v7 validator contracts, policy lifecycle, conditioned coordination, CLI, cadence, experimental burst telemetry, rejected-frame control gate, tamper, and signal teardown"
