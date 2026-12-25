#!/bin/bash
# run.sh - tests for run_shell () of the process module. Usage: run.sh <workdir>
#
# Builds vm/modules/process/process.c twice, with PROCESS_L1VM_USER 0 and 1,
# with AddressSanitizer + UBSan, and checks the command line run_shell () hands
# to system (). No command is executed: system () is replaced by a function
# that prints its argument (see run_shell_check.c).
# Needs: clang.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../.." && pwd)
W=${1:?workdir}; mkdir -p "$W" && W=$(cd "$W" && pwd)
export ASAN_OPTIONS=detect_leaks=0:abort_on_error=0 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
SAN='ERROR: AddressSanitizer|runtime error:|SUMMARY: [A-Za-z]*Sanitizer'
for u in 0 1; do
  # settings.h defines the switch: build from a copy with the wanted value
  rm -rf "$W/src$u"; mkdir -p "$W/src$u/vm/modules/process" "$W/src$u/vm/tests/process"
  cp -r "$ROOT/include" "$ROOT/lib-func" "$W/src$u/"
  cp "$ROOT/vm/modules/process/process.c" "$W/src$u/vm/modules/process/"; cp "$HERE/run_shell_check.c" "$W/src$u/vm/tests/process/"
  sed -i -e "s/^#define PROCESS_L1VM_USER .*/#define PROCESS_L1VM_USER $u/" -e 's/^#define PROCESS_MODULE\b.*/#define PROCESS_MODULE 1/' "$W/src$u/include/settings.h"
  ( cd "$W/src$u" && clang -w -g -O1 -fsanitize=address,undefined -Dsystem=l1vm_test_system vm/tests/process/run_shell_check.c \
      vm/modules/process/process.c lib-func/string.c -o "$W/check$u" ) || { echo "BUILD FAILED (PROCESS_L1VM_USER $u)"; exit 2; }
done

pass=0; fail=0
# t <label> <0|1: PROCESS_L1VM_USER> <argument> <text the output must contain> [text it must not contain]
# RAW: the wait status the replaced system () returns (default 0)
RAW=0
t () {
  local out; out=$(L1VM_TEST_SYSTEM_RET=$RAW timeout 20 "$W/check$2" "$3" 2>&1)
  if echo "$out" | grep -qE "$SAN"; then fail=$((fail+1)); echo "FAIL $1: sanitizer: $(echo "$out" | grep -m1 -E 'ERROR: AddressSanitizer|runtime error' | cut -c1-120)"
  elif ! echo "$out" | grep -qF -- "$4"; then fail=$((fail+1)); echo "FAIL $1: expected '$4', got: $(echo "$out" | cut -c1-100 | tr '\n' '|')"
  elif [ -n "${5:-}" ] && echo "$out" | grep -qF -- "$5"; then fail=$((fail+1)); echo "FAIL $1: must not contain '$5'"
  else pass=$((pass+1)); fi
}
Q="'"
# --- without the l1vm user: the command goes to system () unchanged
t plain/simple 0 'echo hi' 'SYSTEM 7 [echo hi]'
t plain/result_pushed 0 'echo hi' 'RET 0'
# the buffer holds 4096 characters: every length up to that is accepted
for n in 1 256 257 510 511 512 4095 4096; do t plain/len_$n 0 "@$n" "SYSTEM $n ["; done
# longer or unterminated commands are refused, not copied
for a in @4097 @5000 @100000 @u5000; do t plain/refused_$a 0 "$a" 'command string overflow' 'SYSTEM'; t plain/refused_${a}_null 0 "$a" 'RET NULL'; done
# the value pushed is the exit status of the command; a shell that was killed
# by a signal must not look like success
RAW=768; t plain/exit_status_3 0 'echo hi' 'RET 3'
RAW=11; t plain/killed_by_signal_11 0 'echo hi' 'RET 139'
RAW=0
# the existing filter stays
t plain/sudo_refused 0 'sudo ls' 'contains sudo' 'SYSTEM'
t plain/su_refused 0 'su -' 'contains su' 'SYSTEM'
# --- with the l1vm user: the WHOLE line runs as l1vm, whatever the shell
#     makes of it. It is handed to one shell as one quoted argument.
P="sudo -u l1vm sh -c -- "
t user/simple 1 'echo hi' "[${P}${Q}echo hi${Q}]"
t user/two_commands 1 'id;id' "[${P}${Q}id;id${Q}]"
t user/and_pipe 1 'id && id | cat' "[${P}${Q}id && id | cat${Q}]"
t user/dollar_backtick 1 'echo $(id) `id` $HOME' "[${P}${Q}echo \$(id) \`id\` \$HOME${Q}]"
t user/double_quotes 1 'echo "a b"' "[${P}${Q}echo \"a b\"${Q}]"
# a single quote in the command must not end the argument
t user/single_quote 1 "echo ${Q}a${Q}; id" "[${P}${Q}echo ${Q}\\${Q}${Q}a${Q}\\${Q}${Q}; id${Q}]"
t user/only_quote 1 "$Q" "[${P}${Q}${Q}\\${Q}${Q}${Q}]"
# a command that starts with - or + must not be taken as an option of sh
t user/leading_dash 1 '-x; id' "[${P}${Q}-x; id${Q}]"
t user/leading_plus 1 '+x' "[${P}${Q}+x${Q}]"
# prefix (23) + command + closing quote (1) must fit into 4096 characters
t user/len_4072 1 @4072 'SYSTEM 4096 ['
t user/len_4073 1 @4073 'command string overflow' 'SYSTEM'
# each single quote takes 4 characters: 1018 * 4 + 24 = 4096, 1019 * 4 + 24 = 4100
t user/quotes_1018 1 @q1018 'SYSTEM 4096 ['
t user/quotes_1019 1 @q1019 'command string overflow' 'SYSTEM'
t user/quotes_5000 1 @q5000 'command string overflow' 'SYSTEM'
t user/unterminated 1 @u5000 'command string overflow' 'SYSTEM'
t user/sudo_refused 1 'sudo ls' 'contains sudo' 'SYSTEM'

echo "process tests: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
