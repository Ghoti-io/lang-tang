#!/bin/sh
#
# SPDX-License-Identifier: LGPL-3.0-only
#
# Copyright (C) 2024-2026 Corey Pennycuff
#
# This file is part of Ghoti.io Lang-tang.
#
# Ghoti.io Lang-tang is free software: you can redistribute it and/or modify it
# under the terms of the GNU Lesser General Public License version 3 as
# published by the Free Software Foundation.
#
# Ghoti.io Lang-tang is distributed in the hope that it will be useful, but
# WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
# FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public License
# for more details.
#
# You should have received a copy of the GNU Lesser General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.

# Exercises the command line utility and checks what it produces and how it
# exits. Adapted from ctang's cli-test.sh.
#
# The gtest suites link the library and never run the binary, so everything
# the binary does on its own - reading the file, reading stdin, reporting a
# file it cannot read, the exit status of each outcome - is checked here.
#
# Usage: cli-test.sh <path to tang>

set -u

TANG="${1:?usage: cli-test.sh <path to tang>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
CORPUS="$HERE/corpus"
failures=0
# Windows (MSYS2, or the cross-build imitating it) is where the standard streams
# default to text mode and where the descriptor transport is a stub.
case "$(uname -s)" in
  MINGW* | MSYS* | CYGWIN*) WINDOWS=1 ;;
  *) WINDOWS= ;;
esac
TMPFILE="$(mktemp)"
trap 'rm -f "$TMPFILE"' EXIT

# check <name> <expected> <actual>
check() {
  if [ "$2" = "$3" ]; then
    printf '  ok    %s\n' "$1"
  else
    printf '  FAIL  %s\n        expected [%s]\n        got      [%s]\n' "$1" "$2" "$3"
    failures=$((failures + 1))
  fi
}

# status <name> <expected status> <command...>: runs it with all output
# discarded and checks the exit status only.
status() {
  name="$1"; want="$2"; shift 2
  "$@" >/dev/null 2>&1
  got=$?
  check "$name" "$want" "$got"
}

# The tree for 1 + 2, which every way of giving the source must produce.
TREE='Binary (+):
  LHS:
    Integer: 1
  RHS:
    Integer: 2'

# --tree keeps the old behaviour: parse, print the syntax tree, run nothing.
# A script and a template read from a file.
check "file, script" "$TREE" "$("$TANG" --tree -s "$CORPUS/script/expression-only.tang" | head -5)"
check "file, template: text becomes a print" \
  "Block:" "$("$TANG" --tree "$CORPUS/template/plain-text.tang" | head -1)"

# The source from the command line.
check "-e, script" "$TREE" "$("$TANG" --tree -s -e '1 + 2')"
check "--evaluate --script" "$TREE" "$("$TANG" --tree --script --evaluate '1 + 2')"
check "-e, template" "Block:" "$("$TANG" --tree -t -e 'Hello <%= 1+1 %>!' | head -1)"

# The same, read from stdin.
check "stdin, script" "$TREE" "$(printf '1 + 2' | "$TANG" --tree -s)"
check "stdin, template" "Block:" "$(printf 'Hello <%%= 1+1 %%>!' | "$TANG" --tree | head -1)"

# Empty stdin is an empty program, not a read of whatever followed the buffer
# in memory: no output and a success, run or dumped.
check "stdin, empty" "" "$(printf '' | "$TANG" --tree -s)"
status "stdin, empty exits 0" 0 sh -c "printf '' | '$TANG'"
check "stdin, empty runs to nothing" "" "$(printf '' | "$TANG" -s)"
check "-e '', empty" "" "$("$TANG" -s -e '')"

# Running. The output is written rendered: every piece of text encoded as its
# tag says. -e is code, so these are the programs the reference prints.
check "-e prints" "3" "$("$TANG" -e 'print(1+2);')"
check "-e renders per segment" '<b>&lt;i&gt;' "$("$TANG" -e 'print("<b>" + !"<i>");')"
check "-e -s is the same" "3" "$("$TANG" -s -e 'print(1+2);')"
check "-e -t is a template" "Hello 2!" "$("$TANG" -t -e 'Hello <%= 1+1 %>!')"
check "a file runs as a template" "Hello, world!" "$("$TANG" "$CORPUS/template/plain-text.tang" | head -1)"
check "a script file runs" "3" "$(printf 'print(1+2);' > "$TMPFILE"; "$TANG" -s "$TMPFILE")"
check "stdin runs as a template" "Hello 2!" "$(printf 'Hello <%%= 1+1 %%>!' | "$TANG")"
check "stdin runs as a script with -s" "3" "$(printf 'print(1+2);' | "$TANG" -s)"
check "the result is not printed" "" "$("$TANG" -e '1 + 2;')"
check "errors are values and print as nothing" "a" "$("$TANG" -e 'print("a"); print(1/0);')"
check "a marker prints as itself" "[INTEGER TOO LARGE]" "$("$TANG" -e 'print(9223372036854775807 + 1);')"
check "recursion past the depth yields the error and the program goes on" "after" \
  "$("$TANG" -e 'function f(n) { return f(n + 1); } f(0); print("after");')"
check "--depth moves the limit" "ok" \
  "$("$TANG" --depth 100 -e 'function d(n) { if (n <= 0) { return 0; } return d(n - 1); } if (d(99) == 0) { print("ok"); } else { print("no"); }')"
check "--depth bounds it" "no" \
  "$("$TANG" --depth 10 -e 'function d(n) { if (n <= 0) { return 0; } return d(n - 1); } if (d(20) == 0) { print("ok"); } else { print("no"); }')"
check "50,000 deep recursion, depth raised" "50000" \
  "$("$TANG" --depth 100000 -e 'function d(n) { if (n <= 0) { return 0; } return 1 + d(n - 1); } print(d(50000));')"

# --native-stack BYTES is the native stack compiled code may use (AD-28). Calls
# between compiled functions are compiled only under a budget, so the command
# has one by default (1 MiB); 0 is no limit, and then no call is compiled. Only
# a tang built with the JIT has anything to show.
if "$TANG" --jit-threshold 1 -e '1' >/dev/null 2>&1; then
  rec='function d(n) { if (n <= 0) { return 0; } return 1 + d(n - 1); } print(d(20000));'
  # The "calls N," and "call exits N," fields of the --jit-stats line.
  jit_line() { "$TANG" --jit-threshold 1 --jit-stats "$@" 2>&1 >/dev/null; }
  field_of() { printf '%s\n' "$2" | sed -n "s/.*[ ,]$1 \([0-9][0-9]*\)\(,\|\$\).*/\1/p"; }
  jit_field() { field_of "$FIELD" "$(jit_line "$@")"; }
  FIELD=calls
  by_default="$(jit_field --depth 100000 -e "$rec")"
  unlimited="$(jit_field --native-stack 0 --depth 100000 -e "$rec")"
  tiny_line="$(jit_line --native-stack 100000 --depth 100000 -e "$rec")"
  tiny="$(field_of calls "$tiny_line")"
  tiny_exits="$(field_of "call exits" "$tiny_line")"
  FIELD="call exits"
  check "--jit-stats: a correct run has no rebuild failure and no hook argument error" "0 0" \
    "$(field_of "rebuild failures" "$tiny_line") $(field_of "hook argument errors" "$tiny_line")"
  roomy_exits="$(jit_field --native-stack 100000000 --depth 100000 -e "$rec")"
  check "--native-stack: the default budget compiles calls" "yes" "$([ "${by_default:-0}" -gt 1000 ] && echo yes || echo "no ($by_default)")"
  check "--native-stack 0 is no limit, and no call is compiled" "0" "${unlimited:-none}"
  check "--native-stack: a small budget still compiles the calls it has room for" "yes" "$([ "${tiny:-0}" -gt 0 ] && echo yes || echo "no ($tiny)")"
  check "--native-stack: a small budget leaves compiled code at a call, and the interpreter finishes" "yes" "$([ "${tiny_exits:-0}" -gt 0 ] && echo yes || echo "no ($tiny_exits)")"
  check "--native-stack: room for the whole recursion leaves nothing" "0" "${roomy_exits:-none}"
  for budget in 0 4096 100000 1048576; do
    check "--native-stack $budget: the output is the interpreted run's" "20000" \
      "$("$TANG" --jit-threshold 1 --native-stack "$budget" --depth 100000 -e "$rec")"
  done
  # The prints of a compiled loop are compiled (spec-template-compiled story 1).
  printloop='function f(n) { i = 0; while (i < n) { r = print(i); i = i + 1; } return i; } f(5);'
  compiled_prints="$(field_of "compiled prints" "$(jit_line -e "$printloop")")"
  check "--jit-stats: the prints of a compiled loop are compiled" "yes" "$([ "${compiled_prints:-0}" -gt 0 ] && echo yes || echo "no ($compiled_prints)")"
  # A loop over an array is compiled, and leaves compiled code nowhere (spec-tang-host-extensibility
  # story 10); the line ends with that story's counters, none of which a program of built-in values moves.
  forloop='function f(a) { s = 0; for (x : a) { for (y : [x, x]) { s = s + y; } } return s; } print(f([1, 2, 3]) + f([4]));'
  for_line="$(jit_line -e "$forloop")"
  check "--jit-stats: a compiled for loop leaves nowhere" "0 0" "$(field_of deopts "$for_line") $(field_of "exits counted" "$for_line")"
  check "--jit-stats: the host-value counters are on the line, at zero" "0 0 0 0 0 0" \
    "$(field_of "host value operations" "$for_line") $(field_of "request leaves" "$for_line") $(field_of "helper float boxes" "$for_line") $(field_of "float result leaves" "$for_line") $(field_of "cache hits" "$for_line") $(field_of "cache misses" "$for_line")"
  check "--jit-stats: the compiled for loop's output is the interpreter's" "$("$TANG" -e "$forloop")" "$("$TANG" --jit-threshold 1 -e "$forloop")"
fi
status "--native-stack without a number exits 2" 2 "$TANG" --native-stack
status "--native-stack with a word exits 2" 2 "$TANG" --native-stack many -e 1
status "--native-stack with a negative number exits 2" 2 "$TANG" --native-stack -3 -e 1
status "--native-stack with a number runs" 0 "$TANG" --native-stack 65536 -e 1
case "$("$TANG" --help)" in
  *"--native-stack BYTES"*"1048576"*) printf '  ok    --help describes --native-stack and its default\n' ;;
  *) printf '  FAIL  --help describes --native-stack and its default\n'
     failures=$((failures + 1)) ;;
esac

# The standard streams are byte streams on every platform: a newline the
# program prints is one LF, not CR LF (Windows opens them in text mode unless the
# command says otherwise), and diagnostics carry no CR. Counted with tr and wc
# because $(...) strips a trailing LF but not a CR, which is how this was found.
check "stdout: a printed newline is one byte" "4" "$("$TANG" -e 'print("a\nb\n");' | wc -c | tr -d ' ')"
check "stdout: no carriage return is added" "0" "$("$TANG" -e 'print("a\nb\n");' | tr -cd '\r' | wc -c | tr -d ' ')"
check "stderr: a diagnostic carries no carriage return" "0" \
  "$("$TANG" --errors -s -e 'print(1/0);' 2>&1 >/dev/null | tr -cd '\r' | wc -c | tr -d ' ')"
check "stdin: a Ctrl-Z byte is a byte and not the end of the file" "1" \
  "$(printf 'print(1);\032print(2);' | "$TANG" -s >/dev/null 2>&1; echo $?)"

# A runaway loop under a fuel budget pauses; the command has no one to resume
# it, so it says where and exits 5. The process survives.
out="$("$TANG" --fuel 5000 -e 'while (true) {}' 2>&1)"
case "$out" in
  "<evaluate>:1: paused on fuel"*) printf '  ok    a runaway loop pauses at its file and line, naming the fuel\n' ;;
  *) printf '  FAIL  a runaway loop pauses at its file and line, naming the fuel\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
status "a paused run exits 5" 5 "$TANG" --fuel 5000 -e 'while (true) {}'
check "the output so far is written when it pauses" "start" \
  "$("$TANG" --fuel 5000 -e 'print("start"); while (true) {}' 2>/dev/null)"
status "a limit reached inside one operation unwinds and exits 6" 6 "$TANG" --fuel 5000 -e 'x = [0, 0, 0, 0] * 20000000;'
status "--fuel without a number exits 2" 2 "$TANG" --fuel
status "--fuel with a word exits 2" 2 "$TANG" --fuel many -e 1
status "--script and --template together exit 2" 2 "$TANG" -s -t -e 1

# The host API: the built-in libraries, the seed, and the error list.
check "use math" "3.141593" "$("$TANG" -s -e 'use math; print(math.pi);')"
check "use math.pi as pi" "3.141593" "$("$TANG" -s -e 'use math.pi as pi; print(pi);')"
check "an unknown library is null and the program goes on" "start end" \
  "$("$TANG" -s -e 'use nothing; print("start "); print(nothing); print("end");')"
first="$("$TANG" --seed 5 -s -e 'use random; print(random.global.next_int);')"
second="$("$TANG" --seed 5 -s -e 'use random; print(random.global.next_int);')"
check "--seed gives the same number twice" "$first" "$second"
other="$("$TANG" --seed 6 -s -e 'use random; print(random.global.next_int);')"
if [ "$first" != "$other" ]; then
  printf '  ok    another seed gives another number\n'
else
  printf '  FAIL  another seed gives another number\n        got [%s] twice\n' "$first"
  failures=$((failures + 1))
fi
check "random.seeded does not depend on the seed" "5777523539921853504" \
  "$("$TANG" --seed 99 -s -e 'use random; print(random.seeded(123).next_int);')"
check "--seed 0 is a seed" "$("$TANG" --seed 0 -s -e 'use random; print(random.global.next_int);')" \
  "$("$TANG" --seed 0 -s -e 'use random; print(random.global.next_int);')"
status "--seed without a number exits 2" 2 "$TANG" --seed
status "--seed with a word exits 2" 2 "$TANG" --seed many -s -e 1
status "--seed with a negative number exits 2" 2 "$TANG" --seed -3 -s -e 1

out="$("$TANG" --errors -s -e 'print(1/0);' 2>&1 >/dev/null)"
check "--errors writes template:file:line: message" "main:<evaluate>:1: Divide by zero" "$out"
status "--errors does not change the exit status of a run that finished" 0 "$TANG" --errors -s -e 'print(1/0);'
check "without --errors nothing is written to stderr" "" "$("$TANG" -s -e 'print(1/0);' 2>&1 >/dev/null)"
out="$("$TANG" --errors -s -e 's = "abc";
s[0] = "x";
print(s);' 2>&1)"
check "a discarded error is listed, with its line" "abcmain:<evaluate>:2: Not supported" "$out"
out="$("$TANG" --errors -s -e 'print(1/0); print(2 % 0);' 2>&1 >/dev/null)"
check "one entry per swallowed error" "main:<evaluate>:1: Divide by zero
main:<evaluate>:1: Modulo by zero" "$out"
out="$("$TANG" --log-errors --errors -s -e 'x = 1/0; print("a");' 2>&1)"
check "--log-errors enters an error that was only stored" "amain:<evaluate>:1: Divide by zero" "$out"
check "the same program without it lists nothing" "a" "$("$TANG" --errors -s -e 'x = 1/0; print("a");' 2>&1)"

out="$("$TANG" --halt-on-error -s -e 'print("a"); x = 1/0; print("b");' 2>/dev/null)"
check "--halt-on-error stops the output at the first error" "a" "$out"
status "--halt-on-error exits 8, the run's ERR_GUEST" 8 "$TANG" --halt-on-error -s -e 'print("a"); x = 1/0; print("b");'
status "--halt-on-error on a clean program exits 0" 0 "$TANG" --halt-on-error -s -e 'print("a");'
out="$("$TANG" --errors -s -e 'i=0; while (i<1100) { print(1/0); i=i+1; }' 2>&1 >/dev/null | tail -1)"
check "--errors says how many entries the cap turned away" "(76 more errors not listed)" "$out"
out="$("$TANG" --halt-on-error --errors -s -e 'print(1/0);' 2>&1 >/dev/null)"
case "$out" in
  *"main:<evaluate>:1: Divide by zero"*) printf '  ok    --errors lists the error that halted the run\n' ;;
  *) printf '  FAIL  --errors lists the error that halted the run\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
out="$("$TANG" --help)"
case "$out" in
  *"--seed"*"--log-errors"*"--halt-on-error"*"--errors"*) printf '  ok    --help describes --seed, --log-errors, --halt-on-error and --errors\n' ;;
  *) printf '  FAIL  --help describes the host API options\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac

# A compile error that is not a syntax error is refused the same way.
out="$("$TANG" -e 'foo(); function foo() {}' 2>&1)"
case "$out" in
  "<evaluate>:1:"*": "*) printf '  ok    a compile error names name:line:column: message\n' ;;
  *) printf '  FAIL  a compile error names name:line:column: message\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
status "a compile error exits 1" 1 "$TANG" -e 'foo(); function foo() {}'
status "global at top level exits 1" 1 "$TANG" -e 'global x;'
status "a slice is not an assignment target" 1 "$TANG" -e 'a = [1]; a[0:1] = 2;'
check "nothing runs after a refusal" "" "$("$TANG" -e 'print("x"); foo(); function foo() {}' 2>/dev/null)"

# A byte that is not valid UTF-8, in the middle of the input but inside a
# comment, which the scanner skips. Read one character at a time into a char,
# as ctang's reader once did, 0xFF is -1 on a platform where char is signed and
# so compares equal to EOF: everything after it was silently dropped.
check "stdin, 0xFF byte inside a comment" "before-after" \
  "$(printf 'print("before");\n/* \377 */\nprint("-after");\n' | "$TANG" -s)"
nodes="$(printf 'print("before");\n/* \377 */\nprint("-after");\n' | "$TANG" --tree -s | grep -c 'Print')"
check "stdin, 0xFF byte: both prints survive" "2" "$nodes"

# Input larger than any single buffer the reader starts with.
big="$(awk 'BEGIN { while (i++ < 5000) printf "print(\"x\");" }' | "$TANG" --tree -s | grep -c 'Print')"
check "stdin, large input" "5000" "$big"
big="$(awk 'BEGIN { while (i++ < 5000) printf "print(\"x\");" }' | "$TANG" -s | wc -c)"
check "stdin, large input runs" "5000" "$big"

# A tree taller than the budget is refused with no tree, run or dumped.
tall="$(awk 'BEGIN { printf "1"; while (i++ < 10000) printf "+1" }')"
exact="$(awk 'BEGIN { printf "1"; while (i++ < 9999) printf "+1" }')"
status "a tree 10,001 deep is refused" 1 "$TANG" -e "$tall"
status "a tree 10,001 deep is refused when only dumped" 1 "$TANG" --tree -e "$tall"
status "a tree 10,000 deep runs" 0 "$TANG" -e "$exact"
check "a deep tree gives its answer (the print and the block add two levels)" "9998" \
  "$("$TANG" -e "print($(awk 'BEGIN { printf "1"; while (i++ < 9997) printf "+1" }'));")"

# Nesting past the parser's own stack is a refusal (exit 1), not a crash and
# not a success.
deep="$(awk 'BEGIN { while (i++ < 20000) printf "(" }')"
status "nesting limit exits 1" 1 sh -c "printf '%s' '$deep' | '$TANG' -s >/dev/null 2>&1"

# A NUL inside a file would end the source early; it is refused.
nulfile="$(mktemp)"
printf 'print(1);\000print(2);' > "$nulfile"
status "a NUL byte in a file exits 3" 3 "$TANG" -s "$nulfile"
rm -f "$nulfile"

# A syntax error: name:line:column: message on stderr, nothing on stdout, and
# exit 1. The position is 1-based.
out="$("$TANG" -s "$CORPUS/script/reject-syntax-error.tang" 2>&1 >/dev/null)"
case "$out" in
  "$CORPUS/script/reject-syntax-error.tang:1:5: syntax error"*) printf '  ok    syntax error names file:line:column: message\n' ;;
  *) printf '  FAIL  syntax error names file:line:column: message\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
check "syntax error prints no tree" "" "$("$TANG" -s "$CORPUS/script/reject-syntax-error.tang" 2>/dev/null)"
status "syntax error exits 1" 1 "$TANG" -s "$CORPUS/script/reject-syntax-error.tang"

out="$(printf 'a = 1;\nb = ;\n' | "$TANG" -s 2>&1 >/dev/null)"
check "stdin error names <stdin> and the line" "<stdin>:2:5: syntax error, unexpected ;" "$out"
out="$("$TANG" -s -e 'x = ;' 2>&1 >/dev/null)"
check "-e error names <evaluate>" "<evaluate>:1:5: syntax error, unexpected ;" "$out"

# The refusals of section 10.1 all exit 1.
for f in unterminated-string trailing-backslash octal-over-255 template-end-in-script stray-character invalid-utf8-string integer-too-large compound-assign-on-index truncated-block; do
  status "script refusal $f exits 1" 1 "$TANG" -s "$CORPUS/script/reject-$f.tang"
done
status "template refusal exits 1" 1 "$TANG" "$CORPUS/template/reject-comment-tag.tang"

# A file that cannot be read is reported, with its own status, rather than
# read as empty. A directory opens successfully and fails on the first read,
# so it is the case that a check on fopen() alone lets through.
out="$("$TANG" -s /nonexistent/no-such-file.tang 2>&1)"
case "$out" in
  *"failed to read the file"*) printf '  ok    missing file is reported\n' ;;
  *) printf '  FAIL  missing file is reported\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
status "missing file exits 3" 3 "$TANG" -s /nonexistent/no-such-file.tang
out="$("$TANG" -s "$HERE" 2>&1)"
case "$out" in
  *"failed to read the file"*) printf '  ok    directory is reported\n' ;;
  *) printf '  FAIL  directory is reported\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
status "directory exits 3" 3 "$TANG" -s "$HERE"

# Usage errors exit 2.
status "-e without an argument exits 2" 2 "$TANG" -e
status "two files exit 2" 2 "$TANG" a b
status "a file and -e exit 2" 2 "$TANG" -e 1 "$CORPUS/script/empty.tang"
status "an unknown option exits 2" 2 "$TANG" --no-such-option

# Help.
out="$("$TANG" --help)"
case "$out" in
  *"Run a Tang template"*"--tree"*"--fuel"*"--depth"*) printf '  ok    --help describes running, --tree, --fuel and --depth\n' ;;
  *) printf '  FAIL  --help describes running, --tree, --fuel and --depth\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac
status "-h exits 0" 0 "$TANG" -h
status "--cleanup is accepted" 0 "$TANG" -c -s -e '1'

# --dap (story 13): the Debug Adapter Protocol on stdin and stdout, the run's
# own output on stderr. The scripted sessions with a breakpoint, steps and a
# fuel pause are in tests/unit/test_tang_dap.cpp; here is what only the shell
# sees: the misuse, the exit statuses, and that the stream is the protocol's.
status "--dap with --tree exits 2" 2 "$TANG" --dap --tree -s -e '1'
out="$("$TANG" --dap --tree -s -e '1' 2>&1)"
check "--dap with --tree says so" "tang: --dap and --tree cannot be combined: --tree runs nothing to debug" "$out"
status "--dap with the source on stdin exits 2" 2 "$TANG" --dap
out="$("$TANG" --dap </dev/null 2>&1)"
check "--dap with stdin as the source says why" "tang: --dap needs a FILE or --evaluate: standard input carries the debug session" "$out"

if [ -n "$WINDOWS" ]; then
  # runtime-debug's descriptor transport is a stub on Windows, so there is no
  # session to play: the command says so and exits 7, the status of a runtime
  # that could not be set up, without running the program.
  out="$("$TANG" --dap -s -e 'print(1);' </dev/null 2>&1)"
  check "--dap on Windows says it is unsupported" \
    "<evaluate>: --dap is not supported on this platform: the debugger has no transport over standard input and output here" "$out"
  status "--dap on Windows exits 7 (setup)" 7 "$TANG" --dap -s -e 'print(1);'
  check "--dap on Windows runs nothing" "" "$("$TANG" --dap -s -e 'print(1);' 2>/dev/null </dev/null)"
else
# A framed message: Content-Length, a blank line, the body.
frame() {
  printf 'Content-Length: %s\r\n\r\n%s' "${#1}" "$1"
}
session="$( { frame '{"seq":1,"type":"request","command":"initialize","arguments":{"adapterID":"tang"}}'
  frame '{"seq":2,"type":"request","command":"launch","arguments":{}}'
  frame '{"seq":3,"type":"request","command":"configurationDone"}'
  frame '{"seq":4,"type":"request","command":"disconnect","arguments":{}}'; } )"
printf '%s' "$session" > "$TMPFILE"
plain="$("$TANG" -s -e 'print(1 + 2);' 2>&1)"
check "plain -e prints 3" "3" "$plain"
# stdout is the protocol and only the protocol; stderr is what the program printed.
"$TANG" --dap -s -e 'print(1 + 2);' < "$TMPFILE" > "$TMPFILE.out" 2> "$TMPFILE.err"
code=$?
check "--dap session runs to the end and exits 0" "0" "$code"
check "--dap puts the run's output on stderr" "3" "$(cat "$TMPFILE.err")"
case "$(cat "$TMPFILE.out")" in
  "Content-Length: "*"\"event\":\"initialized\""*"\"event\":\"exited\""*"\"exitCode\":0"*"\"event\":\"terminated\""*)
    printf '  ok    --dap stdout is the protocol: initialized, exited with 0, terminated\n' ;;
  *) printf '  FAIL  --dap stdout is the protocol\n        got [%s]\n' "$(cat "$TMPFILE.out")"
     failures=$((failures + 1)) ;;
esac
# A fuel pause is shown to the client once; the next continue ends the run (6).
session="$( { frame '{"seq":1,"type":"request","command":"initialize","arguments":{"adapterID":"tang"}}'
  frame '{"seq":2,"type":"request","command":"launch","arguments":{}}'
  frame '{"seq":3,"type":"request","command":"configurationDone"}'
  frame '{"seq":4,"type":"request","command":"continue","arguments":{"threadId":1}}'
  frame '{"seq":5,"type":"request","command":"disconnect","arguments":{}}'; } )"
printf '%s' "$session" > "$TMPFILE"
"$TANG" --dap --fuel 100 -s -e 'while (true) {}' < "$TMPFILE" > "$TMPFILE.out" 2> /dev/null
check "--dap with a budget pause, continued, exits 6" "6" "$?"
case "$(cat "$TMPFILE.out")" in
  *"\"event\":\"stopped\""*"\"reason\":\"pause\""*"fuel"*"\"exitCode\":6"*) printf '  ok    --dap reports the fuel pause, then the end with exit code 6\n' ;;
  *) printf '  FAIL  --dap reports the fuel pause, then the end with exit code 6\n        got [%s]\n' "$(cat "$TMPFILE.out")"
     failures=$((failures + 1)) ;;
esac
# A client that closes the stream before configurationDone: the run goes free.
"$TANG" --dap -s -e 'print(7);' < /dev/null > /dev/null 2> "$TMPFILE.err"
check "--dap with a client that is already gone runs free (status)" "0" "$?"
check "--dap with a client that is already gone runs free (output)" "7" "$(cat "$TMPFILE.err")"
rm -f "$TMPFILE.out" "$TMPFILE.err"
fi
out="$("$TANG" --help)"
case "$out" in
  *"--dap"*"Debug Adapter Protocol"*) printf '  ok    --help describes --dap\n' ;;
  *) printf '  FAIL  --help describes --dap\n        got [%s]\n' "$out"
     failures=$((failures + 1)) ;;
esac

if [ "$failures" -ne 0 ]; then
  printf '\n%s CLI check(s) failed.\n' "$failures"
  exit 1
fi
printf '\nAll CLI checks passed.\n'
