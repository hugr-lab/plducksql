# Spec 005: the walk of a platform and dynamic SQL

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: Vladimir Gribanov

## Summary

A platform that decides rights, such as duckdb-acl, walks the body of a `DO` before it runs and may replace every
query in it. `EXECUTE` runs a text that is known only at run time; the platform may put its own check in the place of
that node.

## Problem

- A client that sends `DO $$ .. $$` writes its queries itself, so each of them needs the same decision as a query sent
  alone. The tree of the body can be walked today, but only by code compiled into this extension: two extensions share
  nothing but a header that both were compiled with.
- What the walk gives is not readable by itself: in `SELECT sum(v) FROM t WHERE v > x` nobody can tell that `t` is a
  table variable and `x` a variable. If a platform adds `tenant = 1` to a query and the body has a variable `tenant`,
  the query fails, as the name is both (measured).
- A load over a list of tables cannot be written: the name of a table is no value. `sp_executesql` and `EXEC (@sql)`
  of T-SQL have nothing to become.

## Design

### The walk

duckdb-acl builds the sources of this extension into its own, as it does with duckdb-tsql: `plducksql_sources.cmake`
lists them and `RegisterPlducksql` adds the language to a database. A binary has them once, and a database that has the
language refuses it a second time. The contract is a C++ class, `PlPlatform`; the platform builds with the version it
was tested with. The language stays an extension of its own too, made of the same list.

- `CheckPlStatement` takes a parsed `DO` and shows its parts to the platform in the order of the text: each **node**
  with its kind, its name and its place before what is in it, then each **leaf**: a statement, an expression, a type.
- The platform may refuse a part by an error, change it or put another in its place. Everything is decided before the
  first statement runs, also in a branch that is never taken.
- **A table that the block creates** is not in the catalog when the block is checked. As the order is that of the text,
  the platform can keep the names it has seen created. It writes them out, as `temp.main.t`, since the `CREATE` may
  stand in a branch that is not taken. What cannot be decided so goes through `EXECUTE`, which is decided when it is
  reached.
- **A tree may come from elsewhere**: `MakePlStatement` makes a `DO` of one that no text of ours was parsed for, as of a
  T-SQL batch. It is checked and runs as a parsed one.
- **Every leaf is readable by itself.** Variables and table variables are marked before the walk. A mark is final:
  names are not looked up again after it, so a column that a platform adds is never taken for a variable. So a mark
  must not have to be taken back: where `x` may turn out to be a row, as in `FOR x IN`, `x.y` is its field and never
  the column of a table `x`. The names of the marks begin with `0_plducksql`, which a body may not write.
- **Nothing is left out.** The walk is ours, so a platform cannot forget to go on, and no callback has a default, so a
  new one does not compile until it is decided. A platform refuses a kind of node that it does not know. Without a
  platform nothing changes.
- `CALL` is a node with the name of the procedure and its arguments. The platform decides the right to call it. **The
  body of a stored procedure or function is not walked here**: an administrator wrote and checked it, it works on the
  physical catalogs, and a user reaches it by a grant only. Procedures over the virtual catalog of a platform are the
  platform's: it stores them, and it reads, walks and compiles their bodies with the same interface.

### Dynamic SQL

```sql
EXECUTE 'DELETE FROM ' || quote_ident(name) || ' WHERE day = $1' USING d;
n := EXECUTE 'SELECT count(*) FROM ' || quote_ident(name);
FOR r IN EXECUTE q USING d LOOP .. END LOOP;
RETURN QUERY EXECUTE q USING d;
EXECUTE q USING day => d, OUT n;
```

- **The text** holds what a body may hold: one or more statements, `IF`, loops, `CALL`, blocks with `DECLARE`. On the
  right of an assignment, in a `FOR` and in `RETURN QUERY` it is a single query. A text that is `NULL` is an error.
- **It does not see the variables of the body.** Values go in with `USING`: the first is `$1`, and one given as
  `day => d` is also `day` and `$day`. They cannot be set. A bare `day` that is a column too is an error, as in a
  body, `$1` and `$day` never are one; DuckDB does not take both kinds in one text. `OUT n` takes the variable `n` of
  the text back when all of it has succeeded: a value, for rows there is `r := EXECUTE ..`.
- **It runs in the transaction of its caller**, on a connection of its own as every query of a body does. `AT t
  EXECUTE ..` runs it in a named transaction.
- **Refused in the text**: what a body refuses, `RETURN` and `EXIT` to the outside, transactions of the body around
  it. It may declare its own.
- `FOUND` and `ROW_COUNT` are those of its last statement. A text without one that sets them leaves them alone.
- **Errors**: a text that does not parse is `syntax_error`, and a handler may catch it. The place is shown in the
  text. A failed write is what it is for a `CALL`. The depth of `EXECUTE` in `EXECUTE` has the limit of calls.
- **In a function** it only reads, which is checked when it runs. Its calls go one by one, and the function is
  `VOLATILE` unless the author says otherwise.
- **`quote_ident` and `quote_literal`** come with the extension: DuckDB v2.0.1 has neither. `quote_ident` always puts
  quotes, unlike PostgreSQL: which words need them depends on the grammars in use, and a body reserves `BEGIN` and
  `LOOP`.

### `EXECUTE` under a platform

The text and the values of `USING` are expressions, decided with the rest of the body. The object that checked the `DO`
stays with each `EXECUTE` in it. When control reaches one, the platform gets the finished text, which it may refuse or
write to a log, then every part of its tree, as those of a body. That tree runs, the text is not read again: what was
checked is what runs. The same holds for an `EXECUTE` inside the text. A refusal keeps its kind,
`insufficient_privilege`, and a handler may catch it.

### How it runs

- The marking of variables moves from the compiler to a step before the walk.
- A text is compiled to a program of its own, with `USING` as its parameters, and runs as the body of a `CALL` does: on
  the same stack, so the limit of calls and the handlers around it hold for it. A query in the place of one, as in
  `n := EXECUTE ..`, takes that place and nothing else is made for it.
- Nothing is cached: to parse and compile a text of one statement takes 12 µs, 355 µs for twenty `IF` with an `UPDATE`
  in each. The statement itself takes 87 µs and more. All of `EXECUTE` adds about 20 µs to it (Apple silicon).

### Steps

1. **done** Variables and table variables are marked before the walk.
2. **done** `EXECUTE`, `quote_ident`, `quote_literal`. The runner of a platform comes with step 3.
3. **done** The language inside another extension, and `PlPlatform`. The other side is a change of duckdb-acl.

## Enforcement & security

- `EXECUTE` in a procedure has the rights of its author, as the rest of the body. A text joined from the arguments of
  a caller lets that caller run anything with those rights. The author has to pass values with `USING` and names
  through `quote_ident`; the documentation says so where it shows `EXECUTE`.
- A platform sees every part of a `DO` before the first one runs, and those of a text before the first one of it.

## Testing

- sqllogictests for each form of `EXECUTE`, each rule and each refusal; names that need quotes; a text that tries to
  get out of its quotes.
- `plducksql_host_test`: a toy extension that is built from the list of sources, as duckdb-acl will be. It reads every
  statement of a connection through a grammar rule of its own, adds a condition to each query, refuses a table, a
  procedure and a kind of node, and does the same in the text of an `EXECUTE`. It knows the tables that a block creates,
  and runs a tree that was made in code.
- A variable with the name of a column that the platform adds; table variables in `SELECT`, DML, `WITH` and `COPY`.
- AddressSanitizer and ThreadSanitizer. Then the real duckdb-acl, with its own tests.

## Alternatives considered

- **A header shared through duckdb-ext-common**, for two extensions that are loaded apart: a second description of the
  same tree. It is not needed when one links the other.
- **A platform that walks the tree itself and sets a runner on each `EXECUTE`**, as this spec had it first: what it
  forgets runs unchecked, unless one more rule finds it.
- **A leaf that is decided when its turn comes**: `EXECUTE` is that already.
- **A flat list of the queries**, as the prototype had: it hides which loop or handler a query is in.
- **`EXECUTE` in a transaction of its own**: it would not see the rows its caller has not committed.
- **`EXECUTE .. INTO`**: in PL/pgSQL it is the result of the query. Here that is `n := EXECUTE ..`.
- **A check of `EXECUTE` in procedures**: the body is the administrator's.
