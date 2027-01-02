#!/usr/bin/env bash
# The tests of the language once more, with the steps of a DO hidden from DuckDB's optimizers: the answers stay the same.
# A test configuration of duckdb cannot do it: its first statements run before the extension is loaded.
#
#   scripts/ci/test_without_nodes.sh [<pattern, default test/sql/*>]
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/test/sql"
for file in test/sql/*.test; do
	# these are about the plans themselves
	case "$(basename "$file")" in plan_nodes.test | plan_inline.test) continue ;; esac
	awk '{ print }
	     /^require plducksql$/ || /^restart/ { print "\nstatement ok\nSET GLOBAL plducksql_optimizer = false;" }' \
		"$file" >"$tmp/$file"
done
build/release/test/unittest --test-dir "$tmp" "${1:-test/sql/*}"
