# Extension updating 
When cloning this template, the target version of DuckDB should be the latest stable release of DuckDB. However, there 
will inevitably come a time when a new DuckDB is released and the extension repository needs updating. This process goes
as follows:

- Bump submodules
  - `./duckdb` should be set to latest tagged release
  - `./extension-ci-tools` should be set to the branch for that release: a per-release branch where one exists
    (`v1.5.6`), otherwise the release line's branch (`v2.0-cyanoptera` for 2.0.x).
- Bump versions in `.github/workflows`
  - `duckdb_version` in both jobs of `distribution.yml` and in `release.yml` should be set to the tag
  - the reusable workflows (`_extension_distribution.yml`, `_extension_code_quality.yml`) and `ci_tools_version` in
    both files should be set to the extension-ci-tools branch above
- `src/pl_connection.cpp` uses two private fields of DuckDB and names the commit it was checked with: read
  `TransactionContext`, `ValidChecker` and `ClientContext` of the new version, run the tests with the sanitizers, then
  change `CHECKED_SOURCE_ID`. Until then `DO`, `CREATE FUNCTION`, `CREATE PROCEDURE` and the
  calls of both are errors
- `src/pl_error.cpp` reads the kind of an error from the text of DuckDB's message: `test/sql/exception.test` and
  `TestSqlStates` in `test/cpp/test_executor.cpp` run into them
- Update the pin table in `CLAUDE.md` in the same commit: everything moves together.

# API changes
DuckDB extensions built with this extension template are built against the internal C++ API of DuckDB. This API is not guaranteed to be stable.
What this means for extension development is that when updating your extensions DuckDB target version using the above steps, you may run into the fact that your extension no longer builds properly.

Currently, DuckDB does not (yet) provide a specific change log for these API changes, but it is generally not too hard to figure out what has changed.

For figuring out how and why the C++ API changed, we recommend using the following resources:
- DuckDB's [Release Notes](https://github.com/duckdb/duckdb/releases)
- DuckDB's history of [Core extension patches](https://github.com/duckdb/duckdb/commits/main/.github/patches/extensions)
- The git history of the relevant C++ Header file of the API that has changed