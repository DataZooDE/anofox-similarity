# Predecessors and Cold Start

> **Track 1 — Onboarding & Usage** · [Docs Hub](../README.md) · [Guides](README.md) · [Track 2: Predecessors](../concepts/predecessors-and-cold-start.md) · [API Reference](../API_REFERENCE.md)

Use consumption history to find the material a new one replaces, and analogs to forecast it.

> **Data.** The examples read files from the repository ([`test/data/synthetic`](https://github.com/DataZooDE/anofox-similarity/tree/main/test/data/synthetic)). Run them from the root of a
> clone (`git clone https://github.com/DataZooDE/anofox-similarity`), or download those folders and
> keep their paths.

**Use this guide to:**
- Detect predecessor-successor pairs with `infer_predecessors`
- Find analogs with history for a new product with `cold_start_analogs`
- Read the output columns and decide which rows to trust
- Avoid the most common cause of empty results: sparse movement data

The examples use the synthetic dataset in `test/data/synthetic`. Run them from the repository root.

## Load the Data

Both functions need a BOM table and a movements table.

```sql
CREATE TABLE bom_items AS
SELECT parent_id, child_id, quantity FROM read_csv_auto('test/data/synthetic/bom_items.csv.gz');

CREATE TABLE goods_movements AS
SELECT material_id, movement_date, quantity
FROM read_csv_auto('test/data/synthetic/goods_movements.csv.gz');
```

`goods_movements` needs the columns `material_id`, `movement_date` (a DATE or TIMESTAMP) and
`quantity`. Other columns are ignored. The data has 3 991 movements of 41 materials, about one per
week.

Map your own tables with a view. Keep consumption only: MSEG also holds goods receipts (101),
transfers and stock corrections, which are not demand. A date stored as text, such as SAP's posting
date (`20230115`), must be converted; otherwise the call fails with
`column movement_date is VARCHAR, expected DATE or TIMESTAMP`:

```sql
CREATE VIEW my_movements AS
SELECT matnr AS material_id,
       strptime(budat_mkpf, '%Y%m%d')::DATE AS movement_date,   -- posting date (MKPF.BUDAT)
       CASE shkzg WHEN 'H' THEN menge ELSE -menge END AS quantity -- issue +, reversal -
FROM mseg
WHERE bwart IN ('201', '202', '261', '262', '601', '602');      -- cost centre, order, delivery
```

The posting date is in MKPF (`BUDAT`); MSEG carries a copy as `BUDAT_MKPF`. On S/4HANA read the
same columns from `MATDOC`. Add the movement types your plants use for consumption (details in
[ERP BOM models](../concepts/erp-bom-models.md#consumption-from-mseg)).

Quantities are summed per week. Returns with a negative quantity net against the issues of the
same week. Weeks without any movement are skipped, not counted as zero.

## How Predecessor Detection Works

Three signals point to a successor-predecessor pair: similar BOMs (Jaccard at least
`min_similarity`), weekly consumption that hands over (negatively correlated after a shift of
`lag_weeks`, over at least `min_overlapping_weeks`), and the time order (the old material ends
around the new one's start). `confidence` weights them; rows below `min_confidence` are dropped.
Usage means consumption: only weeks with a positive net quantity count, for the correlation and
for first and last usage, so a late customer return or a reversal alone does not move a date.
The formula, the temporal score and a worked example:
[predecessors and cold start](../concepts/predecessors-and-cold-start.md#predecessor-three-signals).

## Find a Predecessor

```sql
SELECT predecessor_id, round(confidence, 3) AS confidence, round(correlation, 3) AS correlation,
       round(similarity, 4) AS similarity, round(temporal_score, 3) AS temporal_score,
       predecessor_last_usage, successor_start, overlapping_weeks
FROM infer_predecessors('S7-PRED-NEW');
```

| predecessor_id | confidence | correlation | similarity | temporal_score | predecessor_last_usage | successor_start | overlapping_weeks |
|----------------|-----------:|------------:|-----------:|---------------:|------------------------|-----------------|------------------:|
| S7-PRED-OLD    | 0.837      | -0.983      | 0.6667     | 0.813          | 2023-03-19             | 2022-11-27      | 25                |

The material id is the first, positional argument. The tuning arguments are named.

### Reading the Output

| Column | Meaning | What to look for |
|---|---|---|
| `confidence` | Combined score in [0, 1] | Rank by it. Review pairs below about 0.7. |
| `correlation` | Correlation of the aligned weekly series | Negative: one falls as the other rises. |
| `similarity` | Jaccard similarity of the BOMs | Low values mean a different product. |
| `temporal_score` | How well the time order fits a succession | Low values: the time order does not fit. |
| `predecessor_first_usage`, `predecessor_last_usage` | First and last consumption week of the candidate, read from at most `lookback_months` before `successor_start` | The window should start before `successor_start`. An older first usage is cut to the lookback. |
| `successor_start` | First usage of the queried material | |
| `overlapping_weeks` | Aligned weekly buckets used for the correlation | Few weeks make the correlation unstable. |

### Check the Time Order

`S12-GEN-00` … `S12-GEN-05` form a generation chain. Each generation replaces the one before.
The next generation, `S12-GEN-04`, is just as similar to `S12-GEN-03` as `S12-GEN-02` is, and its
consumption is anti-correlated as well. Only the time order tells them apart: a predecessor was in
use before the successor started.

```sql
SELECT predecessor_id, round(confidence, 3) AS confidence, round(temporal_score, 3) AS temporal_score,
       predecessor_first_usage, successor_start
FROM infer_predecessors('S12-GEN-03');
```

| predecessor_id | confidence | temporal_score | predecessor_first_usage | successor_start |
|----------------|-----------:|---------------:|-------------------------|-----------------|
| S12-GEN-02     | 0.704      | 0.723          | 2020-01-08              | 2021-01-08      |

`S12-GEN-04` started after `S12-GEN-03`, so it is not listed: only materials in use before the
successor started can be its predecessor.

### Tuning

| Parameter | Default | Raise it to | Lower it to |
|---|---|---|---|
| `min_similarity` | 0.3 | demand closer BOMs | accept redesigns with many new parts |
| `min_confidence` | 0.5 | keep only clear cases | see weak candidates for review |
| `min_overlapping_weeks` | 8 | demand longer overlap | work with shorter overlap (less reliable) |
| `lag_weeks` | 8 | allow a longer ramp-up | match fast changeovers |
| `lookback_months` | 24 | read the candidates' history further back (`predecessor_first_usage` starts no earlier) | read recent history only |

A stricter setting can return nothing. `S7-PRED-OLD` overlaps 25 weeks:

```sql
SELECT count(*) AS n FROM infer_predecessors('S7-PRED-NEW', min_overlapping_weeks := 30);
```

| n |
|--:|
| 0 |

## Pitfall: Sparse Data Returns Nothing

The correlation needs dense, overlapping weekly history. A few movements months apart give no
result, also with relaxed thresholds:

```sql
CREATE TABLE sparse_movements AS SELECT * FROM (VALUES
  ('S7-PRED-OLD', DATE '2022-01-10', 120.0), ('S7-PRED-OLD', DATE '2022-06-13', 80.0),
  ('S7-PRED-NEW', DATE '2022-09-12',  30.0), ('S7-PRED-NEW', DATE '2023-01-09', 90.0))
  t(material_id, movement_date, quantity);

SELECT count(*) AS n
FROM infer_predecessors('S7-PRED-NEW', movements_table := 'sparse_movements', min_overlapping_weeks := 1);
```

| n |
|--:|
| 0 |

An empty result does not mean "no predecessor". Check the data first:

```sql
SELECT material_id, count(*) AS movements,
       count(DISTINCT date_trunc('week', movement_date)) AS weeks,
       min(movement_date) AS first, max(movement_date) AS last
FROM goods_movements WHERE material_id IN ('S7-PRED-OLD', 'S7-PRED-NEW')
GROUP BY material_id ORDER BY material_id;
```

| material_id | movements | weeks | first      | last       |
|-------------|----------:|------:|------------|------------|
| S7-PRED-NEW | 63        | 63    | 2022-11-27 | 2024-02-04 |
| S7-PRED-OLD | 116       | 116   | 2021-01-03 | 2023-03-19 |

You need many weeks with movements on both sides, and a period in which both materials move. If
your movements table mixes receipts and issues, pass only the issues (consumption), for example
through a view.

## Pitfall: a Clean Cut-Over Returns Nothing

Often the old material stops from one week to the next, and the new one starts at the same
demand. There is no ramp in which one falls while the other rises, so the correlation is noise and
the pair is dropped:

```sql
CREATE TABLE cutover_bom AS SELECT * FROM (VALUES
  ('PUMP-V1', 'SEAL-001'), ('PUMP-V1', 'BEARING-X'), ('PUMP-V1', 'MOTOR-M1'), ('PUMP-V1', 'HOUSING-1'),
  ('PUMP-V2', 'SEAL-001'), ('PUMP-V2', 'BEARING-X'), ('PUMP-V2', 'MOTOR-M1'), ('PUMP-V2', 'HOUSING-2'))
  t(parent_id, child_id);
-- Steady demand of about 100 a week; PUMP-V2 replaces PUMP-V1 on 2023-07-03
CREATE TABLE cutover_movements AS
SELECT 'PUMP-V1' AS material_id, DATE '2022-01-03' + 7 * w::INTEGER AS movement_date, 100.0 + (w * 7) % 11 - 5 AS quantity
FROM range(0, 78) t(w)
UNION ALL
SELECT 'PUMP-V2', DATE '2022-01-03' + 7 * w::INTEGER, 100.0 + (w * 5) % 11 - 5
FROM range(78, 130) t(w);

SELECT predecessor_id, confidence, correlation, temporal_score, overlapping_weeks
FROM infer_predecessors('PUMP-V2', bom_table := 'cutover_bom', movements_table := 'cutover_movements',
                        min_confidence := 0.0);
```

| predecessor_id | confidence | correlation | temporal_score | overlapping_weeks |
|----------------|-----------:|------------:|---------------:|------------------:|
| PUMP-V1        | 0.407      | -0.0601     | 0.6767         | 8                 |

With the default `min_confidence` of 0.5 the result is empty. For a cut-over, look for a similar
material whose last movement lies just before the new one's first movement:

```sql
SET VARIABLE successor_start = (SELECT min(movement_date) FROM cutover_movements WHERE material_id = 'PUMP-V2');
SELECT s.material_id AS predecessor_id, round(s.similarity, 2) AS similarity, h.last_usage,
       getvariable('successor_start') - h.last_usage AS days_before_successor
FROM find_similar_materials_jaccard('PUMP-V2', 20, min_similarity := 0.3, bom_table := 'cutover_bom') s
JOIN (SELECT material_id, max(movement_date) AS last_usage FROM cutover_movements GROUP BY material_id) h
  USING (material_id)
WHERE h.last_usage BETWEEN getvariable('successor_start') - INTERVAL 12 WEEK
                       AND getvariable('successor_start') + INTERVAL 4 WEEK
ORDER BY s.similarity DESC;
```

| predecessor_id | similarity | last_usage | days_before_successor |
|----------------|-----------:|------------|----------------------:|
| PUMP-V1        | 0.6        | 2023-06-26 | 7                     |

`infer_predecessors` only considers the 100 materials with the most similar BOMs. In a BOM table
with many near-identical variants, a predecessor can fall outside them; the recipe above has no
such limit if you raise its `k`.

## Cold Start: Analogs for a New Product

A new product has no history. `cold_start_analogs` returns similar materials that do have history.
Their consumption is a starting point for the forecast.

Add a new product that reuses most parts of `FAMILY-00-VAR-1`:

```sql
INSERT INTO bom_items
SELECT 'FAMILY-00-NEXT', child_id, quantity FROM bom_items WHERE parent_id = 'FAMILY-00-VAR-1'
UNION ALL SELECT 'FAMILY-00-NEXT', 'FAMILY-00-NEXT-NEW-000', 1.0;

SELECT material_id, round(similarity, 4) AS similarity, shared_components,
       history_months, first_usage, last_usage, movement_weeks
FROM cold_start_analogs('FAMILY-00-NEXT', 3, min_history_months := 12, min_similarity := 0.3);
```

| material_id     | similarity | shared_components | history_months | first_usage | last_usage | movement_weeks |
|-----------------|-----------:|------------------:|---------------:|-------------|------------|---------------:|
| FAMILY-00-VAR-1 | 0.9091     | 10                | 17             | 2022-07-01  | 2023-12-22 | 78             |
| FAMILY-00-BASE  | 0.75       | 9                 | 47             | 2020-01-01  | 2023-12-20 | 208            |
| FAMILY-00-VAR-2 | 0.5        | 7                 | 23             | 2022-01-01  | 2023-12-23 | 104            |

Only materials with at least one movement row are returned. `k` (here 3) is positional.
`history_months` is the calendar-month difference between the first and the last movement
(`date_diff('month', first_usage, last_usage)`: 31 January to 1 February is 1), not the number of
months with movements. A material with a single movement reports `history_months = 0` and still
passes the default `min_history_months := 0`; pass a positive `min_history_months` when you need a
usable history. History is consumption: only weeks with a positive net quantity count, so a
material with only returns has no history and is not returned. `movement_weeks` counts those weeks
(the density); among analogs with the same similarity the denser one comes first.

How to use the result:

- Weight the analogs' demand by `similarity`, or take the closest one.
- Prefer analogs with a long `history_months` when you need seasonality. `history_months` is the
  calendar span from the first to the last movement, not the number of months with movements.
  Two movements two years apart count as 24 months: check `movement_weeks` before you forecast
  from an analog.
- Check `last_usage`. An analog that stopped long ago describes an old market.

If no material has enough history, the result is empty:

```sql
SELECT count(*) AS n FROM cold_start_analogs('FAMILY-00-NEXT', 3, min_history_months := 100);
```

| n |
|--:|
| 0 |

## Pitfalls

| Pitfall | Solution |
|---|---|
| Empty predecessor result | Check weekly density and overlap. Lower `min_overlapping_weeks` only with care. |
| Old material stops the week the new one starts | No ramp, no anti-correlation. Use the [cut-over recipe](#pitfall-a-clean-cut-over-returns-nothing). |
| "column movement_date is VARCHAR, expected DATE or TIMESTAMP" | `movement_date` is text. Convert it to a DATE in a view. |
| `query_material_id :=` or `k :=` raises an error | The material id and `k` are positional. |
| Receipts and issues in one table | Use the signed view of [guide 12](12-from-erp-extract.md#sap-consumption-and-cold-start) (consumption positive, reversals negative); receipts posted as positive quantities would count as consumption. |
| A candidate still selling at the end of the extract scores `temporal_score` near 1 | When the successor started less than six months before the extract ends, every active sibling looks like it just ended. Check `predecessor_last_usage` against the extract's last date; treat a pair as open until the candidate has stopped. |
| BOM and consumption similarity disagree | Do not add the two: `infer_predecessors` already combines them with the time order. See [combining the signals](../concepts/predecessors-and-cold-start.md#combining-bom-and-consumption). |
| Missing column error | The movements table needs `material_id`, `movement_date`, `quantity`. |

## Next Steps

- [Material similarity](02-material-similarity.md): Jaccard and WL search
- [Evaluation and tuning](07-evaluation-and-tuning.md): measure results against known pairs
- API: [Material search](../api/02-material-search.md)
- [Examples](../../examples/predecessors_cold_start)

> **Deep dive →** [Predecessors and cold start](../concepts/predecessors-and-cold-start.md) · [ERP BOM models](../concepts/erp-bom-models.md#consumption-from-mseg) · [SQL dialect (DuckDB 2.0+)](14-sql-dialect.md#2-tier-2--material-search-lifecycle-bom--native-join--nearest-by)
