# Spec 002: the anonymous block

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: Vladimir Gribanov

## Summary

`DO $$ .. $$` runs a block of statements with variables, `IF` and loops in the caller's transaction. It is the smallest
part of the language ([spec 001](../001-procedural-language/spec.md)) that is useful alone, and it brings what the rest
stands on: the tree, the procedure plan and the executor.

## Problem

A load that repeats a statement per day, or runs one only when another found something, needs a client program today:

```sql
DO $$
DECLARE
  day DATE := DATE '2026-01-01';
  n   BIGINT;
BEGIN
  WHILE day < DATE '2026-02-01' LOOP
    n := SELECT count(*) FROM staging WHERE d = day;
    IF n > 0 THEN
      DELETE FROM sales WHERE sale_day = day;
      INSERT INTO sales SELECT * FROM staging WHERE d = day;
    END IF;
    day := day + 1;
  END LOOP;
END $$;
```

## Design

### What is in

| Part | Forms |
| --- | --- |
| block | `[<<label>>] [DECLARE ..] BEGIN .. END`, nested |
| variable | `x type [:= value]`; `NULL` without a value; any DuckDB type |
| record | `r RECORD`: a row whose columns come with each assignment, `r.a` is a field |
| assignment | `x := expression`, `x := <query>`, `(a, b) := (<query>)`; values are cast to the variables' types |
| condition | `IF .. THEN .. ELSIF .. ELSE .. END IF`; `NULL` counts as false |
| loops | `LOOP`, `WHILE`, `FOR x IN [MATERIALIZE] <query>`, `FOR (a, b) IN [MATERIALIZE] <query>`, labels |
| leaving | `EXIT [label] [WHEN ..]`, `CONTINUE [label] [WHEN ..]`, `RETURN` |
| SQL | `SELECT`, `INSERT`, `UPDATE`, `DELETE`, `MERGE`, `COPY`, DDL |
| state | `FOUND`, `ROW_COUNT` |
| error | `RAISE EXCEPTION 'format %', value, ..` |

`DO` returns no rows. The result of a query that is not assigned is dropped.

### Rules

- **`FOR`** runs the body once per row of a query, `FOR i IN FROM range(1, 4) LOOP` for the numbers 1 to 3. When the
  query has one column, `x` is its value; when it has several, `x` is a record and `x.column` a field. `FOR (a, b)`
  names the columns instead. `range` leaves its end out, `generate_series` includes it.
- **The variables of a `FOR`** belong to the loop, with the types of the query. A name that is already visible is an
  error, as in a nested `DECLARE`. The types are known when the query has run, so an expression that uses such a
  variable is checked when control first reaches it, not before the block starts.
- **The query of a `FOR`** is read as the loop goes, and the loop sees the data as they were when it started. Before the
  first statement of the body that writes (anything but a `SELECT`, and a `SELECT` with DML in its `WITH`) the rest of
  the rows is read, whatever table it writes to. They are held within `memory_limit` and spill to disk. `range` and
  `generate_series` alone never need that. When the transaction reaches a database that is not DuckDB's, all rows are
  read before the first turn: Postgres allows no second query beside an open one.
- **`FOR x IN MATERIALIZE <query>`** always reads all rows before the first turn. It is needed when a function called in
  a `SELECT` of the body changes the tables that the loop reads: DuckDB does not tell that a function writes.
- **`RECORD`**: `r := (SELECT a, b ..)` gives `r` the columns of the query, one column too, and the next assignment may
  give it others. No row makes it `NULL`, and so are its fields; before the first assignment a field is an error. A
  `STRUCT` value or another record can be assigned too. A `FOR` over the name of a declared record fills that one, and
  it keeps the last row; any other name is a variable of the loop.
- **Assignment from a query**: one column per variable; the brackets around the query may be left out. No
  row gives `NULL` to all of them, more than one row is an error; who wants the first writes `ORDER BY` and `LIMIT 1`.
  There is no `SELECT INTO`.
- **`FOUND` and `ROW_COUNT`** are set by a query, by DML and by the end of a `FOR`, `EXIT` from it included: the number
  of rows (of turns for a `FOR`), and whether there was one. For DML that is the number of changed rows, or of returned
  ones with `RETURNING`; `COPY` and `CREATE TABLE .. AS` count too. Other statements and a query inside an expression
  leave them alone. A block starts with false and 0. They are read in assignments, conditions and `RAISE`, not inside a
  query: `row_count` is too common a name of a column. Copy the value to a variable first. PL/pgSQL allows `FOUND` in a
  query: a known difference.
- **Names**: a variable and a column of the same name in one statement are an error when the statement is bound, columns
  of outer queries included. As in PL/pgSQL, `t.x` is then the column and `label.x` the variable, with the label of its
  block or its `FOR`; a table with the name of the label is an error. `ORDER BY x` and `GROUP BY x` always mean a
  column, `LIMIT x` a variable. A nested `DECLARE` cannot reuse a visible name. The name of a table in the query (`x` in
  `FROM sales x`) and that of a result in the same `SELECT` (`count(*) AS x .. HAVING x > 3`) conflict too. `x.y` is a
  field when `x` is a `STRUCT`, and otherwise a column, unless `x` is a label. A view or a macro made in a block does
  not see variables. `RETURNING` cannot use variables: DuckDB passes no parameters there.
- **A query inside an expression**, as in `(SELECT ..) + 1` or `IF EXISTS (..)`, is allowed wherever an expression is.
  The whole expression then runs as a query.
- **Before anything runs**: syntax, unknown and repeated variables, labels, `EXIT` outside a loop, the types of
  variables, expressions without a query, a record or a variable of a `FOR`. **When control reaches the statement**: the
  tables, columns and types of a query, as an earlier statement may have created them.
- **`RAISE`**: `%` stands for the next value, `%%` for a percent sign, `NULL` is shown as `<NULL>`. The number of values
  is checked before anything runs. The error is an `Invalid Input Error`.

### Refused

A clear error names the statement: `BEGIN` / `COMMIT` / `ROLLBACK` of a transaction, `SET`, `RESET`, `USE`, `PRAGMA`,
`ATTACH`, `DETACH`, `LOAD`, `INSTALL`, `PREPARE`, `EXECUTE`, `EXPLAIN`, `CALL`, `DO`. The code lists what is allowed,
not what is refused: a new kind of statement in DuckDB is refused until someone looks at it. `SET threads` in a block
ended the prototype's process in 1 run of 15, and in none of 15 outside a block.

### The tree

- **Grammar only.** `DO` is a rule added to DuckDB's grammar, so the parsed statement already holds the tree. The body
  is read by DuckDB's PEG parser with the rules of the language on top, for example:

  ```text
  PlAssignExpression <- ColId ':=' Expression ';'
  PlAssignQuery      <- ColId ':=' SelectStatement ';'
  PlAssignRow        <- Parens(List(ColId)) ':=' SelectStatement ';'
  PlWhile            <- 'WHILE' Expression 'LOOP' PlStatement* 'END' 'LOOP' ';'
  PlFor              <- 'FOR' ColId 'IN' SelectStatement 'LOOP' PlStatement* 'END' 'LOOP' ';'
  ```

  `Expression`, `SelectStatement`, `Type`, `ColId` and the DML and DDL statements are DuckDB's rules with DuckDB's
  transformers. Changed in the body's grammar: `LOOP` and `BEGIN` are reserved, and the transaction statements are
  taken out, as DuckDB reads `END` as `COMMIT`.
- **No text is handled by hand**: nothing of ours scans, cuts or rewrites the body, before the parser or after it, and
  DuckDB's tokenizer is used as it is. A probe on v2.0.1 read the three assignments and `FOR` this way.
- A node has a kind, its place in the text and its children. A walk visits every node in order and may replace a query,
  an expression or a type. In a walk a variable inside a query is still a plain name; the contract for platforms has
  to say how they tell it from a column.
- Names become parameters when the plan is compiled, after a walk: `x` in a query is marked, and DuckDB's binder asks
  the extension for the marked names as it does for `current_date`. All names in scope are known there, so the
  conflict is found by DuckDB's own rules.
- In the query a variable is a node of its own, a call of `plducksql_variable`, that binding replaces by the parameter.
  DuckDB sends a whole query to an attached database as text before its names are bound; the node keeps it from doing so
  with a name that means nothing there.
- When a database that takes whole queries is attached, a query gets the values of the variables in place of the nodes
  each time it runs, and so all of it can go to that database. Before the first time, and again after DDL in the block,
  DuckDB binds the query with the nodes and does not run it: a value alone would hide a conflict of names. A value
  without an SQL text stays a node.
- The walk is C++ inside this extension. The contract with other extensions is a spec of its own.

### The plan and the executor

- The tree becomes nodes `BLOCK`, `ASSIGN`, `RUN`, `IF`, `LOOP`, `EXIT` and `RAISE`; `RETURN` is an `EXIT` from the
  outermost block. `plducksql_plan('<body>')`, a table function, shows them without running anything: depth, node,
  text.
- `RUN` holds a query. DuckDB plans and runs it when control gets there, in a child context that shares the caller's
  transaction and temporary objects and takes over the search path, the settings and the cancellation. A nested executor
  in the caller's own context crashed the prototype after a caught error next to a hash join.
- `ASSIGN` and `IF` without a query use DuckDB's `ExpressionExecutor`, without planning.
- The nodes are laid out as a flat list of steps with jumps, and each row has its own place in it, so nested nodes take
  no stack. The frame is a `DataChunk` and control flow moves lists of rows, though a block is always one row: functions
  will run the same executor on 2048. Queries for more than one row are not in this spec.

### Transactions and errors

- The block runs in the caller's transaction: it sees uncommitted rows and temporary tables, and `ROLLBACK` undoes it.
- Any error ends the block. In autocommit nothing of it stays; inside an open transaction the transaction is aborted, as
  after any failed statement.
- The error keeps DuckDB's type and message and adds the line of the block.
- Cancellation and `max_execution_time` stop a running query and are checked at every turn of a loop.

### Steps

One pull request each:

1. The grammar, the tree and its walk; the plan of nodes and `plducksql_plan`. **done**
2. Variables, `ASSIGN`, `IF`, `LOOP` and `WHILE`, `RAISE`. **done**
3. `RUN` in the caller's transaction, assignment from a query, `FOUND` and `ROW_COUNT`, the conflict of names,
   cancellation. **done**
4. `FOR` over a query. **done**
5. `FOR` as a stream over any table, `MATERIALIZE`, `RECORD`; variables in queries to attached databases. **done**

Step 1 settled what was not proven, on v2.0.1:

- DuckDB keeps the grammars in use per connection. The extension switches its own on in every connection, open or to
  come, and leaves those of others. `RESET active_grammar_extensions` switches it off for a connection,
  `CALL add_grammar_extension('plducksql')` on again. DuckDB gives no lock for this: a connection that parses on another
  thread at the very moment of `LOAD` is not guarded.
- The body keeps the rules of the connection's other grammar extensions.
- duckdb-acl refuses `DO` under a role, with its prefix and on a bound connection, whichever of the two is loaded first.
- `PREPARE` does not take a `DO`: DuckDB prepares no statement of an extension.

Step 3 measured, on an Apple M4 Max: a `RUN` costs what the statement costs alone. `SELECT 1` 54 µs and 54
in a block, an `INSERT` of a row 92 and 85, a count over 100,000 rows 118 and 107.

Step 4 measured on the same machine: a turn of a `FOR` over `range` costs 0.18 µs, over the rows of a table as records
1.2 µs. 5,000,000 rows of a table went through a loop under a `memory_limit` of 150 MB.

Step 5, on the same machine: a loop over 20,000,000 rows that leaves at the first one takes 7 ms, 47 ms with
`MATERIALIZE`; a turn over the rows of a table as records 0.5 µs. Without reading the rest before a write an `UPDATE`
of the table showed up in later turns, a `DELETE` cut the loop short and an `ALTER TABLE` in the same transaction
crashed the process. Postgres 17 was tried by hand: reading and writing it in and beside a loop, and that queries reach
it whole, with the values. CI has no Postgres.

## Enforcement & security

- The block has the caller's names and rights; there is nothing to gain by wrapping a statement in `DO`.
- The compiler takes queries from the tree only. A test replaces every query in a walk and checks that no original ran.
- Until the contract with a platform exists, a platform that does not know the statement must refuse it, as it does any
  unknown statement. duckdb-acl does.
- The access to DuckDB's private fields is in one file and compares DuckDB's source id at load: with another version
  `DO` is an error, and the rest of the extension loads.

## Testing

- sqllogictests per row of the tables above, each rule and each refused statement; also with `threads = 1`.
- C++ tests: the walk that replaces queries; cancellation in a query and in an empty loop; a body without queries on
  2048 rows against the same body row by row; thousands of failing blocks beside a hash join.
- ThreadSanitizer and AddressSanitizer in a Linux container.
- Measured before it is written down: the cost of an empty block, of a `RUN` against the same statement alone, and of a
  loop's turn.

## Alternatives considered

- **Procedures first**: they need storage, parameters and the author's names, and would hide mistakes of the executor
  behind them.
- **`SELECT INTO`**: a second way to do what an assignment does, with rules of its own for no row and for several. One
  more rule can add it if ported PL/pgSQL needs it.
- **`FOR i IN 1..3`**: DuckDB's lexer reads `1..3` as one number, so it needs a tokenizer of our own; `range`
  does the same.
- **Checking tables before the start**: it would refuse a block that creates a table and then fills it.
- **`FOR` as a stream with `MATERIALIZE` as the only guard**: who forgets it gets wrong rows or a crash.

## Follow-ups

`EXCEPTION` and `FINALLY`; stored procedures and functions; table variables; `EXECUTE`; cursors; `PARALLEL`
and `ASYNC`; transactions of the block's own; `RAISE NOTICE`; the contract that lets a platform walk the tree.
