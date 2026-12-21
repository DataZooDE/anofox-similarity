# Conventions

> Naming, parameters, errors and performance notes that apply to every function.

[API index](../API_REFERENCE.md) · [Guides](../guides/README.md) · [Examples](../../examples/README.md)

## Overview

The extension registers 93 functions: scalar functions, table functions and SQL macros. The
[API index](../API_REFERENCE.md) lists them by topic; each topic page ends with a generated
reference (kind, signature, description, examples).

### Naming Convention

- **Searches** start with `find_` (`find_similar_materials_jaccard`, `find_covering_entities`)
- **Builders** start with `compute_` (embeddings) or end in the thing they build (`minhash_index`, `tree_from_json`)
- **Set measures** are named after the measure (`jaccard_similarity`, `containment`, `tversky_similarity`, `weighted_*`)
- **Helpers** start with `check_`, `create_` or `bom_`

### Glossary

| Term | Meaning |
|---|---|
| query / request | what you search for: a material, a feature multiset, or a request tree |
| candidate / entity / offer / programme | what is searched: BOMs, feature multisets, or candidate trees |
| feature multiset | rows `(entity_id, feature_id, weight)`; without a weight column every feature counts once |
| class | a catalogue category an item of a tree is mapped to; coverage compares classes, then values |
| class resolution | an item's class comes from `class_id`, else the reviewed vocabulary (`overrides_table`), else the classifier (`label_table`) |
| reviewed | a tree whose item classes all come from `class_id` or the reviewed vocabulary |

### Parameterization Pattern

On DuckDB 1.5.6, named arguments of scalar functions are matched by position, so give them in the documented order; DuckDB 2.0 matches them by name.

Table functions take their leading arguments by position and the rest by name. Whether `k` is
one of the leading arguments depends on the family:

| Family | Positional | `k` | Example |
|---|---|---|---|
| material search: `find_similar_materials_jaccard`, `find_similar_materials_wl_kernel`, `cold_start_analogs` | material id, `k` | positional | `find_similar_materials_jaccard('PUMP-A', 5)` |
| covering search: `find_covering_entities`, `find_covering_entities_for` | query, `k` | positional | `find_covering_entities('E1', 10, feature_table := 'fm')` |
| tree functions: `tree_coverage`, `tree_coverage_trace`, `coverage_recall` | the query tree id | named | `tree_coverage('Q1', k := 3)` |
| `find_covering_entities_lsh`, `eval_ranking` | the tables | named | `eval_ranking('results', 'gold', k := [1, 5])` |

`k := 5` on a material search fails with "No function matches the given name and argument types".

All macros support default parameters with `:=` syntax:

```sql
SELECT * FROM macro_name(
  param1 := value1,    -- Optional, uses default if omitted
  param2 := value2
)
```

`duckdb_functions()` lists the named parameters of a table function with their types in DuckDB's
own order, which does not line up with `parameters`; take the types from these pages.

Table parameters take a table or view name, qualified names included (`'db.schema.table'`), so a
database attached `READ_ONLY` can be read directly.

Arguments of table functions must be constants: DuckDB rejects a subquery there ("Table
function cannot contain subqueries"), and table parameters take a table name, not a query.
Compute a value first and pass it with a variable, or materialise the rows as a table:

```sql
SET VARIABLE floor = (SELECT floor FROM cosine_floor('name_vectors', 'vec'));
SELECT * FROM tree_coverage('Q1', k := 5, name_floor := getvariable('floor'));
```

For a prepared table-function query whose input changes between executions, use a prepared
parameter. On DuckDB 1.5.6, `getvariable()` is evaluated when the statement is prepared, so
changing the variable before `EXECUTE` leaves the old search input in place. DuckDB 2.0 picks up
the new value. A parameter works on both versions:

```sql
PREPARE search AS SELECT entity_id FROM find_covering_entities_for($1, 1);
EXECUTE search(MAP {'x': 1});
EXECUTE search(MAP {'y': 1});
```

### Embedding vs signature

- **Embeddings are `FLOAT[n]` arrays**: `FLOAT[384]` textual, `FLOAT[128]` transactional and
  Jaccard, `FLOAT[256]` structural, `FLOAT[768]` fused. That is the type DuckDB `vss` indexes (HNSW
  indexes only `FLOAT[n]` ARRAY columns) and the type `array_distance`, `array_cosine_distance` and
  `array_negative_inner_product` take. Functions that take your own vectors (`calibrated_cosine`,
  `maxsim`, `cosine_floor`, `classify_to_catalogue`, tree name vectors) accept `FLOAT[n]` arrays as
  well as lists; a list of the right length casts into a `FLOAT[n]` parameter, another length is a
  cast error.
- **MinHash signatures for LSH are `UBIGINT[]`** (`weighted_minhash`, `minhash_index`,
  `lsh_bands`): hashes compared for equality, not by distance. `minhash_similarity` takes either
  (the share of equal positions), so it also compares the `FLOAT[128]` Jaccard embeddings; a
  `FLOAT[]` list must be cast to `FLOAT[n]` first.
- **DuckDB 1.5.6 cannot `CASE` over an array**: `CASE WHEN c THEN embed_text(t) END` fails with
  "Unimplemented type for case expression: FLOAT[384]" (2.0 is fine). Cast inside and back:
  `(CASE WHEN c THEN embed_text(t)::FLOAT[] END)::FLOAT[384]`.
- **`round()` of a DOUBLE half-way value differs by DuckDB version**: from 2.0.1 it rounds the stored
  binary value, so `round(0.8875, 3)` is 0.887 there and 0.888 on 1.5.6 and 2.0.0. Shares such as 71/80
  are such values; the examples show them with one more digit. Round a DECIMAL
  (`round(x::DECIMAL(18, 6), 3)`) when a report must match across versions.
- Upgrading from a release with list-typed embeddings: see [upgrading](../UPGRADING.md).

### What LOAD creates

On a writable database (including `:memory:`) LOAD creates, if missing, `material_embeddings`,
`material_embeddings_dirty`, `transactional_embedding_statistics` and
`transactional_feature_mapping`, and, when `vss` is available and `material_embeddings` is new, the
HNSW indexes `hnsw_structural_idx` (`l2sq`), `hnsw_textual_idx` and `hnsw_combined_idx` (`cosine`).
Nothing fills these tables. To keep them out of a file, open the shell without it and `ATTACH` the
file; dropped indexes stay dropped. Change a metric with `DROP INDEX` and `CREATE INDEX ... USING
HNSW (...) WITH (metric = 'cosine')`.

### Read-only databases

Every function works on a database opened read-only (the SQL macros are registered inside the
extension, not in your catalog), except those that read the embedding tables, which LOAD creates
only on a writable database: `compute_fused_embeddings` (Catalog Error: `material_embeddings`
does not exist) and `compute_transactional_embeddings` (an error saying so). Open the database
writable once to create them. `check_statistics_freshness` returns `stat_count = 0`,
`last_updated = NULL`, `is_fresh = false` there.

---

## Parameter Reference

### Common Parameters

**Table References:**
- `bom_table` - Default: 'bom_items' (columns: parent_id, child_id)
- `movements_table` - Default: 'goods_movements' (columns: material_id, movement_date, quantity)

**Dimension Parameters:**
- `k` - Number of results to return: a required positional argument of the search functions
- `max_depth` - Maximum recursion depth (default: 10)
- `iterations` - Algorithm iterations (default: 3)

**Temporal Parameters:**
- `time_window_days` - Historical window (default: 365)
- `lookback_months` - Lookback period (default: 24)
- `lag_weeks` - Expected temporal lag (default: 8)

**Quality Parameters:**
- `min_observations` - Minimum data points (default: 3)
- `min_similarity` - Minimum similarity threshold (default: 0.0)
- `min_overlapping_weeks` - Minimum aligned weekly buckets for predecessor inference (default: 8)

**Weighting Parameters:**
- `weights_structural` - Structural embedding weight (default: 0.5)
- `weights_textual` - Textual embedding weight (default: 0.5)
- `weights_transactional` - Transactional embedding weight (default: 0.0)

---

## Error Handling

Bad input raises an error that names the function and the parameter; data that simply does not
match gives an empty result.

| Scenario | Behavior |
|----------|----------|
| Unknown material id in a material search | Empty result (no error) |
| Unknown query tree, or a request without classified items, in `tree_coverage` | Error naming the tree and the missing input |
| Table parameter names a table that does not exist | Error (catalog or binder error naming the table) |
| Table lacks a required column | Error naming the table, the column and the parameter |
| Identifier that is not a plain or qualified name (`a;drop`) | Error ("Invalid identifier for ...") |
| NULL `k` or another required argument | Error ("k must not be NULL") |
| Negative or non-finite weights | Error naming the entity and feature |
| NULL list in a set measure | NULL; an empty request gives NULL for directional measures, and `jaccard_similarity([], [])` is 0.0 |
| Different dimensions in `value_satisfies` (5 A vs 5 V) | Not an error: score 0.0 with rule `gate` |
| Circular BOM reference | Traversal stops at the depth limit |
| anofox-forecast not loaded | `compute_transactional_embeddings`, `extract_ts_features`, `recompute_embedding_statistics` and `compute_domain_specific_statistics` raise an actionable `BinderException` naming `anofox_forecast` (install/load, or update if `anofox_fcst_ts_features_agg` is missing) |

---

## Performance Notes

| Function | Cost | Notes |
|----------|------|-------|
| Set measures (`jaccard_similarity`, `containment`, ...) | linear in the list lengths | |
| `find_similar_materials_jaccard` | one comparison per BOM | exact; no index is used |
| `find_similar_materials_wl_kernel` | one recursive pass over the BOM table | depth capped at 5 levels |
| BOM explosion | linear in the edges per level | set-based traversal, safe on cycles and diamonds |
| `find_covering_entities` | one pass over the candidates sharing a feature with the query | inverted join on `feature_id` |
| `find_covering_entities_lsh` | only the candidates sharing a band | approximate; see [LSH](16-lsh-and-clustering.md) |
| `tree_coverage` | stage 2 runs on the top `k` stage-1 candidates only | |

Measured timings for the coverage functions are on the [coverage kernel](13-coverage-kernel.md)
page, with the test that reproduces them.

---

## Function Names

All functions are registered in the `main` schema under the names shown in this document; call them
unqualified:
```sql
SELECT * FROM find_similar_materials_jaccard('MAT-001', 10);
```
There is no `anofox_similarity.<function>` schema-qualified form and no `anofox_`-prefixed alias.

---
