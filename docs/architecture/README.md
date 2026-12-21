# Architecture Hub

> **Track 2 — Architecture** · [Docs Hub](../README.md) · [Track 1: Guides](../guides/README.md) · [Concepts](../concepts/README.md) · [API Reference](../API_REFERENCE.md)

This hub documents how `anofox-similarity` is structured: its two SQL entry surfaces, the
seven functional tiers, the source layout, and the invariants that keep DuckDB 1.5.6 and 2.0.1
aligned. For runnable workflows, start in [Track 1 — Guides](../guides/README.md).

![anofox-similarity Architecture Overview](../assets/architecture-overview.svg)

## Two Entry Surfaces, One Execution Engine

`anofox-similarity` separates **syntax ergonomics** from **execution semantics**:

1. **Standard SQL surface (93 functions, DuckDB 1.5.6 & 2.0.1):** scalar functions, SQL macros,
   and table functions registered unconditionally on `LOAD anofox_similarity`. Every computation
   lives here.
2. **Composable PEG syntax extension (`similarity`, DuckDB 2.0+ only):** an opt-in
   `GrammarExtension` (plus subordinate `DialectExtension` alias built from the same
   `BuildSimilarityGrammarChanges()` vector) compiled only when
   `ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR == 1`. Every dialect statement lowers strictly to the
   standard SQL functions above; zero new physical operators or storage formats are introduced.

**Key invariant:** For every `SelectAtom` statement `<stmt>` in the `similarity` grammar
(Tiers 2–7, excluding `SHOW SIMILARITY`), `<stmt>` and `<stmt with SQL flag>` (executed
verbatim) produce identical rows. On DuckDB 1.5.6, the grammar compiles to a no-op and all 93
standard functions remain unchanged.

## Architecture Chapters

| Chapter | Scope | See in practice → |
|---|---|---|
| [PEG SQL Dialect](peg-sql-dialect.md) | `BuildSimilarityGrammarChanges()`, dual registration, precedence rules, 5 smart lowerings, `SQL` audit mode, complete 93-function lowering map | [14 SQL Dialect](../guides/14-sql-dialect.md) · [02](../guides/02-material-similarity.md) · [03](../guides/03-predecessors-and-cold-start.md) · [04](../guides/04-coverage-matching.md) · [11](../guides/11-aas-first-match.md) · [12](../guides/12-from-erp-extract.md) |
| [Multi-Extension Composability](multi-extension-composability.md) | DataZooDE `GrammarExtension` standard, `CompiledGrammar::Get()` internals, 6 mandatory invariants, sibling repo audit, prior-research gap | [14 SQL Dialect](../guides/14-sql-dialect.md#composing-with-other-extensions) |
| [DuckDB 1.5.6 / 2.0 Compatibility](duckdb-compatibility.md) | Single-source dual build, CMake `ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR` probe, macOS `std::exception` catch rule, `check_doc_snippets.py` gating, binding differences | [01 Getting Started](../guides/01-getting-started.md) · [UPGRADING.md](../UPGRADING.md) |

## Algorithm & Semantics Chapters (`docs/concepts/`)

| Chapter | Explains | See in practice → |
|---|---|---|
| [Coverage semantics](../concepts/coverage-semantics.md) | Two-stage recall + kernel formula, assignment, OR alternatives, hierarchies, gaps | [04 Coverage Matching](../guides/04-coverage-matching.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [Quantities and bounds](../concepts/quantities-and-bounds.md) | SI base units, bound keywords, tolerance/soft-band scoring, temperature Kelvin rules | [05 Quantities & Specs](../guides/05-quantities-and-specs.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [Similarity measures](../concepts/similarity-measures.md) | Jaccard, containment, Tversky, weighted variants, WL kernel, MinHash | [02 Material Similarity](../guides/02-material-similarity.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [Predecessors and cold start](../concepts/predecessors-and-cold-start.md) | Anti-correlated consumption, temporal overlap, analog selection | [03 Predecessors & Cold Start](../guides/03-predecessors-and-cold-start.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [ERP BOM models](../concepts/erp-bom-models.md) | SAP (`MAST`/`STKO`/`STPO`/`STAS`) and D365 (`BOMVersion`/`BOM`) extraction rules | [12 From an ERP Extract](../guides/12-from-erp-extract.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [Embeddings and fusion](../concepts/embeddings-and-fusion.md) | Transactional, Jaccard, placeholder textual vectors, fusion weights, HNSW indexes | [06 Classification](../guides/06-classification-and-review.md) · [12 ERP Extract](../guides/12-from-erp-extract.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) · [api/04](../api/04-embeddings.md) |
| [Classification and calibration](../concepts/classification-and-calibration.md) | Pivot classification, centroid vs late interaction, `cosine_floor`, review queues | [06 Classification & Review](../guides/06-classification-and-review.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [Evaluation and scale](../concepts/evaluation-and-scale.md) | Ranking/calibration metrics, cluster bootstrap, LSH banding, duplicate clustering | [07 Evaluation](../guides/07-evaluation-and-tuning.md) · [08 Scale](../guides/08-scale-and-dedup.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |
| [AAS mapping](../concepts/aas-mapping.md) | IDTA submodels → trees, IEC 61360 / ECLASS semantic keys, constraints, write-back | [11 AAS First Match](../guides/11-aas-first-match.md) · [10 AAS Profile](../guides/10-aas-profile.md) · [14 SQL Dialect](../guides/14-sql-dialect.md) |

## Source Map

| Area | Files | Responsibility |
|---|---|---|
| Entry & wiring | `src/anofox_similarity_extension.cpp`, `src/include/anofox_similarity_extension.hpp` | Registers all 93 functions, autoloads `vss`, calls `RegisterSimilarityPegGrammar(loader)` before read-only guard, sets up telemetry/banner |
| PEG grammar (2.0+) | `src/modules/similarity_grammar.cpp`, `src/include/modules/similarity_grammar.hpp` | `BuildSimilarityGrammarChanges()`, `GrammarExtension("similarity")` + `DialectExtension("similarity")` alias, AST lowerings, 1.5.6 no-op |
| Core utilities | `src/core/constants.cpp`, `src/include/core/{constants,error_handling,named_parameters,sap_language,sql_safety}.hpp` | Shared defaults, SQL identifier/table quoting (injection guard), named-parameter helpers |
| Material, BOM & lifecycle | `src/modules/{jaccard_similarity,jaccard_cpp,wl_kernel,wl_kernel_cpp,set_measures,similarity_search,predecessor_inference,bom_utilities,universal_schema}.cpp` | Set/graph similarity, top-k search, predecessor & cold-start inference, BOM explosion/where-used/graph |
| Quantities & coverage | `src/modules/{quantity,property_tree,coverage_search,coverage_kernel}.cpp` | EN/DE unit/bound parser, JSON tree loader & validator, covering search, 2-stage coverage kernel & trace |
| Classification & review | `src/modules/{pivot_classifier,vocabulary_review}.cpp` | Vector classification, `maxsim`, `bhattacharyya`, `calibrated_cosine`, `cosine_floor`, review queue/apply |
| Evaluation & scale | `src/modules/{evaluation,recall_accelerators,entity_clustering}.cpp` | Ranking/calibration metrics, threshold tuning, cluster bootstrap, weight fit, MinHash/LSH, connected components |
| AAS / AASX | `src/modules/aas/{aas_functions,aas_json_reader,aas_xml_reader,aasx_package,aasx_miniz,aas_model,aas_tree_mapper,aas_values,aas_quality,aas_writer,semantic_key}.cpp` | IDTA-02006/02003/02020 readers, IEC 61360/ECLASS semantic keys, quality/issue audit, tree mapping, write-back |
| ERP & embeddings | `src/modules/{sap_transformations,dynamics365_transformations,transactional_embeddings,transactional_embeddings_phase2b,textual_embeddings,multimodal_fusion,embedding_statistics,statistics_functions,incremental_updates,vss_integration,duckpgq_integration}.cpp` | SAP/D365 ingestion, transactional/Jaccard/placeholder textual embeddings, HNSW & DuckPGQ checks |

## Glossary

| Term | Definition |
|---|---|
| **Directional / asymmetric measure** | Scores how much of a query *Q* a candidate *C* covers; extra items in *C* incur no penalty (e.g. containment, Tversky, `tree_coverage`). |
| **Symmetric measure** | Penalizes differences on both sides equally (e.g. Jaccard, WL kernel). |
| **Gap (`is_gap`)** | Flag on `tree_coverage_trace` marking every attribute row belonging to an unsatisfied requirement. Filter with `value_score IS DISTINCT FROM 1 OR count_available < count_needed` (or use `SIMILARITY GAPS`) to keep only failing rows. |
| **Smart lowering** | One of the five `similarity` PEG rewrites that removes repetitive SQL boilerplate (`GAPS` filter, `UNITS` subquery, `AS NODES`/`AS ATTRIBUTES`, `parse_quantity` literal wrapping, `EMBED JACCARD AS VECTORS`). |
| **SQL audit mode** | Optional `SQL` keyword after the leading command keyword on `SelectAtom` statements (Tiers 2–7, excluding `SHOW SIMILARITY`), returning `SELECT '<lowered_sql>' AS sql` without executing. |
| **Contextual keyword** | Token matched only inside a specific PEG rule and never added to DuckDB's `ReservedKeyword` table. |
| **`GrammarExtension`** | DuckDB 2.0 composable parser extension slot activated via `SET active_grammar_extensions = [...]`. |
