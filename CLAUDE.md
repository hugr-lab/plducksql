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
scripts/ci/smoke_load.sh                    # the loadable, out of tree
find src \( -name '*.cpp' -o -name '*.hpp' \) | xargs clang-format -i   # pin: clang_format==11.0.1 (pip)
make format-check                           # duckdb's format.py over src + test
make tidy-check                             # clang-tidy over src; what the distribution's code-quality job runs
```

**Test rules**: a `.test` file's `# group:` equals its directory name (`[sql]`). `require <ext>` resolves only statically
linked extensions and duckdb's autoloadable list. CI's `scripts/ci/assert_ran.sh` floor keeps a silently skipped suite
from passing: raise it as the suite grows.

## Code style

- DuckDB's conventions: tabs for indentation, at most 120 columns, `[u]int(8..64)_t` and `idx_t`,
  `unique_ptr`/`optional_ptr`/`reference`, never raw pointers or `const_cast`, braces always, short comments.
  `clang-format` (pin 11.0.1) before committing.
- Names: files `snake_case`, types and functions `PascalCase`, variables `snake_case`.
- Prefer sqllogictest; every feature lands with tests.

## License

Business Source License 1.1, as duckdb-tsql and hugr-node (`LICENSE`). Code from others keeps its license and is listed
in `NOTICE`: keep it current.

## Process

One spec per feature in `specs/` (`specs/README.md`): write it first, implement with tests, keep it current, set its
status when it lands, supersede rather than rewrite.
