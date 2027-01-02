# plducksql - Development Guidelines

**A procedural language for DuckDB.** One extension, `plducksql`: procedures, functions and anonymous blocks, modelled
on PL/pgSQL, whose steps are DuckDB's own plans. The T-SQL front end over the same procedure code belongs to
`duckdb-tsql`.

Read **[specs/001-procedural-language/spec.md](specs/001-procedural-language/spec.md)** first. The full design and the
prototype behind it are local and gitignored: `design/001-procedural/` (Russian). The prototype is a source of
solutions, not code to copy in: each part lands with its own spec and tests.

## Technology

- **Language**: C++17 (DuckDB extension standard). No dependencies beyond DuckDB.
- **Pins** - one release line, bumped together in one commit (`docs/UPDATING.md`):

  | Piece | Where | Pin |
  | --- | --- | --- |
  | duckdb | submodule `duckdb/` | `v2.0.1` (`8d78114e90a`), the v2.0-cyanoptera line |
  | extension-ci-tools | submodule `extension-ci-tools/` | branch `v2.0-cyanoptera` |
  | CI reusable workflows | `.github/workflows/distribution.yml`, `release.yml` | `@v2.0-cyanoptera`, `duckdb_version: v2.0.1` |

- **Platforms**: linux_amd64, linux_arm64, osx_arm64, windows_amd64, windows_amd64_mingw. `distribution.yml`,
  `release.yml` and `description.yml` name the excluded ones.
- **Release**: set `version` and `ref` in `description.yml`, then tag `vX.Y.Z`: `release.yml` builds and publishes it.
- DuckDB is never forked or patched.

## Commands

```sh
git submodule update --init         # no --recursive: nothing below the submodules is needed
GEN=ninja make                      # release: duckdb CLI + unittest + plducksql (statically linked, and the loadable)
GEN=ninja make debug

build/release/test/unittest 'test/sql/*'    # the sqllogictest suite (what CI runs)
scripts/ci/test_without_nodes.sh            # the same with the steps of a DO hidden from DuckDB's optimizers
scripts/ci/test_with_rewriter.sh            # .. with an extension (test/rewriter) that rewrites the plan of each DO
build/release/extension/plducksql/plducksql_cpp_test    # what SQL cannot reach: the walk, many rows, cancelling
build/release/extension/plducksql/plducksql_host_test   # the language inside another extension, with a platform
scripts/ci/smoke_load.sh                    # the loadable, out of tree
find src test/cpp test/host test/rewriter \( -name '*.cpp' -o -name '*.hpp' \) | xargs clang-format -i   # pin: clang_format==11.0.1 (pip)
make format-check                           # duckdb's format.py over src + test
make tidy-check                             # finds no files: its pattern wants folders below src, in CI too. After it:
clang-tidy -p build/tidy --quiet --config-file=duckdb/.clang-tidy --header-filter="$PWD/src/" src/*.cpp
```

**Test rules**: a `.test` file's `# group:` equals its directory name (`[sql]`). `require <ext>` resolves only statically
linked extensions and duckdb's autoloadable list. CI's `scripts/ci/assert_ran.sh` floor keeps a silently skipped suite
from passing: raise it as the suite grows.

## Code style

- DuckDB's conventions: tabs for indentation, at most 120 columns, `[u]int(8..64)_t` and `idx_t`,
  `unique_ptr`/`optional_ptr`/`reference`, never raw pointers or `const_cast`, braces always, short comments.
  `clang-format` (pin 11.0.1) before committing.
- Our code is in `namespace plducksql`; only the class of the extension is in `duckdb`, where its loader looks for it.
- Names: files `snake_case`, types and functions `PascalCase`, variables `snake_case`.
- Prefer sqllogictest; every feature lands with tests.

## License

Business Source License 1.1, as duckdb-tsql and hugr-node (`LICENSE`). Code from others keeps its license and is listed
in `NOTICE`: keep it current.

## Languages

- **Everything that is committed is in English**: code, comments, identifiers, error messages, specs, docs, tests, commit
  messages, branch names, pull requests. Text in another language appears only as test data.
- **`design/` is in Russian** and never committed (`.gitignore`). A committed file makes sense without it: a spec repeats
  the reasons it needs and does not rest on a local note.
- Talk to the owner in Russian.

## Working process

A feature goes through three stages, each with its own place:

| Stage | Where | Language | Done when |
| --- | --- | --- | --- |
| research and design | `design/NNN-topic/`, local | Russian | the owner has decided the open questions |
| the spec | `specs/NNN-slug/spec.md` | English | the owner has accepted it |
| code and tests | a branch `NNN-slug`, a pull request per step | English | merged, the spec says `implemented` |

1. **Design.** Explore, probe and measure in `design/NNN-topic/` (`design/README.md` has the rules). Mark what is checked,
   what is a proposal and what the owner decided, with the date. A decision changes only by the owner's word.
2. **Spec.** Distil the design into a spec (`specs/README.md`), status `draft`. **No code of the feature before the owner
   accepts it.** A fix or a small change needs no spec of its own: it updates the spec whose behaviour it changes.
3. **Branch.** `main` is protected: every change is a pull request that leaves the tree working. Split a large feature into
   steps and list them in the spec.
4. **Tests** land with the code. A claim about speed, a client or another database is measured before it is written down.
5. **Review before every commit**: read the whole staged diff as a reviewer would - bugs, edge cases, leftovers, secrets,
   missing tests - and fix what you find. **Review the whole branch once more before opening a pull request** and after later
   pushes to it. Say in the report what the review found.
6. **Pull request.** The required checks build Linux only. For the other platforms run
   `gh workflow run distribution.yml --ref <branch>` and wait for it. **Merge only when the owner said so**, at the commit that
   was tested (`gh pr merge --merge --match-head-commit <sha>`).
7. **Afterwards** set the spec's status, its row in the index and this file, and bring `design/SESSION-KICKOFF.md` up to
   date: it is what the next session starts from.

A failed check is explained before it is run again. Report what was not checked as plainly as what was.

### Starting a session

Open it in this clone. Read this file, `specs/README.md`, then `design/SESSION-KICKOFF.md` (local): the state, the next step,
the owner's decisions that are still open. Then name the next step to the owner and wait for the word.

### Limits

- DuckDB is never forked or patched, and a submodule's files are never edited here: a change goes to that repository.
- Work in this repository only. Another one is read, and changed only when the owner says so.
- Docker containers get names beginning with `plducksql-`; those of other projects are not touched.
- Cap DuckDB's memory in every run that may grow: `SET memory_limit = '16GB'` or less.
- Paid or shared resources (Azure, Entra) only with the owner's go-ahead, and removed afterwards.
- An open hole in another project never goes into a public file, commit or pull request.
