#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${KEY_HANDLE_BUILD_DIR:-/tmp/uid80388-key-handle-build}"
ARTIFACT_DIR="${KEY_HANDLE_ARTIFACT_DIR:-$ROOT/artifacts/key-handle-lifecycle}"
SOAK_SECONDS="${KEY_HANDLE_SOAK_SECONDS:-3}"
JOBS="$(nproc 2>/dev/null || echo 4)"

mkdir -p "$BUILD_DIR" "$ARTIFACT_DIR"
cd "$ROOT"

echo "[1/5] Whitespace check"
git diff --check

echo "[2/5] Regenerate the Autotools build system when needed"
if [[ ! -x "$ROOT/configure" || "$ROOT/Makefile-test.am" -nt "$ROOT/Makefile.in" ]]; then
    if [[ -d /home/dev/autoconf-archive/m4 ]]; then
        export ACLOCAL_PATH="/home/dev/autoconf-archive/m4${ACLOCAL_PATH:+:$ACLOCAL_PATH}"
    fi
    ./bootstrap
fi

echo "[3/5] Configure a unit-free out-of-tree build"
if [[ ! -f "$BUILD_DIR/Makefile" ]]; then
    (
        cd "$BUILD_DIR"
        "$ROOT/configure" \
            --disable-unit \
            --disable-integration \
            --with-crypto=ossl
    )
fi

echo "[4/5] Build the key-store handle lifecycle test"
make -C "$BUILD_DIR" test/unit/fapi-key-handle-lifecycle -j"$JOBS"
BIN="$BUILD_DIR/test/unit/fapi-key-handle-lifecycle"

echo "[5/5] Run functional, stress and soak checks"
"$BIN" --quick 2>&1 | tee "$ARTIFACT_DIR/test-quick.log"
"$BIN" --cycles=20000 2>&1 | tee "$ARTIFACT_DIR/test-full.log"
"$BIN" --soak-seconds="$SOAK_SECONDS" --cycles=2000000 2>&1 \
    | tee "$ARTIFACT_DIR/soak-${SOAK_SECONDS}s.log"

grep -q 'KEY_HANDLE_LIFECYCLE: RESULT: PASS' "$ARTIFACT_DIR/test-quick.log"
grep -q 'KEY_HANDLE_LIFECYCLE: RESULT: PASS' "$ARTIFACT_DIR/test-full.log"
grep -q 'KEY_HANDLE_LIFECYCLE: RESULT: PASS' "$ARTIFACT_DIR/soak-${SOAK_SECONDS}s.log"

echo "VERIFY_KEY_HANDLE_LIFECYCLE_OK"
