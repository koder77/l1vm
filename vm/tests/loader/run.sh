#!/bin/bash
# run.sh - loader tests. Usage: run.sh <workdir> [dir with valid .l1obj files]
#
# Builds the loader alone (loader_check) and both VMs (vm/main.c,
# vm/main-scheduler.c, without JIT) with AddressSanitizer + UBSan and checks:
#   reject, reject_packed   load_object () returns 1 with the expected message
#   accept, accept_packed   load_object () returns 0; a packed object loads to
#                           the same code and data as the unpacked one
#   limits                  configured size limits stop a packed file before it
#                           is decoded, and do not refuse what fits
#   names                   program name and HOME lengths around the buffer size
#   valid                   (optional) every real compiled program still loads
#   exec                    programs the VMs really run: end of code, hot reload
#   embedded                the VM as a library: two runs in one process
# A sanitizer report or a timeout is always a failure.
# Needs: clang, python3 and the bzip3 library (libbzip3, header libbz3.h). If
# it is not installed system wide, set BZ3_INC and BZ3_LIB to its include and
# lib directory. With the bzip3 command line tool in the PATH (or BZ3_TOOL set
# to it) objects packed by it are tested too: it is what "l1asm -pack" calls.
# L1VM_TEST_NO_EXEC=1 skips building and running the VMs.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../.." && pwd)
W=${1:?workdir}; VALID=${2:-}
mkdir -p "$W" && W=$(cd "$W" && pwd)
if [ -n "$VALID" ]; then VALID=$(cd "$VALID" && pwd) || exit 2; fi
# allocator_may_return_null: a refused huge calloc () returns NULL as it does
# without the sanitizer, so the loader's own error path is what gets tested
export ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:allocator_may_return_null=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
SANFLAGS="-w -g -O1 -fsanitize=address,undefined"
BZ3="${BZ3_INC:+-I$BZ3_INC} ${BZ3_LIB:+-L$BZ3_LIB -Wl,-rpath,$BZ3_LIB}"
BZ3_TOOL=${BZ3_TOOL:-$(command -v bzip3 || true)}
LIBSRC="$ROOT/lib-func/string.c $ROOT/lib-func/code_datasize.c $ROOT/lib-func/memory_bounds.c"

clang $SANFLAGS $BZ3 "$HERE/loader_check.c" "$ROOT/vm/load-object.c" $LIBSRC -o "$W/loader_check" -lm -lbzip3 || { echo "BUILD FAILED: loader_check"; exit 2; }
# without sanitizers: for the test that runs under an address space limit
clang -w -O1 $BZ3 "$HERE/loader_check.c" "$ROOT/vm/load-object.c" $LIBSRC -o "$W/loader_check_plain" -lm -lbzip3 || { echo "BUILD FAILED: loader_check_plain"; exit 2; }
clang -w -O1 $BZ3 "$HERE/mk_bz3_seed.c" -o "$W/mk_bz3_seed" -lbzip3 || { echo "BUILD FAILED: mk_bz3_seed"; exit 2; }
rm -rf "$W/cases"
python3 -I "$HERE/mk_cases.py" "$W/cases" >/dev/null || exit 2

# a sanitizer report; its "WARNING: ... failed to allocate" line is not one
SAN='ERROR: AddressSanitizer|runtime error:|SUMMARY: [A-Za-z]*Sanitizer'
pass=0; fail=0; OUT=
ok () { pass=$((pass+1)); }
bad () { fail=$((fail+1)); echo "FAIL $1: $2"; }
# t <label> <seconds> <regex one output line must match, or ''> <text the output
#   must contain, or ''> <dir to run in> <command...>
# The exit code of the command is added to the output as "RC <n>".
t () {
  local label=$1 secs=$2 line=$3 msg=$4 dir=$5 rc; shift 5
  OUT=$(cd "$dir" && timeout "$secs" "$@" </dev/null 2>&1); rc=$?; OUT="$OUT
RC $rc"
  if echo "$OUT" | grep -qE "$SAN"; then bad "$label" "sanitizer: $(echo "$OUT" | grep -m1 -E 'ERROR: AddressSanitizer|runtime error' | cut -c1-150)"
  elif [ $rc -eq 124 ]; then bad "$label" "no answer within $secs s"
  elif [ -n "$line" ] && ! echo "$OUT" | grep -qE "$line"; then bad "$label" "expected a line '$line', got: $(echo "$OUT" | grep -m1 -E '^LOAD|^RC' )"
  elif [ -n "$msg" ] && ! echo "$OUT" | grep -qF -- "$msg"; then bad "$label" "expected message '$msg', got: $(echo "$OUT" | grep -v -E '^LOAD|^RC|^SUM' | tail -1 | cut -c1-120)"
  else ok; fi
}
sum () { echo "$OUT" | grep -m1 '^SUM ' | cut -d' ' -f2; }

# --- generated cases
while IFS=$'\t' read -r group name want msg; do
  case $group in
    reject|accept|reject_packed|accept_packed)
      t "$group/$name" 20 "^LOAD $want\$" "$msg" "$W" ./loader_check "cases/$group/$name" ;;
  esac
done < "$W/cases/expect.tsv"

# --- every accept case, packed with real compression, must load to the same
#     code, data and data info as the unpacked file
mkdir -p "$W/cases/accept_bz3"
for f in "$W"/cases/accept/*.l1obj; do
  n=$(basename "$f" .l1obj)
  "$W/mk_bz3_seed" "$f" "$W/cases/accept_bz3/$n.l1obj.bz3" || { bad "accept_bz3/$n" "can't pack"; continue; }
  t "accept/$n (for comparison)" 20 '^LOAD 0$' '' "$W" ./loader_check "cases/accept/$n"; plain=$(sum)
  t "accept_bz3/$n" 20 '^LOAD 0$' '' "$W" ./loader_check "cases/accept_bz3/$n"
  if [ -n "$plain" ] && [ "$plain" = "$(sum)" ]; then ok; else bad "accept_bz3/$n" "packed and unpacked load differently"; fi
done

# --- the same with the bzip3 command line tool, if there is one. It writes one
#     block of up to 16 MiB by default, mk_bz3_seed blocks of 65 KiB.
if [ -n "$BZ3_TOOL" ]; then
  mkdir -p "$W/cases/accept_tool"
  for f in "$W"/cases/accept/*.l1obj ${VALID:+"$VALID"/*.l1obj}; do
    n=$(basename "$f" .l1obj)
    "$BZ3_TOOL" -c "$f" > "$W/cases/accept_tool/$n.l1obj.bz3" || { bad "accept_tool/$n" "can't pack"; continue; }
    t "accept_tool/$n (for comparison)" 20 '^LOAD 0$' '' "$W" ./loader_check "${f%.l1obj}"; plain=$(sum)
    t "accept_tool/$n" 20 '^LOAD 0$' '' "$W" ./loader_check "cases/accept_tool/$n"
    if [ -n "$plain" ] && [ "$plain" = "$(sum)" ]; then ok; else bad "accept_tool/$n" "packed and unpacked load differently"; fi
  done
else
  echo "note: no bzip3 tool found, objects packed by it are not tested"
fi

# --- size limits, as MAX_CODE_SIZE / MAX_DATA_SIZE set them (here: 1 MiB each)
LIM="L1VM_TEST_MAX_CODE=1048576 L1VM_TEST_MAX_DATA=1048576"
# a packed file that claims far more than the limits is refused before it is
# decoded: the answer has to come at once, not after 128 MiB of work
t "limit/packed_bomb_33_bytes" 5 '^LOAD 1$' 'uncompressed size too big' "$W" env $LIM ./loader_check cases/limit/packed_bomb_33_bytes
# the limits must not refuse a small program
t "limit/small_program" 20 '^LOAD 0$' '' "$W" env $LIM ./loader_check cases/accept/vars_all_types
t "limit/small_program_packed" 20 '^LOAD 0$' '' "$W" env $LIM ./loader_check cases/accept_bz3/vars_all_types
# 3 MiB of data are over the data limit for a full load ...
mkdir -p "$W/cases/limit_bz3"; "$W/mk_bz3_seed" "$W/cases/limit/big_data.l1obj" "$W/cases/limit_bz3/big_data.l1obj.bz3"
t "limit/big_data" 20 '^LOAD 1$' 'data_mem_size to big' "$W" env $LIM ./loader_check cases/limit/big_data
t "limit/big_data_packed" 20 '^LOAD 1$' '' "$W" env $LIM ./loader_check cases/limit_bz3/big_data
# ... and a code hot reload reads the code only, so the unpacked file loads.
# The packed one is refused all the same: it would have to be unpacked as a
# whole first, and the limits are what bounds that work.
t "limit/big_data_code_only" 20 '^LOAD 0$' '' "$W" env $LIM L1VM_TEST_CODE_ONLY=1 ./loader_check cases/limit/big_data
t "limit/big_data_code_only_packed" 20 '^LOAD 1$' 'uncompressed size too big' "$W" env $LIM L1VM_TEST_CODE_ONLY=1 ./loader_check cases/limit_bz3/big_data
t "limit/packed_bomb_33_bytes_code_only" 5 '^LOAD 1$' 'uncompressed size too big' "$W" env $LIM L1VM_TEST_CODE_ONLY=1 ./loader_check cases/limit/packed_bomb_33_bytes

# the limit for the code alone, at its boundary (min_rts has a code size of 17)
t "limit/code_at_limit" 20 '^LOAD 0$' '' "$W" env L1VM_TEST_MAX_CODE=17 ./loader_check cases/accept/min_rts
t "limit/code_over_limit" 20 '^LOAD 1$' 'code_size to big' "$W" env L1VM_TEST_MAX_CODE=16 ./loader_check cases/accept/min_rts
# blocks whose inner header claims 128 MiB of work are refused at once, with limits too
for n in lzp rle; do
  t "limit/packed_inner_${n}_size_128_mib" 5 '^LOAD 1$' "can't decode block" "$W" env $LIM ./loader_check cases/reject_packed/packed_inner_${n}_size_128_mib
done
# --- a second load in the same process (embedded VM) gives the same result
t "twice/vars_all_types" 20 '^LOAD2 0$' 'SUM2 same' "$W" env L1VM_TEST_TWICE=1 ./loader_check cases/accept/vars_all_types
t "twice/vars_all_types_packed" 20 '^LOAD2 0$' 'SUM2 same' "$W" env L1VM_TEST_TWICE=1 ./loader_check cases/accept_bz3/vars_all_types
# --- the data buffer holds the variables and the stacks: a stack size below 1
#     must not make it smaller than the variables
for s in -1000 -1 0; do
  t "stack/size_$s" 20 '^LOAD 1$' 'illegal stack size' "$W" env L1VM_TEST_STACK=$s ./loader_check cases/accept/vars_all_types
done
t "stack/size_1" 20 '^LOAD 0$' '' "$W" env L1VM_TEST_STACK=1 ./loader_check cases/accept/vars_all_types
# the same for the number of CPU cores, and for a product that overflows
for c in -1 0; do
  t "stack/cpu_$c" 20 '^LOAD 1$' 'illegal stack size' "$W" env L1VM_TEST_CPU=$c ./loader_check cases/accept/vars_all_types
done
t "stack/size_times_cpu_overflows" 20 '^LOAD 1$' 'illegal stack size' "$W" env L1VM_TEST_STACK=4611686018427387904 L1VM_TEST_CPU=4 ./loader_check cases/accept/vars_all_types
t "stack/cpu_2" 20 '^LOAD 0$' '' "$W" env L1VM_TEST_CPU=2 ./loader_check cases/accept/vars_all_types
# --- the decoder is sized by the blocks the file has, not by the block size
#     its header names (511 MiB here, for a file of a few bytes): it must load
#     with 1 GiB of address space. No sanitizer: ASan needs far more than that.
t "limit/packed_block_size_511_mib_in_1_gib" 20 '^LOAD 0$' '' "$W" bash -c 'ulimit -v 1048576; exec ./loader_check_plain cases/accept_packed/packed_block_size_511_mib'

# --- real compiled programs
if [ -n "$VALID" ]; then for f in "$VALID"/*.l1obj; do t "valid/$(basename "$f" .l1obj)" 20 '^LOAD 0$' '' "$W" ./loader_check "${f%.l1obj}"; done; fi

# --- program name: objname[512] holds name + ".l1obj.bz3" + '\0', so 501
#     characters are the longest name. Longer ones are refused, not overrun.
for n in 250 400 500 501; do t "name/missing_len_$n" 20 '^LOAD 1$' '' "$W" ./loader_check "$(printf 'x%.0s' $(seq $n))"; done
for n in 502 505 506 511 512 600 2000; do t "name/missing_len_$n" 20 '^LOAD 1$' 'filename too long' "$W" ./loader_check "$(printf 'x%.0s' $(seq $n))"; done
# an existing program at a path of exactly n characters
D=$(printf 'd%.0s' $(seq 200)); mkdir -p "$W/$D/$D"
for n in 500 501 502; do
  p="$D/$D/$(printf 'n%.0s' $(seq $((n - 402))))"; cp "$W/cases/accept/min_rts.l1obj" "$W/$p.l1obj"
  if [ $n -le 501 ]; then t "name/existing_len_$n" 20 '^LOAD 0$' '' "$W" ./loader_check "$p"
  else t "name/existing_len_$n" 20 '^LOAD 1$' 'filename too long' "$W" ./loader_check "$p"; fi
done
# the sandbox path is built from HOME: unset and over-long values are refused
t "name/home_unset" 20 '^LOAD 1$' 'HOME is not set' "$W" env -u HOME ./loader_check no_such_program
t "name/home_600_chars" 20 '^LOAD 1$' 'sandbox root too long' "$W" env HOME="$(printf '/h%.0s' $(seq 300))" ./loader_check no_such_program

# --- programs the VMs run
if [ -z "${L1VM_TEST_NO_EXEC:-}" ]; then
  # the VM sources include "jit.h" from their own directory: build from a copy
  # in which the JIT compiler is switched off
  rm -rf "$W/vmsrc"; mkdir -p "$W/vmsrc/vm"
  cp "$ROOT"/vm/*.c "$ROOT"/vm/*.h "$W/vmsrc/vm/"; ln -s "$ROOT/include" "$W/vmsrc/include"; ln -s "$ROOT/lib-func" "$W/vmsrc/lib-func"
  sed -i 's/^#define JIT_COMPILER .*/#define JIT_COMPILER 0/' "$W/vmsrc/vm/jit.h"
  rm -f "$W/vm-main" "$W/vm-main-scheduler" "$W/embed-main" "$W/embed-main-jit"		# no binary of an earlier run
  for m in main main-scheduler; do
    ( cd "$W/vmsrc/vm" && clang $SANFLAGS $BZ3 $m.c load-object.c debugger.c ../lib-func/string.c ../lib-func/code_datasize.c ../lib-func/memory_bounds.c \
        -o "$W/vm-$m" -lm -ldl -lpthread -lbzip3 -Wl,--export-dynamic ) &
  done; wait
  for m in main main-scheduler; do
    [ -x "$W/vm-$m" ] || { echo "BUILD FAILED: vm/$m.c"; exit 2; }
    while IFS=$'\t' read -r group name want msg; do
      [ "$group" = exec ] || { [ "$group" = exec_sched ] && [ $m = main-scheduler ]; } || continue
      line=''; [ "$want" = - ] || line="^RC $want\$"
      t "exec/$m/$name" 20 "$line" "$msg" "$W/cases/exec" "$W/vm-$m" "$name" -q
      # the VMs exit with 0 after most of their own run-time errors: a case
      # that expects success must also show no error message
      if [ "$want" = 0 ]; then
        if echo "$OUT" | grep -qi 'error'; then bad "exec/$m/$name" "error message: $(echo "$OUT" | grep -m1 -i 'error' | cut -c1-120)"; else ok; fi
      fi
    done < "$W/cases/expect.tsv"
    # the option checks of the VM itself: each has its own message (the
    # loader's is "illegal stack size")
    for s in -1000 -1 0; do t "exec/$m/stack_size_$s" 20 '^RC 1$' 'stack size less than 1' "$W/cases/accept" "$W/vm-$m" vars_all_types -q -S $s; done
    for c in -1 0; do t "exec/$m/cpu_cores_$c" 20 '^RC 1$' 'max_cpu less than 1 core' "$W/cases/accept" "$W/vm-$m" vars_all_types -q -C $c; done
    for d in -5 0; do t "exec/$m/local_data_$d" 20 '^RC 1$' 'local data max less than 1' "$W/cases/accept" "$W/vm-$m" vars_all_types -q -D $d; done
    t "exec/$m/options_valid" 20 '^RC 0$' '' "$W/cases/exec" "$W/vm-$m" jsr_to_end_of_code_returns -q -S 1000 -C 2 -D 4
    if [ $m = main-scheduler ]; then
      for c in -1 0; do t "exec/$m/virtual_cpus_$c" 20 '^RC 1$' 'max_virtcpu less than 1 core' "$W/cases/accept" "$W/vm-$m" vars_all_types -q -T $c; done
    fi
  done
  # the embedded VM (L1VM_EMBEDDED 1), driven by a host program that runs a
  # program twice in one process and cleans up three times. vm/main.c only:
  # vm/main-scheduler.c does not compile with L1VM_EMBEDDED 1.
  rm -rf "$W/embsrc"; mkdir -p "$W/embsrc"; cp -r "$W/vmsrc/vm" "$ROOT/include" "$ROOT/lib-func" "$W/embsrc/"
  sed -i 's/^#define L1VM_EMBEDDED .*/#define L1VM_EMBEDDED 1/' "$W/embsrc/include/settings.h"
  ( cd "$W/embsrc/vm" && clang $SANFLAGS $BZ3 "$HERE/embed_check.c" main.c load-object.c debugger.c ../lib-func/string.c ../lib-func/code_datasize.c ../lib-func/memory_bounds.c \
      -o "$W/embed-main" -lm -ldl -lpthread -lbzip3 -Wl,--export-dynamic ) || { echo "BUILD FAILED: embedded vm/main.c"; exit 2; }
  t "embedded/main/first_run" 20 '^RUN 1 0$' 'DONE' "$W/cases/exec" "$W/embed-main" p_embedded
  t "embedded/main/second_run" 20 '^RUN 2 0$' 'DONE' "$W/cases/exec" "$W/embed-main" p_embedded
  t "embedded/main/data_size_within_buffer" 20 '^SIZE 2 ok$' 'SIZE 1 ok' "$W/cases/exec" "$W/embed-main" p_embedded
  # nothing is left after the cleanup, also after a failed code hot reload
  t "embedded/main/nothing_left_after_cleanup" 20 '^AFTER ok$' 'DONE' "$W/cases/exec" "$W/embed-main" p_embedded
  t "embedded/main/nothing_left_after_failed_reload" 20 '^AFTER ok$' 'DONE' "$W/cases/exec" "$W/embed-main" reload_missing
  # the same host with JIT_COMPILER 1 and a stub for the JIT compiler: the
  # cleanup frees the JIT_code table, and a second cleanup must not free it again
  cp "$ROOT/vm/jit.h" "$W/embsrc/vm/jit.h"
  ( cd "$W/embsrc/vm" && clang $SANFLAGS $BZ3 "$HERE/embed_check.c" "$HERE/jit_stub.c" main.c load-object.c debugger.c ../lib-func/string.c ../lib-func/code_datasize.c ../lib-func/memory_bounds.c \
      -o "$W/embed-main-jit" -lm -ldl -lpthread -lbzip3 -Wl,--export-dynamic ) || { echo "BUILD FAILED: embedded vm/main.c with JIT_COMPILER 1"; exit 2; }
  t "embedded/main-jit/cleanup_twice" 20 '^RUN 2 0$' 'DONE' "$W/cases/exec" "$W/embed-main-jit" p_embedded
  # a second program without a cleanup in between: a valid one runs, a
  # refused one ends with the loader's message and no write past a buffer
  t "embedded/main/second_program_no_cleanup" 20 '^RUN 2 0$' 'DONE' "$W/cases/exec" "$W/embed-main" p_embedded p_embedded
  t "embedded/main/second_program_bad_code_size" 20 '^RUN 1 0$' 'illegal code_size' "$W/cases/exec" "$W/embed-main" p_embedded ../reject/codesize_over_bound
  t "embedded/main/second_program_bad_data_info" 20 '^RUN 1 0$' 'illegal data info size' "$W/cases/exec" "$W/embed-main" p_embedded ../reject/datainfo_sum_over_bound
fi

echo "loader tests: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
