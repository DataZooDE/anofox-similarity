# SQL Dialect (DuckDB 2.0+)

> **Track 1 — Onboarding & Usage** · [Docs Hub](../README.md) · [Guides](README.md) · [Track 2: PEG SQL Dialect](../architecture/peg-sql-dialect.md) · [Multi-Extension Composability](../architecture/multi-extension-composability.md)

Activate the opt-in `similarity` grammar extension on DuckDB 2.0+ to replace nested unnest
boilerplate, wide named-parameter lists, and the `is_gap` filter trap with concise SQL. Every
statement lowers strictly to the 93 standard SQL functions, so DuckDB 1.5.6 and 2.0.1 compute
identical results.

## Activation & First Query

Loading `anofox_similarity` never changes SQL parsing on its own. Opt in per session on
DuckDB 2.0+:

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SELECT name
FROM duckdb_grammar_extensions()
WHERE name = 'similarity';
-- => similarity
```

Prefer `active_grammar_extensions` over `SET current_dialect = 'similarity';`. The dialect
setting occupies an exclusive single slot and disables sibling grammar extensions (`scenario`,
`tabular`, `decide`, `duckpgq`). Reset back to stock DuckDB SQL anytime with
`RESET active_grammar_extensions;`.

No domain word is reserved. Tables, columns, and CTEs named `similarity`, `cover`, `gaps`,
`bom`, `aas`, `cluster`, `quantity`, `score`, `search`, or `units` remain valid unquoted
identifiers.

| Surface | Prefix Rule | Example |
|---|---|---|
| Statements (`SelectAtom`) | `SIMILARITY <VERB>` primary; `SIMILARITY` optional on `BOM`, `AAS`, `COVER` | `COVER TREES 'REQ' ...`, `BOM EXPLODE 'P1' ...`, `AAS FIND ...` |
| Inline expressions (`SingleExpression`) | Always `SIMILARITY`-prefixed | `SIMILARITY SCORE q AGAINST c USING JACCARD` |
| Introspection (`DescribeStatement`) | `SHOW SIMILARITY ...` | `SHOW SIMILARITY UNITS;` |

## Setup Tables

These small inline tables are portable SQL and run on both DuckDB 1.5.6 and DuckDB 2.0.1:

```sql
CREATE OR REPLACE TABLE bom_items (parent_id VARCHAR, child_id VARCHAR);
INSERT INTO bom_items VALUES
  ('PUMP-A', 'SEAL-001'), ('PUMP-A', 'BEARING-X'), ('PUMP-A', 'MOTOR-M1'),
  ('PUMP-B', 'SEAL-001'), ('PUMP-B', 'BEARING-X'), ('PUMP-B', 'MOTOR-M1'), ('PUMP-B', 'GASKET-Y'),
  ('PUMP-C', 'FILTER-F1'), ('PUMP-C', 'VALVE-V2');

CREATE OR REPLACE TABLE docs AS SELECT * FROM (VALUES
  ('{"tree_id": "REQ", "root": {"node_id": "REQ", "kind": "container", "children": [
     {"node_id": "REQ.1", "kind": "item", "label": "seat heating", "class_id": "heating", "attributes": [
        {"attr_id": "t", "name": "time to 37 °C", "text": "max. 180 s"},
        {"attr_id": "i", "name": "current draw", "text": "höchstens 8 A"}]},
     {"node_id": "REQ.2", "kind": "item", "label": "headrest", "class_id": "headrest", "attributes": [
        {"attr_id": "h", "name": "height travel", "text": "at least 60 mm"}]}]}}'),
  ('{"tree_id": "OFFER-A", "root": {"node_id": "A", "kind": "container", "children": [
     {"node_id": "A.1", "kind": "item", "label": "heater mat", "class_id": "heating", "attributes": [
        {"attr_id": "t", "name": "Aufheizzeit", "text": "150 s"},
        {"attr_id": "i", "name": "Stromaufnahme", "text": "7,5 A"}]},
     {"node_id": "A.2", "kind": "item", "label": "powered headrest", "class_id": "headrest", "attributes": [
        {"attr_id": "h", "name": "Verstellweg", "text": "8 cm"}]}]}}'),
  ('{"tree_id": "OFFER-B", "root": {"node_id": "B", "kind": "container", "children": [
     {"node_id": "B.1", "kind": "item", "label": "heater mat", "class_id": "heating", "attributes": [
        {"attr_id": "t", "name": "heat-up time", "text": "170 s"},
        {"attr_id": "i", "name": "current", "text": "7 A"}]},
     {"node_id": "B.2", "kind": "item", "label": "headrest", "class_id": "headrest", "attributes": [
        {"attr_id": "h", "name": "height travel", "text": "50 mm"}]}]}}')
) t(doc);

CREATE OR REPLACE TABLE nodes AS SELECT unnest(tree_from_json(doc)) AS n FROM docs;
CREATE OR REPLACE TABLE tree_nodes AS SELECT n.* EXCLUDE (attributes) FROM nodes;
CREATE OR REPLACE TABLE tree_attributes AS SELECT unnest(n.attributes, recursive := true) FROM nodes;
```

## Before & After Across Core Workflows

### 1. Tier 1 — Inline Expressions & Quantity Checks

Portable SQL (DuckDB 1.5.6 and 2.0.1 — scalar named args bind by position on 1.5.6):

```sql
SELECT
  round(tversky_similarity(['A', 'B'], ['A', 'B', 'C'], 1.0, 0.25), 3) AS tv,
  value_satisfies(parse_quantity('at least 60 mm'), parse_quantity('50 mm')).score AS ok;
-- => 0.889 | 0.0
```

DuckDB 2.0 PEG — always wrap struct-returning inline expressions (`SIMILARITY SATISFIES`,
`SIMILARITY QUANTITY`) in parentheses before `.field` access so `.score` / `.lo` does not bind
to the trailing literal. Pass `LANG 'de'` (and/or `UNITS tbl`) on German decimal-comma or
thousands-dot specs:

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SELECT
  round(SIMILARITY SCORE ['A', 'B'] AGAINST ['A', 'B', 'C'] USING TVERSKY (ALPHA 1.0, BETA 0.25), 3) AS tv,
  (SIMILARITY SATISFIES '50 mm' FOR 'at least 60 mm').score AS ok,
  (SIMILARITY SATISFIES '2.500 mA' FOR 'mindestens 2 A' LANG 'de').score AS de_ok;
-- => 0.889 | 0.0 | 1.0
```

String-literal auto-parsing applies only to literal tokens. When passing `VARCHAR` columns,
call `parse_quantity(col)` explicitly.

### 2. Tier 2 — Material Search, Lifecycle, BOM & Native `JOIN ... NEAREST BY`

Portable SQL (DuckDB 1.5.6 and 2.0.1):

```sql
SELECT material_id, similarity, shared_components, total_components
FROM find_similar_materials_jaccard('PUMP-A', 3);
-- => PUMP-B | 0.75 | 3 | 4
```

DuckDB 2.0 PEG (`USING` defaults to `JACCARD`; WL `DEPTH` maps to `iterations`, capped at 5;
`PREDECESSORS`/`ANALOGS` batch accepts `FROM tbl` directly without `OF`):

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SIMILARITY SEARCH 'PUMP-A' IN bom_items USING JACCARD TOP 3;
-- => PUMP-B | 0.75 | 3 | 4
```

Compose inline `SIMILARITY SCORE` directly inside DuckDB 2.0's native `JOIN ... NEAREST BY`:

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

WITH mat_sets AS (
  SELECT parent_id AS material_id, list(DISTINCT child_id ORDER BY child_id) AS parts
  FROM bom_items
  GROUP BY parent_id
)
SELECT a.material_id AS query_id, b.material_id AS match_id,
       SIMILARITY SCORE a.parts AGAINST b.parts USING JACCARD AS sim
FROM (SELECT * FROM mat_sets WHERE material_id = 'PUMP-A') a
JOIN (SELECT * FROM mat_sets WHERE material_id <> 'PUMP-A') b
  NEAREST 1 BY SIMILARITY (SIMILARITY SCORE a.parts AGAINST b.parts USING JACCARD);
```

Lifecycle and BOM traversal forms (showing `BOM` short alias and `IN` defaulting to `bom_items`):

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SELECT count(*) > 0 AS has_fp
FROM (BOM FINGERPRINT 'PUMP-A' DEPTH 2);
```

### 3. Tier 3 — Tree Ingestion, Coverage & Failing Gaps

Portable SQL (DuckDB 1.5.6 and 2.0.1):

```sql
SELECT candidate_id, round(coverage, 3) AS coverage, n_requirements, n_gaps
FROM tree_coverage('REQ', candidates := ['OFFER-A', 'OFFER-B']);
-- => OFFER-A | 1.0 | 2 | 0
-- => OFFER-B | 0.5 | 2 | 1
```

```sql
SELECT req_node_id, attr_name, req_value, prov_value, value_score
FROM tree_coverage_trace('REQ', candidates := ['OFFER-B'])
WHERE is_gap AND (value_score IS DISTINCT FROM 1 OR count_available < count_needed)
ORDER BY req_node_id, attr_name;
-- => REQ.2 | height travel | at_least 0.06 m | 0.05 m | 0.0
```

DuckDB 2.0 PEG (`AS NODES` is the default when `AS` is omitted; `SIMILARITY GAPS` filters
automatically to failing rows instead of returning passing rows of a failing item):

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SELECT node_id, class_id
FROM (SIMILARITY TREES FROM JSON docs.doc AS NODES)
WHERE tree_id = 'REQ'
ORDER BY node_id;

COVER TREES 'REQ'
FROM tree_nodes (ATTRS tree_attributes)
AGAINST tree_nodes (ATTRS tree_attributes)
CANDIDATES ('OFFER-A', 'OFFER-B');

SIMILARITY GAPS 'REQ'
FROM tree_nodes (ATTRS tree_attributes)
AGAINST tree_nodes (ATTRS tree_attributes)
CANDIDATES ('OFFER-B');
```

Pass `FULL TRACE` after the `SIMILARITY GAPS` clauses when you want passing rows too. Note
that `COVER TREES ... CATALOGUE <tbl>` auto-sets `default_bounds := 'catalogue'`.

### 4. Tier 7 — SAP & Dynamics 365 ERP Ingestion

Load the bundled synthetic extract (`examples/erp_extract/data/`, run from repository root) —
this setup block is portable SQL:

```sql
CREATE OR REPLACE TABLE mast AS SELECT * FROM read_csv('examples/erp_extract/data/mast.csv', all_varchar := true);
CREATE OR REPLACE TABLE stko AS SELECT * FROM read_csv('examples/erp_extract/data/stko.csv', all_varchar := true);
CREATE OR REPLACE TABLE stpo AS SELECT * FROM read_csv('examples/erp_extract/data/stpo.csv', all_varchar := true, types := {'menge': 'DOUBLE'});
CREATE OR REPLACE TABLE stas AS SELECT * FROM read_csv('examples/erp_extract/data/stas.csv', all_varchar := true);
CREATE OR REPLACE TABLE bomversion AS SELECT * FROM read_csv('examples/erp_extract/data/bomversion.csv', all_varchar := true);
CREATE OR REPLACE TABLE bom AS SELECT * FROM read_csv('examples/erp_extract/data/bom.csv', all_varchar := true, types := {'BOMQty': 'DOUBLE', 'BOMQtySerie': 'DOUBLE'});
```

DuckDB 2.0 PEG for SAP (`sap_to_bom_items` returns `qty`; rename `qty AS quantity` before
passing into `BOM CONVERT ... TO COMPONENTS` or `bom_items`), D365, and `EMBED JACCARD`
(`AS ROWS` is default; pass `AS VECTORS` for `FLOAT[128]`):

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

CREATE OR REPLACE TABLE sap_bom_edges AS
SELECT parent_id, child_id, qty AS quantity
FROM (SIMILARITY ERP SAP BOM FROM (mast, stko, stpo, STAS stas) USAGE '1')
WHERE client = '100';

SELECT count(*) > 0 AS has_d365_hdr
FROM (SIMILARITY ERP D365 BOM HEADER FROM bomversion AS OF '2024-06-01');

SELECT count(*) > 0 AS has_vecs
FROM (SIMILARITY EMBED JACCARD FROM sap_bom_edges AS VECTORS);
```

### 5. Tiers 4–6 at a Glance

| Tier | Example PEG Statement (`-- DuckDB 2.0+`) | Portable Function |
|---|---|---|
| T4 · Classification & Review | `SIMILARITY CLASSIFY items TO CATALOGUE cat USING LATE INTERACTION TOP 3;` | `classify_to_catalogue` |
| T4 · Floor & Queue | `SIMILARITY FLOOR ON name_vectors.vec;` · `SIMILARITY REVIEW QUEUE ON nodes DECISIONS dec;` | `cosine_floor`, `vocabulary_review_queue` |
| T5 · Evaluation | `SIMILARITY EVALUATE RANKING res AGAINST gold AT K (1, 5, 20);` · `SIMILARITY EVALUATE THRESHOLD res AGAINST gold;` | `eval_ranking`, `threshold_at_precision` |
| T5 · LSH & Dedup | `SIMILARITY INDEX MINHASH ON features;` · `SIMILARITY CLUSTER pairs (a, b, SCORE s) THRESHOLD 0.85;` | `minhash_index`, `cluster_matches` |
| T6 · AAS | `AAS TREES FROM 'offers/*' UNITS eclass_units AS NODES;` · `AAS FIND '0173-1#02-BAA120#008' SATISFYING 'at least 7.6 A' IN tree_attributes;` | `aas_to_trees`, `attrs_satisfying` |
| T6 · AAS Write-Back | `AAS COVERAGE RESULT FROM trace;` *(use `USING TRACE` / `FULL TRACE`, never filtered `SIMILARITY GAPS`)* | `aas_coverage_result` |

For the full 93-function lowering map (all clauses for Tiers 1–7), see
[PEG SQL Dialect](../architecture/peg-sql-dialect.md#complete-7-tier-lowering-map-93--93-functions).

## The Five Smart Lowerings

1. **`SIMILARITY GAPS` / `USING GAPS`:** appends `WHERE is_gap AND (value_score IS DISTINCT FROM 1 OR count_available < count_needed)` automatically (`FULL TRACE` disables the filter). **Warning:** never feed filtered `SIMILARITY GAPS` into `AAS COVERAGE RESULT`; `aas_coverage_result` averages `req_score` over its input rows and would omit passing requirements.
2. **`UNITS tbl`:** expands to `(SELECT list(u) FROM tbl u)` (on `AAS FIND`, lowers to `unit_table := 'tbl'` so `attrs_satisfying` parses the requirement once).
3. **`AS NODES` / `AS ATTRIBUTES` / `AS RAW`:** `AS NODES` (default) projects `n.* EXCLUDE (attributes)`; `AS ATTRIBUTES` unnests attributes recursively; `AS RAW` returns the un-unnested `trees` list (drops `filename` on globs). Calling `AAS TREES ... AS NODES` and `AS ATTRIBUTES` separately parses files twice — stage once via `AS RAW` for large AASX folders.
4. **String-literal auto-parse:** wraps string literals in `SIMILARITY SATISFIES` and `AAS FIND` inside `parse_quantity(<literal>[, <lang>[, <units>]])` (except `AAS FIND ... UNITS tbl`, which passes the raw literal and `unit_table := 'tbl'` to `attrs_satisfying`). Literal-only: columns are not auto-parsed, and `LANG`/`UNITS` require a literal operand.
5. **`EMBED JACCARD ... AS VECTORS`:** aggregates MinHash rows into `FLOAT[128]` via `array_agg(minhash_value ORDER BY seed)::FLOAT[128]`. Default when `AS` is omitted is `AS ROWS`.

## `SQL` Audit Mode (Debugging & 1.5.6 Export)

All `SelectAtom` statements in **Tiers 2–7** accept `SQL` immediately after the leading
command keyword (`SIMILARITY COVER SQL ...`, `AAS SQL FIND ...`, `BOM SQL EXPLODE ...`,
`SIMILARITY ERP SQL SAP BOM ...`) to emit the lowered standard SQL without executing.
`SHOW SIMILARITY ...` (`DescribeStatement`) does **not** accept `SQL`.

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SIMILARITY COVER SQL TREES 'REQ'
FROM tree_nodes (ATTRS tree_attributes)
AGAINST tree_nodes (ATTRS tree_attributes)
CANDIDATES ('OFFER-B');
```

The returned `sql` column executes unchanged on DuckDB 1.5.6 and DuckDB 2.0.1.

## Introspection

```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

SHOW SIMILARITY STATUS;
```

## Composing with Other Extensions

Because `similarity` uses `GrammarExtension` with DuckDB's default tokenizer, zero reserved
keywords, and additive rules only, it activates alongside compliant DataZooDE grammar
extensions in one connection regardless of list order:

```text
SET active_grammar_extensions = ['similarity', 'scenario', 'tabular', 'decide'];
```

See [Multi-Extension Composability](../architecture/multi-extension-composability.md) for the
full CTE composition example and sibling repo status.

## DuckDB 1.5.6 Portability

On DuckDB 1.5.6, `similarity` compiles to a no-op and `active_grammar_extensions` does not
exist. Use the portable functions directly (or export queries via `SIMILARITY <VERB> SQL` on
2.0). See [DuckDB 1.5.6 / 2.0 Compatibility](../architecture/duckdb-compatibility.md).

## Practical Notes

- **Use `TEMP TABLE` or `VIEW`, not CTEs, for C++ table-function verbs:** Table-name parameters (such as `IN bom_items`, `FROM tree_nodes`, `UNITS eclass_units`) are looked up in the catalog, not against `WITH` CTEs. Materialize intermediate inputs with `CREATE TEMP TABLE` or `CREATE TEMP VIEW`.
- **DuckDB 2.0 `JOIN ... NEAREST k BY SIMILARITY` self-join pitfall:** A trailing `WHERE a.id <> b.id` runs *after* `NEAREST k`, dropping the self-match and returning only `k - 1` rows. Pre-filter the right side (as in the `mat_sets` example above), and write `NEAREST k BY SIMILARITY (SIMILARITY SCORE ...)` rather than bare `SIMILARITY(a, b)` tuple syntax.
- **`SAP BOM` column name:** `SIMILARITY ERP SAP BOM` returns `qty`; alias it as `qty AS quantity` before feeding the result into `BOM CONVERT ... TO COMPONENTS` or `bom_items`.
- **Quoted identifiers:** Double-quoted table and column names with spaces, punctuation, or dots (`"my bom"`, `"a.b"`, `s1."a.b"`, `memory.s1.tbl.col`) are preserved end to end across grammar rules and catalog validation.
- **Flexible clause order & optional fusion modalities:** `SIMILARITY CLASSIFY`, `COVER ... IN INDEX` (LSH), and `SIMILARITY CLUSTER` accept their optional clauses in any order (duplicate clauses are rejected). Scalar `SIMILARITY FUSE` accepts any non-empty subset of `STRUCTURAL`, `TEXTUAL`, and `TRANSACTIONAL`, substituting `CAST(NULL AS FLOAT[256|384|128])` for omitted modalities.
- **Generic string and vector metrics:** Use stock DuckDB functions (`array_cosine_similarity`, `levenshtein`, `jaro_winkler_similarity`) directly; the dialect covers `anofox_similarity`'s domain functions only.

## Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| `Parser Error: syntax error at or near "SIMILARITY"` | Grammar not activated (off by default) or running on DuckDB 1.5.6 | Run `SET active_grammar_extensions = ['similarity'];` on DuckDB 2.0+, or use standard functions on 1.5.6 |
| `Binder Error: Cannot extract field ... from expression "'50 mm'"` | `.field` bound to trailing literal inside `PrefixExpression` | Parenthesize: `(SIMILARITY SATISFIES '50 mm' FOR 'at least 60 mm').score` |
| Sibling extension syntax stops working after activating `similarity` | Used `SET current_dialect = 'similarity';` (exclusive slot) | Run `RESET current_dialect;` and use `SET active_grammar_extensions = ['similarity', 'scenario'];` |
| German `'2.500 mA'` parsed as `2.5 mA` in `SIMILARITY SATISFIES` | Default language list includes `'en'` | Add `LANG 'de'` after `FOR <req>` |
| `SIMILARITY GAPS` hides passing attributes of a failing item | Smart lowering #1 filters to failing rows by default | Add `FULL TRACE` at the end of the statement |
| Unsure what parameters a statement passed | Wide signature lowered implicitly | Insert `SQL` after the leading command keyword to inspect the emitted query |

## Next Steps

- [Material similarity](02-material-similarity.md) · [Predecessors and cold start](03-predecessors-and-cold-start.md) · [From an ERP extract](12-from-erp-extract.md)
- [Coverage matching](04-coverage-matching.md) · [Quantities and specs](05-quantities-and-specs.md) · [Classification](06-classification-and-review.md)
- [Evaluation and tuning](07-evaluation-and-tuning.md) · [Scale and deduplication](08-scale-and-dedup.md) · [AAS: first match](11-aas-first-match.md)
- [API reference](../API_REFERENCE.md): every function signature and default
- **Deep dive →** [PEG SQL Dialect](../architecture/peg-sql-dialect.md) · [Multi-Extension Composability](../architecture/multi-extension-composability.md) · [DuckDB Compatibility](../architecture/duckdb-compatibility.md)
