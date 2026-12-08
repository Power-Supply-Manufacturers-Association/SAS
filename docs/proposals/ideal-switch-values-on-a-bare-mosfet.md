# Proposal: a bare MOSFET states the threshold and on-resistance it is simulated with

Status: APPROVED by Alf 2026-12-03, with the precedence amended by Alf the same day (point 3 below: a bound
part uses its own datasheet values at EVERY fidelity; the design values are for bare MOSFETs only); implemented in schemas/inputs/designRequirements.json
(MOSFET branch: `onResistance`, `gateThresholdVoltage`), docs/schema.md, examples/18_mosfet_seed_design_values.json
and tests/test_schemas.py. The SAS `IDEAL_SW_*` constants and the CIAS `value_or` defaults are removed.
Context: TAS pwm-stimulus work, 2026-12-03 (Alf decision 2). The CIAS commit that removed the CIAS
defaults (0233496) was reverted on the `mosfet-gate-source` branch for this reason.

## The gap

A bare MOSFET is a seed with no catalogue part bound to it:
`{"semiconductor": {"mosfet": {"inputs": {"designRequirements": {"deviceType": "mosfet", ...}}}}}`.
Every Kirchhoff topology builder writes its switches this way. To simulate one, the SAS switch leaf
needs a gate threshold (the `Vt` of the ngspice `S` switch) and an on-resistance (`Ron`). The seed has
no field for either:

- `designRequirements` (MOSFET branch) has `maximumOnResistance`, a selection LIMIT ("maximum allowed
  R_DS(on)"). It says which parts are acceptable, not what the circuit is simulated with. It has no
  threshold field at all.
- `manufacturerInfo.datasheetInfo.electrical.onResistance` / `.gateThresholdVoltage` belong to a
  selected part. A seed has no `manufacturerInfo`, and inventing one would make the seed look like a
  datasheet.

So the values come from constants in code:

- SAS `src/SasConverter.cpp:28-29`: `IDEAL_SW_RON = 0.01` ohm, `IDEAL_SW_VTH = 2.5` V, used for every
  switch below REAL fidelity. They are pinned to MKF's ideal switch
  (`.model SW1 SW VT=2.5 VH=0.5 RON=0.01 ROFF=1e6`), so a Kirchhoff deck reproduces MKF's simulation
  (Kirchhoff `tests/test_mkf_equivalence.cpp`).
- CIAS `src/CiasCircuitConverter.cpp` (S card, about line 613): `value_or(0.01)` / `value_or(2.5)` when
  the device's electrical block has no value.

These are defaults: the document never states the values it is simulated with.

## Measured reach of the defaults

Measured on a Kirchhoff build with the SAS constants removed (measurement patch, never committed):

- All **55** builder-made decks are refused: **156** seed switches with no stated values, **0**
  catalogue parts among them.
- **255** Kirchhoff Catch2 cases depend on the defaults: 240 cases that pass on origin/main fail, plus
  all 15 cases of `test_stimulus_drive`. 9 more cases were not reached.
- Catalogue parts (re-measured 2026-12-03 under the amended precedence, TAS `data/mosfets.ndjson`,
  14,255 MOSFETs, all bound): at DATASHEET/REAL fidelity none changes (each takes its own
  `onResistance` / `gateThresholdVoltage`). At REQUIREMENTS fidelity, which used to give every switch
  0.01 ohm / 2.5 V, **13,991** parts are now simulated with their own datasheet R_DS(on) and V_GS(th)
  (2 of them happen to print exactly 0.01 ohm / 2.5 V, so their deck is unchanged), and the **264**
  multi-die packages (per-die electricals in `dies[]`, no package-level block) are now refused at
  REQUIREMENTS fidelity too, as they already were at DATASHEET/REAL. None of the 55 builder decks
  binds a catalogue part.

## Change (SAS only)

Add two optional DESIGN values to the MOSFET branch of `schemas/inputs/designRequirements.json`.
They follow the diode precedent `junctionCapacitance` (SAS d007437): "a design value for a diode that
is not selected yet ... It is not a selection limit."

1. `onResistance`, number, ohm, `exclusiveMinimum: 0`. The R_DS(on) the circuit is designed and
   simulated with while no part is selected. It is the same quantity as
   `manufacturerInfo.datasheetInfo.electrical.onResistance` of a selected part. It is not a selection
   limit; `maximumOnResistance` remains the limit.
2. `gateThresholdVoltage`, number, V. The V_GS(th) of the switch while no part is selected, with the
   same sign convention as the part-side field (a p-channel threshold is negative; CIAS uses its
   magnitude). A plain number, not a `dimensionWithTolerance`: it is one design value, not a printed
   spread.
3. Precedence (amended by Alf 2026-12-03): a BOUND catalogue MOSFET is simulated with its own
   datasheet `onResistance` / `gateThresholdVoltage` from its record at EVERY fidelity, REQUIREMENTS
   included (REQUIREMENTS keeps the switch ideal otherwise: no Coss, no body diode). The design values
   are needed only on a BARE MOSFET (no part bound); a bare MOSFET stating neither is refused
   (`MissingField`). A bound part without a package-level electrical block (multi-die) is refused at
   every fidelity (typed `MissingField` on `manufacturerInfo.datasheetInfo.electrical`); its design
   values never stand in. The two schema descriptions carry this wording (description-only edit,
   approved by Alf 2026-12-03).
4. Docs (`docs/schema.md`, MOSFET requirements table) and one example with both fields.
5. Tests: a mosfet seed with both fields validates; `onResistance: 0` and a string threshold fail.
   Each test is revert-checked.

No PEAS change; no other family affected.

## Code, if approved

- SAS: a bound part's switch leaf takes its datasheet values at every fidelity; a bare MOSFET's ideal
  switch leaf reads `designRequirements.onResistance` / `.gateThresholdVoltage`. A bare seed without
  them is refused with `SasConversionError` `MissingField` and the field path. The `IDEAL_SW_*`
  constants are deleted.
- CIAS: `value_or(0.01)` / `value_or(2.5)` are deleted. A part with `manufacturerInfo` takes its
  electrical block (absent -> `CiasConversionError` `MissingField` on the electrical path); only a bare
  MOSFET reads its design values (absent -> `MissingField` on the designRequirements path).
- Kirchhoff: `req::mosfet` (src/ComponentRequirements.hpp) writes 0.01 ohm / 2.5 V on every builder
  switch, as `IdealGateDrive.hpp` already writes the 5 V / 0 V drive levels. These are the builders'
  simulation design choice (MKF's ideal switch), stated in the document instead of implied by code.
  The 55 decks then stay byte-identical, which is the counter-check.

## Open points for Alf

- The ideal switch also has `Vh = 0.5` V and `Roff = 1e6` ohm, hard-coded in the CIAS S card for every
  model-less MOSFET, bound or not. This proposal leaves them in code; they could become design values
  the same way.
- Should a MOSFET seed with no design values still be simulated (current behaviour, with defaults), or
  refused? This proposal refuses it, consistent with "no fallbacks".
