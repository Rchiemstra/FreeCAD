#!/bin/sh
# Check that the committed scanner and parser files are exactly what flex and
# bison make from the grammars.
#
# The generating scripts next to the grammars run on a copy, so the checkout
# stays as it is. The output of flex and bison depends on their version. Another
# version is an error and not a reason to skip the check.
#
# Usage: check-generated-parsers.sh [REPO_ROOT]
set -eu

flex_version="flex 2.6.4"
bison_version="bison (GNU Bison) 3.8.2"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=${1:-$(CDPATH= cd -- "$script_dir/../.." && pwd)}

# require_version NAME WANTED
require_version() {
  found=$("$1" --version 2>/dev/null | head -n 1) || found=""
  if [ "$found" != "$2" ]; then
    echo "FAIL: this check needs '$2', found '${found:-no $1}'" >&2
    exit 1
  fi
}

require_version flex "$flex_version"
require_version bison "$bison_version"

work=$(mktemp -d /tmp/fc-generated-parsers.XXXXXX)
trap 'rm -rf "$work"' EXIT

failed=0

# check_parser DIR SCRIPT GRAMMAR GENERATED...
# Only the grammar goes into the copy: a file that the script does not make must
# not be compared with itself.
check_parser() {
  dir=$1
  script=$2
  grammar=$3
  shift 3
  mkdir -p "$work/$dir"
  cp "$repo_root/$dir/$script" "$repo_root/$dir/$grammar.l" "$repo_root/$dir/$grammar.y" "$work/$dir/"
  if ! sh "$work/$dir/$script" > "$work/log" 2>&1; then
    cat "$work/log" >&2
    echo "FAIL: $dir/$script stopped with an error" >&2
    failed=1
    return 0
  fi
  for name in "$@"; do
    if cmp -s "$work/$dir/$name" "$repo_root/$dir/$name"; then
      echo "ok: $dir/$name"
    else
      diff -u "$repo_root/$dir/$name" "$work/$dir/$name" | head -n 40 >&2 || true
      echo "FAIL: $dir/$name is not what $dir/$script makes from $grammar.l and $grammar.y" >&2
      failed=1
    fi
  done
}

check_parser src/App ExpressionParser.sh Expression \
  Expression.lex.c Expression.tab.c Expression.tab.h
check_parser src/Base Parser.sh Quantity \
  Quantity.lex.c Quantity.tab.c

if [ "$failed" -ne 0 ]; then
  echo "Run the script with $flex_version and $bison_version and commit its output." >&2
  exit 1
fi
echo "check-generated-parsers: PASS ($flex_version, $bison_version)"
