# Multi-Extension PEG Composability Standard

> **Track 2 — Architecture** · [Docs Hub](../README.md) · [Architecture Hub](README.md) · [PEG SQL Dialect](peg-sql-dialect.md) · **See in practice →** [14 SQL Dialect — Composing with Other Extensions](../guides/14-sql-dialect.md#composing-with-other-extensions)

This document defines the **DataZooDE Multi-Extension PEG Composability Standard**: every
DataZooDE extension that extends DuckDB 2.0's SQL parser must compose cleanly in the same
connection and the same query alongside sibling extensions (`similarity`, `scenario`, `tabular`,
`decide`, `duckpgq`).

## Start with the Goal: One Query, Four Extensions

```sql
LOAD anofox_similarity;
LOAD anofox_tabular;
LOAD anofox_scenario;
LOAD anofox_decide;

SET active_grammar_extensions = ['similarity', 'tabular', 'scenario', 'decide'];

WITH clean_offers AS (
  TABULAR CHECK ON raw_offers (
    pos_count: item_count > 0,
    not_null(offer_id)
  ) ON VIOLATION DROP
),
scenario_offers AS (
  IN SCENARIO q4_pricing (SELECT * FROM clean_offers)
),
ranked AS (
  SIMILARITY COVER TREES 'RFQ-2026-117'
  FROM request_nodes (ATTRS request_attributes)
  AGAINST tree_nodes (ATTRS tree_attributes)
  TOP 5
)
SELECT r.candidate_id, round(r.coverage, 3) AS coverage, r.n_gaps,
       DECIDE 'recommended for engineering review' ON r.candidate_id AS review_p
FROM ranked r
JOIN scenario_offers s ON s.offer_id = r.candidate_id
ORDER BY r.rank;
```

![DataZooDE Multi-Extension PEG Composability](../assets/peg-composability.svg)

## Why `GrammarExtension`, Not `DialectExtension`

DuckDB 2.0 exposes two parser-extension mechanisms (`src/main/parser_context.cpp` and
`src/parser/peg/compiled_grammar.cpp`):

| Mechanism | SQL Setting | Composition | Tokenizer |
|---|---|---|---|
| `DialectExtension` | `SET current_dialect = '<name>'` | **Exclusive single slot.** When set, `CompiledGrammar::Get()` short-circuits and ignores `active_grammar_extensions`. | May supply a custom `Tokenizer` subclass (which cannot be merged). |
| `GrammarExtension` | `SET active_grammar_extensions = ['a', 'b', ...]` | **Composable list.** Applies every extension's `vector<GrammarChange>` sequentially onto `ParsedGrammar::CreateDefault()`. | Always DuckDB's **default `Tokenizer`**. Custom tokenizers are never invoked. |

Using `DialectExtension` as the primary API forces users to choose one extension per session:
`scenario` *or* `similarity`, never both in one query. `GrammarExtension` removes that
limitation; `DialectExtension("similarity")` exists strictly as a legacy single-slot alias
sharing the exact same `vector<GrammarChange>`.

## Six Mandatory Cross-Extension Invariants

Every compliant DataZooDE grammar extension enforces all six invariants:

| # | Invariant | What It Prevents | How `similarity` Satisfies It |
|---|---|---|---|
| 1 | Primary `GrammarExtension("<name>", "<desc>")` backed by `vector<GrammarChange> Build<Name>GrammarChanges()` | Divergence between dialect and grammar paths; undiscoverable extensions | Discoverable via `duckdb_grammar_extensions()`; legacy `DialectExtension("similarity")` loops over the same vector |
| 2 | Default tokenizer only (zero custom `Tokenizer` subclasses) | Token-stream incompatibilities when multiple extensions compose | Uses DuckDB's default tokenizer exclusively |
| 3 | Zero `ReservedKeyword` additions | Breaking user tables, columns, or CTEs named after domain words | All keywords (`similarity`, `cover`, `gaps`, `bom`, `aas`, ...) stay contextual identifiers |
| 4 | Strictly namespaced rule names | Silent overwrite inside `ParsedGrammar::rules` (`case_insensitive_map_t`) | Every added rule begins with `Similarity*` (siblings use `Scenario*`, `Tabular*`, `Decide*`) |
| 5 | Additive hooks only (`AddRule` + `PrependChoice` / `AddChoice`) | `ReplaceRule` silently clobbering another extension's changes to `SelectStatement`, `WhereClause`, `JoinClause`, etc. | Zero `ReplaceRule` calls anywhere in `BuildSimilarityGrammarChanges()` |
| 6 | Order-independent disjoint leading tokens | Parse outcome changing when array order in `active_grammar_extensions` changes | Leading anchors are disjoint: `SIMILARITY`, `BOM`/`AAS`/`COVER` + verb, `SHOW SIMILARITY` |

## Ecosystem Alignment Audit

| Extension | Primary Registration | Tokenizer | Rule Prefix | Core `ReplaceRule` | Status |
|---|---|---|---|---|---|
| `anofox-scenario` | `GrammarExtension("scenario")` + compat alias | Default | `Scenario*` | 0 | **Compliant (reference)** |
| `anofox-similarity` | `GrammarExtension("similarity")` + compat alias | Default | `Similarity*` | 0 | **Compliant** (verified live alongside `scenario` in both array orders) |
| `anofox-tabular-peg-dialect` | `DialectExtension("tabular")` only | Default | `Tabular*` | 0 | Follow-up PR: return `vector<GrammarChange>` and register `GrammarExtension("tabular")` |
| `anofox-decide` | `DialectExtension("decide")` only | Custom `DecideTokenizer` (`?WHERE`, `?AND`, `?LIMIT`, `?DECIDE_JOIN`) | `Decide*` | 5 (`SelectStatement`, `ExplainSelectStatement`, `WhereClause`, `OrderByExpression`, `LimitClause`) | Follow-up PR: drop custom tokenizer from shared grammar and remove core `ReplaceRule` overrides |

Per repository scope, `anofox-tabular-peg-dialect` and `anofox-decide` migrations are tracked
as separate pull requests in their own repositories.

## Failure Modes & Debugging

- **Symptom:** A query using `scenario` syntax fails immediately after
  `SET current_dialect = 'similarity'`.
  **Cause:** `current_dialect` occupies the exclusive single slot and disables
  `active_grammar_extensions`. **Fix:** Run `RESET current_dialect;` and use
  `SET active_grammar_extensions = ['similarity', 'scenario'];`.
- **Symptom:** Adding a second extension breaks an existing `SELECT` or `JOIN`.
  **Cause:** Violates Invariant 4 (rule-name collision) or Invariant 5 (`ReplaceRule` on a core
  rule). **Fix:** Verify order independence by running the same query under both `['a', 'b']`
  and `['b', 'a']`.
- **Discovery:** Inspect loaded grammar extensions at runtime via:
  ```sql
  SELECT name, description FROM duckdb_grammar_extensions() ORDER BY name;
  ```

## Prior Research & Why This Syntax Exists

Over 25 years of similarity-aware SQL extensions cover adjacent problems but leave an explicit
gap:

| Thread | Representative Systems | What They Solve | Gap Left Open |
|---|---|---|---|
| Metric-space SQL | SIREN (VLDB 2006), SimDB (SIGMOD 2010), SSJoin (ICDE 2006), FraQL | Symmetric proximity joins & metric grouping | Flat spaces only; no directional tree coverage or gap traces |
| Entity resolution | AJAX, Dedupalog, HIL, Swoosh, Splink | Record linkage & dedup DAGs | No unit-aware physical bounds or manufacturing BOM kernels |
| Vector / semantic SQL | DuckDB 2.0 `NEAREST BY`, `pgvector`, SurrealQL, LOTUS, ThalamusDB | Dense vector k-NN & LLM predicates | Symmetric/unstructured; no deterministic SI tolerances or OR alternatives |
| Units in SQL | `postgresql-unit`, `vgi-units` | Dimensional arithmetic & conversion | No directional bounds (`at_least`, `at_most`, `±`) or soft-band scoring |
| AAS query language | IDTA-01002 Part 2 | Exact scalar filtering on AAS submodels | No unit normalization, tolerance scoring, hierarchical coverage, or gaps |

`anofox-similarity` fills that gap inside DuckDB without replacing DuckDB's storage engine,
tokenizer, or join optimizer: asymmetric hierarchical requirements coverage, directional
unit-and-tolerance-aware quantities, BOM graph kernels & lifecycle inference, and IEC 61360 /
ECLASS semantic-key querying — all composable with native `JOIN ... NEAREST BY` and sibling
DataZooDE grammar extensions.
