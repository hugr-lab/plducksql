# plducksql

A procedural language for DuckDB: procedures, functions and anonymous blocks, modelled on PL/pgSQL, whose steps are
DuckDB's own plans.

**Status** (2026-12): anonymous blocks, functions and procedures work, also with rows and with table variables, catch
errors with `EXCEPTION WHEN` and commit work of their own in named transactions,
which may be tried again after a conflict.
The language is described in [spec 001](specs/001-procedural-language/spec.md) and lands
[feature by feature](specs/README.md). Built against DuckDB v2.0.1.

```sql
LOAD plducksql;

CREATE FUNCTION steps(n BIGINT) RETURNS INT AS $$
DECLARE
  c INT := 0;
BEGIN
  WHILE n > 1 LOOP
    n := CASE WHEN n % 2 = 0 THEN n // 2 ELSE 3 * n + 1 END;
    c := c + 1;
  END LOOP;
  RETURN c;
END $$;

SELECT i, steps(i) FROM range(1, 10) r(i);
```

## Build and test

```sh
git submodule update --init            # duckdb (v2.0.1) and extension-ci-tools (v2.0-cyanoptera)
GEN=ninja make
build/release/test/unittest 'test/sql/*'
scripts/ci/smoke_load.sh               # the built file loads from outside the tree
```

Platforms: Linux x64 and arm64, macOS arm64, Windows x64 (MSVC and MinGW). A tag `vX.Y.Z` that matches
`description.yml` builds and publishes a release.

## License

[Business Source License 1.1](LICENSE): free in production, embedding included; a commercial licence only to offer it
to others as a hosted or managed service. Each version becomes Apache-2.0 four years after its release. Parts that
come from others under MIT are listed in [NOTICE](NOTICE).
