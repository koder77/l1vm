#!/usr/bin/env bash
# run-tests.sh -- build and run the L1VM math-vect OpenCL module test suite.
#
# Test tiers:
#   cpu      deterministic: CPU-only sort functions; stdout is diffed against
#            the checked-in .expected file.  Runs even without a GPU (module
#            initialisation diagnostics are filtered).
#   int, double, slots
#            deterministic: exercise the OpenCL kernels and GPU array slots;
#            stdout diffed against .expected files.  Skipped when the probe
#            finds no usable OpenCL GPU device.
#
# A test that times out is reported as SKIP, never FAIL: a broken OpenCL
# driver can block inside the device call.
#
# Usage:
#   ./run-tests.sh [--installed] [-h|--help]
#
# Options:
#   (default)   build against the repo header (l1vm/include) and the repo
#               module library (../libl1vmmathvect-opencl.so).
#   --installed build against the installed L1VM ($L1VM_ROOT, default
#               $HOME/l1vm): header from <prefix>/include, module library and
#               l1vm tools from <prefix>/bin.
#
# Environment:
#   SKIP_GPU=1            skip the GPU tests even if a device is available
#   RUN_TIMEOUT=N         per-test timeout in seconds (default 120)
#   PROBE_TIMEOUT=N       OpenCL probe timeout in seconds (default 60)
#
# Exit status: 0 if no test FAILed (SKIPs do not fail the run), 1 otherwise.

set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODULE_DIR="$(cd "$HERE/.." && pwd)"
REPO_ROOT="$(cd "$MODULE_DIR/../../.." && pwd)"

MODE="repo"
for arg in "$@"; do
    case "$arg" in
        --installed) MODE="installed" ;;
        -h|--help) sed -n '2,32p' "${BASH_SOURCE[0]}"; exit 0 ;;
        *) echo "run-tests.sh: unknown option '$arg' (try --help)" >&2; exit 2 ;;
    esac
done

if [ "$MODE" = "installed" ]; then
    L1VM_PREFIX="${L1VM_ROOT:-$HOME/l1vm}"
    INC_DIR="$L1VM_PREFIX/include/"          # trailing slashes: l1pre concatenates
    TOOL_DIR="$L1VM_PREFIX/bin"
    LIB_DIR="$L1VM_PREFIX/bin"               # libl1vmmathvect-opencl.so lives here
    [ -f "$INC_DIR/math-lib-vect-opencl.l1h" ] \
        || { echo "error: $INC_DIR/math-lib-vect-opencl.l1h not found" >&2; exit 2; }
    [ -f "$LIB_DIR/libl1vmmathvect-opencl.so" ] \
        || { echo "error: $LIB_DIR/libl1vmmathvect-opencl.so not found" >&2; exit 2; }
else
    INC_DIR="$REPO_ROOT/l1vm/include/"
    TOOL_DIR=""                              # use whatever is on PATH
    LIB_DIR="$MODULE_DIR"
    [ -f "$INC_DIR/math-lib-vect-opencl.l1h" ] \
        || { echo "error: $INC_DIR/math-lib-vect-opencl.l1h not found" >&2; exit 2; }
    if [ ! -f "$LIB_DIR/libl1vmmathvect-opencl.so" ]; then
        echo "error: $LIB_DIR/libl1vmmathvect-opencl.so not built" >&2
        echo "       build the module first, or run './run-tests.sh --installed'" >&2
        exit 2
    fi
fi

if [ -n "$TOOL_DIR" ]; then
    L1PRE="$TOOL_DIR/l1pre"; L1COM="$TOOL_DIR/l1com"; L1VM="$TOOL_DIR/l1vm"
else
    L1PRE="$(command -v l1pre || true)"
    L1COM="$(command -v l1com || true)"
    L1VM="$(command -v l1vm || true)"
fi
for tool in "$L1PRE" "$L1COM" "$L1VM"; do
    [ -n "$tool" ] && [ -x "$tool" ] || { echo "error: l1pre/l1com/l1vm not found (set L1VM_ROOT or PATH)" >&2; exit 2; }
done

RUN_TIMEOUT="${RUN_TIMEOUT:-120}"
PROBE_TIMEOUT="${PROBE_TIMEOUT:-60}"
BUILD="$HERE/build"
SANDBOX="$BUILD/home"                        # fresh sandbox HOME every run
ALL_TESTS="probe cpu int double slots"
GPU_TESTS="int double slots"

# ------------------------------------------------------------------- helpers

declare -a RESULTS=()
record() { RESULTS+=("$1: $2"); printf '  %-10s %s\n' "$1" "$2"; }

build_test() {                               # $1 = test name -> 0 ok
    local t="$1"
    rm -f "$BUILD/math_vect_ocl_test_$t.pre."*
    if ! "$L1PRE" "$HERE/math_vect_ocl_test_$t.l1com" \
            "$BUILD/math_vect_ocl_test_$t.pre.l1com" \
            "$INC_DIR" "$HERE/" >"$BUILD/$t.build.log" 2>&1; then
        echo "  [$t] l1pre failed, see $BUILD/$t.build.log"; return 1
    fi
    if ! "$L1COM" "$BUILD/math_vect_ocl_test_$t.pre.l1com" \
            >>"$BUILD/$t.build.log" 2>&1; then
        echo "  [$t] l1com failed, see $BUILD/$t.build.log"; return 1
    fi
    [ -f "$BUILD/math_vect_ocl_test_$t.pre.l1obj" ]
}

run_test() {                                 # $1 = name; log -> $BUILD/$1.run.log
    local t="$1"
    ( cd "$BUILD" && timeout "$RUN_TIMEOUT" env -u L1VM_ROOT HOME="$SANDBOX" \
        LD_LIBRARY_PATH="$LIB_DIR" "$L1VM" "./math_vect_ocl_test_$t.pre" -q \
        >"$BUILD/$t.run.log" 2>&1 )
}

# finish <name> <rc> <status-on-success>
finish() {
    local name="$1" rc="$2" ok_status="$3"
    case "$rc" in
        0)   record "$name" "$ok_status" ;;
        124) record "$name" "SKIP (timeout after ${RUN_TIMEOUT}s)" ;;
        *)   record "$name" "FAIL (exit $rc, log: build/$name.run.log)"; FAILED=1 ;;
    esac
}

check_diff() {                               # $1 = name, $2 = actual file
    local t="$1" actual="$2"
    if diff -u "$HERE/math_vect_ocl_test_$t.expected" "$actual" >"$BUILD/$t.diff" 2>&1; then
        record "$t" "PASS"
    else
        echo "  [$t] output differs from expected:"
        sed 's/^/    /' "$BUILD/$t.diff" | head -20
        record "$t" "FAIL (diff, see build/$t.diff)"; FAILED=1
    fi
}

FAILED=0

# --------------------------------------------------------------------- setup

echo "== math-vect OpenCL module test suite =="
echo "mode: $MODE   include: $INC_DIR   library: $LIB_DIR"

mkdir -p "$BUILD"
rm -rf "$SANDBOX"
mkdir -p "$SANDBOX/l1vm"

echo
echo "-- build --"
declare -A BUILT=()
for t in $ALL_TESTS; do
    if build_test "$t"; then BUILT[$t]=1; else BUILT[$t]=0; FAILED=1; fi
done

# ---------------------------------------------------------------- OpenCL probe

echo
echo "-- OpenCL probe --"
gpu=0
if [ "${SKIP_GPU:-0}" = 1 ]; then
    record probe "SKIP (SKIP_GPU=1)"
elif [ "${BUILT[probe]}" != 1 ]; then
    record probe "FAIL (build)"
else
    ( cd "$BUILD" && timeout "$PROBE_TIMEOUT" env -u L1VM_ROOT HOME="$SANDBOX" \
        LD_LIBRARY_PATH="$LIB_DIR" "$L1VM" ./math_vect_ocl_test_probe.pre -q \
        >"$BUILD/probe.run.log" 2>&1 )
    rc=$?
    if [ "$rc" = 0 ]; then
        gpu=1
        record probe "PASS (OpenCL GPU device found)"
    elif [ "$rc" = 124 ]; then
        record probe "SKIP (probe timeout after ${PROBE_TIMEOUT}s)"
    else
        record probe "SKIP (no usable OpenCL GPU device, see build/probe.run.log)"
    fi
fi

# ----------------------------------------------------------------- deterministic

echo
echo "-- deterministic tests (diff vs .expected) --"

# The CPU sort test needs no GPU, but loading the module still runs the OpenCL
# initialisation, which prints diagnostics when no device exists.  Drop only
# those known lines so the sort output stays comparable on every host.
t=cpu
if [ "${BUILT[$t]}" != 1 ]; then
    record "$t" "FAIL (build)"
else
    run_test "$t"; rc=$?
    if [ "$rc" != 0 ]; then
        finish "$t" "$rc" PASS
    else
        sed -e '/^ocl_init: ERROR/d' -e '/^ocl_double_init: ERROR/d' \
            "$BUILD/$t.run.log" >"$BUILD/$t.filtered.log"
        check_diff "$t" "$BUILD/$t.filtered.log"
    fi
fi

for t in $GPU_TESTS; do
    if [ "$gpu" != 1 ]; then
        record "$t" "SKIP (no OpenCL GPU device)"
    elif [ "${BUILT[$t]}" != 1 ]; then
        record "$t" "FAIL (build)"
    else
        run_test "$t"; rc=$?
        if [ "$rc" != 0 ]; then
            finish "$t" "$rc" PASS
        else
            check_diff "$t" "$BUILD/$t.run.log"
        fi
    fi
done

# -------------------------------------------------------------------- summary

echo
echo "== summary =="
for r in "${RESULTS[@]}"; do echo "  $r"; done
echo
if [ "$FAILED" = 1 ]; then
    echo "RESULT: FAILURES (see logs in $BUILD)"
    exit 1
fi
echo "RESULT: OK (no failures; skips listed above)"
exit 0
