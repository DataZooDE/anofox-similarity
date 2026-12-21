<p align="center">
  <img src="docs/assets/logo.svg" alt="Anofox Logo" width="72" height="72">
</p>

<h1 align="center">anofox-similarity</h1>
<p align="center"><strong>Product similarity and asymmetric requirements coverage for DuckDB</strong></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-BSL%201.1-blue.svg" alt="License: BSL 1.1"></a>
  <a href="https://duckdb.org"><img src="https://img.shields.io/badge/DuckDB-2.0.1%20%7C%201.5.6-green.svg" alt="DuckDB 2.0.1 and 1.5.6"></a>
  <a href="https://github.com/DataZooDE/anofox-similarity/actions/workflows/MainDistributionPipeline.yml"><img src="https://github.com/DataZooDE/anofox-similarity/actions/workflows/MainDistributionPipeline.yml/badge.svg" alt="Build"></a>
  <a href="#-claude-code-skills-ai-pair-programming"><img src="https://img.shields.io/badge/Claude%20Code-skills%20plugin-D97757.svg" alt="Claude Code AI skills plugin"></a>
</p>

<p align="center">
  <a href="#installation">Install</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="#capabilities">Capabilities</a> ·
  <a href="#4-duckdb-156-portable-surface">1.5.6 Surface</a> ·
  <a href="docs/guides/README.md">Guides (Track 1)</a> ·
  <a href="docs/architecture/README.md">Architecture (Track 2)</a> ·
  <a href="docs/API_REFERENCE.md">API Ref</a> ·
  <a href="#-claude-code-skills-ai-pair-programming">Claude Skills</a>
</p>

<p align="center">
  <img src="docs/assets/architecture-overview.svg" alt="anofox-similarity architecture: ERP, AAS, specs, and vectors flow through the optional DuckDB 2.0 Similarity SQL dialect or standard SQL functions and macros into five core capability areas" width="880">
</p>

**anofox-similarity** answers two questions on enterprise master data directly inside DuckDB:

- **Which products are alike?** Rank materials by shared BOM components or depth kernels, detect
  predecessors from anti-correlated consumption, and pick cold-start analogs for new items.
- **Which past solution covers this request?** Score offers, designs, or AAS submodels by
  directional coverage with SI unit conversion, bounds (`at most 8 A`), OR variants, and
  value-by-value gap explanations.

Works directly on SAP, Dynamics 365, JSON tender extractions, and IDTA AAS/AASX shells. Bring
your own `FLOAT[n]` vectors for text classification; the extension ships no language models.

```sql
INSTALL anofox_similarity FROM community;
LOAD anofox_similarity;
SET active_grammar_extensions = ['similarity'];   -- DuckDB 2.0+ composable similarity SQL

CREATE OR REPLACE TABLE demo_bom (parent_id VARCHAR, child_id VARCHAR);
INSERT INTO demo_bom VALUES
  ('PUMP-A', 'SEAL-001'), ('PUMP-A', 'BEARING-X'), ('PUMP-A', 'MOTOR-M1'),
  ('PUMP-B', 'SEAL-001'), ('PUMP-B', 'BEARING-X'), ('PUMP-B', 'MOTOR-M1'), ('PUMP-B', 'GASKET-Y');

-- 1. Rank similar materials by BOM overlap (zero reserved keywords)
SIMILARITY SEARCH 'PUMP-A' IN demo_bom USING JACCARD TOP 3;

-- 2. Direction- and unit-aware requirement check (EN/DE)
SELECT (SIMILARITY SATISFIES '7,5 A' FOR 'höchstens 8 A').score;   -- 1.0
SELECT (SIMILARITY QUANTITY '250 psi').lo;                         -- 1723689.32 Pa
```

> **DuckDB 1.5.6?** The PEG syntax above requires DuckDB 2.0+ and is **off by default** until
> you run `SET active_grammar_extensions = ['similarity'];`. It composes alongside `scenario`,
> `tabular`, `decide`, and `duckpgq` in one session. On DuckDB 1.5.6 — or in parameterized apps —
> use the identical portable SQL functions (`find_similar_materials_jaccard`, `tree_from_json`,
> `tree_coverage`, `tree_coverage_trace`). See [§4, DuckDB 1.5.6 Portable Surface](#4-duckdb-156-portable-surface).

> **Built for AI pair-programming.** Six [Claude Code skills](#-claude-code-skills-ai-pair-programming)
> encode every PEG statement, portable function, schema, and gotcha:
> `/plugin install anofox-similarity --marketplace DataZooDE/anofox-similarity`.

---

## Capabilities

| Area | DuckDB 2.0 PEG Syntax | What It Solves |
|---|---|---|
| **Material & BOM Search** | `SIMILARITY SEARCH`, `PREDECESSORS`, `ANALOGS`, `BOM *`, `SCORE` | Jaccard & WL kernel ranking, predecessor inference, cold-start analogs, explosion & where-used |
| **Requirements Coverage** | `SIMILARITY QUANTITY`, `SATISFIES`, `TREES FROM JSON`, `COVER TREES`, `SIMILARITY GAPS` | EN/DE unit & bound parsing (`max. 38 dB(A)`, `höchstens 8 A`), property trees, gap traces |
| **Classification & Review** | `SIMILARITY CLASSIFY`, `FLOOR`, `REVIEW QUEUE \| APPLY \| UNCERTAIN` | BYO-vector catalogue scoring, corpus cosine floor, human-in-the-loop review queues |
| **Evaluation & Scale** | `SIMILARITY EVALUATE`, `FIT`, `INDEX MINHASH`, `CLUSTER` | Ranking & calibration metrics, confidence intervals, weight fitting, LSH, entity clustering |
| **AAS, ERP & Embeddings** | `AAS TREES \| ISSUES \| FIND \| EXPORT`, `SIMILARITY ERP`, `EMBED`, `FUSE`, `SHOW SIMILARITY STATUS` | IDTA AAS v3 read/audit/search/write-back, SAP & D365 ingestion, fused vectors (textual is placeholder) |

Every PEG statement lowers strictly to standard SQL functions and macros (93 total) that run
identically on DuckDB 1.5.6 and 2.0.1. Insert `SQL` after the leading keyword to emit the
portable SQL string without executing it.

---

## Installation

```sql
INSTALL anofox_similarity FROM community;
LOAD anofox_similarity;
SET active_grammar_extensions = ['similarity'];   -- DuckDB 2.0+ only
```

Use `FORCE INSTALL anofox_similarity FROM community;` to upgrade a cached release.

<details>
<summary>Build from source (Git, CMake, Ninja, C++17)</summary>

```bash
git clone --recurse-submodules https://github.com/DataZooDE/anofox-similarity.git
cd anofox-similarity
GEN=ninja make release
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_similarity/anofox_similarity.duckdb_extension'"
```

On DuckDB 1.5.6 source builds, `./build/release/duckdb` has the extension linked in directly.

</details>

---

## Quick Start

Enable the composable DuckDB 2.0 grammar (or `SET current_dialect = 'similarity';` for the
exclusive dialect slot). For DuckDB 1.5.6, skip to [§4, DuckDB 1.5.6 Portable Surface](#4-duckdb-156-portable-surface).

### 1. Material Similarity & BOM Search

<!-- doc-snippets: new session -->
```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

CREATE OR REPLACE TABLE bom_items (parent_id VARCHAR, child_id VARCHAR);
INSERT INTO bom_items VALUES
  ('PUMP-A', 'SEAL-001'), ('PUMP-A', 'BEARING-X'), ('PUMP-A', 'MOTOR-M1'),
  ('PUMP-B', 'SEAL-001'), ('PUMP-B', 'BEARING-X'), ('PUMP-B', 'MOTOR-M1'), ('PUMP-B', 'GASKET-Y'),
  ('PUMP-C', 'FILTER-F1'), ('PUMP-C', 'VALVE-V2');

-- Depth-kernel similarity inline in any SELECT
SELECT round(SIMILARITY SCORE 'PUMP-A' AGAINST 'PUMP-B' USING WL KERNEL (DEPTH 3), 3) AS wl;

-- Rank nearest materials by shared BOM components
SIMILARITY SEARCH 'PUMP-A' IN bom_items USING JACCARD TOP 3;
-- => PUMP-B | 0.75 | 3 | 4
```

Starting from raw SAP (`MAST`/`STKO`/`STPO`/`STAS`) or Dynamics 365 (`BOMVersion`/`BOM`)
exports? Use `SIMILARITY ERP SAP BOM` or `D365` — see [guide 12 — From an ERP extract](docs/guides/12-from-erp-extract.md).

### 2. Requirements Coverage & Gap Trace

<!-- doc-snippets: new session -->
```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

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

-- Smart lowerings replace nested unnest boilerplate
CREATE OR REPLACE TABLE tree_nodes AS
  SIMILARITY TREES FROM JSON docs.doc AS NODES;
CREATE OR REPLACE TABLE tree_attributes AS
  SIMILARITY TREES FROM JSON docs.doc AS ATTRIBUTES;

-- Score both offers (OFFER-A: 1.0, OFFER-B: 0.5)
COVER TREES 'REQ'
FROM tree_nodes (ATTRS tree_attributes)
AGAINST tree_nodes (ATTRS tree_attributes)
CANDIDATES ('OFFER-A', 'OFFER-B');

-- Auto-filter failing gaps without manual WHERE clauses
SELECT req_node_id, attr_name, req_value, prov_value, value_score
FROM (
  SIMILARITY GAPS 'REQ'
  FROM tree_nodes (ATTRS tree_attributes)
  AGAINST tree_nodes (ATTRS tree_attributes)
  CANDIDATES ('OFFER-B')
)
ORDER BY req_node_id, attr_name;
-- => REQ.2 | height travel | at_least 0.06 m | 0.05 m | 0.0
```

German and English names and units normalize automatically (`8 cm` → `0.08 m`, `7,5 A` → `7.5 A`).
Extra items in an offer incur no penalty. See [`docs/assets/coverage-pipeline.svg`](docs/assets/coverage-pipeline.svg)
and [guide 14](docs/guides/14-sql-dialect.md) for all 7 PEG tiers.

### 3. Inline Quantities, SQL Audit & Status

<!-- doc-snippets: new session -->
```sql
-- DuckDB 2.0+
SET active_grammar_extensions = ['similarity'];

-- Parse EN/DE values (including built-in lb and psi) and check directional bounds
SELECT (SIMILARITY QUANTITY '10 lb').dimension,
       round((SIMILARITY QUANTITY '250 psi').lo, 2),
       (SIMILARITY SATISFIES '7,5 A' FOR 'höchstens 8 A').score;

-- Audit the exact DuckDB 1.5.6-portable SQL lowered from any PEG statement
SIMILARITY SEARCH SQL 'PUMP-A' IN bom_items USING JACCARD TOP 3;

-- Inspect optional companions (anofox_forecast, duckpgq, vss), stats freshness & unit count
SHOW SIMILARITY STATUS;
```

### 4. DuckDB 1.5.6 Portable Surface

Every DuckDB 2.0 PEG statement lowers to standard SQL functions and macros that run identically
on **DuckDB 1.5.6 and 2.0.1** (no `SET active_grammar_extensions` needed). Use `SQL` audit mode
on DuckDB 2.0 to print the exact portable call for any statement.

<!-- doc-snippets: new session -->
```sql
CREATE OR REPLACE TABLE p_bom_items (parent_id VARCHAR, child_id VARCHAR);
INSERT INTO p_bom_items VALUES
  ('PUMP-A', 'SEAL-001'), ('PUMP-A', 'BEARING-X'), ('PUMP-A', 'MOTOR-M1'),
  ('PUMP-B', 'SEAL-001'), ('PUMP-B', 'BEARING-X'), ('PUMP-B', 'MOTOR-M1'), ('PUMP-B', 'GASKET-Y');

SELECT material_id, similarity, shared_components, total_components
FROM find_similar_materials_jaccard('PUMP-A', 3, bom_table := 'p_bom_items');

CREATE OR REPLACE TABLE p_docs AS SELECT * FROM (VALUES
  ('{"tree_id": "REQ", "root": {"node_id": "REQ", "kind": "container", "children": [
     {"node_id": "REQ.1", "kind": "item", "label": "headrest", "class_id": "headrest", "attributes": [
        {"attr_id": "h", "name": "height travel", "text": "at least 60 mm"}]}]}}'),
  ('{"tree_id": "OFFER-A", "root": {"node_id": "A", "kind": "container", "children": [
     {"node_id": "A.1", "kind": "item", "label": "headrest", "class_id": "headrest", "attributes": [
        {"attr_id": "h", "name": "Verstellweg", "text": "8 cm"}]}]}}'),
  ('{"tree_id": "OFFER-B", "root": {"node_id": "B", "kind": "container", "children": [
     {"node_id": "B.1", "kind": "item", "label": "headrest", "class_id": "headrest", "attributes": [
        {"attr_id": "h", "name": "height travel", "text": "50 mm"}]}]}}')
) t(doc);
CREATE OR REPLACE TABLE p_nodes AS SELECT unnest(tree_from_json(doc)) AS n FROM p_docs;
CREATE OR REPLACE TABLE p_tree_nodes AS SELECT n.* EXCLUDE (attributes) FROM p_nodes;
CREATE OR REPLACE TABLE p_tree_attributes AS SELECT unnest(n.attributes, recursive := true) FROM p_nodes;

SELECT candidate_id, round(coverage, 3) AS coverage, n_requirements, n_gaps
FROM tree_coverage('REQ', candidates := ['OFFER-A', 'OFFER-B'],
                   nodes_table := 'p_tree_nodes', attrs_table := 'p_tree_attributes',
                   candidate_nodes_table := 'p_tree_nodes', candidate_attrs_table := 'p_tree_attributes');

SELECT req_node_id, attr_name, req_value, prov_value, value_score
FROM tree_coverage_trace('REQ', candidates := ['OFFER-B'],
                         nodes_table := 'p_tree_nodes', attrs_table := 'p_tree_attributes',
                         candidate_nodes_table := 'p_tree_nodes', candidate_attrs_table := 'p_tree_attributes')
WHERE is_gap AND (value_score IS DISTINCT FROM 1 OR count_available < count_needed)
ORDER BY req_node_id, attr_name;
-- => REQ.1 | height travel | at_least 0.06 m | 0.05 m | 0.0
```

| Area | DuckDB 2.0 PEG | Portable SQL Functions (1.5.6 & 2.0.1) |
|---|---|---|
| **Material & BOM** | `SIMILARITY SEARCH`, `PREDECESSORS`, `ANALOGS`, `BOM *` | `find_similar_materials_jaccard`, `find_similar_materials_wl_kernel`, `infer_predecessors`, `cold_start_analogs`, `bom_*` |
| **Coverage & Trees** | `SIMILARITY QUANTITY`, `SATISFIES`, `TREES FROM JSON`, `COVER TREES`, `GAPS` | `parse_quantity`, `value_satisfies`, `tree_from_json`, `tree_coverage`, `tree_coverage_trace`, `find_covering_entities` |
| **Classification** | `SIMILARITY CLASSIFY`, `FLOOR`, `REVIEW *` | `classify_to_catalogue`, `cosine_floor`, `vocabulary_review_queue`, `apply_vocabulary_review`, `uncertain_decisions` |
| **Eval & Scale** | `SIMILARITY EVALUATE`, `FIT`, `INDEX MINHASH`, `CLUSTER` | `eval_ranking`, `eval_calibration`, `threshold_at_precision`, `bootstrap_ci`, `fit_coverage_weights`, `find_covering_entities_lsh`, `cluster_matches` |
| **AAS, ERP & Embed** | `AAS *`, `SIMILARITY ERP`, `EMBED`, `FUSE` | `aas_to_trees`, `aas_issues`, `aas_quality`, `attrs_satisfying`, `aas_export`, `aas_coverage_result`, `sap_to_*`, `dynamics365_to_*`, `compute_*_embeddings` |

On DuckDB 1.5.6, named arguments of **scalar** functions bind by position; table functions bind
by name on all versions. All functions work on read-only databases except
`compute_fused_embeddings` and `compute_transactional_embeddings`
([conventions](docs/api/00-conventions.md#read-only-databases)).

---

## Documentation (Two Tracks)

Start at the **[documentation hub (`docs/README.md`)](docs/README.md)**, organized into two
mutually interlinked tracks:

| Track | Document | Focus |
|---|---|---|
| **Track 1 · Onboarding & Usage** | [Guides Hub (01–14)](docs/guides/README.md) | Task-based SQL walkthroughs: materials, predecessors, coverage, tenders, quantities, classification, evaluation, LSH, nightly jobs, AAS, ERP |
| **Track 1 · Onboarding & Usage** | [14 SQL Dialect (DuckDB 2.0+)](docs/guides/14-sql-dialect.md) | Composable `similarity` syntax, before/after SQL across all 7 tiers, smart lowerings, `SQL` audit mode |
| **Track 1 · Reference** | [API Reference](docs/API_REFERENCE.md) · [Examples](examples/README.md) · [Tutorials](docs/guides/tutorials/) | All 93 functions, runnable scripts, AdventureWorks & SAP walkthroughs, [Upgrading](docs/UPGRADING.md) |
| **Track 2 · Algorithms & Architecture** | [Architecture Hub](docs/architecture/README.md) | System overview, source map, invariants, and glossary |
| **Track 2 · Algorithms & Architecture** | [PEG SQL Dialect](docs/architecture/peg-sql-dialect.md) | Dual registration, precedence, 5 smart lowerings, 93-function lowering map |
| **Track 2 · Algorithms & Architecture** | [Multi-Extension Composability](docs/architecture/multi-extension-composability.md) | DataZooDE `GrammarExtension` standard (`similarity`, `scenario`, `tabular`, `decide`), 6 invariants, audit |
| **Track 2 · Algorithms & Architecture** | [DuckDB 1.5.6 / 2.0 Compat](docs/architecture/duckdb-compatibility.md) | CMake header probe, macOS exception safety, CI gating, `DOC_SNIPPETS_FORCE_NO_PEG=1` |
| **Track 2 · Algorithms & Architecture** | [Concepts Hub (9 pages)](docs/concepts/README.md) | Coverage semantics, quantities/bounds, similarity measures, predecessors, ERP models, embeddings, calibration, LSH, AAS mapping |

---

## Multi-Language Support (Python)

Pin the client version to the extension build (`pip install duckdb==2.0.1` or `1.5.6`); R, Java,
and Node.js DuckDB clients work the same way:

```python
import duckdb

con = duckdb.connect("materials.duckdb")
con.execute("LOAD anofox_similarity;")
con.execute("SET active_grammar_extensions = ['similarity'];")

df = con.execute("""
    SIMILARITY SEARCH 'PUMP-A' IN bom_items USING JACCARD TOP 5
""").df()

# DuckDB 1.5.6 portable equivalent (omit SET active_grammar_extensions):
df_156 = con.execute("""
    SELECT * FROM find_similar_materials_jaccard('PUMP-A', 5, bom_table := 'bom_items')
""").df()
```

---

## 🤖 Claude Code Skills (AI pair-programming)

Install the bundled [Claude Code](https://claude.com/claude-code) plugin (`plugins/anofox-similarity/`)
for six tested skills covering every function and gotcha:

```text
/plugin install anofox-similarity --marketplace DataZooDE/anofox-similarity
```

On Claude Code before 2.1.275: `/plugin marketplace add DataZooDE/anofox-similarity` then
`/plugin install anofox-similarity@anofox-similarity`. Skills: `material-search`, `coverage`,
`classification-review`, `evaluation-scale`, `erp-embeddings`, `aas`.

---

## Development

```bash
DATAZOO_DISABLE_TELEMETRY=1 make test
make check-docs                                                  # validates API ref, README, guides, concepts, skills
DOC_SNIPPETS_FORCE_NO_PEG=1 python3 scripts/check_doc_snippets.py # simulates DuckDB 1.5.6 doc gate
```

Run tests under `test/sql/` ([overview](test/README.md)) and examples with
`scripts/run_examples.sh`. After editing function metadata, regenerate the API reference with
`python3 scripts/generate_api_reference.py`.

---

## Telemetry, License & Feedback

- **Telemetry:** Anonymous load + function-name events (no SQL or data). Disable with
  `DATAZOO_DISABLE_TELEMETRY=1` or `SET anofox_telemetry_enabled = false;`
  ([TELEMETRY.md](TELEMETRY.md)). Daily interactive banner: `SET datazoo_banner = false;` or
  `DATAZOO_NO_BANNER=1`.
- **License:** [BSL 1.1](LICENSE) — free for internal production, development, and research;
  no hosted/embedded third-party offering; converts to MPL 2.0 four years after release
  (Change Date: five years after first publication, earlier applies).
- **Support & Issues:** [GitHub Issues](https://github.com/DataZooDE/anofox-similarity/issues).
  Include your data shape for matching questions.
- **Citation:** Joachim Rosskopf and DataZoo GmbH (2026), *Anofox Similarity: Product Similarity
  and Requirements Coverage for DuckDB*, `https://github.com/DataZooDE/anofox-similarity`.
