#!/bin/sh
# SPDX-License-Identifier: LGPL-3.0-only
#
# Checks documentation/host-parity.md, the comparison of ctang's host surface with
# lang-tang's, against what it names:
#   - every capability row names a test that tests/ defines, or a ledger row that
#     the divergence ledger has (or both), and nothing it names is missing;
#   - every public name ctang's namespace.h maps is matched by a pattern of the
#     "Public names" table, every pattern matches a name, and the capability rows a
#     pattern names exist.
#
#   tools/check-host-parity.sh PARITY LEDGER TESTS NAMESPACE
#   tools/check-host-parity.sh --selftest PARITY LEDGER TESTS NAMESPACE
#
# --selftest first checks PARITY as it is (the control, which must pass), then
# three planted copies, each of which must fail naming its defect: a row stripped
# of its tests and its ledger row, a test that does not exist, and a pattern taken
# out of the names table.

set -u

selftest=0
if [ "${1:-}" = "--selftest" ]; then
  selftest=1
  shift
fi
if [ $# -ne 4 ]; then
  printf 'usage: %s [--selftest] PARITY LEDGER TESTS NAMESPACE\n' "$0" >&2
  exit 2
fi
parity=$1
ledger=$2
tests=$3
namespace=$4
for f in "$parity" "$ledger" "$namespace"; do
  if [ ! -f "$f" ]; then
    printf 'check-host-parity: %s is not a file\n' "$f" >&2
    exit 2
  fi
done
if [ ! -d "$tests" ]; then
  printf 'check-host-parity: %s is not a directory\n' "$tests" >&2
  exit 2
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/check-host-parity.XXXXXX") || exit 2
trap 'rm -rf "$work"' EXIT INT TERM

# The three populations the file is checked against. Each must be non-empty: a
# check against an empty set of names or tests would pass over nothing.
sed -n 's/^#define \([A-Za-z_][A-Za-z0-9_]*\) GHOTIIO_TANG(.*/\1/p' "$namespace" | sort -u > "$work/names"
find "$tests" -name '*.cpp' -o -name '*.h' | while IFS= read -r f; do
  sed -n -E 's/^[[:space:]]*TEST(_F|_P)?\([[:space:]]*([A-Za-z0-9_]+)[[:space:]]*,[[:space:]]*([A-Za-z0-9_]+).*/\2.\3/p' "$f"
done | sort -u > "$work/tests"
sed -n 's/^| \(D-[0-9][0-9]*\) |.*/\1/p' "$ledger" | sort -u > "$work/ledger"
for p in names tests ledger; do
  if [ ! -s "$work/$p" ]; then
    printf 'check-host-parity: found no %s to check against (in %s)\n' "$p" "$(case $p in names) echo "$namespace" ;; tests) echo "$tests" ;; *) echo "$ledger" ;; esac)" >&2
    exit 1
  fi
done

# check FILE: the verdict on one copy of the parity file. Prints each failure on
# stderr and a summary on stdout; exits non-zero on any failure.
check() {
  awk -v names="$work/names" -v tests="$work/tests" -v ledger="$work/ledger" '
    function trim(s) { sub(/^[ \t]+/, "", s); sub(/[ \t]+$/, "", s); return s }
    function fail(msg) { printf "check-host-parity: %s\n", msg > "/dev/stderr"; failed = 1 }
    # The backticked items of a cell.
    function items(cell, out,    n, s) {
      n = 0
      s = cell
      while (match(s, /`[^`]+`/)) {
        out[++n] = substr(s, RSTART + 1, RLENGTH - 2)
        s = substr(s, RSTART + RLENGTH)
      }
      return n
    }
    function glob_re(g,    r) {
      r = g
      gsub(/\*/, ".*", r)
      gsub(/\?/, ".", r)
      return "^" r "$"
    }
    BEGIN {
      while ((getline line < names) > 0) { name[line] = 1; name_count++ }
      while ((getline line < tests) > 0) { test_ok[line] = 1 }
      while ((getline line < ledger) > 0) { ledger_ok[line] = 1 }
    }
    /^## Capabilities/ { section = "cap"; next }
    /^## Public names/ { section = "names"; next }
    /^## / { section = ""; next }
    section == "" || !/^\|/ || /^\|[-| ]+\|$/ { next }
    {
      n = split($0, col, "|")
      # col[1] is the empty text before the first bar, col[n] the empty text after the last.
      if (section == "cap") {
        if (trim(col[2]) == "#") { next }
        if (n != 8) { fail("capability row has " (n - 2) " cells, not 6: " $0); next }
        row = trim(col[2])
        if (row !~ /^[0-9]+$/) { fail("capability row number is not a number: " row); next }
        if (row in seen_row) { fail("capability row " row " appears twice") }
        seen_row[row] = 1
        rows++
        nt = items(col[6], t)
        tcell = trim(col[6])
        lcell = trim(col[7])
        nl = 0
        s = lcell
        while (match(s, /D-[0-9]+/)) { l[++nl] = substr(s, RSTART, RLENGTH); s = substr(s, RSTART + RLENGTH) }
        if (nt == 0 && tcell != "-") { fail("row " row ": the tests cell is neither tests nor -: " tcell) }
        if (nl == 0 && lcell != "-") { fail("row " row ": the ledger cell is neither ledger rows nor -: " lcell) }
        if (nt == 0 && nl == 0) { fail("row " row " (" trim(col[3]) ") names no test and no ledger row") }
        for (i = 1; i <= nt; i++) {
          test_count++
          if (!(t[i] in test_ok)) { fail("row " row ": the test " t[i] " is not defined under tests/") }
        }
        for (i = 1; i <= nl; i++) {
          ledger_count++
          if (!(l[i] in ledger_ok)) { fail("row " row ": the ledger row " l[i] " is not in the divergence ledger") }
        }
      }
      else {
        if (trim(col[2]) == "Names") { next }
        if (n != 5) { fail("names row has " (n - 2) " cells, not 3: " $0); next }
        np = items(col[2], p)
        if (np == 0) { fail("names row with no pattern: " $0); next }
        refs[++ref_rows] = trim(col[3])
        if (trim(col[4]) == "") { fail("names row with no account: " $0) }
        for (i = 1; i <= np; i++) { pattern[++patterns] = p[i] }
      }
    }
    END {
      if (rows == 0) { fail("no capability rows") }
      if (patterns == 0) { fail("no names patterns") }
      for (r = 1; r <= ref_rows; r++) {
        if (refs[r] == "-") { continue }
        k = split(refs[r], ids, /[ ,]+/)
        for (i = 1; i <= k; i++) {
          if (ids[i] == "") { continue }
          if (!(ids[i] in seen_row)) { fail("a names row refers to capability row " ids[i] ", which does not exist") }
        }
      }
      for (i = 1; i <= patterns; i++) { re[i] = glob_re(pattern[i]); used[i] = 0 }
      for (nm in name) {
        hit = 0
        for (i = 1; i <= patterns; i++) {
          if (nm ~ re[i]) { hit = 1; used[i] = 1 }
        }
        if (!hit) { fail("ctang maps the public name " nm ", which no pattern accounts for") }
      }
      for (i = 1; i <= patterns; i++) {
        if (!used[i]) { fail("the pattern " pattern[i] " matches no name ctang maps") }
      }
      if (failed) { exit 1 }
      printf "check-host-parity: ok: %d capability rows (%d tests, %d ledger references); %d public names of ctang in %d patterns\n", rows, test_count, ledger_count, name_count, patterns
    }
  ' "$1"
}

if [ "$selftest" -eq 0 ]; then
  check "$parity"
  exit $?
fi

# The control: the file as it is must pass.
if ! check "$parity" > /dev/null; then
  printf 'check-host-parity: selftest: the control failed: %s does not pass as it is\n' "$parity" >&2
  exit 1
fi

# expect_fail NAME FILE NEEDLE: the planted copy FILE must fail, saying NEEDLE.
selftest_failed=0
expect_fail() {
  out=$(check "$2" 2>&1)
  rc=$?
  if [ "$rc" -eq 0 ]; then
    printf 'check-host-parity: selftest: %s passed the gate\n' "$1" >&2
    selftest_failed=1
    return
  fi
  case "$out" in
    *"$3"*) printf 'check-host-parity: selftest: %s fails as it must\n' "$1" ;;
    *) printf 'check-host-parity: selftest: %s failed, but without saying "%s":\n%s\n' "$1" "$3" "$out" >&2; selftest_failed=1 ;;
  esac
}

# A row stripped of its tests and its ledger row: row 7 (index, assign-index, slice).
awk 'BEGIN { FS = OFS = "|" } /^\| 7 \|/ { $6 = " - "; $7 = " - " } { print }' "$parity" > "$work/stripped.md"
if cmp -s "$parity" "$work/stripped.md"; then
  printf 'check-host-parity: selftest: could not plant the stripped row (no row 7)\n' >&2
  exit 1
fi
expect_fail "a row with no test and no ledger row" "$work/stripped.md" "row 7 (Index, assign-index and slice) names no test and no ledger row"

# A test that does not exist, in place of row 2's first.
awk '/^\| 2 \|/ { sub(/`Custom\.[A-Za-z0-9_]+`/, "`Custom.NoSuchTestWasEverWritten`") } { print }' "$parity" > "$work/missing-test.md"
if cmp -s "$parity" "$work/missing-test.md"; then
  printf 'check-host-parity: selftest: could not plant the missing test (row 2 names no Custom test)\n' >&2
  exit 1
fi
expect_fail "a test that does not exist" "$work/missing-test.md" "the test Custom.NoSuchTestWasEverWritten is not defined"

# A pattern taken out: the casts.
awk '{ gsub(/`gta_computed_value_cast\*`/, "") } { print }' "$parity" > "$work/no-pattern.md"
if cmp -s "$parity" "$work/no-pattern.md"; then
  printf 'check-host-parity: selftest: could not plant the missing pattern\n' >&2
  exit 1
fi
expect_fail "a pattern taken out" "$work/no-pattern.md" "the public name gta_computed_value_cast, which no pattern accounts for"

if [ "$selftest_failed" -ne 0 ]; then
  exit 1
fi
printf 'check-host-parity: selftest: the control passes and every planted copy fails\n'
