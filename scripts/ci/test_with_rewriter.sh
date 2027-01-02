#!/usr/bin/env bash
# The tests of the language once more, with an extension loaded from a file that puts all neighbouring steps into steps
# of its own and runs them at the same time where the frame allows it: the answers stay the same.
#
#   scripts/ci/test_with_rewriter.sh [<pattern, default test/sql/*>]
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/test/sql"
rewriter="$PWD/build/release/extension/plducksql/plducksql_test_rewriter.duckdb_extension"
for file in test/sql/*.test; do
	# these are about the plans themselves
	case "$(basename "$file")" in plan_nodes.test | plan_inline.test) continue ;; esac
	awk -v rewriter="$rewriter" '{ print }
	     /^require plducksql$/ || /^restart/ {
	       print "\nstatement ok\nLOAD '"'"'" rewriter "'"'"';"
	       print "\nstatement ok\nSET GLOBAL rewriter = '"'"'all'"'"';"
	       print "\nstatement ok\nSET GLOBAL plducksql_parallel_steps = 4;" }' \
		"$file" >"$tmp/$file"
done
build/release/test/unittest --test-dir "$tmp" "${1:-test/sql/*}"
