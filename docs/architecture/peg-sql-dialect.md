# PEG SQL Dialect (`similarity`)

> **Track 2 — Architecture** · [Docs Hub](../README.md) · [Architecture Hub](README.md) · [Multi-Extension Composability](multi-extension-composability.md) · [API Reference](../API_REFERENCE.md) · **See in practice →** [14 SQL Dialect](../guides/14-sql-dialect.md) · [02 Material](../guides/02-material-similarity.md) · [03 Lifecycle](../guides/03-predecessors-and-cold-start.md) · [04 Coverage](../guides/04-coverage-matching.md) · [05 Quantities](../guides/05-quantities-and-specs.md) · [06 Classification](../guides/06-classification-and-review.md) · [07 Eval](../guides/07-evaluation-and-tuning.md) · [08 Scale](../guides/08-scale-and-dedup.md) · [11 AAS](../guides/11-aas-first-match.md) · [12 ERP](../guides/12-from-erp-extract.md)

## Problem First

In standard SQL, `anofox-similarity`'s 93 functions expose complete capability, but three
ergonomic patterns create boilerplate and footguns:

1. **Nested unnesting:** loading JSON trees or AAS files requires `unnest(...)`,
   `EXCLUDE (attributes)`, and a second `unnest(n.attributes, recursive := true)`.
2. **The `is_gap` footgun:** `tree_coverage_trace` sets `is_gap = true` on *every* attribute row
   of a failing requirement, not just the failing attribute.
3. **Wide signatures and positional traps:** `tree_coverage` accepts 28 parameters; scalar
   functions on DuckDB 1.5.6 bind named arguments by position; unit overrides require
   `(SELECT list(u) FROM eclass_units u)`.

The `similarity` syntax extension fixes these at the DuckDB 2.0 parser layer by lowering
domain-structured SQL strictly onto the existing 93 functions — with zero runtime overhead and
zero new catalog state.

## Registration Architecture

```mermaid
flowchart TB
    SRC["BuildSimilarityGrammarChanges()\n(default tokenizer, zero ReservedKeyword,\nSimilarity* rules, AddRule + PrependChoice only)"]
    SRC --> GE["GrammarExtension('similarity')\nSET active_grammar_extensions = ['similarity']"]
    SRC --> DE["DialectExtension('similarity')\nSET current_dialect = 'similarity' (compat alias)"]

    GE --> T["AST Transformers (similarity_grammar.cpp)"]
    DE --> T
    T --> AUDIT{"SQL audit flag?"}
    AUDIT -- "Yes" --> STR["SELECT '<lowered_sql>' AS sql"]
    AUDIT -- "No" --> FN["Standard DuckDB AST\n(93 existing functions)"]
```

- **Single source of truth:** `vector<GrammarChange> BuildSimilarityGrammarChanges()` builds
  the entire grammar once. Both `GrammarExtension("similarity", ...)` (primary) and
  `DialectExtension("similarity")` (subordinate legacy single-slot alias) consume the same
  vector so the two entry points cannot drift.
- **Load order & read-only databases:** `anofox::RegisterSimilarityPegGrammar(loader)` runs in
  `LoadInternal` *before* `if (!read_only)`. Grammar registration modifies parser metadata in
  the `DatabaseInstance`, not catalog tables, so the syntax works on read-only `.duckdb` files.
- **Idempotent double-load:** Registration catches `const std::exception &ex` (never a
  concrete DuckDB exception subclass; see [macOS `type_info` safety](duckdb-compatibility.md#macos-type_info-exception-catching))
  and ignores `ErrorData(ex).Type() == ExceptionType::INVALID_INPUT` errors containing `"already"`.
- **Inactive by default:** Loading `anofox_similarity` never alters SQL parsing until the user
  explicitly activates `similarity`.
- **Compile-time guard:** When `ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR == 0` (DuckDB 1.5.6),
  `RegisterSimilarityPegGrammar` compiles to a no-op.

## Hybrid Prefixing & Contextual Keywords

| Surface | Rule | Example | Rationale |
|---|---|---|---|
| Statements (`SelectAtom`) | `SIMILARITY <VERB>` primary; optional `'SIMILARITY'?` on `BOM`, `AAS`, `COVER` | `COVER TREES 'RFQ' ...`, `BOM EXPLODE 'P1'`, `AAS FIND ...` | Keeps everyday manufacturing, AAS, and coverage queries concise. Following verb token disambiguates from tables named `bom`, `aas`, or `cover`. |
| Inline expressions (`SingleExpression`) | Strictly `SIMILARITY`-prefixed | `SIMILARITY SCORE q AGAINST c USING JACCARD` | Prevents collisions with bare column/table/function names inside `SELECT`, `WHERE`, and `JOIN` expressions. |
| Introspection (`DescribeStatement`) | `SHOW SIMILARITY ...` | `SHOW SIMILARITY UNITS`, `SHOW SIMILARITY STATUS` | Matches `SHOW TABULAR` and `SHOW SCENARIOS`. |

No keyword is added to DuckDB's `ReservedKeyword` table. Words such as `similarity`, `cover`,
`gaps`, `bom`, `aas`, `cluster`, `quantity`, `score`, `search`, `analogs`, `predecessors`,
`evaluate`, `classify`, `review`, `index`, `embed`, `erp`, `units`, `trees`, `anchors`,
`multiset`, `satisfies`, `compat`, `normalize`, `minhash`, `bands`, `floor`, and `fit` remain
valid unquoted table, column, and CTE names.

## Precedence & Ambiguity Control

1. **`PrefixExpression` inside `SingleExpression` (parenthesize `.field`):** Operands use
   `PrefixExpression` (allowing unary `-`/`+` without grabbing trailing binary operators) rather
   than greedy `Expression` so trailing operators (`>= 0.5`, `AND`,
   `OR`, `AS alias`) bind outside the similarity expression. Trade-off: postfix `.field`
   extraction on struct-returning expressions (`SIMILARITY SATISFIES`, `SIMILARITY QUANTITY`)
   binds to the trailing literal unless parenthesized: write
   `(SIMILARITY SATISFIES '50 mm' FOR 'at least 60 mm').score`, never unparenthesized
   `... 'at least 60 mm'.score`.
2. **Least-specific-first `PrependChoice`:** Rules are prepended into `SelectAtom`,
   `SingleExpression`, and `DescribeStatement` from shortest prefix to longest so specialized
   variants (`TABLE`, parens lists, `... SQL`, `USING GAPS`, `FULL TRACE`, `AS NODES`,
   `AS ATTRIBUTES`) match before shorter fallbacks.
3. **Never override `JoinClause`:** DuckDB 2.0 ships native
   `FROM a JOIN b [APPROX|EXACT] NEAREST [k] BY [DISTANCE|SIMILARITY] <expr>`. Leaving
   `JoinClause` untouched lets `SIMILARITY SCORE ...` compose directly inside `NEAREST BY`
   with zero parser conflict.
4. **AST builders & `ParseStandardSelect`:** Most statements build `SelectStatement` /
   `FunctionExpression` AST nodes directly (`MakeTableFunctionSelect`, `NamedArg`,
   `QuoteIdent`, `QuoteLiteral`). `ParseStandardSelect` is used for SQL-string projections and
   helpers: `AS NODES` / `AS ATTRIBUTES` / `AS RAW`, `USING GAPS` (`WHERE` filter),
   `AAS ISSUES/QUALITY/HIERARCHY`, `EMBED JACCARD AS VECTORS`, `SHOW SIMILARITY STATUS`,
   `WrapUnitsSubqueryExpr`, and `WrapAsSqlAudit`.
5. **No `ReplaceRule`:** Core DuckDB grammar rules are extended solely with `AddRule` and
   `PrependChoice`. See [Multi-Extension Composability](multi-extension-composability.md).

## The Five Smart Lowerings

| # | Dialect Form | Emitted Standard SQL | Caveats & Controls |
|---|---|---|---|
| 1 | `SIMILARITY GAPS ...` / `COVER ... USING GAPS` | `tree_coverage_trace(...) WHERE is_gap AND (value_score IS DISTINCT FROM 1 OR count_available < count_needed)` | Pass `FULL TRACE` to return all rows. **Warning:** never feed filtered `SIMILARITY GAPS` into `AAS COVERAGE RESULT` — `aas_coverage_result` averages `req_score` over its input rows and would silently omit passing requirements. Use `USING TRACE` or `FULL TRACE`. |
| 2 | `UNITS tbl` | `(SELECT list(u) FROM tbl u)` (or `unit_table := 'tbl'` on `AAS FIND`) | Eliminates repeated scalar subquery boilerplate around unit override tables. |
| 3 | `AS NODES` / `AS ATTRIBUTES` / `AS RAW` on `TREES FROM JSON` and `AAS TREES` | `AS NODES` (default when `AS` omitted): `n.* EXCLUDE (attributes)`. `AS ATTRIBUTES`: `unnest(n.attributes, recursive := true)`. `AS RAW`: un-unnested `trees` list (drops `filename` on globs). | Calling `AAS TREES ... AS NODES` and `AS ATTRIBUTES` separately parses files twice. Stage once via `AS RAW` for large AASX directories. |
| 4 | String literal in `SIMILARITY SATISFIES` and `AAS FIND` | Wraps literal operand in `parse_quantity(<literal>[, <lang>[, <units>]])` (`AAS FIND ... UNITS tbl` passes the raw literal plus `unit_table := 'tbl'` and optional `lang := ...` for `attrs_satisfying` to parse once in a CTE) | AST literal-only: `VARCHAR` columns are **not** auto-parsed (call `parse_quantity(col)`). Pass `LANG 'de'` (and/or `UNITS tbl`) on German decimal-comma/thousands-dot specs so `'2.500 mA'` is not parsed as `2.5 mA`. Passing `LANG`/`UNITS` with a non-literal operand raises `ParserException`. |
| 5 | `SIMILARITY EMBED JACCARD FROM bom AS VECTORS` | `array_agg(minhash_value ORDER BY seed)::FLOAT[128]` grouped per material | Default when `AS` is omitted is `AS ROWS` (128 seed rows/material). Pass `AS VECTORS` explicitly for `FLOAT[128]`. |

Also note: `COVER TREES ... CATALOGUE <tbl>` auto-sets `default_bounds := 'catalogue'` on
`tree_coverage` / `tree_coverage_trace`.

## `SQL` Audit Mode

All `SelectAtom` statements in **Tiers 2–7** accept an optional `SQL` keyword immediately
after the leading command keyword (e.g. `SIMILARITY COVER SQL TREES ...`, `AAS SQL FIND ...`,
`BOM SQL EXPLODE ...`, `SIMILARITY ERP SQL SAP BOM ...`). `SHOW SIMILARITY ...`
(`DescribeStatement`) does **not** accept `SQL`.

Instead of executing, `WrapAsSqlAudit` emits a single-row query:

```sql
SELECT '<lowered_sql>' AS sql
```

The returned SQL runs unchanged on DuckDB 1.5.6 and DuckDB 2.0.1.

## Complete 7-Tier Lowering Map (93 / 93 Functions)

Every function in [`API_REFERENCE.md`](../API_REFERENCE.md) maps to one of seven tiers
(32 + 17 + 9 + 5 + 8 + 4 + 18 = **93**).

### Tier 1 — Inline Expressions (`SingleExpression`, 32)

| Dialect Expression | Underlying Function |
|---|---|
| `SIMILARITY SCORE q AGAINST c USING JACCARD` | `jaccard_similarity(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING CONTAINMENT` | `containment(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING TVERSKY [(ALPHA a, BETA b)]` | `tversky_similarity(q, c[, a, b])` |
| `SIMILARITY SCORE q AGAINST c USING WEIGHTED JACCARD` | `weighted_jaccard(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING WEIGHTED CONTAINMENT` | `weighted_containment(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING WEIGHTED TVERSKY [(ALPHA a, BETA b)]` | `weighted_tversky(q, c[, a, b])` |
| `SIMILARITY SCORE q AGAINST c USING WL KERNEL [(DEPTH d [, IN bom])]` | `wl_kernel_similarity(q, c, d, bom)` (`d` = `iterations`, capped at 5) |
| `SIMILARITY SCORE q AGAINST c USING MAXSIM` | `maxsim(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING BHATTACHARYYA` | `bhattacharyya(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING CALIBRATED COSINE (FLOOR f)` | `calibrated_cosine(q, c, f)` |
| `SIMILARITY SCORE q AGAINST c USING MINHASH` | `minhash_similarity(q, c)` |
| `SIMILARITY SCORE q AGAINST c USING COVERAGE KERNEL [WITH (...)]` | `coverage_kernel(q, c, struct_pack(...))` |
| `SIMILARITY QUANTITY text [LANG l] [UNITS u]` | `parse_quantity(...)` |
| `SIMILARITY NORMALIZE val UNIT unit [UNITS u]` | `normalize_quantity(...)` |
| `SIMILARITY SATISFIES prov FOR req [LANG l] [UNITS u] [WITH (...)]` | `value_satisfies(...)` |
| `SIMILARITY COMPAT prov FOR req IN dim [USING rules]` | `compat_score(...)` |
| `SIMILARITY MINHASH map (HASHES n [, SEED s])` | `weighted_minhash(...)` |
| `SIMILARITY LSH BANDS sig (BANDS b)` | `lsh_bands(...)` |
| `SIMILARITY TREE MULTISET nodes` | `tree_multiset(...)` |
| `SIMILARITY TREE FROM JSON json [ID id] [LANG l] [UNITS u]` | `tree_from_json(...)` |
| `SIMILARITY COMPONENTS pairs` | `connected_components(...)` |
| `SIMILARITY FUSE (STRUCTURAL s, TEXTUAL t, TRANSACTIONAL x) WEIGHTS (<ws, wt, wx> \| STRUCTURAL ws, ...)` | `fuse_embeddings(...)` (any non-empty modality subset accepted; omitted modalities become `CAST(NULL AS FLOAT[256\|384\|128])`; named weights default omitted modalities to `0.0`) |
| `SIMILARITY EMBED text [USING provider [CONFIG cfg]]` | `embed_text(...)` / `embedding_backend(...)` |
| `SIMILARITY SEMANTIC KEY id [KEEP VERSION]` | `semantic_key(...)` |
| `SIMILARITY AAS B64URL id` | `aas_id_b64url(...)` |
| `SIMILARITY AAS PARSE blob [ID id] [UNITS u]` | `aas_to_trees(...)` |
| `SIMILARITY AAS ISSUES OF blob [ID id] [UNITS u]` | `aas_issues(...)` |
| `SIMILARITY AAS QUALITY OF blob [UNITS u]` | `aas_quality(...)` |
| `SIMILARITY AAS HIERARCHY OF blob` | `aas_class_hierarchy(...)` |
| `SIMILARITY AAS FROM TREES nodes [CATALOGUE cat]` | `trees_to_aas(...)` |
| `SIMILARITY AAS FROM COVERAGE (qid, cid, cov, rows) [PREFIX p]` | `coverage_result_to_aas(...)` |

### Tier 2 — Material Search, Lifecycle & BOM (`SelectAtom`, 17)

| Dialect Statement (`[SQL]` after leading keyword) | Underlying Function |
|---|---|
| `SIMILARITY SEARCH [SQL] <id \| FROM tbl> [IN bom] [USING JACCARD \| CONTAINMENT \| WL KERNEL [(DEPTH d)]] [TOP k] [WITH (...)]` | `find_similar_materials_jaccard` (default when `USING` omitted) / `find_similar_materials_wl_kernel` |
| `SIMILARITY PREDECESSORS [SQL] <OF id \| [OF] FROM tbl> [IN bom] [MOVEMENTS mov] [WITH (...)]` | `infer_predecessors(...)` |
| `SIMILARITY ANALOGS [SQL] <OF id \| [OF] FROM tbl> [IN bom] [MOVEMENTS mov] [TOP k] [WITH (...)]` | `cold_start_analogs(...)` |
| `[SIMILARITY] BOM [SQL] EXPLODE id [DEPTH n] [FROM hdr, comp]` | `bom_explosion_1level` (`DEPTH 1`) / `bom_explosion_multilevel` (omitted `DEPTH` defaults to `10`, or `DEPTH n`) |
| `[SIMILARITY] BOM [SQL] WHERE USED child [FROM hdr, comp]` | `bom_where_used(...)` |
| `[SIMILARITY] BOM [SQL] COMMON m1 AND m2 [FROM hdr, comp]` | `bom_common_components(...)` |
| `[SIMILARITY] BOM [SQL] NEIGHBORHOOD root [DEPTH n] [IN bom]` | `bom_dfs_neighborhood(...)` |
| `[SIMILARITY] BOM [SQL] FINGERPRINT root [DEPTH n] [IN bom]` | `wl_fingerprint(...)` (defaults `bom` to `'bom_items'`) |
| `[SIMILARITY] BOM [SQL] COMPONENTS [FROM bom] [FOR (a, ...)]` | `aggregate_material_components(...)` |
| `[SIMILARITY] BOM [SQL] GRAPH [SOURCE src]` | `create_bom_property_graph(...)` |
| `[SIMILARITY] BOM [SQL] CONVERT hdr, comp TO ITEMS` | `bom_to_items(...)` |
| `[SIMILARITY] BOM [SQL] CONVERT items TO MATERIALS \| HEADER [SOURCE src]` | `items_to_materials` / `items_to_bom_header` |
| `[SIMILARITY] BOM [SQL] CONVERT items TO COMPONENTS` | `items_to_bom_component(...)` (rejects `SOURCE`) |
| `SIMILARITY MOVEMENTS [SQL] FROM mov [WINDOW n DAYS] [MIN QUANTITY q]` | `filter_recent_movements(...)` |

### Tier 3 — Coverage & Property Trees (`SelectAtom`, 9)

| Dialect Statement | Underlying Function |
|---|---|
| `[SIMILARITY] COVER [SQL] ENTITY id IN tbl [(ent, feat [, WEIGHT w \| UNWEIGHTED])] [USING CONTAINMENT \| JACCARD \| TVERSKY [(ALPHA a, BETA b)]] [TOP k] [WITH (...)]` | `find_covering_entities(...)` |
| `[SIMILARITY] COVER [SQL] FEATURES map_expr IN tbl [(...)] [USING ...] [TOP k] [WITH (...)]` | `find_covering_entities_for(...)` |
| `[SIMILARITY] COVER [SQL] FROM q_tbl IN INDEX idx_tbl [(BANDS b_tbl)] [USING LSH CONTAINMENT \| LSH JACCARD [(THRESHOLD t)]] [TOP k]` | `find_covering_entities_lsh(...)` (optional clauses accepted in any order; duplicates rejected) |
| `[SIMILARITY] COVER [SQL] TREES <id \| (id1, ...)> [FROM qn [(ATTRS qa \| NO ATTRS)]] [AGAINST cn [(ATTRS ca \| NO ATTRS, INDEX idx)]] [CANDIDATES (...) \| INDEX ms] [OVERRIDES o] [LABELS l [SOFT \| HARD]] [CATALOGUE t] [RULES r] [HIERARCHY h [(CREDIT c)]] [USING RECALL \| KERNEL \| TRACE \| GAPS] [TOP k] [FULL TRACE] [WITH (...)]` | `coverage_recall` / `tree_coverage` / `tree_coverage_trace` / filtered gap trace (`FULL TRACE` disallowed on `RECALL`/`KERNEL`; `ATTRS`/`CATALOGUE`/`RULES`/`HIERARCHY`/`LABELS SOFT\|HARD` disallowed on `RECALL`) |
| `SIMILARITY GAPS [SQL] <id \| (id1, ...)> [same clauses, no USING] [FULL TRACE]` | Filtered `tree_coverage_trace(...)` (or unfiltered with `FULL TRACE`) |
| `SIMILARITY TREES [SQL] FROM JSON <'glob' \| tbl.col> [ID id] [LANG l] [UNITS u] [AS NODES \| AS ATTRIBUTES \| AS RAW]` | `tree_from_json(...)` (reads `'glob'` via `read_text`; default `AS NODES`) |
| `SIMILARITY TREES [SQL] VALIDATE \| ANCHORS \| MULTISET nodes [(ATTRS attrs)] [FOR (...)] [WITH (...)]` | `validate_trees` / `tree_anchors` / `tree_class_multiset` |

### Tier 4 — Classification & Review (`SelectAtom`, 5)

| Dialect Statement | Underlying Function |
|---|---|
| `SIMILARITY CLASSIFY [SQL] items TO CATALOGUE cat [USING CENTROID \| LATE INTERACTION] [TOP k] [WITH (...)]` | `classify_to_catalogue(...)` (optional clauses accepted in any order; duplicates rejected) |
| `SIMILARITY FLOOR [SQL] ON tbl.vec_col [WITH (...)]` | `cosine_floor(...)` |
| `SIMILARITY REVIEW [SQL] QUEUE ON trees DECISIONS dec [OVERRIDES ovr] [WITH (...)]` | `vocabulary_review_queue(...)` |
| `SIMILARITY REVIEW [SQL] APPLY review [TO ovr \| FRESH]` | `apply_vocabulary_review(...)` |
| `SIMILARITY REVIEW [SQL] UNCERTAIN dec [THRESHOLD t \| SHARE s] [TEXTS txt] [CATALOGUE cat] [TOP k] [WITH (...)]` | `uncertain_decisions(...)` |

### Tier 5 — Evaluation, Weight Fitting, LSH & Clustering (`SelectAtom`, 8)

| Dialect Statement | Underlying Function |
|---|---|
| `SIMILARITY EVALUATE [SQL] RANKING res AGAINST gold [AT K (1, 5, ...)] [WITH (...)]` | `eval_ranking(...)` |
| `SIMILARITY EVALUATE [SQL] CALIBRATION res AGAINST gold [WITH (...)]` | `eval_calibration(...)` |
| `SIMILARITY EVALUATE [SQL] THRESHOLD res AGAINST gold [PRECISION p] [GOOD g] [WITH (...)]` | `threshold_at_precision(...)` (default `PRECISION 0.95`) |
| `SIMILARITY EVALUATE [SQL] BOOTSTRAP tbl BY cluster_col [METRICS (...)] [WITH (...)]` | `bootstrap_ci(...)` |
| `SIMILARITY FIT [SQL] COVERAGE WEIGHTS ON matches [FROM ...] [AGAINST ...] [OVERRIDES o] [LABELS l [SOFT \| HARD]] [CATALOGUE t] [RULES r] [HIERARCHY h [(CREDIT c)]] [WITH (...)]` | `fit_coverage_weights(...)` (rejects `TOP`, `CANDIDATES`, `INDEX`, `USING`, `FULL TRACE`) |
| `SIMILARITY INDEX [SQL] MINHASH ON tbl [(ent, feat [, WEIGHT w \| UNWEIGHTED])] [WITH (...)]` | `minhash_index(...)` |
| `SIMILARITY INDEX [SQL] BANDS ON idx_tbl` | `minhash_bands(...)` |
| `SIMILARITY CLUSTER [SQL] pairs [(l, r [, SCORE s])] [THRESHOLD t] [WITH (...)]` | `cluster_matches(...)` (optional clauses accepted in any order; duplicates rejected) |

### Tier 6 — AAS Pipelines & Capability Search (`SelectAtom`, 4 table functions + file pipelines)

| Dialect Statement | Underlying Function |
|---|---|
| `[SIMILARITY] AAS [SQL] TREES FROM <'glob' \| TABLE tbl.col> [ID id] [UNITS u] [AS NODES \| AS ATTRIBUTES \| AS RAW]` | `read_blob(...)` + `aas_to_trees(...)` (default `AS NODES`) |
| `[SIMILARITY] AAS [SQL] ISSUES \| QUALITY FROM <'glob' \| TABLE tbl.col> [ID id] [UNITS u]` | `aas_issues(...)` / `aas_quality(...)` (with `filename` on globs only) |
| `[SIMILARITY] AAS [SQL] HIERARCHY FROM <'glob' \| TABLE tbl.col>` | `aas_class_hierarchy(...)` |
| `[SIMILARITY] AAS [SQL] FIND attr_key SATISFYING req_expr [LANG l] [UNITS u] [IN attrs] [WITH (...)]` | `attrs_satisfying(...)` (`LANG`/`UNITS` require string-literal `req_expr`) |
| `[SIMILARITY] AAS [SQL] EXPORT [nodes [(ATTRS attrs)]] [CATALOGUE cat] [FOR (...)] [WITH (...)]` | `aas_export(...)` |
| `[SIMILARITY] AAS [SQL] COVERAGE RESULT FROM trace [PREFIX uri]` | `aas_coverage_result(...)` (pass `USING TRACE` / `FULL TRACE`, not `GAPS`) |
| `[SIMILARITY] AAS [SQL] SUGGEST SEMANTIC ID FOR items FROM dict [USING LATE INTERACTION \| CENTROID] [WITH (...)]` | `suggest_semantic_id(...)` |

### Tier 7 — ERP, Embeddings & Introspection (`SelectAtom` + `DescribeStatement`, 18)

| Dialect Statement | Underlying Function |
|---|---|
| `SIMILARITY ERP [SQL] SAP BOM FROM (mast, stko, stpo [, STAS stas]) [AS OF date] [USAGE u] [ALTERNATIVE a] [WITH (...)]` | `sap_to_bom_items(...)` (returns `qty`, rename `qty AS quantity` for `BOM CONVERT TO COMPONENTS`) |
| `SIMILARITY ERP [SQL] SAP MATERIALS FROM mara [DESC makt [LANG l]] [WITH (...)]` | `sap_to_materials` / `sap_to_materials_with_desc` |
| `SIMILARITY ERP [SQL] SAP DESCRIPTIONS FROM makt [LANG l]` | `extract_material_descriptions(...)` |
| `SIMILARITY ERP [SQL] D365 MATERIALS FROM invent [WITH (...)]` | `dynamics365_to_materials(...)` |
| `SIMILARITY ERP [SQL] D365 BOM HEADER FROM ver [TABLE\|BOMTABLE bom_tbl] [AS OF date] [WITH (...)]` | `dynamics365_to_bom_header(...)` |
| `SIMILARITY ERP [SQL] D365 BOM COMPONENTS FROM lines VERSION ver [AS OF date] [WITH (...)]` | `dynamics365_to_bom_component(...)` |
| `SIMILARITY EMBED [SQL] JACCARD FROM bom [AS ROWS \| AS VECTORS]` | `compute_jaccard_embeddings(...)` (default `AS ROWS`) |
| `SIMILARITY EMBED [SQL] TRANSACTIONAL FROM mov [WITH (...)]` | `compute_transactional_embeddings(...)` |
| `SIMILARITY EMBED [SQL] TEXTUAL FROM makt [LANG l] [USING prov] [WITH (...)]` | `compute_textual_embeddings(...)` |
| `SIMILARITY EMBED [SQL] FUSED [WEIGHTS (STRUCTURAL s, TEXTUAL t, TRANSACTIONAL x)]` | `compute_fused_embeddings(...)` (explicit `WEIGHTS` sets omitted modalities to `0.0`; rejects duplicates) |
| `SIMILARITY EMBED [SQL] TS FEATURES FROM mov [WITH (...)]` | `extract_ts_features(...)` |
| `SIMILARITY EMBED [SQL] STATISTICS FROM mov [DOMAIN ONLY] [WITH (...)]` | `recompute_embedding_statistics` / `compute_domain_specific_statistics` |
| `SHOW SIMILARITY UNITS` | `quantity_units()` (no `SQL` audit flag) |
| `SHOW SIMILARITY STATISTICS` | `check_statistics_freshness()` (no `SQL` audit flag) |
| `SHOW SIMILARITY STATUS` | Combined status view (`check_anofox_forecast_available`, `check_duckpgq_available`, `vss`, freshness, unit count; no `SQL` audit flag) |

## Trade-offs & Explicit Non-Goals

- **No silent auto-activation:** Users must run `SET active_grammar_extensions = ['similarity']`
  (or `current_dialect`). This adds one statement per session in exchange for zero risk of
  altering existing SQL queries.
- **No DuckDB 1.5.6 parser patching:** DuckDB 1.5.6 lacks `GrammarExtension`. Attempting a
  regex/token pre-parser would break composability and diverge on edge cases. The `SQL` audit
  flag lets users author on 2.0 and copy portable SQL to 1.5.6.
- **No new optimizer rules:** Lowering happens purely in the parser transformer, so `EXPLAIN`
  shows the exact underlying function plan.
- **No wrappers for stock DuckDB metrics:** For generic string and vector metrics, use DuckDB's built-in `array_cosine_similarity`, `levenshtein`, and `jaro_winkler_similarity` directly.
