# Quantities

> Parse, normalise and compare values with units and direction.

[API index](../API_REFERENCE.md) · [Guides](../guides/README.md) · [Examples](../../examples/README.md)

## Quantities: units, parsing and direction-aware comparison

Numbers need rules, not embeddings: the unit is a hard gate, the value is checked
with a direction, and the distance to compliance is reported. Why these rules, and how bounds,
tolerances, spans, scales and gates combine: [quantities and bounds](../concepts/quantities-and-bounds.md).

**`quantity_units()`**: the built-in, read-only units seed. It returns `symbol, alias
VARCHAR[], dimension, factor, offset, base_unit` (base = value × factor + offset). It covers SI
units with prefixes, mass (including imperial `lb`, alias `lbs`, Rec 20 `LBR`), pressure (including imperial `psi`, alias `PSI`, Rec 20 `PS`), time (s … year, weeks/Wochen, days/Tage), temperature (K, °C, °F), sound
level (dB(A)), percent/ppm, counts (cycles/Zyklen, pcs), data and data rates, and ISO-4217
currencies. Currencies have `factor` NULL and are never converted.

**`parse_quantity(text [, lang [, unit_table]])`** → `STRUCT(lo, hi, unit, dimension, bound, raw,
source_unit, category)`

| Text | lo, hi (base unit) | bound |
|---|---|---|
| `max. 38 dB(A)` | 38, 38 dB(A) | at_most |
| `mindestens 24 cm` | 0.24, 0.24 m | at_least |
| `6–18 V`, `40 bis 60 W`, `zwischen 15 und 25 mm/s` | range | within |
| `220 N ± 2 %` (also `220N±2%`, `+/-`, `+-`) | 215.6, 224.4 N (the ends the tolerance allows) | equals |
| `20 kg ± 500 g`, `50 % ± 5 %` | 19.5, 20.5 kg; 45, 55 % (a % on a % nominal is percentage points) | equals |
| `max. 20 kg ± 1 kg`, `min. 20 kg ± 1 kg` | 21 kg; 19 kg (the end the tolerance allows) | at_most; at_least |
| `Nennwert 220 N` | 220, 220 N | equals |
| `38 dB(A)` | 38, 38 | NULL (unqualified) |
| `37 °C` | 310.15 K | NULL |
| `65.000 Zyklen` with lang `'de'` | 65000 (count) | NULL |
| `IP54 or better` | NULL; `category` = IP54 | at_least |
| `12 furlongs` | 12; `dimension` NULL, `unit` = furlongs | NULL |
| `3.1 acc. to EN 10204`, `420 x 310 x 180 mm` | empty (unknown word, then another number) | NULL |

- `lang` is `'en'`, `'de'` or a list; default `['en', 'de']`. It only decides ambiguous
  separators (`2.500` is 2500 in German and 2.5 in English); bound words of both languages are
  always recognised. A comma or dot with one or two digits after it is always a decimal
  separator.
- A bare number is a count (`unit` '1'). An unknown unit is never guessed: the number stays as
  written and `dimension` is NULL, so every comparison with it is a gate. When another number
  follows the unknown word (a certificate `3.1 acc. to EN 10204`, a box `420 x 310 x 180 mm`), the
  value is part of a designation and the result is empty.
- A category is a single upper-case code with digits and no number in front (`IP54`, `F1`,
  `M8`); `1 F` is one farad.
- `unit_table` is a LIST of `STRUCT(symbol, alias, unit_id, dimension, factor, offset)` (`unit_id` optional), e.g.
  `(SELECT list(u) FROM my_units u)`. It extends the seed, and a symbol that is already in the
  seed is overridden. The seed itself can be passed back in. Pass `lang` before `unit_table`
  (on 1.5.6 scalar arguments bind by position).

**`normalize_quantity(value, unit [, unit_table])`** → `STRUCT(value, unit, dimension)`: converts
to the base unit; an unknown unit returns the input unchanged with `dimension` NULL. `unit` may
also be a **unit identifier** (see below).

**Unit identifiers (`unit_id`).** In AAS data the unit sits in the ConceptDescription as `unit`
(symbol text) and `unitId` (a reference to a unit dictionary entry). Unit fields resolve by
symbol or alias first, then by identifier; identifiers are compared with
[`semantic_key`](17-aas.md), so the IRDI and the ECLASS IRI form and any release suffix match.

- The seed carries **UN/ECE Recommendation 20** codes for its common units (`AMP`, `4K`, `VLT`,
  `KWT`, `NU`, `CEL`, …; see the `unit_id` column of `quantity_units()`). Rec 20 is published
  freely by UNECE.
- **ECLASS unit IRDIs are not shipped.** ECLASS content is licensed; the extension redistributes
  none of it. Attach your licensed unit list through `unit_table`: an entry with only `symbol` and
  `unit_id` adds identifiers to a known unit, without restating factors:

  ```sql
  CREATE TABLE eclass_units (symbol VARCHAR, unit_id VARCHAR);  -- from your ECLASS licence
  INSERT INTO eclass_units VALUES ('mA', '0173-1#05-AAA236#003');
  SELECT normalize_quantity(7637.1, '0173-1#05-AAA236#004', (SELECT list(u) FROM eclass_units u));
  -- {'value': 7.6371, 'unit': A, 'dimension': current}
  ```
- A new unit may bring its own ids (`unit_id` is a VARCHAR or a list). Two units claiming one
  identifier is an error. An entry without dimension whose symbol is unknown is an error.
- A row for a **known** symbol without a factor only attaches ids and aliases, also when it
  carries the quantity column (`('mA', '0173-1#05-AAA236#003', 'current')`); with another
  dimension it is an error. It never redefines the unit with factor 1. A same-dimension override
  with a factor merges the seed's aliases and codes (so `Tage` and Rec-20 codes like `DAY`/`AMP`
  are preserved even when `alias` or `unit_id` is omitted or NULL), while a different-dimension
  override replaces the entry cleanly without carrying over old aliases or codes.
- Identifiers never take part in free-text parsing: `parse_quantity('5 NEW')` is not 5 newtons.
- An unknown identifier is never guessed: the value comes back unchanged with `dimension` NULL,
  and `validate_trees` reports `unknown_unit` for such attributes.

**`value_satisfies(requirement, provided [, scale [, tol, soft_band [, default_bound]]])`** →
`STRUCT(score, distance, rule)`

Both arguments are structs with `lo`, `hi` and `dimension` (and optionally `unit`); the
requirement also has `bound`. `parse_quantity` output plugs straight in. A value in a
non-base unit of its dimension (`{'lo': 250, 'unit': 'mm', 'dimension': 'length'}`) is
normalised first.

| Rule | Satisfied when | `distance` |
|---|---|---|
| `at_least v` | the provided high end `p_hi ≥ v` | `(v − p_hi)/\|v\|` |
| `at_most v` | the provided low end `p_lo ≤ v` | `(p_lo − v)/\|v\|` |
| `within [lo, hi]` | the provided range covers the required range (log: share of the decades) | uncovered share |
| `equals v` | `\|v − p\| ≤ tol` relative, on every scale; `p` is the farther end of a provided range | `\|v − p\|/\|v\|` |
| `equals [lo, hi]` (a nominal with a tolerance) | the provided value or range lies inside `[lo, hi]`, within `tol` relative to the nominal (linear on every scale; temperature: 1 K) | how far the farther end lies outside, `/\|nominal\|` (`/` half-width for a zero nominal) |
| `point` (no bound) | the provided value lies within `[v·10⁻⁰·⁰¹, v·10⁰·⁰¹]` (log) or ±1 % (linear) | uncovered share |
| `gate` | different or unknown dimensions, or different currencies; score 0 | NULL |
| `missing` | no provided value; score 0 | NULL |

Worked examples of each rule, and why `tol`, `soft_band` and the scale are set as they are:
[scoring per bound](../concepts/quantities-and-bounds.md#scoring-per-bound).

- `score` is 1 within `tol` (default 0.02: decades on a log scale, i.e. 4.5 % relative;
  relative on a linear scale) and falls linearly to 0 across `soft_band` (default 0.05).
  With `soft_band` 0 the limit is strict. For `within` and `point` the score with a band is the
  covered share of the required range; with `soft_band` 0 it is 1 when the range (widened by
  `tol`) is covered and 0 otherwise.
- `scale` defaults per dimension: linear for time, currency, percent and sound level, log
  otherwise; a non-positive value falls back to linear.
- A limit of 0 uses an absolute distance and a strict score.
- **Temperature** (stored in K) uses a fixed absolute tolerance of `1 K` and soft band of `2.5 K`
  unless hard limits (`tol := 0, soft_band := 0`) are specified; its `distance` is in K for the
  limit rules (and a share for `within`/`point`).
- `default_bound` gives an unqualified requirement a direction, typically the bound of its
  catalogue attribute template. A stated bound always wins.
- Categorical values (`category` set) are rejected; use `compat_score`.
- `distance` is relative for the limit rules, a share for within and point, and kelvin for
  the temperature limit rules (temperature within and point are shares too). Write "misses by
  x %" only for the limit rules.
- A value exactly at the tolerance scores 1 in every unit: `at least 100 mm` against `98 mm`
  (linear) and `at least 100 m` against `98 m` both pass.

**`compat_score(dimension, required, provided [, rules_table := 'compatibility_rules'])`** →
DOUBLE: looks up a curated rules table `(dimension, required, provided, score)`. The table must
exist (it may be empty). Without a rule the result is 1 if the categories are equal, else 0, so
`at_least IP65` is not met by `IP67` unless a rule says so; a NULL category gives NULL. Text
similarity is never used.

```sql
-- Which seat-track applications meet a German spec in cm and dB(A)?
-- Every requirement must be met; one the application does not state counts as failed
-- (an inner join would drop it and let an incomplete offer pass).
SELECT c.node_id
FROM (SELECT DISTINCT node_id FROM module_attributes) c
CROSS JOIN (SELECT attr, parse_quantity(value_text, 'de') AS q FROM requirement) r
LEFT JOIN module_attributes a ON a.node_id = c.node_id AND a.attr_id = r.attr
GROUP BY c.node_id
HAVING bool_and(COALESCE(value_satisfies(r.q, {'lo': a.lo, 'hi': a.hi, 'dimension': a.dimension}).score, 0) = 1);
-- requirement: travel 'mindestens 24 cm', noise 'max. 38 dB(A)'; A1 offers 0.25 m and 36 dB(A),
-- A2 only 0.25 m  =>  A1

-- Unqualified values take the direction of their catalogue template
SELECT value_satisfies(parse_quantity('38 dB(A)'), {'lo': 35, 'hi': 35, 'dimension': 'sound_level'},
                       NULL, 0.02, 0.05, 'at_most');               -- score 1
```

**Performance:** about 0.3 s per 10⁵ values for `parse_quantity` and 0.4 s per 10⁵ pairs for
`value_satisfies`.

<!-- generated:functions:start -->

## Function reference

*Generated from the extension's function metadata by `scripts/generate_api_reference.py`.*

### `quantity_units`

*Table function*

The built-in, read-only units seed of the quantity layer: symbol, alias (list), unit_id (UN/ECE Rec 20 codes; no ECLASS content), dimension, factor, offset (base = value * factor + offset) and base_unit. Currencies have factor NULL and are never converted. Copy it into a table to extend it and pass (SELECT list(u) FROM my_units u) as unit_table.

```sql
quantity_units()
```

**Examples**

```sql
SELECT * FROM quantity_units() WHERE dimension = 'length';
CREATE TABLE my_units AS SELECT symbol, alias, unit_id, dimension, factor, "offset" FROM quantity_units();
```

### `parse_quantity`

*Scalar function*

Parses a quantity written in English or German ('max. 38 dB(A)', 'mindestens 24 cm', '6–18 V', 'zwischen 15 und 25 mm/s', '220 N ± 2 %', 'IP54 or better') into STRUCT(lo, hi, unit, dimension, bound, raw, source_unit, category). lo/hi are in the base unit of the dimension (unit); bound is at_least, at_most, within, equals or NULL when the text states none. A nominal with a tolerance ('220 N ± 2 %', '20 kg ± 1 kg') is equals with lo and hi at the ends it allows; a tolerance alone ('± 0,05 mm') is at_most its half-width. lang ('en', 'de' or a list, first entry decides ambiguous separators such as '2.500') defaults to ['en', 'de']. unit_table is a LIST of STRUCT(symbol, alias, unit_id, dimension, factor, offset) that extends or overrides the seed (see quantity_units()). A space between groups of three digits is a thousands separator ('1 000 N'). A bare number is a count; an unknown unit keeps the number and has dimension NULL; with another number after it ('3.1 acc. to EN 10204', '420 x 310 x 180 mm') the result is empty. Pass lang before unit_table (DuckDB 1.5.6 binds by position).

```sql
parse_quantity(text VARCHAR) → STRUCT(lo DOUBLE, hi DOUBLE, unit VARCHAR, dimension VARCHAR, bound VARCHAR, raw VARCHAR, source_unit VARCHAR, category VARCHAR)
parse_quantity(text VARCHAR, lang VARCHAR) → STRUCT(lo DOUBLE, hi DOUBLE, unit VARCHAR, dimension VARCHAR, bound VARCHAR, raw VARCHAR, source_unit VARCHAR, category VARCHAR)
parse_quantity(text VARCHAR, lang VARCHAR[]) → STRUCT(lo DOUBLE, hi DOUBLE, unit VARCHAR, dimension VARCHAR, bound VARCHAR, raw VARCHAR, source_unit VARCHAR, category VARCHAR)
parse_quantity(text VARCHAR, lang VARCHAR, unit_table ANY) → STRUCT(lo DOUBLE, hi DOUBLE, unit VARCHAR, dimension VARCHAR, bound VARCHAR, raw VARCHAR, source_unit VARCHAR, category VARCHAR)
parse_quantity(text VARCHAR, lang VARCHAR[], unit_table ANY) → STRUCT(lo DOUBLE, hi DOUBLE, unit VARCHAR, dimension VARCHAR, bound VARCHAR, raw VARCHAR, source_unit VARCHAR, category VARCHAR)
```

**Examples**

```sql
SELECT parse_quantity('max. 38 dB(A)');
SELECT parse_quantity('65.000 Zyklen', 'de');
SELECT parse_quantity('2.500 mA', ['de', 'en']);
SELECT parse_quantity('3 Stk.', 'de', (SELECT list(u) FROM my_units u));
SELECT parse_quantity('3 Stk.', ['de'], (SELECT list(u) FROM my_units u));
```

### `normalize_quantity`

*Scalar function*

Converts a value in a unit to the base unit of its dimension: STRUCT(value, unit, dimension). An unknown unit is never guessed: value and unit come back unchanged with dimension NULL. Currencies keep their value (same-currency comparison only). unit is a symbol, an alias or a unit identifier (UN/ECE Rec 20 code such as 'AMP', or a unit_id from unit_table such as an ECLASS unit IRDI, compared with semantic_key). unit_table extends the seed as in parse_quantity; an entry with only symbol and unit_id attaches identifiers to a known unit.

```sql
normalize_quantity(value DOUBLE, unit VARCHAR) → STRUCT(value DOUBLE, unit VARCHAR, dimension VARCHAR)
normalize_quantity(value DOUBLE, unit VARCHAR, unit_table ANY) → STRUCT(value DOUBLE, unit VARCHAR, dimension VARCHAR)
```

**Examples**

```sql
SELECT normalize_quantity(2500, 'mA'); -- 2.5 A
SELECT normalize_quantity(3, 'lanes', (SELECT list(u) FROM my_units u));
```

### `value_satisfies`

*Scalar function*

Direction-aware comparison of a requirement with a provided value (both STRUCTs with lo, hi, dimension; the requirement also bound, either may carry unit). Returns STRUCT(score, distance, rule). at_least uses the high end of a provided range, at_most the low end, within the share of the required range covered, equals the relative difference (with lo < hi, as parsed from a tolerance, how far the offer lies outside the span); an unqualified value is a point widened by ±0.01 decades unless default_bound gives it a direction. score is 1 within tol (decades on log scale, relative on linear scale), falling to 0 across soft_band; distance is relative (absolute in K for temperature, which uses a 1 K tolerance and 2.5 K band). Different dimensions, or different currencies, give rule 'gate' and score 0. scale defaults per dimension (linear for time, currency, percent, sound level). Pass the options in order: scale, tol, soft_band, default_bound.

```sql
value_satisfies(requirement ANY, provided ANY) → STRUCT(score DOUBLE, distance DOUBLE, rule VARCHAR)
value_satisfies(requirement ANY, provided ANY, scale VARCHAR) → STRUCT(score DOUBLE, distance DOUBLE, rule VARCHAR)
value_satisfies(requirement ANY, provided ANY, scale VARCHAR, tol DOUBLE, soft_band DOUBLE) → STRUCT(score DOUBLE, distance DOUBLE, rule VARCHAR)
value_satisfies(requirement ANY, provided ANY, scale VARCHAR, tol DOUBLE, soft_band DOUBLE, default_bound VARCHAR) → STRUCT(score DOUBLE, distance DOUBLE, rule VARCHAR)
```

**Examples**

```sql
SELECT value_satisfies(parse_quantity('max. 38 dB(A)'), parse_quantity('35 dB(A)'));
SELECT value_satisfies(parse_quantity('at least 24 cm'), parse_quantity('0.235 m'), 'linear');
SELECT value_satisfies(parse_quantity('at least 24 cm'), parse_quantity('23 cm'), NULL, 0.05, 0.1);
SELECT value_satisfies(parse_quantity('24 cm'), parse_quantity('26 cm'), NULL, 0.02, 0.05, 'at_least');
```

### `compat_score`

*Scalar macro*

Compatibility of a provided category with a required one for an ordinal or categorical dimension (protection class, certification level, qualifier), looked up in a curated rules table (dimension, required, provided, score). Without a rule: 1 if equal, else 0. Text similarity is never used.

```sql
compat_score(dimension, required, provided, rules_table)
```

**Examples**

```sql
SELECT compat_score('protection_class', 'IP54', 'IP65');
SELECT compat_score('cert_level', 'silver', 'gold', rules_table := 'my_rules');
```

<!-- generated:functions:end -->
