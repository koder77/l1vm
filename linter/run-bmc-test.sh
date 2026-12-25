#!/bin/bash
# Regression tests for the CBMC-style bounded model checking pass.
# Usage: ./run-bmc-test.sh [path-to-l1vm-linter]

set -u

here="$(cd "$(dirname "$0")" && pwd)"
linter="${1:-$here/l1vm-linter}"
unwind="$here/bmc-unwind.l1com"
pass="$here/bmc-pass.l1com"
fileloc="$here/bmc-file-loc.l1com"
contracts="$here/bmc-contracts.l1com"
race="$here/bmc-race.l1com"
race2="$here/bmc-race2.l1com"
bounds="$here/bmc-bounds.l1com"
globals="$here/bmc-globals-test.l1com"
race3="$here/bmc-race3.l1com"
intr1="$here/bmc-intr1-precision.l1com"

if [ ! -x "$linter" ]; then
    echo "error: linter executable not found: $linter" >&2
    echo "build it first with: CC=gcc ./make.sh" >&2
    exit 1
fi

if ! (nm "$linter" 2>/dev/null || strings "$linter" 2>/dev/null) | grep -q 'Z3_mk_context'; then
    echo "Z3 solver support not compiled in; skipping BMC regression test"
    exit 0
fi

failed=0
check()
{
    local description="$1"
    local condition="$2"
    if ! eval "$condition"; then
        echo "FAIL: $description" >&2
        failed=1
    else
        echo "ok: $description"
    fi
}

# 1. Exceeded unwinding bound is UNKNOWN by default and exit code stays 0.
output="$("$linter" -bmc -k 3 "$unwind" 2>&1)"
status=$?
check "UNKNOWN VC is reported" "grep -qF 'bmc: [main.unwinding.' <<< \"\$output\" && grep -qF 'UNKNOWN: loop unwinding bound exceeded' <<< \"\$output\""
check "report contains the source filename" "grep -qF \"file: '$unwind' line: 12\" <<< \"\$output\""
check "default exit code is 0" "[ \"\$status\" -eq 0 ]"

# 2. --unknown-exit maps UNKNOWN to a CI-friendly nonzero exit code.
output="$("$linter" -bmc -k 3 --unknown-exit=2 "$unwind" 2>&1)"
status=$?
check "--unknown-exit=2 returns 2" "[ \"\$status\" -eq 2 ]"

# 3. Fatal unwinding assertions turn the exceeded bound into a FAIL diagnostic.
output="$("$linter" -bmc -k 3 --unwinding-assertions=fatal "$unwind" 2>&1)"
status=$?
check "fatal unwinding assertion reports a solver error" "grep -qF 'linter error: solver: loop unwinding bound exceeded' <<< \"\$output\""
check "fatal report contains the source filename and line" "grep -qF \"file: '$unwind' line: 12\" <<< \"\$output\""
check "fatal unwinding assertion returns 1" "[ \"\$status\" -eq 1 ]"

# 4. Counterexample traces are available on request.
output="$("$linter" -bmc -k 3 --trace "$unwind" 2>&1)"
check "trace header is printed" "grep -qF 'bmc: counterexample for main.unwinding.' <<< \"\$output\""
check "trace contains modelled variables" "grep -qF '#0 main.' <<< \"\$output\""

# 5. SARIF output is machine readable and carries the source location.
rm -f "$unwind.sarif"
"$linter" -bmc -k 3 --unwinding-assertions=fatal --sarif "$unwind" > /dev/null 2>&1
check "SARIF file was written" "[ -f \"$unwind.sarif\" ]"
check "SARIF contains the status" "grep -qF '\"status\": \"FAIL\"' \"$unwind.sarif\""
check "SARIF contains the line number" "grep -qF '\"startLine\": 12' \"$unwind.sarif\""
rm -f "$unwind.sarif"

# 6. A sufficient bound yields a PASS verification condition.
output="$("$linter" -bmc -k 4 "$pass" 2>&1)"
status=$?
check "sufficient bound reports PASS" "grep -qF '1 PASS, 0 FAIL, 0 UNKNOWN' <<< \"\$output\""
check "sufficient bound returns 0" "[ \"\$status\" -eq 0 ]"

# 7. FILE: marker attribution. a.l1h and b.l1h each report a division by
# zero at their own per-file line 8; the file index must keep both reports
# distinct, and the main-region finding must use the program filename.
rm -f "$fileloc.l1lint"
output="$("$linter" -bmc "$fileloc" 2>&1)"
status=$?
rm -f "$fileloc.l1lint"
check "include report uses the FILE: marker name" "grep -qF \"file: 'a.l1h' line: 8\" <<< \"\$output\""
check "second include file reports the same per-file line" "grep -qF \"file: 'b.l1h' line: 8\" <<< \"\$output\""
check "main region report uses the program filename" "grep -qF \"file: '$fileloc' line: 16\" <<< \"\$output\""
check "raw FILE: marker never leaks into a report" "! grep -qF \"file: 'FILE:\" <<< \"\$output\""
check "three attributed FAILs return 1" "[ \"\$status\" -eq 1 ]"

# 8. Contract VCs and unsafe region audits. The alwaysAbort precondition
# guard fires on every path (FAIL), holdPre/holdPost prove their contracts
# (PASS), rawUnsafe needs an audit (UNKNOWN) and auditUnsafe carries an
# "unsafe-audit" justification comment (PASS).
rm -f "$contracts.l1lint" "$contracts.sarif"
output="$("$linter" -bmc "$contracts" 2>&1)"
status=$?
check "precondition violation is reported" "grep -qF 'linter error: solver: precondition violated on every feasible path' <<< \"\$output\""
check "violation report has file and line" "grep -qF \"file: '$contracts' line: 26\" <<< \"\$output\""
check "unaudited unsafe region is UNKNOWN" "grep -qF 'UNKNOWN: unsafe region disables memory bounds checks (audit required)' <<< \"\$output\""
check "VC summary counts contract proofs and audits" "grep -qF '3 PASS, 1 FAIL, 1 UNKNOWN' <<< \"\$output\""
check "contract violation returns 1" "[ \"\$status\" -eq 1 ]"
rm -f "$contracts.l1lint"

output="$("$linter" "$contracts" 2>&1)"
check "default mode still reports the contract violation" "grep -qF 'linter error: solver: precondition violated on every feasible path' <<< \"\$output\""
check "default mode stays quiet about audits" "! grep -qF 'audit required' <<< \"\$output\""
rm -f "$contracts.l1lint"

"$linter" -bmc --sarif "$contracts" > /dev/null 2>&1
check "SARIF records the contract FAIL" "grep -qF 'contract.pre' \"$contracts.sarif\""
check "SARIF records the postcondition proof" "grep -qF 'contract.post' \"$contracts.sarif\""
check "SARIF records the unsafe audit VCs" "grep -qF 'unsafe.71' \"$contracts.sarif\" && grep -qF 'unsafe.83' \"$contracts.sarif\""
rm -f "$contracts.sarif" "$contracts.l1lint"

# 9. Concurrency VCs: shared-state and data-race hazards. counter is
# written unlocked by the thread functions incA and incB (FAIL at each
# racing write) and by main between spawn and join (FAIL); safedata is
# only written under globallock/globalunlock (silent) and t~ is
# thread-local (silent). The write after (:join !) is safe.
rm -f "$race.l1lint" "$race.sarif"
output="$("$linter" -bmc "$race" 2>&1)"
status=$?
check "thread write/write race is reported" "grep -qF \"linter error: solver: data race hazard: shared variable 'counter' is written by thread functions 'incA', 'incB' without synchronization\" <<< \"\$output\""
check "racing write report has file and line" "grep -qF \"file: '$race' line: 55\" <<< \"\$output\""
check "main write during thread run is reported" "grep -qF \"linter error: solver: shared variable 'counter' is written in main while threads may still run (data race hazard)\" <<< \"\$output\""
check "main write report has file and line" "grep -qF \"file: '$race' line: 39\" <<< \"\$output\""
check "exactly three race FAILs" "grep -qF '0 PASS, 3 FAIL, 0 UNKNOWN' <<< \"\$output\""
check "locked shared data stays silent" "! grep -qF \"shared variable 'safedata'\" <<< \"\$output\""
check "thread-local writes stay silent" "! grep -F 'race hazard' <<< \"\$output\" | grep -qF 't~'"
check "race FAILs return 1" "[ \"\$status\" -eq 1 ]"

output="$("$linter" "$race" 2>&1)"
check "default mode still reports the races" "grep -qF 'data race hazard' <<< \"\$output\""
rm -f "$race.l1lint"

"$linter" -bmc --sarif "$race" > /dev/null 2>&1
check "SARIF records the race VCs" "grep -qF 'incA.race.55' \"$race.sarif\" && grep -qF 'incB.race.71' \"$race.sarif\" && grep -qF 'main.race.39' \"$race.sarif\""
rm -f "$race.sarif" "$race.l1lint"

# 10. No false positives on the real L1VM threading examples: their
# shared state is either thread-private (~), lock-protected or written
# before the spawn.
threads=(
    "$here/thread/pthread.l1com"
    "$here/thread/pthread-2.l1com"
    "$here/thread/hello-sched-3.l1com"
    "$here/thread/webserver-thread-local-2.l1com"
)
for tf in "${threads[@]}"; do
    if [ -f "$tf" ]; then
        output="$("$linter" "$tf" 2>&1)"
        check "no race findings in $(basename "$tf")" "! grep -qF 'race hazard' <<< \"\$output\" && ! grep -qF 'written in main while threads' <<< \"\$output\""
        rm -f "$tf.l1lint"
    fi
done

# 11. Concurrency v2: read/write hazards and races through callee
# analysis. writer and reader race on 'flag' (R/W hazard at each of their
# accesses); t1 and t2 both call bump, which writes 'shared' (write/write
# race at bump); dentry and dentry2 reach deepwrite through middle, so the
# race on 'depth' sits two frames down and only the default depth sees it.
# seq is written and read inside one thread entry and is never flagged.
rm -f "$race2.l1lint" "$race2.sarif"
output="$("$linter" -bmc "$race2" 2>&1)"
status=$?
check "read/write race on flag is reported" "grep -qF \"linter error: solver: data race hazard: shared variable 'flag' is written by 'writer' and read by 'reader' without synchronization\" <<< \"\$output\""
check "r/w race report has file and line" "grep -qF \"file: '$race2' line: 75\" <<< \"\$output\""
check "callee write/write race on shared via bump is reported" "grep -qF \"linter error: solver: data race hazard: shared variable 'shared' is written by thread functions 'bump' without synchronization\" <<< \"\$output\""
check "callee race report has file and line" "grep -qF \"file: '$race2' line: 114\" <<< \"\$output\""
check "depth-2 callee race on depth via deepwrite is reported" "grep -qF \"linter error: solver: data race hazard: shared variable 'depth' is written by thread functions 'deepwrite' without synchronization\" <<< \"\$output\""
check "depth-2 race report has file and line" "grep -qF \"file: '$race2' line: 159\" <<< \"\$output\""
check "exactly four race FAILs at default depth" "grep -qF '0 PASS, 4 FAIL, 0 UNKNOWN' <<< \"\$output\""
check "sequential seq access is never flagged" "! grep -qF \"shared variable 'seq'\" <<< \"\$output\""
check "race2 FAILs return 1" "[ \"\$status\" -eq 1 ]"

output="$("$linter" -bmc --depth 1 "$race2" 2>&1)"
check "depth-2 race on depth disappears with --depth 1" "! grep -qF \"shared variable 'depth'\" <<< \"\$output\""
check "callee race on shared survives --depth 1" "grep -qF \"shared variable 'shared'\" <<< \"\$output\""
check "three race FAILs with --depth 1" "grep -qF '0 PASS, 3 FAIL, 0 UNKNOWN' <<< \"\$output\""
rm -f "$race2.l1lint"

# 12. Memory bounds VCs: the index inside "base [ off ]" is a byte offset,
# the same value the runtime memory_bounds() validates. rg_buf[80] exceeds
# the 80-byte array's last valid offset 72 (range FAIL); ng_buf[-8] is below
# zero (neg FAIL); al_buf[4] is misaligned to the 8-byte element (align
# FAIL); the element reads of bmc_bounds_unknown leave the offset precisely
# modelled so the second access stays provable, while an unevaluable index
# yields an honest UNKNOWN; bmc_bounds_safe and the (unsafe) region stay silent.
rm -f "$bounds.l1lint" "$bounds.sarif"
output="$("$linter" -bmc "$bounds" 2>&1)"
status=$?
check "out-of-range byte offset is reported" "grep -qF \"linter error: solver: byte offset of array 'rg_buf' may exceed its 80 bytes\" <<< \"\$output\""
check "range report has file and line" "grep -qF \"file: '$bounds' line: 40\" <<< \"\$output\""
check "negative byte offset is reported" "grep -qF \"linter error: solver: byte offset of array 'ng_buf' may be negative\" <<< \"\$output\""
check "misaligned byte offset is reported" "grep -qF \"linter error: solver: byte offset of array 'al_buf' may not be aligned to its 8 byte element\" <<< \"\$output\""
check "unevaluable index is UNKNOWN" "grep -qF 'bmc_bounds_unknown.bounds.88] UNKNOWN: bounds of the' <<< \"\$output\""
check "bounds VC totals" "grep -qF '16 PASS, 3 FAIL, 1 UNKNOWN' <<< \"\$output\""
check "safe access stays silent" "! grep -qF \"sf_buf\" <<< \"\$output\""
check "unsafe access stays silent" "! grep -qF \"us_buf\" <<< \"\$output\""
check "bounds FAILs return 1" "[ \"\$status\" -eq 1 ]"

"$linter" -bmc --sarif "$bounds" > /dev/null 2>&1
check "SARIF records the bounds FAIL VCs" "grep -qF 'bmc_bounds_range.bounds.range.40' \"$bounds.sarif\" && grep -qF 'bmc_bounds_align.bounds.align.70' \"$bounds.sarif\" && grep -qF 'bmc_bounds_unknown.bounds.88' \"$bounds.sarif\""
check "SARIF proves the access after an element read" "grep -qF 'bmc_bounds_unknown.bounds.range.87' \"$bounds.sarif\""

# --trace must survive the model-carrying bounds queries (a Z3 model
# use-after-free once crashed exactly this run) and print the concrete
# assignments witnessing each FAIL; a stepless UNKNOWN must not claim
# a counterexample.
output="$("$linter" -bmc --trace "$bounds" 2>&1)"
status=$?
check "bounds --trace completes" "[ \"$status\" -eq 1 ]"
check "trace shows the out-of-range offset" "grep -qF 'bmc_bounds_range.rg_off = 80' <<< \"\$output\""
check "trace shows the negative offset signed" "grep -qF 'bmc_bounds_neg.ng_off = -8' <<< \"\$output\""
check "trace shows the misaligned offset" "grep -qF 'bmc_bounds_align.al_off = 4' <<< \"\$output\""
check "stepless UNKNOWN claims no counterexample" "! grep -qF 'counterexample for bmc_bounds_unknown' <<< \"\$output\""
rm -f "$bounds.sarif" "$bounds.l1lint"

# 13. Variable type modelling: byte/int16/int32/bool operands are modelled
# with their type domain, so a divisor declared zero (or false) is proven
# infeasible; a typed divisor declared non-zero stays silent.
types="$here/bmc-types.l1com"
output="$("$linter" -bmc "$types" 2>&1)"
status=$?
check "typed div0 FAIL count is exactly 4" "[ \"$(grep -cF 'linter error: solver: division by zero on every feasible path!' <<< \"$output\")\" -eq 4 ]"
check "byte div0 has file and line" "grep -qF \"file: '$types' line: 26\" <<< \"\$output\""
check "bool false divisor is proven" "grep -qF \"file: '$types' line: 63\" <<< \"\$output\""
check "safe typed divisor stays silent" "! grep -qF 'ts_y' <<< \"\$output\""
check "typed div0 FAILs return 1" "[ \"$status\" -eq 1 ]"
rm -f "$types.sarif" "$types.l1lint"

# 14. "double" modelling: fp64 variables keep the path precise (an integer
# division-by-zero after a double declaration is still proven), and a
# floating division by zero is IEEE-defined and stays silent.
double="$here/bmc-double.l1com"
output="$("$linter" -bmc "$double" 2>&1)"
status=$?
check "double decl keeps integer div0 provable" "grep -qF \"file: '$double' line: 28\" <<< \"\$output\""
check "double fixture reports exactly one finding" "[ \"$(grep -cF 'linter error:' <<< \"$output\")\" -eq 1 ]"
check "floating div by zero stays silent" "! grep -qF 'ds_z' <<< \"\$output\" && ! grep -qF 'df_w' <<< \"\$output\""
check "double FAIL returns 1" "[ \"$status\" -eq 1 ]"
rm -f "$double.sarif" "$double.l1lint"

# 15. First-class "(assume ...)" / "(assert ...)" path constraints: bare
# constraint lines feed Z3 like the comment annotations.  The contradicting
# assumption FAILs and prunes; a satisfiable assumption stays silent and
# does not prune (the assertion after it still fires); a provable assertion
# stays silent; a satisfiable assumption over a "(nondet ...)" input makes
# the following division provably unsafe; the interval pass treats the
# constraint lines as opaque.
assume="$here/bmc-assume.l1com"
output="$("$linter" -bmc "$assume" 2>&1)"
status=$?
check "contradicting assumption FAILs" "grep -qF 'linter error: solver: assumption can never hold at this point' <<< \"\$output\""
check "assumption FAIL has file and line" "grep -qF \"file: '$assume' line: 19\" <<< \"\$output\""
check "contradicting assertion FAILs" "grep -qF 'linter error: solver: assertion is always false at this point' <<< \"\$output\""
check "assertion FAIL has file and line" "grep -qF \"file: '$assume' line: 30\" <<< \"\$output\""
check "assumption makes nondet division provably unsafe" "grep -qF 'linter error: solver: division by zero on every feasible path' <<< \"\$output\""
check "nondet div0 FAIL has file and line" "grep -qF \"file: '$assume' line: 55\" <<< \"\$output\""
check "interval pass stays silent on the nondet division" "[ \"$(grep -cF 'linter error: division by zero!' <<< \"$output\")\" -eq 0 ]"
check "exactly three constraint VCs" "[ \"$(grep -cF 'linter error: solver:' <<< \"$output\")\" -eq 3 ]"
check "VC summary counts the three FAILs" "grep -qF '3 named verification condition(s): 0 PASS, 3 FAIL, 0 UNKNOWN' <<< \"\$output\""
check "satisfiable assumption stays silent" "[ \"$(grep -cF 'assumption can never hold' <<< \"$output\")\" -eq 1 ]"
check "provably safe function stays silent" "! grep -qF 'aq_x' <<< \"\$output\""
check "constraint FAILs return 1" "[ \"$status\" -eq 1 ]"
rm -f "$assume.l1lint"

# 9. Global data propagation: top-level array dimensions reach every part,
# an out-of-range clean index FAILs, while an in-range access and an index
# tainted by an opaque call stay silent.
rm -f "$globals.l1lint"
output="$("$linter" -bmc -k 8 --depth 4 "$globals" 2>&1)"
status=$?
rm -f "$globals.l1lint"
check "global array bounds FAIL is reported" "grep -qF \"linter error: solver: byte offset of array 'g_arr' may exceed its 40 bytes\" <<< \"\$output\""
check "global array bounds FAIL has file and line" "grep -qF \"file: '$globals' line: 30\" <<< \"\$output\""
check "exactly one solver error in the globals fixture" "[ \"$(grep -cF 'linter error: solver:' <<< \"$output\")\" -eq 1 ]"
check "globals VC summary counts the FAIL" "grep -qF 'named verification condition(s): 3 PASS, 1 FAIL, 0 UNKNOWN' <<< \"\$output\""
check "globals bounds FAIL returns 1" "[ \"$status\" -eq 1 ]"

# 16. Per-opcode intr1 effects in the state transformer: get_cpu (op 4)
# writes only its target variable and globallock (op 6) writes none, so
# the environment stays precise across them and the out-of-range array
# accesses after them FAIL instead of going silent under a full havoc.
rm -f "$intr1.l1lint"
output="$("$linter" -bmc "$intr1" 2>&1)"
status=$?
rm -f "$intr1.l1lint"
check "get_cpu keeps the array offset modelled" "grep -qF \"linter error: solver: byte offset of array 'gc_buf' may exceed its 80 bytes\" <<< \"\$output\""
check "globallock keeps the array offset modelled" "grep -qF \"linter error: solver: byte offset of array 'gl_buf' may exceed its 80 bytes\" <<< \"\$output\""
check "intr1 precision FAILs return 1" "[ \"$status\" -eq 1 ]"

# 17. Race analysis on preprocessed programs: the solver sees the
# expanded intr1 forms - op 19 spawns the loadl-mapped thread entry,
# op 22 joins - and reports the unlocked shared write in both thread
# functions plus main's write between spawn and join. The write after
# the join stays silent (exactly three solver errors).
rm -f "$race3.l1lint"
output="$("$linter" -bmc "$race3" 2>&1)"
status=$?
rm -f "$race3.l1lint"
check "expanded vcpu_RUN spawns are analysed for races" "grep -qF \"linter error: solver: data race hazard: shared variable 'counter' is written by thread functions 'wr_a', 'wr_b' without synchronization\" <<< \"\$output\""
check "expanded-form racing write has file and line" "grep -qF \"file: '$race3' line: 36\" <<< \"\$output\""
check "main write during expanded-form thread run is reported" "grep -qF \"linter error: solver: shared variable 'counter' is written in main while threads may still run (data race hazard)\" <<< \"\$output\""
check "write after the expanded join stays silent" "[ \"$(grep -cF 'linter error: solver:' <<< \"$output\")\" -eq 3 ]"
check "expanded-form race FAILs return 1" "[ \"$status\" -eq 1 ]"

if [ "$failed" -ne 0 ]; then
    exit 1
fi

echo "BMC regression test passed"
exit 0
