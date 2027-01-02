# plducksql

A procedural language for DuckDB: procedures, functions and anonymous blocks, modelled on PL/pgSQL, whose steps are
DuckDB's own plans.

**Status** (2026-12): anonymous blocks, functions and procedures work, also with rows and with table variables, catch
errors with `EXCEPTION WHEN`, commit work of their own in named transactions, which may be tried again after a conflict,
and run SQL whose text is made at run time.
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

### SQL from a text

```sql
EXECUTE 'DELETE FROM ' || quote_ident(name) || ' WHERE day = $1' USING d;
n := EXECUTE 'SELECT count(*) FROM ' || quote_ident(name);
```

A text runs with the rights of the body around it. In a procedure those are the rights of its author, so a caller whose
argument is joined into the text as it is can run anything. Pass values with `USING`, names through `quote_ident`, and
`quote_literal` where a value has to stand in the text itself.

### The plan of a body

`EXPLAIN DO $$ .. $$` shows the steps of a block with their queries and runs nothing. The steps are nodes of DuckDB's
plan, so an optimizer of another extension may rewrite them ([how](docs/EMBEDDING.md#rewriting-the-plan-of-a-body));
`SET plducksql_optimizer = false` hides them from it. The same holds for the bodies of procedures and functions, which
`EXPLAIN` does not show. Variables count towards `memory_limit`, as the rows of table variables do. Those go to disk when
memory is short; `DECLARE t TABLE (a INT) IN MEMORY` keeps them from it, within `operator_memory_limit`, and is an error
when they do not fit.

A `FOR` over a query whose body is one `INSERT .. VALUES` runs as one `INSERT .. SELECT` where that gives the same. Name
the columns of the query and use them all: with `SELECT *` from a table it stays a loop.

A function whose body is assignments and one `RETURN` or `RETURN QUERY` becomes a part of the query that calls it, as a
macro does, so filters get into it. It still sees the names of its author and not the temporary tables of the caller.
`EXPLAIN` shows its tables then; `SET plducksql_inline = false` keeps functions with rows apart.

Two settings of a connection, or with `SET GLOBAL` of all, keep a body from taking every core:

- `plducksql_threads`: how many threads one query of a body, a function or a procedure may take. 0, the default, is no
  limit. Building the hash table of a large join is not held to it.
- `plducksql_parallel_steps`: how many steps of a block may run at the same time, 1 by default. Only an optimizer of
  another extension puts steps together; this extension has none that does.

A body that reaches something which takes one caller at a time says so, in a function or a procedure:
`CREATE FUNCTION f(x INT) RETURNS INT WITH (NO_PARALLEL) AS $$ .. $$`. A query then never calls it from two threads at
once, and no step of it runs beside another. The whole query that calls such a function gets one thread for each of its
pipelines, so it is slower too.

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
