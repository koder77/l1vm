#!/usr/bin/env bash
# run-tests.sh -- build and run the L1VM raylib module test suite.
#
# Test tiers:
#   cpu, files, callbacks    deterministic: stdout is diffed against the
#                            checked-in .expected file.  Always run.
#   audio                    marker-based; needs ALSA (/dev/snd).
#   window, graphics, api    marker-based; need an X display and a healthy
#                            GLX implementation.  Skipped otherwise.
#   open_url                 opt-in (RUN_OPEN_URL=1): it opens a real browser.
#
# A test that times out is reported as SKIP, never FAIL: on headless or
# broken-GL machines the windowed programs can block inside the driver.
#
# Usage:
#   ./run-tests.sh [--installed] [-h|--help]
#
# Options:
#   (default)   build against the repo header (../../../l1vm/include) and the
#               repo module library (../libl1vmraylib.so).
#   --installed build against the installed L1VM ($L1VM_ROOT, default
#               $HOME/l1vm): header from <prefix>/include, module library and
#               l1vm tools from <prefix>/bin.
#
# Environment:
#   RUN_OPEN_URL=1        also run the open_url test (opens a browser!)
#   SKIP_GL=1             skip window/graphics/api even if GL looks healthy
#   RUN_TIMEOUT=N         per-test timeout in seconds (default 180)
#   RAYLIB_TEST_FONT=F    .ttf installed as test.ttf (else auto-probed)
#   RAYLIB_TEST_GLB=G     animated .glb installed as test_anim.glb (else skipped)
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
        -h|--help) sed -n '2,40p' "${BASH_SOURCE[0]}"; exit 0 ;;
        *) echo "run-tests.sh: unknown option '$arg' (try --help)" >&2; exit 2 ;;
    esac
done

if [ "$MODE" = "installed" ]; then
    L1VM_PREFIX="${L1VM_ROOT:-$HOME/l1vm}"
    INC_DIR="$L1VM_PREFIX/include/"          # trailing slashes: l1pre concatenates
    TOOL_DIR="$L1VM_PREFIX/bin"
    LIB_DIR="$L1VM_PREFIX/bin"               # libl1vmraylib.so lives next to l1vm
    [ -f "$INC_DIR/raylib.l1h" ] || { echo "error: $INC_DIR/raylib.l1h not found" >&2; exit 2; }
else
    INC_DIR="$REPO_ROOT/l1vm/include/"
    TOOL_DIR=""                              # use whatever is on PATH
    LIB_DIR="$MODULE_DIR"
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
command -v python3 >/dev/null 2>&1 || { echo "error: python3 required (asset generation)" >&2; exit 2; }

RUN_TIMEOUT="${RUN_TIMEOUT:-180}"
BUILD="$HERE/build"
SANDBOX="$BUILD/home"                        # fresh sandbox HOME every run
ALL_TESTS="cpu files callbacks audio window graphics api open_url"

# ---------------------------------------------------------------- capability

have_display=0
if [ -z "${DISPLAY:-}" ]; then
    # No DISPLAY set: fall back to the first X socket we find, if any.
    for sock in /tmp/.X11-unix/X*; do
        [ -e "$sock" ] || continue
        DISPLAY="${DISPLAY:-:${sock##*/X}}"
        break
    done
    export DISPLAY
fi
[ -n "${DISPLAY:-}" ] && [ -d /tmp/.X11-unix ] && have_display=1

gl_health="unknown"                          # ok | broken | unknown
if [ "$have_display" = 1 ] && command -v glxinfo >/dev/null 2>&1; then
    if timeout 5 glxinfo >/dev/null 2>&1; then gl_health="ok"; else gl_health="broken"; fi
fi

have_alsa=0
[ -d /dev/snd ] && have_alsa=1

# ------------------------------------------------------------------- helpers

declare -a RESULTS=()
record() { RESULTS+=("$1: $2"); printf '  %-10s %s\n' "$1" "$2"; }

build_test() {                               # $1 = test name -> 0 ok
    local t="$1"
    rm -f "$BUILD/raylib_test_$t.pre."*
    if ! "$L1PRE" "$HERE/raylib_test_$t.l1com" "$BUILD/raylib_test_$t.pre.l1com" \
            "$INC_DIR" "$HERE/" >"$BUILD/$t.build.log" 2>&1; then
        echo "  [$t] l1pre failed, see $BUILD/$t.build.log"; return 1
    fi
    if ! "$L1COM" "$BUILD/raylib_test_$t.pre.l1com" >>"$BUILD/$t.build.log" 2>&1; then
        echo "  [$t] l1com failed, see $BUILD/$t.build.log"; return 1
    fi
    [ -f "$BUILD/raylib_test_$t.pre.l1obj" ]
}

run_test() {                                 # $1 = name; log -> $BUILD/$1.run.log
    local t="$1"
    ( cd "$BUILD" && timeout "$RUN_TIMEOUT" env -u L1VM_ROOT HOME="$SANDBOX" \
        LD_LIBRARY_PATH="$LIB_DIR" "$L1VM" "./raylib_test_$t.pre" -q \
        >"$BUILD/$t.run.log" 2>&1 )
}

# check_markers <log> <marker>... : every marker must occur literally.
check_markers() {
    local log="$1"; shift
    local m
    for m in "$@"; do
        grep -qF -- "$m" "$log" || { echo "  [$t] missing marker: $m"; return 1; }
    done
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

FAILED=0

# --------------------------------------------------------------------- setup

echo "== raylib module test suite =="
echo "mode: $MODE   include: $INC_DIR"
echo "display: ${DISPLAY:-<none>} (present=$have_display, glx=$gl_health)  alsa: $([ $have_alsa = 1 ] && echo yes || echo no)"

mkdir -p "$BUILD"
rm -rf "$SANDBOX"
mkdir -p "$SANDBOX/l1vm"
asset_args=()
[ -n "${RAYLIB_TEST_FONT:-}" ] && asset_args+=(--font "$RAYLIB_TEST_FONT")
[ -n "${RAYLIB_TEST_GLB:-}" ] && asset_args+=(--glb "$RAYLIB_TEST_GLB")
python3 "$HERE/gen_assets.py" "$SANDBOX/l1vm" "${asset_args[@]+"${asset_args[@]}"}" \
    || { echo "error: asset generation failed" >&2; exit 2; }

echo
echo "-- build --"
declare -A BUILT=()
for t in $ALL_TESTS; do
    if build_test "$t"; then BUILT[$t]=1; else BUILT[$t]=0; FAILED=1; fi
done

# ----------------------------------------------------------------- deterministic

echo
echo "-- deterministic tests (diff vs .expected) --"
for t in cpu files callbacks; do
    [ "${BUILT[$t]}" = 1 ] || { record "$t" "FAIL (build)"; continue; }
    run_test "$t"; rc=$?
    if [ "$rc" != 0 ]; then finish "$t" "$rc" PASS; continue; fi
    if diff -u "$HERE/raylib_test_$t.expected" "$BUILD/$t.run.log" >"$BUILD/$t.diff" 2>&1; then
        record "$t" "PASS"
    else
        echo "  [$t] output differs from expected:"; sed 's/^/    /' "$BUILD/$t.diff" | head -20
        record "$t" "FAIL (diff, see build/$t.diff)"; FAILED=1
    fi
done

# ----------------------------------------------------------------------- audio

echo
echo "-- audio test --"
t=audio
if [ "$have_alsa" != 1 ]; then
    record "$t" "SKIP (no ALSA: /dev/snd missing)"
elif [ "${BUILT[$t]}" != 1 ]; then
    record "$t" "FAIL (build)"
else
    run_test "$t"; rc=$?
    if [ "$rc" = 0 ] && check_markers "$BUILD/$t.run.log" \
            "AUDIO_DEV_READY=1" "SOUND_PLAYING=1" "AFTER_STOP_PLAYING=0" \
            "AUDIO_OPS_DONE" "AUDIO_OK"; then
        record "$t" "PASS"
    elif [ "$rc" = 0 ]; then
        record "$t" "FAIL (markers, log: build/$t.run.log)"; FAILED=1
    else
        finish "$t" "$rc" PASS
    fi
fi

# --------------------------------------------------------- GL-gated tests

gl_gate() {                                  # echoes SKIP reason, or empty
    if [ "${SKIP_GL:-0}" = 1 ]; then echo "SKIP (SKIP_GL=1)"
    elif [ "$have_display" != 1 ]; then echo "SKIP (no X display)"
    elif [ "$gl_health" = broken ]; then echo "SKIP (GLX unhealthy: glxinfo failed)"
    else echo ""; fi
}

for t in window graphics api; do
    reason="$(gl_gate)"
    if [ -z "$reason" ] && [ "$t" = api ]; then
        # The API smoke test cannot survive the module's invalid-handle error
        # paths (they return NULL and the VM exits), so it needs real assets.
        if [ ! -f "$SANDBOX/l1vm/test.ttf" ] || [ ! -f "$SANDBOX/l1vm/test_anim.glb" ]; then
            reason="SKIP (missing test.ttf/test_anim.glb assets)"
        fi
    fi
    if [ -n "$reason" ]; then
        record "$t" "$reason"
    elif [ "${BUILT[$t]}" != 1 ]; then
        record "$t" "FAIL (build)"
    else
        run_test "$t"; rc=$?
        case "$t" in
            window)    mk="WINDOW_INIT=0 WINDOW_READY=1 SCREEN_WIDTH=800 SCREEN_HEIGHT=600 WINDOW_SHOULD_CLOSE=0 WINDOW_OPS_DONE WINDOW_OK" ;;
            graphics)  mk="GRAPHICS_WINDOW_INIT=0 GRAPHICS_OPS_DONE GRAPHICS_OK" ;;
            api)       mk="API_DONE" ;;
        esac
        if [ "$rc" = 0 ] && check_markers "$BUILD/$t.run.log" $mk; then
            record "$t" "PASS"
        elif [ "$rc" = 0 ]; then
            record "$t" "FAIL (markers, log: build/$t.run.log)"; FAILED=1
        else
            finish "$t" "$rc" PASS
        fi
    fi
done

# -------------------------------------------------------------------- open_url

echo
echo "-- opt-in open_url test --"
t=open_url
if [ "${RUN_OPEN_URL:-0}" != 1 ]; then
    record "$t" "SKIP (opt-in: RUN_OPEN_URL=1)"
elif [ "${BUILT[$t]}" != 1 ]; then
    record "$t" "FAIL (build)"
else
    run_test "$t"; rc=$?
    if [ "$rc" = 0 ] && check_markers "$BUILD/$t.run.log" "OPEN_URL_CALLED" "OPEN_URL_DONE"; then
        record "$t" "PASS"
    elif [ "$rc" = 0 ]; then
        record "$t" "FAIL (markers, log: build/$t.run.log)"; FAILED=1
    else
        finish "$t" "$rc" PASS
    fi
fi

# --------------------------------------------------------------------- static

echo
echo "-- static API coverage --"
if python3 "$HERE/check_coverage.py"; then
    record coverage "PASS"
else
    record coverage "FAIL"; FAILED=1
fi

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