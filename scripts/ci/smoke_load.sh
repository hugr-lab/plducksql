#!/usr/bin/env bash
# The artifact must LOAD, not only compile: symbol visibility, a runtime dependency that resolved on the build
# machine only, an init that throws - all pass a build and fail the first user. The built file is copied out of
# the tree and loaded by the CLI from a different directory, as an operator would, and has to answer.
#
#   scripts/ci/smoke_load.sh [<extension file>] [<duckdb binary>]
set -euo pipefail
ext="${1:-build/release/extension/plducksql/plducksql.duckdb_extension}"
duckdb="${2:-build/release/duckdb}"
[ -f "$ext" ] || { echo "smoke_load: no extension at $ext" >&2; exit 1; }
[ -x "$duckdb" ] || { echo "smoke_load: no duckdb CLI at $duckdb" >&2; exit 1; }
ext_abs="$(cd "$(dirname "$ext")" && pwd)/$(basename "$ext")"
duckdb_abs="$(cd "$(dirname "$duckdb")" && pwd)/$(basename "$duckdb")"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
cp "$ext_abs" "$tmp/plducksql.duckdb_extension"
cd "$tmp"

out="$("$duckdb_abs" -unsigned -csv -noheader -c "LOAD '$tmp/plducksql.duckdb_extension';
	SELECT 'version=' || plducksql_version();" 2>&1)" ||
	{ echo "smoke_load: the artifact did not load:" >&2; echo "$out" >&2; exit 1; }
grep -qE '^version=.+' <<<"$out" || { echo "smoke_load: plducksql_version wrong:" >&2; echo "$out" >&2; exit 1; }

echo "smoke_load: ok ($(grep -E '^version=' <<<"$out"); size $(wc -c <"$ext_abs" | tr -d ' ') bytes)"
