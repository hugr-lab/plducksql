# Feature specs

We keep one **lightweight spec per feature** here. This is deliberately *not* full spec-kit — no
plan/tasks/constitution machinery, no generated branches. Just a short, honest document per feature
so design decisions are written down and reviewable.

## Layout

Each feature is a numbered folder holding its `spec.md` (plus any feature-local assets):

```text
specs/
  TEMPLATE.md
  001-procedural-language/
    spec.md
  002-<slug>/
    spec.md
```

## Process

1. **Design first.** Research lives in a local, un-committed `design/` folder, in Russian. What reaches this folder is the
   decision, not the search for it.
2. **Write the spec** in English: create `specs/NNN-slug/spec.md` from `TEMPLATE.md`, where `NNN` is the next zero-padded
   number and `slug` is a short kebab-case name, and add its row to the index. Fill in the problem, the design, and how it will
   be tested. The status is `draft`.
3. **The owner accepts it** - `accepted` - before any code of the feature is written.
4. **Implement with tests.** Prefer sqllogictest (`test/sql/`); add C++ tests only where SQL cannot express it. A large
   feature is split into steps, one pull request each, listed in the spec and marked **done** as they land.
5. **Keep the spec current.** When the design shifts during implementation, update the spec in the same pull request. Set
   `implemented` when the last step lands.
6. **Supersede, don't rewrite history.** If a later feature reverses a decision, add a new spec and mark the old one
   `superseded by NNN`.

A fix or a small change needs no spec of its own: it updates the spec whose behaviour it changes.

## What a spec is

- **Is**: the problem, the chosen design and why, what is deliberately left out, the security implications, the tests that
  prove it, the alternatives considered. Known differences and limits are stated, not implied.
- **Isn't**: a diary, a list of tasks, or a reference manual.
- It stands on its own: a reader without `design/` misses nothing. Measured facts say how they were measured.

## Index

| Spec | Title | Status |
| --- | --- | --- |
| [001](001-procedural-language/spec.md) | the procedural language: procedures, functions and blocks as steps of DuckDB plans | accepted |
| [002](002-anonymous-block/spec.md) | the anonymous block: `DO` with variables, `IF`, loops and SQL in the caller's transaction | implemented |
| [003](003-functions-and-procedures/spec.md) | functions and procedures: `CREATE`, `CALL`, and queries that run once for a batch of calls | implemented |
| [004](004-errors-and-transactions/spec.md) | errors and transactions: `EXCEPTION WHEN`, and named transactions on connections of their own | implemented |
| [005](005-walk-and-dynamic-sql/spec.md) | the walk of a platform over the body of a `DO`, and dynamic SQL with `EXECUTE` | implemented |
| [006](006-plan-nodes/spec.md) | the steps of a body as nodes of DuckDB's plan, open to the optimizers of other extensions | implemented |
