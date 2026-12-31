#!/usr/bin/env bash
set -euo pipefail

TMPDIR=$(mktemp -d /tmp/xtra-lc-tmp.XXXXXX)
export TMPDIR
trap 'rm -rf "$TMPDIR"' EXIT

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"
HARNESS="$REPO_DIR/thirdparty_libs/latency_sim/tests/run_latencycheck_test.sh"
export VALGRIND_OPTS="${VALGRIND_OPTS:---fair-sched=yes}"

bash "$HARNESS" "$@"
