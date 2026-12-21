# anofox-similarity Documentation

Product similarity and asymmetric requirements coverage for DuckDB — 93 standard SQL functions
(DuckDB 1.5.6 and 2.0.1) plus an opt-in composable PEG syntax extension (`similarity`) on
DuckDB 2.0+.

Documentation is split into **two interlinked tracks**:

- **Track 1 — Onboarding & Usage** ([`guides/`](guides/README.md)): task-based walkthroughs,
  runnable SQL, before/after examples, and API reference. Start here to solve a problem.
- **Track 2 — Algorithms, Architecture & Details** ([`concepts/`](concepts/README.md) and
  [`architecture/`](architecture/README.md)): mathematical definitions, invariants, trade-offs,
  parser lowering rules, and DuckDB compatibility. Start here when tuning parameters, debugging
  surprises, or extending the code.

```mermaid
flowchart LR
    subgraph T1["Track 1 — Onboarding & Usage"]
        direction TB
        G0["Guides Hub (01–14)"]
        G14["14 SQL Dialect (DuckDB 2.0+)"]
        API["API Reference (93 fns)"]
        EX["Runnable Examples"]
        G0 --> G14
        G0 --> API
        G0 --> EX
    end

    subgraph T2["Track 2 — Algorithms, Architecture & Details"]
        direction TB
        CH["Concepts Hub (9 pages)"]
        AH["Architecture Hub"]
        AP["PEG SQL Dialect"]
        AC["Multi-Extension Composability"]
        AD["DuckDB 1.5.6 / 2.0 Compat"]
        AH --> AP
        AH --> AC
        AH --> AD
        AH --> CH
    end

    G0 -. "Deep dive →" .-> CH
    G14 -. "Deep dive →" .-> AP
    G14 -. "Deep dive →" .-> AC
    CH -. "See in practice →" .-> G0
    AP -. "See in practice →" .-> G14
    AD -. "See in practice →" .-> G0
```

## Pick Your Reading Path

| Task / Role | Start here (Track 1) | Deep dive (Track 2) |
|---|---|---|
| First query & table shapes | [01 Getting Started](guides/01-getting-started.md) | [Architecture Hub](architecture/README.md) |
| Use the DuckDB 2.0 `similarity` SQL syntax | [14 SQL Dialect](guides/14-sql-dialect.md) | [PEG SQL Dialect](architecture/peg-sql-dialect.md) · [Multi-Extension Composability](architecture/multi-extension-composability.md) |
| Similar materials, BOMs, predecessors, cold start | [12 ERP Extract](guides/12-from-erp-extract.md) → [02 Material Similarity](guides/02-material-similarity.md) → [03 Predecessors](guides/03-predecessors-and-cold-start.md) | [Similarity Measures](concepts/similarity-measures.md) · [Predecessors & Cold Start](concepts/predecessors-and-cold-start.md) · [ERP BOM Models](concepts/erp-bom-models.md) |
| Match tenders or specs with units & gap traces | [04 Coverage Matching](guides/04-coverage-matching.md) → [13 Tender to Trees](guides/13-tender-to-trees.md) → [05 Quantities](guides/05-quantities-and-specs.md) | [Coverage Semantics](concepts/coverage-semantics.md) · [Quantities & Bounds](concepts/quantities-and-bounds.md) |
| Classify items & run human-in-the-loop review | [06 Classification & Review](guides/06-classification-and-review.md) | [Classification & Calibration](concepts/classification-and-calibration.md) · [Embeddings & Fusion](concepts/embeddings-and-fusion.md) |
| Evaluate quality, set thresholds, scale with LSH | [07 Evaluation & Tuning](guides/07-evaluation-and-tuning.md) · [08 Scale & Dedup](guides/08-scale-and-dedup.md) | [Evaluation & Scale](concepts/evaluation-and-scale.md) |
| Asset Administration Shells (AAS / AASX) | [11 AAS First Match](guides/11-aas-first-match.md) → [10 AAS Profile](guides/10-aas-profile.md) | [AAS Mapping](concepts/aas-mapping.md) |
| Scheduled production jobs & DuckDB 1.5.6 | [09 Nightly Pipelines](guides/09-nightly-pipelines.md) · [UPGRADING.md](UPGRADING.md) | [DuckDB Compatibility](architecture/duckdb-compatibility.md) |
| Extend the grammar or compose with sibling extensions | [14 SQL Dialect](guides/14-sql-dialect.md) | [Multi-Extension Composability](architecture/multi-extension-composability.md) |

## Track 1 — Onboarding & Usage

| Document | Contents |
|---|---|
| [Guides Hub](guides/README.md) | 14 task-based guides verified top-down by `make check-docs` |
| [14 SQL Dialect](guides/14-sql-dialect.md) | DuckDB 2.0 `similarity` PEG syntax across all 7 tiers, side-by-side with DuckDB 1.5.6 portable SQL, smart lowerings, and `SQL` audit mode |
| [API Reference](API_REFERENCE.md) | Generated reference for all 93 functions across 15 topic pages in [`api/`](api/) |
| [Examples](../examples/README.md) | Runnable SQL scripts on repository fixtures and synthetic ERP/AAS scenarios |
| [Tutorials](guides/tutorials/) | AdventureWorks and SAP end-to-end walkthroughs |
| [Upgrading](UPGRADING.md) | Breaking changes and migration steps between releases |

## Track 2 — Algorithms, Architecture & Details

| Document | Contents |
|---|---|
| [Architecture Hub](architecture/README.md) | System overview diagram, subsystem/source map, invariants, and glossary |
| [PEG SQL Dialect](architecture/peg-sql-dialect.md) | Dual registration, rule precedence, 5 smart lowerings, `SQL` audit mode, and full 93-function lowering map |
| [Multi-Extension Composability](architecture/multi-extension-composability.md) | DataZooDE `GrammarExtension` standard, 6 invariants, ecosystem audit, and prior-research gap |
| [DuckDB 1.5.6 / 2.0 Compatibility](architecture/duckdb-compatibility.md) | Single-source dual build, CMake header probe, macOS exception safety, and `check_doc_snippets.py` gating |
| [Concepts Hub](concepts/README.md) | 9 algorithm & semantics chapters covering coverage, quantities, set/graph similarity, classification, evaluation, LSH, ERP, embeddings, and AAS |

Historical design notes (not the current contract) live in [`background/`](background/README.md)
and [`requirements-matching/`](requirements-matching/README.md).

## AI Pair-Programming (Claude Code Plugin)

Six tested skills under [`plugins/anofox-similarity/`](../plugins/anofox-similarity/) mirror
the API surface for Claude Code. Every SQL block in the skills, `README.md`, `docs/guides/`, and
`docs/concepts/` runs against the build under `make check-docs`.
