#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"

# A release archive has no index. Scan its files directly, including when
# extracted beneath a different Git working tree. Real Git errors must fail.
grep_mode=()
if [ -e .git ]; then
    paths=$(git ls-files)
else
    grep_mode=(--no-index)
    paths=$(find . \( -type f -o -type l \) -print)
fi

scan_sources() {
    local status=0
    git grep "${grep_mode[@]}" "$@" || status=$?
    if [ "$status" -gt 1 ]; then
        echo "Source scan failed (git grep returned $status)" >&2
        return "$status"
    fi
}

found=0
matches=$(scan_sources -lI -E \
    -e 'AKIA[0-9A-Z]{16}' \
    -e 'gh[pousr]_[A-Za-z0-9_]{20,}' \
    -e 'github_pat_[A-Za-z0-9_]{20,}' \
    -e 'BEGIN (RSA|OPENSSH|EC|DSA|PRIVATE) KEY' \
    -e 'password[[:space:]]*=[[:space:]]*["'"'][^"'"']+["'"']' \
    -e 'api[_-]?key[[:space:]]*=[[:space:]]*["'"'][^"'"']+["'"']' \
    -- . ':!*.png' ':!*.svg' ':!*.bpf.o' ':!*.bin')
if [ -n "$matches" ]; then
    echo "secret-pattern: $matches"
    found=1
fi

matches=$(scan_sources -nI -E -e '/home/[A-Za-z0-9_.-]+' -- . \
    ':!artifacts/**' \
    ':!*.png' ':!*.svg' ':!*.bpf.o' ':!*.bin' ':!*.csv' ':!*.log')
if [ -n "$matches" ]; then
    echo "machine-path: $matches"
    found=1
fi

if [ "$found" -ne 0 ]; then
    echo "SECURITY_SCAN_FAIL" >&2
    exit 1
fi

if tracked_runtime=$(printf '%s\n' "$paths" | grep -En \
    '(^|/)(vmlinux\.h|orchestra_(bridge|loader)|fixed_work|.*\.bpf\.o|.*\.skel\.h)$' \
    2>/dev/null); then
    echo "tracked-runtime-artifact: $tracked_runtime" >&2
    echo "SECURITY_SCAN_FAIL" >&2
    exit 1
fi

if tracked_secret_file=$(printf '%s\n' "$paths" | grep -En \
    '(^|/)(\.env($|\.)|.*\.(pem|key|p12|pfx|kdbx)$|id_(rsa|ed25519)(\.pub)?$)' \
    2>/dev/null); then
    echo "tracked-secret-file: $tracked_secret_file" >&2
    echo "SECURITY_SCAN_FAIL" >&2
    exit 1
fi

# External actions execute third-party code in CI. Require an immutable full
# commit SHA; local actions under ./ remain tied to this repository revision.
workflow_uses=$(scan_sources -nI -E \
    'uses:[[:space:]]*[^[:space:]#]+' -- \
    '.github/*.yml' '.github/*.yaml' '.github/**/*.yml' '.github/**/*.yaml')
if [ -n "$workflow_uses" ]; then
    unpinned_actions=$(printf '%s\n' "$workflow_uses" | grep -Ev \
        'uses:[[:space:]]*(\./[^[:space:]#]+|[^[:space:]#]+@[0-9a-fA-F]{40})([[:space:]]|#|$)' \
        || true)
    if [ -n "$unpinned_actions" ]; then
        echo "unpinned-workflow-action: $unpinned_actions" >&2
        echo "SECURITY_SCAN_FAIL" >&2
        exit 1
    fi
fi

echo "SECURITY_SCAN_PASS"
