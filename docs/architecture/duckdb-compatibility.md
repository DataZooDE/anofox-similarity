# DuckDB 1.5.6 & 2.0 Compatibility

> **Track 2 — Architecture** · [Docs Hub](../README.md) · [Architecture Hub](README.md) · [PEG SQL Dialect](peg-sql-dialect.md) · **See in practice →** [01 Getting Started](../guides/01-getting-started.md) · [14 SQL Dialect](../guides/14-sql-dialect.md#duckdb-156-portability) · [UPGRADING.md](../UPGRADING.md)

## Single Source Tree, Dual CI Matrix

`anofox-similarity` compiles against both **DuckDB v2.0.1** (default submodule pin) and
**DuckDB v1.5.6** from one C++17 source tree. CI builds and tests both versions in
`.github/workflows/MainDistributionPipeline.yml`.

| Capability | DuckDB v1.5.6 | DuckDB v2.0.1 |
|---|---|---|
| All 93 standard SQL functions | Available | Available |
| `similarity` PEG `GrammarExtension` / `DialectExtension` | No-op (`ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=0`) | Enabled (`ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=1`) |
| Native `JOIN ... NEAREST k BY SIMILARITY` | Not available | Available (composes with `SIMILARITY SCORE`) |
| Scalar named arguments | Bind **by position** — keep signature order | Bind by name |
| Table-function named arguments | Bind by name | Bind by name |

### Submodule Pins (v2.0.1 Default)

Matching `anofox-scenario`:

| Submodule | Pin |
|---|---|
| `duckdb` | `v2.0.1` (`8d78114e90a53823803660bf821f6073ac87da8c`) |
| `extension-ci-tools` | `v2.0-cyanoptera` (`43dae9ec2b843bf9c6200ea4bbe5ad703cd01f77`) |
| `duckdb-compat` | `b7539b64472954cfc94418ed4a6731197922ad8c` |

## CMake Header Probe (Never `__has_include`)

Do **not** guard DuckDB 2.0 headers with `#if __has_include("duckdb/parser/grammar_extension.hpp")`.
When a developer machine or build image has DuckDB 2.0 headers installed in `/usr/include/duckdb`,
`__has_include` finds the system header even during a DuckDB 1.5.6 build and fails compilation.

Instead, `CMakeLists.txt` probes the pinned source tree explicitly:

```cmake
if(NOT DEFINED ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR)
    set(ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/duckdb")
endif()
if(EXISTS "${ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR}/src/include/duckdb/parser/grammar_extension.hpp"
   AND EXISTS "${ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR}/src/include/duckdb/parser/peg/dialect_extension.hpp")
    add_definitions(-DANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=1)
else()
    add_definitions(-DANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=0)
endif()
```

**Invariant:** `src/modules/similarity_grammar.cpp` checks only
`#if ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR`. On DuckDB 1.5.6, `HasSimilarityPegGrammarSupport()`
returns `false` and `RegisterSimilarityPegGrammar(...)` is an empty function.

## macOS `type_info` Exception Catching

In loadable DuckDB extensions on macOS, the extension binary and host DuckDB binary can carry
distinct `std::type_info` symbols for exception subclasses. Catching `InvalidInputException &`
directly can miss the thrown exception and crash during double-load registration.

Always catch `const std::exception &ex` and check
`ErrorData(ex).Type() == ExceptionType::INVALID_INPUT` plus the message (`"already"`) for
idempotent registration:

- Catches both `GrammarExtension` and `DialectExtension` double-loads safely across Linux,
  macOS (x86_64/ARM64), and Windows.
- Rethrows any non-duplicate registration error explicitly.

## Read-Only Databases & Catalog Side Effects

`RegisterSimilarityPegGrammar(loader)` runs **before** the `if (!read_only)` guard in
`src/anofox_similarity_extension.cpp`. Parser grammar registration lives in memory on the
`DatabaseInstance` and requires no writes.

By contrast, on a writable database, `LOAD anofox_similarity` creates the embedding tables
(`material_embeddings`, etc.) and, when `vss` is available, three HNSW indexes. All 93
functions work on a read-only database except `compute_fused_embeddings` and
`compute_transactional_embeddings` (see [conventions](../api/00-conventions.md#read-only-databases)).

## PEG Test Packaging (`test/sql_peg/*.test_peg`)

DuckDB v1.5.6 `make test_release` (including `duckdb/community-extensions`'s `build_variegata`
job) auto-globs every `test/sql/**/*.test` file, ignoring custom `Makefile` filters. All DuckDB
2.0+ PEG dialect tests therefore live outside `test/sql/` in `test/sql_peg/*.test_peg` and are
executed by `test/cpp/test_peg_syntax.cpp` (attached to `unittest` via `cmake_language(DEFER ...)`
in `CMakeLists.txt`, matching `anofox-scenario`):

- On DuckDB 2.0+ (`ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=1`), all 6 `test/cpp/peg_*` Catch2 cases run
  the `.test_peg` files through `SQLLogicTestRunner`.
- On DuckDB 1.5.6 (`ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=0`), `test/cpp/peg_syntax_skipped` passes
  cleanly with `SUCCEED`.

## Verification Gate (`scripts/check_doc_snippets.py`)

`scripts/check_doc_snippets.py` checks `README.md`, `docs/guides/*.md`, `docs/concepts/*.md`,
and `plugins/anofox-similarity/skills/**/*.md` against the built binary (auto-loading the
sibling `.duckdb_extension` on DuckDB 2.0.1 when `ANOFOX_EXTENSION` is unset):

1. **PEG capability detection:** At startup the checker probes `duckdb_settings()` for
   `active_grammar_extensions` alongside the DuckDB major version.
2. **Version-gated blocks:** Any SQL block whose first line is `-- DuckDB 2.0+` (or that sets
   `active_grammar_extensions` / inherits it in a sequential guide) runs on DuckDB 2.0.1 and
   is marked `SKIP-VERSION` on DuckDB 1.5.6.
3. **Local 1.5.6 simulation:** Test the non-PEG path against a 2.0 build without switching
   submodules:
   ```bash
   DOC_SNIPPETS_FORCE_NO_PEG=1 python3 scripts/check_doc_snippets.py
   ```
4. **Sequential guide invariant:** Because `docs/guides/*.md` executes top-down in one session,
   shared setup tables must live in plain portable SQL blocks — never inside a
   `-- DuckDB 2.0+` block — so portable blocks stay executable independently.

## Trade-offs

- **One source tree vs. version branches:** Dual builds catch API drift immediately in CI at
  the cost of a small set of CMake/compat guards instead of maintaining diverging release branches.
- **No PEG polyfill on 1.5.6:** Older clients use the identical 93 standard SQL functions
  directly (or SQL emitted by `SIMILARITY <VERB> SQL` on 2.0).
