#!/bin/bash
# Regression test for the CBMC-style logical bug diagnostics.
# Usage: ./run-logic-test.sh [path-to-l1vm-linter]

set -u

here="$(cd "$(dirname "$0")" && pwd)"
linter="${1:-$here/l1vm-linter}"
program="$here/linter-logic-test.l1com"

if [ ! -x "$linter" ]; then
    echo "error: linter executable not found: $linter" >&2
    echo "build it first with: CC=gcc ./make.sh" >&2
    exit 1
fi

output="$("$linter" "$program" 2>&1)"
status=$?
rm -f "$program.l1lint"

expected=(
    "condition is always true, the else branch is dead code"
    "condition is always false, the then branch is dead code"
    "assertion is always false at this point"
    "assumption can never hold at this point"
    "assignment to constant variable 'zero'"
    "self-assignment of variable 'x' (no-op)"
    "unreachable code (control flow ends before this line)"
    "duplicate switch case value 1"
    "function 'inc' can reach (funcend) without a return value"
    "interprocedural: in function 'divarg' called from 'main': division by zero"
    "interprocedural: in function 'inner': division by zero"
    "interprocedural: in function 'arrow->div' called from 'main': division by zero"
    "division by zero"
    "shift amount out of range"
)

failed=0
for text in "${expected[@]}"; do
    if ! grep -qF "$text" <<< "$output"; then
        echo "MISSING: $text" >&2
        failed=1
    fi
done

if [ "$status" -eq 0 ]; then
    echo "error: linter returned success but warnings were expected" >&2
    failed=1
fi

# "!"-form calls/exit and per-function "~" thread-locals: the fixture is
# clean apart from the duplicate z~ declaration inside one function.
bang="$here/linter-bang-test.l1com"
bang_output="$("$linter" "$bang" 2>&1)"
bang_status=$?
rm -f "$bang.l1lint"
if ! grep -qF "variable 'z~' is declared more than once" <<< "$bang_output"; then
    echo "MISSING: bang fixture duplicate '~' declaration" >&2
    failed=1
fi
if [ "$bang_status" -ne 1 ]; then
    echo "error: bang fixture should return 1 (got $bang_status)" >&2
    failed=1
fi
if [ "$(grep -cF 'linter error:' <<< "$bang_output")" -ne 1 ]; then
    echo "error: bang fixture must report exactly one finding" >&2
    failed=1
fi

# Infer-style summary reuse: the same pure call from an identical state is
# answered with the identical diagnostic at both call sites (the second from
# the summary cache, which re-emits the captured callee diagnostic), and
# --no-ip-cache must produce byte-identical output.
cache="$here/ip-cache.l1com"
cache_output="$("$linter" "$cache" 2>&1)"
cache_status=$?
rm -f "$cache.l1lint"
if [ "$(grep -cF "interprocedural: in function 'cache_probe' called from 'main': division by zero" <<< "$cache_output")" -ne 2 ]; then
    echo "error: cache fixture must report the callee diagnostic at both call sites" >&2
    failed=1
fi
nocache_output="$("$linter" --no-ip-cache "$cache" 2>&1)"
if [ "$cache_output" != "$nocache_output" ]; then
    echo "error: cached and --no-ip-cache runs of the cache fixture differ" >&2
    failed=1
fi
if [ "$cache_status" -ne 1 ]; then
    echo "error: cache fixture should return 1 (got $cache_status)" >&2
    failed=1
fi

if [ "$failed" -ne 0 ]; then
    echo "--- linter output ---" >&2
    echo "$output" >&2
    echo "--- bang fixture output ---" >&2
    echo "$bang_output" >&2
    echo "--- cache fixture output ---" >&2
    echo "$cache_output" >&2
    exit 1
fi

echo "logical bug regression test passed"
exit 0
