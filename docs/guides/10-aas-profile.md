# The DataZoo AAS Profile: Variants and Counts

> Say "one of these configurations" and "8 channels per card, 2 cards" in an Asset
> Administration Shell, so offers match without one shell per variant.

> **Data.** The examples read files from the repository ([`examples/aas_capability_matching/data`](https://github.com/DataZooDE/anofox-similarity/tree/main/examples/aas_capability_matching/data)). Run them from the root of a
> clone (`git clone https://github.com/DataZooDE/anofox-similarity`), or download those folders and
> keep their paths.

[Guides](README.md) · [AAS API](../api/17-aas.md) · [Term reference](../aas/index.md) · [Examples](../../examples/aas_capability_matching/)

> Advanced. New to AAS matching? Start with [AAS: First Match](11-aas-first-match.md).

## What AAS cannot say

AAS v3 has no construct for a configuration space ("one of these variants") or for additive
counts ("2 cards with 8 channels each" = 16 channels), so without a convention a supplier
publishes one shell per variant. Why ECLASS and IDTA-02020 do not cover it:
[AAS mapping](../concepts/aas-mapping.md#what-aas-cannot-say).

The profile is three small, optional markers. Plain AAS without them still loads. The markers are
ordinary AAS (qualifiers and a semanticId), so every AAS tool keeps reading the file.

| Marker | Where | Meaning | Tree |
|---|---|---|---|
| qualifier `type = "anofox:VariantGroup"` | a SubmodelElementCollection | its child collections are alternatives | `node_kind = 'variant_group'`, children `edge_type = 'OR'` |
| qualifier `type = "anofox:Count"`, `value = "2"` | a collection | the collection occurs that many times | node `count` |
| Property with semanticId `https://anofox.com/aas/Count/1/0` | inside a collection | the same, as a property (e.g. channels per card) | node `count`; not an attribute |

The VariantGroup qualifier counts by its presence; its value is not read. A Count is any positive
number, whatever its valueType; `trees_to_aas` writes `xs:boolean` `true` and `xs:double`. The
Count semanticId is read with `http://`, `www.` or another version (`/2/0`), but a longer term such
as `https://anofox.com/aas/CountryCode/1/0` is an ordinary value. All terms:
[term reference](../aas/index.md).

When a collection carries both, the qualifier wins. A collection with a dictionary semanticId and
only a count (no other values) is an item: "8 digital inputs" is a requirement or an offer even
without further properties.

Counts multiply along the path: a card with `anofox:Count = 2` holding a channel block with a
Count property of 8 gives 16 channels. The kernel sums counts only within one alternative, never
across alternatives of a variant group.

## Example

A remote I/O station in three configurations (abridged from
`examples/aas_capability_matching/data/io_profile/ostwald_ios.aas.json`):

```json
{"modelType": "SubmodelElementCollection", "idShort": "Configuration",
 "qualifiers": [{"type": "anofox:VariantGroup", "valueType": "xs:string", "value": "true"}],
 "value": [
   {"modelType": "SubmodelElementCollection", "idShort": "Config16DI8DO", "value": [
     {"modelType": "SubmodelElementCollection", "idShort": "DI8Card",
      "qualifiers": [{"type": "anofox:Count", "valueType": "xs:int", "value": "2"}],
      "value": [
        {"modelType": "SubmodelElementCollection", "idShort": "DigitalInputs",
         "semanticId": {"type": "ExternalReference", "keys": [{"type": "GlobalReference", "value": "0173-1#01-AAZ100#001"}]},
         "value": [
           {"modelType": "Property", "idShort": "ChannelCount", "valueType": "xs:int", "value": "8",
            "semanticId": {"type": "ExternalReference", "keys": [{"type": "GlobalReference",
                           "value": "https://anofox.com/aas/Count/1/0"}]}},
           {"modelType": "Property", "idShort": "InputVoltage", "valueType": "xs:double", "value": "24",
            "semanticId": {"type": "ExternalReference", "keys": [{"type": "GlobalReference", "value": "0173-1#02-AAZ101#001"}]}}]}]},
     {"modelType": "SubmodelElementCollection", "idShort": "DigitalOutputs", "...": "8 channels, 2 A"}]},
   {"modelType": "SubmodelElementCollection", "idShort": "Config16DI", "...": "2 cards of 8 inputs"},
   {"modelType": "SubmodelElementCollection", "idShort": "Config8DI8DO", "...": "8 inputs, 8 outputs of 0.5 A"}]}
```

A request for 20 inputs and 8 outputs then scores 0.9: the best configuration has 16 of the 20
inputs and all 8 outputs.

```sql
CREATE TABLE raw AS
SELECT unnest(aas_to_trees(content, 'RFQ-2026-311')) AS n FROM read_text('examples/aas_capability_matching/data/io_profile/rfq_2026_311.aas.json')
UNION ALL SELECT unnest(aas_to_trees(content, 'IO-S')) FROM read_text('examples/aas_capability_matching/data/io_profile/ostwald_ios.aas.json');
CREATE TABLE tree_nodes AS SELECT n.* EXCLUDE (attributes) FROM raw;
CREATE TABLE tree_attributes AS SELECT unnest(n.attributes, recursive := true) FROM raw;

SELECT candidate_id, coverage, n_gaps FROM tree_coverage('RFQ-2026-311', candidates := ['IO-S']);
-- IO-S | 0.9 | 1
```

The same file without the markers (`ostwald_ios_plain.aas.json`) loads too, but every channel
block counts once and the configurations are siblings: coverage 0.2.

## Rules and limits

- A value directly inside a variant group is reported (`value_in_variant_group`) and ignored: a
  variant group holds alternatives, not values.
- A count that is not a positive number is reported (`bad_count`) and 1 is used.
- **One configuration per request.** `tree_coverage` holds a request to one alternative of each
  variant group (`alternatives := 'joint'`, the default): in the example both inputs and outputs
  come from `Config16DI8DO`. `alternatives := 'per_requirement'` lets each requirement pick its
  own alternative, e.g. to see what a mix would give.
- The writer (`trees_to_aas`, `aas_export`) writes the markers back, so a tree round-trips:
  `aas_to_trees(trees_to_aas(aas_to_trees(content)))` gives the same variant groups and counts.

> **Deep dive →** [AAS mapping](../concepts/aas-mapping.md) · [Coverage semantics](../concepts/coverage-semantics.md)
