# Proposal: a bridge rectifier's printed output current gets its own field

Status: APPROVED by Alf 2026-12-01 (as drafted); implemented in schemas/diode.json. The optional condition field was dropped: SAS has no condition-field pattern for diode currents.
Context: ABT #2709. 729 catalogue rows are verified as bridge rectifiers from their own datasheets
(Taiwan Semiconductor 538, Central 117, onsemi 53, Vishay GBU 21). The verified tags are held in
`TAS/staging/cleanup/abt_2709/held_tag_fixes.jsonl`. Alf chose (widget, 2026-12-01) to add a
bridge output-current field.

## The conflict

- SAS 442bfc2: `internalConnection: "bridge"` requires `dieConfiguration: "array"` and
  `electrical.numberOfElements: 4`. The electrical block then describes ONE diode, and the docs forbid
  dividing a package total by the count.
- Rectifier-family diodes REQUIRE `electrical.forwardCurrent` (I_F(AV), per diode).
- Every bridge datasheet prints I_F(AV) as the bridge's rectified OUTPUT current, a package total
  (Vishay GBU4K: "Maximum average forward rectified output current at T_C = 100 °C: 4.0 A"). Only V_F,
  I_R and C_j are printed per diode, leg or element.

So a correctly tagged bridge can be stored only by putting a package total in a per-diode field, or it
fails the schema.

## Change (SAS only)

1. New optional field `electrical.rectifiedOutputCurrent`: the bridge's maximum average rectified
   output current, in A, as printed for the whole bridge. Optional `rectifiedOutputCurrentCondition`
   follows the pattern SAS already uses for condition fields: case or ambient temperature, heatsink.
   Legal only when `part.internalConnection` is `bridge`.
2. For `internalConnection: "bridge"`, `forwardCurrent` is NOT required, and `rectifiedOutputCurrent`
   IS required, since every bridge sheet prints it. `forwardCurrent` stays legal on a bridge, but only
   when the sheet prints a per-diode figure. It is still never derived by dividing.
3. Docs: the per-diode rule gets the bridge sentence ("a bridge's printed output current is a package
   value and goes in rectifiedOutputCurrent"), and the stale `dieConfiguration` row that says a diode
   allows only `single`/`dual` is fixed (`array` has been legal since 442bfc2).
4. Tests: a bridge with `rectifiedOutputCurrent` and no `forwardCurrent` validates; a bridge without
   either fails; `rectifiedOutputCurrent` on a non-bridge diode fails. Each test is revert-checked.

No PEAS change; no other family affected.

## Data, if approved (ABT #2709)

For the 729 held rows, one manifest:
- the tag: dieConfiguration `array`, internalConnection `bridge`, numberOfElements 4;
- the move of the live `forwardCurrent` value to `rectifiedOutputCurrent`, quoting the sheet's
  "output current" line. A row whose sheet prints a per-diode current keeps it in `forwardCurrent`.

## Kirchhoff

Kirchhoff's bridge leaf uses only the per-diode V_F / I_R / C_j, so it is unchanged.
`rectifiedOutputCurrent` is a rating, read by the physics validator and the part searches, not by the
SPICE model.
