# Spec 004: errors and transactions

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: Vladimir Gribanov

## Summary

`EXCEPTION WHEN` lets a body ([spec 001](../001-procedural-language/spec.md)) catch an error and go on. A **named
transaction** runs steps on a DuckDB connection of its own and commits by itself; data crosses its border only through
`USING` and `INTO`. That border is the only place where a failed write can be caught.

## Problem

Any error ends the whole body and undoes its work. A nightly job cannot note that one file was bad and take the next
one, keep what it has loaded so far, or try again after a conflict.

```sql
CREATE PROCEDURE load_day(d DATE) AS $$
DECLARE
  t     TRANSACTION ON erp;
  lg    TRANSACTION;
  stage TABLE (id BIGINT, v BIGINT);
  n     BIGINT;
BEGIN
  stage := SELECT id, v FROM incoming WHERE day = d;
  TRANSACTION t USING stage, d INTO n RETRY 3 DO
    DELETE FROM erp.orders WHERE day = d;
    INSERT INTO erp.orders SELECT id, v, d FROM stage;
    n := row_count;
  END TRANSACTION;
EXCEPTION WHEN OTHERS THEN
  TRANSACTION lg USING d, sqlstate, sqlerrm DO
    INSERT INTO log VALUES (d, sqlstate, sqlerrm);
  END TRANSACTION;
  RAISE;
END $$;
```

## Design

### What a failed write leaves behind

DuckDB has no savepoints. Measured on v2.0.1, 300,000 rows, the last one fails, the mark "aborted" taken off the
transaction:

| Statement | What stays in the transaction |
| --- | --- |
| `INSERT` of 1, 2 or 2,000 rows | nothing, the indexes are right too |
| `INSERT` of 300,000 rows, `CREATE TABLE AS` | 299,008 rows |
| `UPDATE`, `DELETE` | 299,008 changed rows with one thread, 157,696 to 299,008 with several, not the same twice |
| the same three writes of 300,000 rows in DuckLake | nothing |

A `COMMIT` after that succeeds without a word. Nor can the damage be seen afterwards: the sizes that DuckDB gives for the
changes of a transaction are estimates, and stayed the same while 2,048 rows were left. So the rule goes by the kind of
the step, and is the same for every database.

### Catching

```sql
BEGIN
  ..
EXCEPTION
  WHEN division_by_zero OR SQLSTATE '22P02' THEN ..
  WHEN OTHERS THEN ..
END;
```

| What failed | A handler in the same transaction |
| --- | --- |
| an expression, a condition, a cast, `RAISE` | runs |
| a query that only reads, a call of a function | runs |
| `COPY .. TO`: a file is no part of the transaction, half of it may stay | runs |
| a write before it started: no such table or column, no right to it | runs |
| a write that had started | **does not run**: the error leaves the transaction, and all of it is undone |
| `CALL` | as for the step that failed inside |
| a cancellation, a time limit, an internal or fatal error of DuckDB | never runs |

- When a handler is passed over for a write, the error says so and names the way out, a transaction of its own.
- **Writes that were complete before the error stay.** T-SQL's `TRY` / `CATCH` does the same; PL/pgSQL undoes the block,
  which DuckDB cannot do. What has to be undone together goes into a named transaction.
- Variables keep the values they had when the error came. A step that fails changes no variable and no table variable.
- The first `WHEN` that fits runs; an error that fits none goes on. An error in a handler goes to the blocks around.
- Any block may have handlers, in `DO`, in a procedure and in a function.

### Kinds of errors

- Names and `SQLSTATE` codes are PostgreSQL's; a code that ends in `000` stands for its class. A name that does not exist
  is an error of `CREATE`.
- `sqlstate` and `sqlerrm` are variables of the handler, in queries too. A handler inside another has its own.
- No variable may be called `sqlstate` or `sqlerrm`.
- A table function whose `RETURN QUERY` fails under a handler gives none of the rows of that query. To know this, it
  keeps them until the query has ended; without a handler they leave while it runs.
- `RAISE;` in a handler throws the same error again. Anywhere else it is an error of `CREATE`.
- `RAISE EXCEPTION 'no %', x USING ERRCODE = '50001'` gives a code; without one it is `P0001`. The code travels with the
  error through calls and through SQL.
- An error also carries the procedure and the line where it came up, and any further fields that a front end gives it,
  such as the number, severity and state of T-SQL. `RAISE;` leaves all of them as they are.
- DuckDB knows only broad types, such as "Constraint Error". The rest is read from the text of its message. The table for
  that is in one file with a test for each row, and is checked at every bump of DuckDB.
- `1 / 0` is infinity in DuckDB and no error; `1 // 0` is `division_by_zero`.

### Named transactions

```sql
DECLARE t TRANSACTION ON erp;                 -- ON: the only database it may write to
BEGIN t USING stage;                          -- input for the whole transaction, taken once
AT t USING load_id INTO n DO .. END AT;       -- steps in it; without DO a single statement
COMMIT t;                                     -- or ROLLBACK t; then BEGIN t again
TRANSACTION t USING d INTO n RETRY 5 DO .. EXCEPTION WHEN .. THEN .. END TRANSACTION;
```

| Border | Rule |
| --- | --- |
| in | only the names in `USING` are visible, and they cannot be set. The name of any other variable is an error of `CREATE` that says what to add; a column of that name is written with its table |
| out | only the names in `INTO`, when the step has succeeded; for `TRANSACTION`, when it has committed. After an error they keep their old values |
| data | `t` sees what is committed. It sees neither the caller's uncommitted rows nor its temporary tables: a table variable carries them in |
| back | the caller's transaction keeps its snapshot and may not see what `t` committed: take the result with `INTO` |
| an error leaves `AT` | any handler may catch it, also a failed write. `t` is broken, only `ROLLBACK t` is left; the caller's transaction is whole |
| an error leaves `TRANSACTION` | `t` is undone, then its `EXCEPTION` runs in the caller's transaction |
| the end | a transaction still open at the end of the block that declares it, or at `RETURN`, is undone, and that is an error |

- Every `BEGIN t` has the same `USING`, and stands above the first `AT t` in the text: what an `AT` sees is known at
  `CREATE`. `USING` takes `sqlstate` and `sqlerrm` too.
- `ON erp` lets `t` read every database and write to `erp` only. Without it `t` may write to one database, the first one
  it writes to, as any transaction of DuckDB. If the caller's transaction is `READ ONLY`, so is `t`.
- The errors have codes: `25001` it is already open, `25P01` it is not, `25P02` it is broken, `2D000` it was open at
  the end.
- They belong to procedures and `DO`, also inside a transaction of the caller. A function only reads and cannot declare one.
- Inside `AT` and `TRANSACTION`: all statements of the language, `CALL` included. Not there: `RETURN`, `RETURN NEXT`, an
  `EXIT` to a loop outside, another transaction of the same body, `SHARED`, `RAISE;` for an error from outside.
- `BEGIN t;` is always the start of a transaction. A block whose first statement is the query `t;` is written `FROM t;`.
- `ROLLBACK t` does not take back what an `AT` has given through `INTO`. Without an open `t` it does nothing.
- What `t` has committed stays when the caller's transaction fails later. A log is written that way.
- **`RETRY n`** runs the block again up to `n` times, after a conflict only, with a random pause that grows. A duplicate
  key is tried once more: a key that somebody has inserted since the snapshot looks the same as a real duplicate. The
  pause is at most 4 ms before the second try, twice that before the next, and never more than a second. A conflict is
  what has the code `40001` or `40P01`, also from a `RAISE`. After the last try its error goes on. Files, requests to
  other systems, the numbers of a sequence and what a `CALL` inside has committed by itself are not undone.
- `TRANSACTION t` has a `USING` of its own and nothing to do with that of a `BEGIN t`. An open `t` is an error.
- **Two transactions that change one row** conflict, they do not wait. On DuckDB's own tables the second one fails at
  once. In DuckLake `t` commits, and then the `COMMIT` of the caller fails (measured).

`BEGIN;`, `COMMIT;` and `ROLLBACK;` without a name remain errors: the caller's transaction is the caller's. T-SQL's
`BEGIN TRAN` steers the client's own transaction, and its `#temp` tables belong to the client's connection: both are
the business of a driver above that connection, not of named transactions.

### How it runs

- The tree gets handlers in the node of a block, and nodes for `BEGIN`, `AT`, `COMMIT`, `ROLLBACK` and `TRANSACTION`.
  Their conditions, statements, `USING` and `INTO` are children and fields that a platform can walk and check. All of it
  is rules of the PEG grammar.
- The program gets a table of handlers: a range of steps, the conditions, where to go on, which loops to close. A body
  that raises no error does no work for it.
- **A batch.** One step serves up to 2048 calls, and one of them may fail. A step that fails under a handler is run again
  call by call, and each failed call goes to its own handler. Functions only read, so this is safe; `random()` is
  computed again. A query that fails for a batch runs call by call from then on: 20,000 calls of a function with one
  query took 0.01 s without an error and 3.6 s when one call in 100 failed (one thread, Apple silicon).
- The other prices, measured the same way: 5 million calls of a small body use 0.27 s of a processor without and 0.31 s
  with a handler that never runs; an error that is raised and caught in a loop takes 12 µs.
- **Whether a write had started** DuckDB does not say. After such an error the statement is planned once more, without
  running it: the same error again means that nothing was written.
- The step's error takes the called procedures off the stack with their open queries, and the mark "aborted" off the
  transaction, as is done today when a query cannot run for a batch.
- `t` is an internal connection with a transaction of its own. It gets the caller's settings, search path,
  cancellation and time limit, not its temporary objects, and lives from `BEGIN t` to `COMMIT t` or `ROLLBACK t`.
- The statements of an `AT` are a program of their own, run on that connection as a procedure is: `USING` are its
  parameters, `INTO` its results. That makes the border: the program has no other variables. Its `CALL`s find procedures
  as `t` sees them.
- `TRANSACTION` is one step that does all of it: begin, run, commit, then set `INTO`. The rows for `INTO` are copied before
  the `COMMIT`, so that nothing can fail after it. Its `EXCEPTION` is in the tree a block with handlers around it.
- The price, measured the same way in memory: 48 µs for a transaction that does nothing; an `INSERT` of one row takes
  76 µs more in a transaction of its own than without.
- Transactions inside transactions, by way of `CALL`, count as nested calls, whose depth has a limit.

### Steps

1. **done** `EXCEPTION WHEN`, `sqlstate`, `sqlerrm`, `RAISE;`, `USING ERRCODE`.
2. **done** `DECLARE t TRANSACTION`, `BEGIN`, `AT`, `COMMIT`, `ROLLBACK`, `USING`, `INTO`. The error of a write that
   no handler took names them as the way out.
3. **done** `TRANSACTION .. END TRANSACTION`, `RETRY`.

## Enforcement & security

- Inside `AT` a stored body still has the names and rights of its author, and a block those of its caller. A platform
  decides each statement in it as any other: the walk reaches them.
- A handler sees the text of an error, which may hold values of rows. So does whoever makes the call today.
- `t` commits while the caller's transaction may still be undone. That is its purpose, and a reason to name it.

## Testing

- sqllogictests for each row of the tables above, on a database in memory, in a file and in DuckLake; each function on
  a batch and call by call with the same answer.
- A failed read under a handler inside `BEGIN .. COMMIT` of the client: earlier writes are committed.
- A failed write of many rows, in the caller's transaction and in `t`: no row of it is ever committed.
- An error in every kind of step under a handler, in loops with an open query, in nested calls, in recursion.
- C++ tests: cancellation in a handler, in `AT` and between two tries; many connections that change one row with `RETRY`;
  AddressSanitizer and ThreadSanitizer. The Windows build, whose stack an error may use up.
- Measured before it is claimed: the price of a handler that does not run, of a batch that is run again, of a transaction.
- SQL Server and PostgreSQL as the database of `t`: errors, waiting for locks, an answer to `COMMIT` that never comes.

## Alternatives considered

- **Catch every failed write**: commits half-written statements, see the measurements.
- **Catch a write that left nothing**: DuckDB cannot say so reliably. An `INSERT` of one row is safe, and may be allowed
  later: that only turns an error into a caught one. T-SQL code that inserts, catches the duplicate and updates would
  gain from it: SQL Server lets such a transaction go on (measured on SQL Server 2025, `XACT_ABORT OFF`).
- **A procedure that commits its steps by itself** (`WITH TRANSACTION CONTROL` of spec 001): a second mechanism beside
  named transactions, and no visible border between what is in a transaction and what is not.
- **The caller's temporary tables inside `t`**: works in a probe, and would go around `USING`.
- **`FINALLY`**: neither PL/pgSQL nor T-SQL has it. A handler with `RAISE;` and the code after the block do the same.

## Follow-ups

`FINALLY`; catching an `INSERT` of one row; table variables that enter `t` as a stream and not as a copy; `RAISE NOTICE`;
transactions side by side.
