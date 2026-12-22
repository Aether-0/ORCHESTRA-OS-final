#!/usr/bin/env bash
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
export_dir=$(mktemp -d "${TMPDIR:-/tmp}/orchestra-scan.XXXXXXXX")
trap 'rm -rf -- "$export_dir"' EXIT
mkdir "$export_dir/scripts"
cp "$root/scripts/security-scan.sh" "$export_dir/scripts/"
scan() { bash "$export_dir/scripts/security-scan.sh"; }

scan | grep -q SECURITY_SCAN_PASS
touch "$export_dir/fixture.bpf.o"
if scan >/dev/null 2>&1; then
    echo 'Export scan accepted a generated object' >&2
    exit 1
fi
rm "$export_dir/fixture.bpf.o"
mkdir -p "$export_dir/.github/workflows"
printf '%s\n' '  - uses: example/action@main' >"$export_dir/.github/workflows/example.yml"
if scan >/dev/null 2>&1; then
    echo 'Export scan accepted a mutable action reference' >&2
    exit 1
fi
rm "$export_dir/.github/workflows/example.yml"
printf '%s\n' 'example' >"$export_dir/note.txt"
# A failing grep must never be reported as a clean scan.
mkdir "$export_dir/mock"
printf '%s\n' '#!/bin/sh' 'exit 128' >"$export_dir/mock/git"
chmod 0755 "$export_dir/mock/git"
if PATH="$export_dir/mock:$PATH" scan >/dev/null 2>&1; then
    echo 'Export scan ignored a failed Git operation' >&2
    exit 1
fi
echo 'PASS source export scanner without a Git index'
