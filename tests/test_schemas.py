"""Validation tests for the SAS schemas.

Run with:   pytest tests/
or:         python3 -m pytest tests/test_schemas.py -v

Covers:
  * every SAS schema parses and passes Draft 2020-12 meta-validation
  * cross-document $refs resolve (SAS + PEAS schemas registered)
  * the canonical examples validate
  * negative cases:
      - top-level oneOf (must have exactly one of mosfet/diode/igbt/bjt/thyristor/jfet/optocoupler/module)
      - manufacturerInfo is required
      - electrical is required inside datasheetInfo
      - per-type-specific required electrical fields
      - extra properties rejected (additionalProperties: false)
      - dimensionWithTolerance shape
      - designRequirements deviceType discriminator drives required ratings
"""

import copy
import json
from pathlib import Path

import pytest
from jsonschema import Draft202012Validator
from referencing import Registry, Resource
from referencing.jsonschema import DRAFT202012

REPO = Path(__file__).resolve().parents[1]
SCHEMA_DIR = REPO / "schemas"
EXAMPLES_DIR = REPO / "examples"
PEAS_SCHEMA_DIR = REPO.parent / "PEAS" / "schemas"

SAS_SCHEMA_FILES = [
    "SAS.json",
    "inputs.json",
    "outputs.json",
    "utils.json",
    "mosfet.json",
    "diode.json",
    "igbt.json",
    "bjt.json",
    "thyristor.json",
    "jfet.json",
    "optocoupler.json",
    "led.json",
    "module.json",
    "rfTransistor.json",
    "inputs/designRequirements.json",
]


# ---------------------------------------------------------------------------
# Fixtures
# ---------------------------------------------------------------------------

def _load(path: Path):
    return json.loads(path.read_text())


@pytest.fixture(scope="session")
def schemas():
    out = {}
    for rel in SAS_SCHEMA_FILES:
        s = _load(SCHEMA_DIR / rel)
        out[s["$id"]] = s
    # Pull every PEAS schema we might $ref so the registry resolves them.
    for path in PEAS_SCHEMA_DIR.rglob("*.json"):
        s = _load(path)
        out[s["$id"]] = s
    return out


@pytest.fixture(scope="session")
def registry(schemas):
    resources = [
        (sid, Resource(contents=s, specification=DRAFT202012))
        for sid, s in schemas.items()
    ]
    return Registry().with_resources(resources)


@pytest.fixture(scope="session")
def sas_validator(schemas, registry):
    return Draft202012Validator(
        schemas["https://psma.com/sas/SAS.json"],
        registry=registry,
    )


@pytest.fixture
def mosfet_doc():
    return _load(EXAMPLES_DIR / "01_mosfet_ipb017n10n5.json")


@pytest.fixture
def diode_doc():
    return _load(EXAMPLES_DIR / "02_diode_stps30l60ct.json")


@pytest.fixture
def module_doc():
    return _load(EXAMPLES_DIR / "03_module_ff2mr12w3m1h.json")


@pytest.fixture
def multi_die_doc():
    return _load(EXAMPLES_DIR / "04_mosfet_dual_iaucn04s7l025ah.json")


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

def assert_valid(validator, doc):
    errs = sorted(validator.iter_errors(doc), key=lambda e: list(e.path))
    assert not errs, "expected valid, got errors:\n" + "\n".join(
        f"  - {e.message} @ {list(e.absolute_path)}" for e in errs
    )


def assert_invalid(validator, doc, *, contains=None):
    errs = list(validator.iter_errors(doc))
    assert errs, "expected invalid, got no errors"
    if contains:
        joined = " | ".join(e.message for e in errs)
        assert contains in joined, f"expected error containing {contains!r}, got: {joined}"


# ---------------------------------------------------------------------------
# Schema-level tests
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("rel", SAS_SCHEMA_FILES)
def test_schema_parses(rel):
    _load(SCHEMA_DIR / rel)


@pytest.mark.parametrize("rel", SAS_SCHEMA_FILES)
def test_schema_meta_valid(rel):
    Draft202012Validator.check_schema(_load(SCHEMA_DIR / rel))


# ---------------------------------------------------------------------------
# Positive examples
# ---------------------------------------------------------------------------

def test_mosfet_example_validates(sas_validator, mosfet_doc):
    assert_valid(sas_validator, mosfet_doc)


def test_diode_example_validates(sas_validator, diode_doc):
    assert_valid(sas_validator, diode_doc)


def test_module_example_validates(sas_validator, module_doc):
    assert_valid(sas_validator, module_doc)


# ---------------------------------------------------------------------------
# Top-level oneOf: exactly one of mosfet/diode/igbt/bjt/thyristor/jfet/optocoupler/module
# ---------------------------------------------------------------------------

def test_missing_device_type_field_invalid(sas_validator, mosfet_doc):
    del mosfet_doc["mosfet"]
    assert_invalid(sas_validator, mosfet_doc)


def test_two_device_type_fields_invalid(sas_validator, mosfet_doc, diode_doc):
    mosfet_doc["diode"] = diode_doc["diode"]
    assert_invalid(sas_validator, mosfet_doc)


def test_unknown_device_type_field_rejected(sas_validator, mosfet_doc):
    mosfet_doc["vacuumTube"] = mosfet_doc.pop("mosfet")
    assert_invalid(sas_validator, mosfet_doc)


# ---------------------------------------------------------------------------
# inputs / outputs structural requirements
# ---------------------------------------------------------------------------

def test_inputs_required(sas_validator, mosfet_doc):
    del mosfet_doc["inputs"]
    assert_invalid(sas_validator, mosfet_doc)


def test_outputs_required(sas_validator, mosfet_doc):
    del mosfet_doc["outputs"]
    assert_invalid(sas_validator, mosfet_doc)


def test_outputs_must_be_array(sas_validator, mosfet_doc):
    mosfet_doc["outputs"] = {}
    assert_invalid(sas_validator, mosfet_doc)


def test_operating_points_min_one(sas_validator, mosfet_doc):
    mosfet_doc["inputs"]["operatingPoints"] = []
    assert_invalid(sas_validator, mosfet_doc)


# ---------------------------------------------------------------------------
# Per-type schema requirements
# ---------------------------------------------------------------------------

def test_manufacturer_info_required(sas_validator, mosfet_doc):
    del mosfet_doc["mosfet"]["manufacturerInfo"]
    assert_invalid(sas_validator, mosfet_doc)


def test_datasheet_info_required(sas_validator, mosfet_doc):
    del mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]
    assert_invalid(sas_validator, mosfet_doc)


def test_electrical_required_in_datasheet_info(sas_validator, mosfet_doc):
    del mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]
    assert_invalid(sas_validator, mosfet_doc)


def test_part_required_in_datasheet_info(sas_validator, mosfet_doc):
    del mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]
    assert_invalid(sas_validator, mosfet_doc)


def test_mosfet_required_electrical_fields(sas_validator, mosfet_doc):
    elec = mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]
    for field in ("drainSourceVoltage", "onResistance", "continuousDrainCurrent"):
        bad = copy.deepcopy(mosfet_doc)
        del bad["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"][field]
        assert_invalid(sas_validator, bad)


def test_diode_required_electrical_fields(sas_validator, diode_doc):
    for field in ("reverseVoltage", "forwardVoltage", "forwardCurrent"):
        bad = copy.deepcopy(diode_doc)
        del bad["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"][field]
        assert_invalid(sas_validator, bad)


def test_part_no_device_type_property(sas_validator, mosfet_doc):
    # The deviceType field is intentionally removed from `part` — the field name
    # at the top level of the doc is the discriminator. additionalProperties:false
    # on `part` should reject it.
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["deviceType"] = "mosfet"
    assert_invalid(sas_validator, mosfet_doc)


def test_part_unknown_field_rejected(sas_validator, mosfet_doc):
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["bogus"] = "x"
    assert_invalid(sas_validator, mosfet_doc)


def test_electrical_unknown_field_rejected(sas_validator, mosfet_doc):
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["bogus"] = 1
    assert_invalid(sas_validator, mosfet_doc)


def test_dimension_with_tolerance_requires_one_field(sas_validator, mosfet_doc):
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["gateThresholdVoltage"] = {}
    assert_invalid(sas_validator, mosfet_doc)


# ---------------------------------------------------------------------------
# designRequirements deviceType discriminator
# ---------------------------------------------------------------------------

def test_design_requirements_device_type_required(sas_validator, mosfet_doc):
    del mosfet_doc["inputs"]["designRequirements"]["deviceType"]
    assert_invalid(sas_validator, mosfet_doc)


def test_design_requirements_mosfet_rated_fields_optional(sas_validator, mosfet_doc):
    # Deliberately seed-friendly (commit 1540d54): a pre-sourcing seed with only
    # deviceType must validate; rated* fields are optional.
    ok = copy.deepcopy(mosfet_doc)
    del ok["inputs"]["designRequirements"]["ratedDrainSourceVoltage"]
    del ok["inputs"]["designRequirements"]["ratedContinuousDrainCurrent"]
    assert_valid(sas_validator, ok)


def test_design_requirements_diode_rated_fields_optional(sas_validator, diode_doc):
    ok = copy.deepcopy(diode_doc)
    del ok["inputs"]["designRequirements"]["ratedReverseVoltage"]
    del ok["inputs"]["designRequirements"]["ratedForwardCurrent"]
    assert_valid(sas_validator, ok)


def test_design_requirements_diode_junction_capacitance(sas_validator, diode_doc):
    # A design C_j for a not-yet-selected diode, stated at its reverse bias.
    ok = copy.deepcopy(diode_doc)
    ok["inputs"]["designRequirements"]["junctionCapacitance"] = 100e-12
    ok["inputs"]["designRequirements"]["junctionCapacitanceVr"] = 10.0
    assert_valid(sas_validator, ok)
    # dependentRequired: C_j without its bias point is ambiguous.
    no_vr = copy.deepcopy(ok)
    del no_vr["inputs"]["designRequirements"]["junctionCapacitanceVr"]
    assert_invalid(sas_validator, no_vr)
    # The bias alone is allowed (it constrains nothing).
    vr_only = copy.deepcopy(ok)
    del vr_only["inputs"]["designRequirements"]["junctionCapacitance"]
    assert_valid(sas_validator, vr_only)
    zero = copy.deepcopy(ok)
    zero["inputs"]["designRequirements"]["junctionCapacitance"] = 0
    assert_invalid(sas_validator, zero)
    neg_vr = copy.deepcopy(ok)
    neg_vr["inputs"]["designRequirements"]["junctionCapacitanceVr"] = -1.0
    assert_invalid(sas_validator, neg_vr)


def test_design_requirements_junction_capacitance_is_diode_only(sas_validator, mosfet_doc):
    mosfet_doc["inputs"]["designRequirements"]["junctionCapacitance"] = 100e-12
    mosfet_doc["inputs"]["designRequirements"]["junctionCapacitanceVr"] = 10.0
    assert_invalid(sas_validator, mosfet_doc)


def test_unknown_device_type_in_design_requirements_rejected(sas_validator, mosfet_doc):
    mosfet_doc["inputs"]["designRequirements"]["deviceType"] = "vacuumTube"
    assert_invalid(sas_validator, mosfet_doc)


def test_design_requirements_mosfet_channel(sas_validator, mosfet_doc):
    for ch in ("nChannel", "pChannel"):
        ok = copy.deepcopy(mosfet_doc)
        ok["inputs"]["designRequirements"]["channel"] = ch
        assert_valid(sas_validator, ok)
    mosfet_doc["inputs"]["designRequirements"]["channel"] = "powerBlock"  # a package, not a channel
    assert_invalid(sas_validator, mosfet_doc)


def test_design_requirements_channel_is_mosfet_only(sas_validator, diode_doc):
    diode_doc["inputs"]["designRequirements"]["channel"] = "nChannel"
    assert_invalid(sas_validator, diode_doc)


def test_design_requirements_bjt_polarity(sas_validator, mosfet_doc):
    dr = mosfet_doc["inputs"]["designRequirements"]
    for k in [k for k in dr if k.startswith(("rated", "maximum"))]:
        del dr[k]
    dr["deviceType"] = "bjt"
    for pol in ("npn", "pnp"):
        dr["polarity"] = pol
        errs = [e for e in sas_validator.iter_errors(mosfet_doc) if "designRequirements" in e.json_path]
        assert not errs, [e.message for e in errs]
    dr["polarity"] = "nChannel"
    errs = [e for e in sas_validator.iter_errors(mosfet_doc) if "designRequirements" in e.json_path]
    assert errs


def test_allowed_technologies_enum(sas_validator, mosfet_doc):
    mosfet_doc["inputs"]["designRequirements"]["allowedTechnologies"] = ["unobtainium"]
    assert_invalid(sas_validator, mosfet_doc)


# ---------------------------------------------------------------------------
# Power module (module.json)
# ---------------------------------------------------------------------------

def _module_electrical(module_doc):
    return module_doc["module"]["manufacturerInfo"]["datasheetInfo"]["electrical"]


def test_module_seed_valid(sas_validator):
    # A bare pre-sourcing seed must validate (maxProperties: 1 at the top,
    # empty device body allowed by maxProperties: 0).
    assert_valid(sas_validator, {"module": {}})


def test_module_and_mosfet_together_invalid(sas_validator, module_doc, mosfet_doc):
    module_doc["mosfet"] = mosfet_doc["mosfet"]
    assert_invalid(sas_validator, module_doc)


def test_module_required_electrical_fields(sas_validator, module_doc):
    for field in ("topology", "switchTechnology", "numberOfSwitches", "switch"):
        bad = copy.deepcopy(module_doc)
        del _module_electrical(bad)[field]
        assert_invalid(sas_validator, bad)


def test_module_unknown_topology_rejected(sas_validator, module_doc):
    _module_electrical(module_doc)["topology"] = "quadPack"
    assert_invalid(sas_validator, module_doc)


def test_module_unknown_switch_technology_rejected(sas_validator, module_doc):
    _module_electrical(module_doc)["switchTechnology"] = "germaniumBjt"
    assert_invalid(sas_validator, module_doc)


def test_module_switch_shape_pinned_by_technology(sas_validator, module_doc):
    # sicMosfet pins the mosfet electrical shape: an igbt-shaped switch block
    # must be rejected (collectorEmitterVoltage is not a mosfet field, and the
    # mosfet required quintet is missing).
    _module_electrical(module_doc)["switch"] = {
        "collectorEmitterVoltage": 1200,
        "collectorEmitterSaturation": 1.85,
        "continuousCollectorCurrent": 115,
    }
    assert_invalid(sas_validator, module_doc)


def test_module_igbt_switch_shape_accepted(sas_validator, module_doc):
    # siliconIgbt pins the igbt electrical shape.
    elec = _module_electrical(module_doc)
    elec["switchTechnology"] = "siliconIgbt"
    elec["switch"] = {
        "collectorEmitterVoltage": 1200,
        "collectorEmitterSaturation": 1.85,
        "continuousCollectorCurrent": 115,
    }
    # sicMosfet-only requirement fields stay valid (allowedSwitchTechnologies is a
    # requirement, not a datasheet constraint), but keep the doc self-consistent.
    module_doc["inputs"]["designRequirements"]["allowedSwitchTechnologies"] = ["siliconIgbt"]
    module_doc["module"]["manufacturerInfo"]["datasheetInfo"]["part"]["technology"] = "Si"
    assert_valid(sas_validator, module_doc)


def _igbt_module(module_doc):
    elec = _module_electrical(module_doc)
    elec["switchTechnology"] = "siliconIgbt"
    elec["switch"] = {
        "collectorEmitterVoltage": 1200,
        "collectorEmitterSaturation": 1.85,
        "continuousCollectorCurrent": 115,
    }
    module_doc["inputs"]["designRequirements"]["allowedSwitchTechnologies"] = ["siliconIgbt"]
    module_doc["module"]["manufacturerInfo"]["datasheetInfo"]["part"]["technology"] = "Si"
    return elec["switch"]


def test_igbt_collector_current_accepts_temperature_points(sas_validator, module_doc):
    _igbt_module(module_doc)["continuousCollectorCurrent"] = [
        {"value": 115, "temperature": 25},
        {"value": 70, "temperature": 100},
    ]
    assert_valid(sas_validator, module_doc)


# [{"value": 115}] (a point without temperature) left this list on 2026-12-30: the ruling "Optional on every point"
# makes it valid; it is asserted valid in test_point_without_temperature_accepted_reversed_base_cases.
@pytest.mark.parametrize("bad", [
    [],
    [{"temperature": 25}],
    [{"value": 115, "temperature": 25, "note": "x"}],
    [115],
    "115",
])
def test_igbt_collector_current_rejects_malformed_points(sas_validator, module_doc, bad):
    _igbt_module(module_doc)["continuousCollectorCurrent"] = bad
    assert_invalid(sas_validator, module_doc)


def test_module_ntc_fields_require_ntc_integrated(sas_validator, module_doc):
    del _module_electrical(module_doc)["ntcIntegrated"]
    assert_invalid(sas_validator, module_doc)


def test_module_electrical_unknown_field_rejected(sas_validator, module_doc):
    _module_electrical(module_doc)["bogus"] = 1
    assert_invalid(sas_validator, module_doc)


def test_module_part_subtype_mirrors_topology_enum(sas_validator, module_doc):
    module_doc["module"]["manufacturerInfo"]["datasheetInfo"]["part"]["subType"] = "nChannel"
    assert_invalid(sas_validator, module_doc)


def test_module_terminal_style_enum(sas_validator, module_doc):
    mech = module_doc["module"]["manufacturerInfo"]["datasheetInfo"]["mechanical"]
    mech["terminalStyle"] = "weldTab"
    assert_invalid(sas_validator, module_doc)


def test_module_design_requirements_seed_friendly(sas_validator, module_doc):
    # Only deviceType is required in the module requirements branch.
    module_doc["inputs"]["designRequirements"] = {"deviceType": "module"}
    assert_valid(sas_validator, module_doc)


def test_module_design_requirements_topology_enum(sas_validator, module_doc):
    module_doc["inputs"]["designRequirements"]["moduleTopology"] = "quadPack"
    assert_invalid(sas_validator, module_doc)


def test_module_topology_field_rejected_on_other_device_types(sas_validator, mosfet_doc):
    # moduleTopology belongs to the module branch only.
    mosfet_doc["inputs"]["designRequirements"]["moduleTopology"] = "halfBridge"
    assert_invalid(sas_validator, mosfet_doc)


# ---------------------------------------------------------------------------
# Multi-die MOSFET packages (SAS-RFC 0002)
# ---------------------------------------------------------------------------

def _mosfet_di(mosfet_doc):
    return mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]


def _die(name, r_ds_on, sub_type="nChannel"):
    return {
        "name": name,
        "subType": sub_type,
        "electrical": {
            "drainSourceVoltage": 30,
            "onResistance": {"maximum": r_ds_on},
            "continuousDrainCurrent": 10,
            "gateThresholdVoltage": {"nominal": 1.5},
            "totalGateCharge": 10e-9,
        },
    }


def _make_two_die(mosfet_doc, r1=0.095, r2=0.095):
    di = _mosfet_di(mosfet_doc)
    di.pop("electrical")
    di["part"]["dieConfiguration"] = "dual"
    di["dies"] = [_die("Q1", r1), _die("Q2", r2)]
    return mosfet_doc


def test_two_die_document_validates(sas_validator, mosfet_doc):
    assert_valid(sas_validator, _make_two_die(mosfet_doc, 0.0091, 0.0034))


def test_two_equal_die_validate_and_differ_from_single_die(sas_validator, mosfet_doc):
    """'Both die are 95 mOhm' and 'the part is 95 mOhm' must be different documents."""
    single = copy.deepcopy(mosfet_doc)
    single["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["onResistance"] = {"maximum": 0.095}
    assert_valid(sas_validator, single)
    dual = _make_two_die(mosfet_doc, 0.095, 0.095)
    assert_valid(sas_validator, dual)
    assert dual != single


def test_dual_die_configuration_forbids_package_electrical(sas_validator, mosfet_doc):
    """THE GATE: a package declaring two die cannot carry one die's R_DS(on) as the part's."""
    di = _mosfet_di(mosfet_doc)
    di["part"]["dieConfiguration"] = "dual"
    assert_invalid(sas_validator, mosfet_doc)


def test_electrical_and_dies_together_rejected(sas_validator, mosfet_doc):
    di = _mosfet_di(mosfet_doc)
    di["dies"] = [_die("Q1", 0.095), _die("Q2", 0.095)]
    assert_invalid(sas_validator, mosfet_doc)


def test_neither_electrical_nor_dies_rejected(sas_validator, mosfet_doc):
    _mosfet_di(mosfet_doc).pop("electrical")
    assert_invalid(sas_validator, mosfet_doc)


def test_dies_requires_at_least_two_entries(sas_validator, mosfet_doc):
    doc = _make_two_die(mosfet_doc)
    _mosfet_di(doc)["dies"] = _mosfet_di(doc)["dies"][:1]
    assert_invalid(sas_validator, doc)


def test_die_subtype_power_block_rejected(sas_validator, mosfet_doc):
    doc = _make_two_die(mosfet_doc)
    _mosfet_di(doc)["dies"][0]["subType"] = "powerBlock"
    assert_invalid(sas_validator, doc)


def test_die_requires_subtype_and_electrical(sas_validator, mosfet_doc):
    doc = _make_two_die(mosfet_doc)
    _mosfet_di(doc)["dies"][0].pop("subType")
    assert_invalid(sas_validator, doc)


def test_die_unknown_property_rejected(sas_validator, mosfet_doc):
    doc = _make_two_die(mosfet_doc)
    _mosfet_di(doc)["dies"][0]["onResistance"] = 0.095
    assert_invalid(sas_validator, doc)


def test_complementary_pair_carries_both_channel_types(sas_validator, mosfet_doc):
    di = _mosfet_di(mosfet_doc)
    di.pop("electrical")
    di["part"]["dieConfiguration"] = "complementary"
    di["part"]["internalConnection"] = "commonDrain"
    di["dies"] = [_die("Q1", 0.05, "nChannel"), _die("Q2", 0.09, "pChannel")]
    assert_valid(sas_validator, mosfet_doc)


def test_die_configuration_enum_closed(sas_validator, mosfet_doc):
    _mosfet_di(mosfet_doc)["part"]["dieConfiguration"] = "triple"
    assert_invalid(sas_validator, mosfet_doc)


def test_internal_connection_enum_closed(sas_validator, mosfet_doc):
    _mosfet_di(mosfet_doc)["part"]["internalConnection"] = "backToBack"
    assert_invalid(sas_validator, mosfet_doc)


def _full_bridge(mosfet_doc):
    """onsemi FDMQ8203: two N-channel and two P-channel die wired as an H-bridge."""
    di = _mosfet_di(mosfet_doc)
    di.pop("electrical", None)
    di["part"].update(dieConfiguration="array", internalConnection="fullBridge")
    di["part"].pop("subType", None)
    di["dies"] = [_die("Q1", 0.11, "nChannel"), _die("Q2", 0.19, "pChannel"),
                  _die("Q3", 0.19, "pChannel"), _die("Q4", 0.11, "nChannel")]
    return mosfet_doc


def test_mosfet_full_bridge_package(sas_validator, mosfet_doc):
    assert_valid(sas_validator, _full_bridge(mosfet_doc))


def test_mosfet_diode_bridge_word_rejected(sas_validator, mosfet_doc):
    """'bridge' is the diode rectifier; four MOSFET die are a 'fullBridge'."""
    doc = _full_bridge(mosfet_doc)
    _mosfet_di(doc)["part"]["internalConnection"] = "bridge"
    assert_invalid(sas_validator, doc)


def test_single_die_configuration_does_not_require_dies(sas_validator, mosfet_doc):
    _mosfet_di(mosfet_doc)["part"]["dieConfiguration"] = "single"
    assert_valid(sas_validator, mosfet_doc)


def test_multi_die_example_validates(sas_validator, multi_die_doc):
    assert_valid(sas_validator, multi_die_doc)


def test_multi_die_example_carries_no_package_electrical(sas_validator, multi_die_doc):
    """The example is the whole point: two die, no package-level electrical slot."""
    di = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]
    assert "electrical" not in di
    assert len(di["dies"]) == 2
    assert {d["electrical"]["onResistance"]["maximum"] for d in di["dies"]} == {0.00256, 0.00504}
    di["electrical"] = dict(di["dies"][0]["electrical"])
    assert_invalid(sas_validator, multi_die_doc)


def test_die_electrical_does_not_require_continuous_drain_current(sas_validator, mosfet_doc):
    """A continuous drain current is a PACKAGE rating: TI's power-block datasheets
    publish one operating current for both die, so requiring it per die would make
    the faithful record unwritable."""
    doc = _make_two_die(mosfet_doc, 0.0091, 0.0034)
    for die in _mosfet_di(doc)["dies"]:
        die["electrical"].pop("continuousDrainCurrent")
    assert_valid(sas_validator, doc)


def test_package_electrical_still_requires_continuous_drain_current(sas_validator, mosfet_doc):
    """The relaxation is scoped to dies[]: a single-die part still rates its I_D."""
    _mosfet_di(mosfet_doc)["electrical"].pop("continuousDrainCurrent")
    assert_invalid(sas_validator, mosfet_doc, contains="'continuousDrainCurrent' is a required property")


def test_module_switch_still_requires_continuous_drain_current(sas_validator, module_doc):
    """module.json $refs the mosfet electrical block; splitting out the base must
    not have loosened it there."""
    sw = module_doc["module"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["switch"]
    sw.pop("continuousDrainCurrent", None)
    assert_invalid(sas_validator, module_doc, contains="'continuousDrainCurrent' is a required property")


# ---------------------------------------------------------------------------
# TVS/ESD pulse-rating waveforms (SAS-RFC 0003, PEAS-RFC 0003 surgeWaveform)
# ---------------------------------------------------------------------------

@pytest.fixture
def tvs_doc():
    return _load(EXAMPLES_DIR / "05_tvs_ptvs1_022c_h.json")


def _tvs_electrical(doc):
    return doc["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"]


def test_tvs_example_validates(sas_validator, tvs_doc):
    assert_valid(sas_validator, tvs_doc)


def test_tvs_example_states_every_waveform(tvs_doc):
    el = _tvs_electrical(tvs_doc)
    assert el["peakPulseCurrentWaveform"] == "8/20"
    assert el["clampingWaveform"] == "8/20"
    assert el["clampingCurrent"] == el["peakPulseCurrent"]


@pytest.mark.parametrize("subtype, electrical", [
    # peakPulseCurrentWaveform without peakPulseCurrent (rating given as power)
    ("tvs", {"standoffVoltage": 5, "clampingVoltage": 9.8, "peakPulsePower": 350,
             "peakPulseCurrentWaveform": "8/20"}),
    # peakPulsePowerWaveform without peakPulsePower
    ("tvs", {"standoffVoltage": 5, "clampingVoltage": 9.8, "peakPulseCurrent": 20,
             "peakPulsePowerWaveform": "10/1000"}),
    # clampingWaveform without clampingVoltage (esd needs no V_C)
    ("esd", {"standoffVoltage": 5, "peakPulseCurrent": 20,
             "clampingWaveform": "TLP 100 ns"}),
])
def test_waveform_without_its_value_rejected(sas_validator, tvs_doc, subtype, electrical):
    tvs_doc["diode"]["manufacturerInfo"]["datasheetInfo"]["part"]["subType"] = subtype
    tvs_doc["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"] = electrical
    assert_invalid(sas_validator, tvs_doc, contains="is a dependency of")


def test_clamping_current_without_clamping_voltage_rejected(sas_validator, tvs_doc):
    el = _tvs_electrical(tvs_doc)
    del el["clampingVoltage"]
    del el["clampingWaveform"]
    tvs_doc["diode"]["manufacturerInfo"]["datasheetInfo"]["part"]["subType"] = "esd"
    assert_invalid(sas_validator, tvs_doc, contains="is a dependency of")


@pytest.mark.parametrize("field", [
    "peakPulseCurrentWaveform", "clampingWaveform",
])
@pytest.mark.parametrize("bad", ["8x20", "8/20us", "ISO 7637-2 pulse 1", "IEC 61000-4-2", ""])
def test_unknown_waveform_rejected(sas_validator, tvs_doc, field, bad):
    _tvs_electrical(tvs_doc)[field] = bad
    assert_invalid(sas_validator, tvs_doc, contains="is not one of")


def test_peak_pulse_power_waveform_unknown_rejected(sas_validator, tvs_doc):
    el = _tvs_electrical(tvs_doc)
    el["peakPulsePower"] = 350
    el["peakPulsePowerWaveform"] = "10/1000us"
    assert_invalid(sas_validator, tvs_doc, contains="is not one of")


def test_peak_pulse_power_waveform_accepted(sas_validator, tvs_doc):
    el = _tvs_electrical(tvs_doc)
    el["peakPulsePower"] = 350
    el["peakPulsePowerWaveform"] = "10/1000"
    assert_valid(sas_validator, tvs_doc)


def test_clamping_current_must_be_positive(sas_validator, tvs_doc):
    _tvs_electrical(tvs_doc)["clampingCurrent"] = 0
    assert_invalid(sas_validator, tvs_doc)


def test_pulse_values_without_waveform_still_valid(sas_validator, tvs_doc):
    """Absent waveform = not stated; the 14k legacy TVS/ESD rows stay valid."""
    el = _tvs_electrical(tvs_doc)
    for k in ("peakPulseCurrentWaveform", "clampingWaveform", "clampingCurrent"):
        del el[k]
    assert_valid(sas_validator, tvs_doc)


# ---------------------------------------------------------------------------
# Multi-die BJT packages: dies[] + matching[], gated like the MOSFET
# ---------------------------------------------------------------------------

@pytest.fixture
def bjt_pair_doc():
    return _load(EXAMPLES_DIR / "06_bjt_dual_matched_ssm2212.json")


def _bjt_di(doc):
    return doc["bjt"]["manufacturerInfo"]["datasheetInfo"]


def _bjt_single(doc):
    """The SSM2212 rewritten as a single-die record (package electrical, no dies/matching)."""
    di = _bjt_di(doc)
    di["electrical"] = copy.deepcopy(di.pop("dies")[0]["electrical"])
    di.pop("matching")
    di["part"].pop("dieConfiguration")
    return doc


def test_bjt_matched_pair_example_validates(sas_validator, bjt_pair_doc):
    assert_valid(sas_validator, bjt_pair_doc)


def test_bjt_matched_pair_example_is_per_die(bjt_pair_doc):
    di = _bjt_di(bjt_pair_doc)
    assert "electrical" not in di
    assert [d["name"] for d in di["dies"]] == ["Channel 1", "Channel 2"]
    assert di["matching"][0]["baseEmitterVoltageMatch"] == {"nominal": 1e-05, "maximum": 0.0002}


def test_bjt_single_die_record_still_valid(sas_validator, bjt_pair_doc):
    assert_valid(sas_validator, _bjt_single(bjt_pair_doc))


def test_bjt_dies_beside_package_electrical_rejected(sas_validator, bjt_pair_doc):
    di = _bjt_di(bjt_pair_doc)
    di["electrical"] = copy.deepcopy(di["dies"][0]["electrical"])
    assert_invalid(sas_validator, bjt_pair_doc)


def test_bjt_neither_electrical_nor_dies_rejected(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc).pop("dies")
    _bjt_di(bjt_pair_doc).pop("matching")
    assert_invalid(sas_validator, bjt_pair_doc)


def test_bjt_matching_requires_dies(sas_validator, bjt_pair_doc):
    doc = _bjt_single(bjt_pair_doc)
    _bjt_di(doc)["matching"] = [{"baseEmitterVoltageMatch": {"maximum": 2e-4}}]
    assert_invalid(sas_validator, doc, contains="'dies' is a required property")


def test_bjt_complementary_forbids_part_subtype(sas_validator, bjt_pair_doc):
    di = _bjt_di(bjt_pair_doc)
    di["part"]["dieConfiguration"] = "complementary"
    di["dies"][1]["subType"] = "pnp"
    assert_invalid(sas_validator, bjt_pair_doc)
    di["part"].pop("subType")
    assert_valid(sas_validator, bjt_pair_doc)


def test_bjt_matching_entry_needs_a_quantity(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["matching"] = [{"testCollectorCurrent": 1e-3}]
    assert_invalid(sas_validator, bjt_pair_doc)


def test_bjt_matching_unknown_field_rejected(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["matching"][0]["offsetVoltage"] = 1e-5
    assert_invalid(sas_validator, bjt_pair_doc, contains="unexpected")


def test_bjt_dies_requires_two_entries(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["dies"] = _bjt_di(bjt_pair_doc)["dies"][:1]
    assert_invalid(sas_validator, bjt_pair_doc, contains="is too short")


def test_bjt_die_requires_collector_current(sas_validator, bjt_pair_doc):
    """BJT duals print I_C per transistor, so the die keeps the single-part requirement."""
    _bjt_di(bjt_pair_doc)["dies"][0]["electrical"].pop("collectorCurrent")
    assert_invalid(sas_validator, bjt_pair_doc, contains="'collectorCurrent' is a required property")


def test_bjt_die_requires_polarity(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["dies"][0].pop("subType")
    assert_invalid(sas_validator, bjt_pair_doc, contains="'subType' is a required property")


def test_bjt_quad_as_array(sas_validator, bjt_pair_doc):
    di = _bjt_di(bjt_pair_doc)
    di["part"]["dieConfiguration"] = "array"
    di["dies"] = [dict(copy.deepcopy(di["dies"][0]), name=f"Q{i}") for i in range(1, 5)]
    assert_valid(sas_validator, bjt_pair_doc)


def test_bjt_die_configuration_quad_rejected(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["part"]["dieConfiguration"] = "quad"
    assert_invalid(sas_validator, bjt_pair_doc)


@pytest.mark.parametrize("cfg", ["dual", "complementary", "array"])
def test_bjt_multi_die_with_package_electrical_rejected(sas_validator, bjt_pair_doc, cfg):
    """The gate: a package declaring two or more die must describe them per die."""
    doc = _bjt_single(bjt_pair_doc)
    _bjt_di(doc)["part"]["dieConfiguration"] = cfg
    if cfg == "complementary":
        _bjt_di(doc)["part"].pop("subType")
    assert_invalid(sas_validator, doc, contains="'dies' is a required property")


@pytest.mark.parametrize("cfg", ["dual", "complementary", "array"])
def test_bjt_multi_die_with_dies_accepted(sas_validator, bjt_pair_doc, cfg):
    di = _bjt_di(bjt_pair_doc)
    di["part"]["dieConfiguration"] = cfg
    if cfg == "complementary":
        di["part"].pop("subType")
        di["dies"][1]["subType"] = "pnp"
    assert_valid(sas_validator, bjt_pair_doc)


@pytest.mark.parametrize("cfg", ["single", None])
def test_bjt_single_die_package_electrical_not_gated(sas_validator, bjt_pair_doc, cfg):
    doc = _bjt_single(bjt_pair_doc)
    if cfg:
        _bjt_di(doc)["part"]["dieConfiguration"] = cfg
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", ["commonEmitter", "commonBase", "commonCollector", "currentMirror", "independent"])
def test_bjt_internal_connection_bjt_words(sas_validator, bjt_pair_doc, value):
    _bjt_di(bjt_pair_doc)["part"]["internalConnection"] = value
    assert_valid(sas_validator, bjt_pair_doc)


@pytest.mark.parametrize("value", ["commonDrain", "commonSource", "halfBridge", "fullBridge", "commonCathode"])
def test_bjt_internal_connection_other_device_words_rejected(sas_validator, bjt_pair_doc, value):
    _bjt_di(bjt_pair_doc)["part"]["internalConnection"] = value
    assert_invalid(sas_validator, bjt_pair_doc)


def test_bjt_package_power_dissipation_beside_dies(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["packagePowerDissipation"] = 0.3
    assert_valid(sas_validator, bjt_pair_doc)


def test_bjt_package_power_dissipation_requires_dies(sas_validator, bjt_pair_doc):
    doc = _bjt_single(bjt_pair_doc)
    _bjt_di(doc)["packagePowerDissipation"] = 0.3
    assert_invalid(sas_validator, doc, contains="'dies' is a required property")


@pytest.mark.parametrize("field", ["voltageNoiseDensityFrequency", "voltageNoiseDensityCollectorCurrent"])
def test_bjt_noise_condition_requires_noise_value(sas_validator, bjt_pair_doc, field):
    el = _bjt_di(bjt_pair_doc)["dies"][0]["electrical"]
    el.pop("voltageNoiseDensity")
    for k in ("voltageNoiseDensityFrequency", "voltageNoiseDensityCollectorCurrent"):
        if k != field:
            el.pop(k)
    assert_invalid(sas_validator, bjt_pair_doc, contains="is a dependency of")


def test_bjt_old_noise_name_rejected(sas_validator, bjt_pair_doc):
    _bjt_di(bjt_pair_doc)["dies"][0]["electrical"]["noiseVoltageDensity"] = 8.5e-10
    assert_invalid(sas_validator, bjt_pair_doc, contains="unexpected")


def test_mosfet_array_requires_dies(sas_validator, mosfet_doc):
    """'array' joins the shared enum; on a MOSFET it is gated exactly like 'dual'."""
    _mosfet_di(mosfet_doc)["part"]["dieConfiguration"] = "array"
    assert_invalid(sas_validator, mosfet_doc, contains="'dies' is a required property")


@pytest.mark.parametrize("value", ["dual", "complementary", "array"])
def test_igbt_multi_die_configuration_rejected(sas_validator, value):
    doc = {"igbt": {"manufacturerInfo": {"name": "X", "datasheetInfo": {
        "part": {"partNumber": "X1", "technology": "Si", "dieConfiguration": value},
        "electrical": {"collectorEmitterVoltage": 1200, "collectorEmitterSaturation": 1.7,
                       "continuousCollectorCurrent": 40}}}}}
    assert_invalid(sas_validator, doc)
    doc["igbt"]["manufacturerInfo"]["datasheetInfo"]["part"]["dieConfiguration"] = "single"
    assert_valid(sas_validator, doc)


# ---------------------------------------------------------------------------
# Resistor-equipped ("pre-biased", "digital", BRT/RET) BJTs: electrical.biasResistors
# and the input-voltage fields. The presence of biasResistors is the only marker.
# ---------------------------------------------------------------------------

PREBIAS_KEYS = ("biasResistors", "inputOnVoltage", "inputOnVoltageVce", "inputOnVoltageIc",
                "inputOffVoltage", "inputOffVoltageVce", "inputOffVoltageIc", "inputVoltageMax",
                "inputReverseVoltageMax", "outputCurrentMax")


@pytest.fixture
def brt_pair_doc():
    return _load(EXAMPLES_DIR / "07_bjt_prebiased_dual_pumh11.json")


@pytest.fixture
def brt_single_doc(brt_pair_doc):
    """The PUMH11's TR1 block as a single-die record (package electrical)."""
    di = _bjt_di(brt_pair_doc)
    di["electrical"] = copy.deepcopy(di.pop("dies")[0]["electrical"])
    di.pop("packagePowerDissipation")
    di["part"].pop("dieConfiguration")
    di["part"].pop("internalConnection")
    di["mechanical"]["pinout"] = di["mechanical"]["pinout"][:3]
    return brt_pair_doc


def _brt_el(doc):
    return _bjt_di(doc)["electrical"]


def _plain(doc):
    for k in PREBIAS_KEYS:
        _brt_el(doc).pop(k, None)
    return doc


def test_brt_pair_example_validates(sas_validator, brt_pair_doc):
    assert_valid(sas_validator, brt_pair_doc)


def test_brt_pair_example_is_per_die(brt_pair_doc):
    di = _bjt_di(brt_pair_doc)
    assert "electrical" not in di
    for die in di["dies"]:
        br = die["electrical"]["biasResistors"]
        assert br["resistanceRatioDefinition"] == "R2/R1"
        # Nexperia prints VI(on) 'Min 2.5' (the guarantee) -> the distribution's maximum.
        assert die["electrical"]["inputOnVoltage"] == {"nominal": 1.8, "maximum": 2.5}
        assert die["electrical"]["inputOffVoltage"] == {"minimum": 0.8, "nominal": 1.1}


def test_brt_single_die_validates(sas_validator, brt_single_doc):
    assert_valid(sas_validator, brt_single_doc)
    _bjt_di(brt_single_doc)["part"]["dieConfiguration"] = "single"
    assert_valid(sas_validator, brt_single_doc)


def test_brt_plain_record_without_prebias_fields_valid(sas_validator, brt_single_doc):
    assert_valid(sas_validator, _plain(brt_single_doc))


@pytest.mark.parametrize("drop, missing", [
    ("resistanceRatioDefinition", "'resistanceRatioDefinition' is a dependency of 'resistanceRatio'"),
    ("baseEmitterResistance", "'baseEmitterResistance' is a dependency of 'resistanceRatio'"),
    ("resistanceRatio", "'resistanceRatio' is a dependency of 'resistanceRatioDefinition'"),
])
def test_brt_ratio_dependencies(sas_validator, brt_single_doc, drop, missing):
    _brt_el(brt_single_doc)["biasResistors"].pop(drop)
    assert_invalid(sas_validator, brt_single_doc, contains=missing)


def test_brt_ratio_direction_enum_closed(sas_validator, brt_single_doc):
    _brt_el(brt_single_doc)["biasResistors"]["resistanceRatioDefinition"] = "R1:R2"
    assert_invalid(sas_validator, brt_single_doc, contains="is not one of")


def test_brt_ratio_r1_over_r2_accepted(sas_validator, brt_single_doc):
    _brt_el(brt_single_doc)["biasResistors"]["resistanceRatioDefinition"] = "R1/R2"
    assert_valid(sas_validator, brt_single_doc)


def test_brt_empty_bias_resistors_rejected(sas_validator, brt_single_doc):
    """biasResistors needs R1 or R2 (anyOf): an empty block cannot mark a part as pre-biased."""
    _brt_el(brt_single_doc)["biasResistors"] = {}
    assert_invalid(sas_validator, brt_single_doc, contains="{} is not valid under any of the given schemas")


def test_brt_bias_resistors_closed(sas_validator, brt_single_doc):
    _brt_el(brt_single_doc)["biasResistors"]["tolerancePercent"] = 30
    assert_invalid(sas_validator, brt_single_doc, contains="'tolerancePercent' was unexpected")


def test_brt_r1_only_and_r2_only(sas_validator, brt_single_doc):
    el = _brt_el(brt_single_doc)
    el["biasResistors"] = {"baseResistance": {"minimum": 7000, "nominal": 10000, "maximum": 13000}}
    assert_valid(sas_validator, brt_single_doc)
    el["biasResistors"] = {"baseEmitterResistance": {"nominal": 10000}}
    assert_valid(sas_validator, brt_single_doc)


def test_brt_resistance_must_be_dimension(sas_validator, brt_single_doc):
    _brt_el(brt_single_doc)["biasResistors"]["baseResistance"] = 10000
    assert_invalid(sas_validator, brt_single_doc, contains="is not of type 'object'")


@pytest.mark.parametrize("field, value", [
    ("inputOnVoltage", {"nominal": 1.8, "maximum": 2.5}),
    ("inputOffVoltage", {"minimum": 0.8}),
    ("inputVoltageMax", 40),
    ("inputReverseVoltageMax", 10),
    ("outputCurrentMax", 0.05),
])
def test_brt_input_fields_require_bias_resistors(sas_validator, brt_single_doc, field, value):
    doc = _plain(brt_single_doc)
    _brt_el(doc)[field] = value
    assert_invalid(sas_validator, doc, contains=f"'biasResistors' is a dependency of '{field}'")


@pytest.mark.parametrize("cond, value", [
    ("inputOnVoltageVce", "inputOnVoltage"), ("inputOnVoltageIc", "inputOnVoltage"),
    ("inputOffVoltageVce", "inputOffVoltage"), ("inputOffVoltageIc", "inputOffVoltage"),
])
def test_brt_condition_requires_its_voltage(sas_validator, brt_single_doc, cond, value):
    el = _brt_el(brt_single_doc)
    el.pop(value)
    for k in (value + "Vce", value + "Ic"):
        if k != cond:
            el.pop(k)
    assert_invalid(sas_validator, brt_single_doc, contains=f"'{value}' is a dependency of '{cond}'")


def test_brt_input_voltage_shapes(sas_validator, brt_single_doc):
    el = _brt_el(brt_single_doc)
    el["inputOnVoltageVce"] = 0
    assert_invalid(sas_validator, brt_single_doc, contains="less than or equal to the minimum")
    el["inputOnVoltageVce"] = 0.3
    el["inputOnVoltage"] = 2.5
    assert_invalid(sas_validator, brt_single_doc, contains="is not of type 'object'")


@pytest.mark.parametrize("cfg", ["dual", "complementary", "array"])
def test_brt_multi_die_forbids_package_bias_resistors(sas_validator, brt_single_doc, cfg):
    di = _bjt_di(brt_single_doc)
    di["part"]["dieConfiguration"] = cfg
    if cfg == "complementary":
        di["part"].pop("subType")
    assert_invalid(sas_validator, brt_single_doc, contains="'dies' is a required property")


def test_brt_multi_die_plain_package_block_rejected(sas_validator, brt_single_doc):
    doc = _plain(brt_single_doc)
    _bjt_di(doc)["part"]["dieConfiguration"] = "dual"
    assert_invalid(sas_validator, doc, contains="'dies' is a required property")


def test_brt_mixed_pair(sas_validator, brt_pair_doc):
    for k in PREBIAS_KEYS:
        _bjt_di(brt_pair_doc)["dies"][1]["electrical"].pop(k, None)
    assert_valid(sas_validator, brt_pair_doc)


def test_brt_complementary_pair_with_different_resistors(sas_validator, brt_pair_doc):
    di = _bjt_di(brt_pair_doc)
    di["part"]["dieConfiguration"] = "complementary"
    di["part"].pop("subType")
    di["dies"][1]["subType"] = "pnp"
    di["dies"][1]["electrical"]["biasResistors"] = {
        "baseResistance": {"minimum": 7000, "nominal": 10000, "maximum": 13000},
        "baseEmitterResistance": {"nominal": 47000},
        "resistanceRatio": {"minimum": 3.7, "nominal": 4.7, "maximum": 5.7},
        "resistanceRatioDefinition": "R2/R1"}
    assert_valid(sas_validator, brt_pair_doc)


def test_brt_bias_resistors_outside_electrical_rejected(sas_validator, brt_pair_doc):
    di = _bjt_di(brt_pair_doc)
    br = copy.deepcopy(di["dies"][0]["electrical"]["biasResistors"])
    di["dies"][0]["biasResistors"] = br
    assert_invalid(sas_validator, brt_pair_doc, contains="'biasResistors' was unexpected")
    di["dies"][0].pop("biasResistors")
    di["biasResistors"] = br
    assert_invalid(sas_validator, brt_pair_doc, contains="'biasResistors' was unexpected")


def test_common_emitter_pair_may_share_a_pin(sas_validator, brt_pair_doc):
    """A shared emitter pin is listed by both die (dieBase.pins); the schema does not forbid it."""
    di = _bjt_di(brt_pair_doc)
    di["part"]["internalConnection"] = "commonEmitter"
    di["dies"][0]["pins"] = ["1", "2", "6"]
    di["dies"][1]["pins"] = ["1", "3", "5"]
    assert_valid(sas_validator, brt_pair_doc)


# ---------------------------------------------------------------------------
# Thyristor / JFET / optocoupler kinds (2026-10)
# ---------------------------------------------------------------------------

NEW_KIND_EXAMPLES = {
    "08_thyristor_scr_bt151_500r.json": "thyristor",
    "09_thyristor_triac_bta16_600b.json": "thyristor",
    "10_thyristor_protector_tisp4350h3bj.json": "thyristor",
    "11_optocoupler_vo617a_3.json": "optocoupler",
    "12_jfet_jfe150.json": "jfet",
    "21_rftransistor_mrf101an.json": "rfTransistor",
    "32_thyristor_quadrac_q4006lttp.json": "thyristor",
    "33_thyristor_quadrac_alternistor_q6015lthtp.json": "thyristor",
}


def _ex(name):
    return _load(EXAMPLES_DIR / name)


def _di(doc):
    return doc[next(iter(doc))]["manufacturerInfo"]["datasheetInfo"]


def assert_invalid_deep(validator, doc, contains):
    """Like assert_invalid, but also searches the nested oneOf/anyOf branch errors, where the
    reason a body fails a kind's rule actually lives."""
    errs = list(validator.iter_errors(doc))
    assert errs, "expected invalid, got no errors"
    msgs, stack = [], list(errs)
    while stack:
        e = stack.pop()
        msgs.append(e.message)
        stack.extend(e.context or [])
    assert any(contains in m for m in msgs), f"expected an error containing {contains!r}"


@pytest.mark.parametrize("name, kind", NEW_KIND_EXAMPLES.items())
def test_new_kind_example_validates(sas_validator, name, kind):
    doc = _ex(name)
    assert list(doc) == [kind]
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("kind", ["thyristor", "jfet", "optocoupler", "rfTransistor"])
def test_new_kind_seed_valid(sas_validator, kind):
    assert_valid(sas_validator, {kind: {}})


def test_two_new_kinds_in_one_document_rejected(sas_validator):
    doc = {"thyristor": _ex("08_thyristor_scr_bt151_500r.json")["thyristor"],
           "jfet": _ex("12_jfet_jfe150.json")["jfet"]}
    assert_invalid(sas_validator, doc, contains="is valid under each of")


def test_thyristor_subtype_closed(sas_validator):
    doc = _ex("08_thyristor_scr_bt151_500r.json")
    _di(doc)["part"]["subType"] = "tvs"
    assert_invalid(sas_validator, doc, contains="is not one of")


def test_quadrant_ratings_are_triac_only(sas_validator):
    doc = _ex("08_thyristor_scr_bt151_500r.json")
    _di(doc)["electrical"]["quadrantRatings"] = [{"quadrant": "Q1", "gateTriggerCurrent": {"maximum": 0.015}}]
    assert_invalid(sas_validator, doc, contains="should not be valid under")


def test_triac_requires_rms_on_state_current(sas_validator):
    doc = _ex("09_thyristor_triac_bta16_600b.json")
    _di(doc)["electrical"].pop("rmsOnStateCurrent")
    assert_invalid(sas_validator, doc, contains="'rmsOnStateCurrent' is a required property")


def test_triac_pinout_uses_main_terminals(sas_validator):
    doc = _ex("09_thyristor_triac_bta16_600b.json")
    funcs = {p.get("function") for p in _di(doc)["mechanical"]["pinout"]}
    assert {"mainTerminal1", "mainTerminal2", "gate"} <= funcs


def test_surge_protector_requires_peak_pulse_currents(sas_validator):
    doc = _ex("10_thyristor_protector_tisp4350h3bj.json")
    _di(doc)["electrical"].pop("peakPulseCurrents")
    assert_invalid(sas_validator, doc, contains="'peakPulseCurrents' is a required property")


def test_protector_example_keeps_every_printed_waveform():
    doc = _ex("10_thyristor_protector_tisp4350h3bj.json")
    wf = [r["waveform"] for r in _di(doc)["electrical"]["peakPulseCurrents"]]
    assert {"5/310", "5/200", "0.2/310"} <= set(wf)


def test_impulse_rating_requires_its_waveform(sas_validator):
    doc = _ex("10_thyristor_protector_tisp4350h3bj.json")
    _di(doc)["electrical"]["peakPulseCurrents"].append({"current": 100})
    assert_invalid(sas_validator, doc, contains="'waveform' is a required property")


@pytest.mark.parametrize("bad", ["10x1000", "10/1000us", ""])
def test_impulse_rating_unknown_waveform_rejected(sas_validator, bad):
    doc = _ex("10_thyristor_protector_tisp4350h3bj.json")
    _di(doc)["electrical"]["peakPulseCurrents"][0]["waveform"] = bad
    assert_invalid(sas_validator, doc, contains="is not one of")


def test_surge_on_state_current_requires_shape(sas_validator):
    doc = _ex("08_thyristor_scr_bt151_500r.json")
    _di(doc)["electrical"]["surgeOnStateCurrent"][0].pop("shape")
    assert_invalid(sas_validator, doc, contains="'shape' is a required property")


def test_isolation_capacitance_requires_isolation_voltage(sas_validator):
    doc = _ex("08_thyristor_scr_bt151_500r.json")
    _di(doc)["electrical"]["isolationCapacitance"] = 1e-11
    assert_invalid(sas_validator, doc, contains="'isolationVoltage' is a dependency")


def test_dual_thyristor_requires_dies(sas_validator):
    doc = _ex("08_thyristor_scr_bt151_500r.json")
    _di(doc)["part"]["dieConfiguration"] = "dual"
    assert_invalid(sas_validator, doc, contains="'dies' is a required property")


def _dual_protector():
    """Synthetic STRUCTURE fixture (not a catalogue part): two copies of the TISP die block."""
    doc = _ex("10_thyristor_protector_tisp4350h3bj.json")
    di = _di(doc)
    di["part"]["dieConfiguration"] = "dual"
    di["dies"] = [{"name": n, "electrical": copy.deepcopy(di["electrical"])} for n in ("line A", "line B")]
    return doc


def test_dual_protector_described_per_die(sas_validator):
    doc = _dual_protector()
    _di(doc).pop("electrical")
    assert_valid(sas_validator, doc)


def test_thyristor_dies_beside_package_electrical_rejected(sas_validator):
    assert_invalid_deep(sas_validator, _dual_protector(), contains="should not be valid under")


# Quadrac: a triac with a trigger diac built into its gate lead (electrical.integratedTriggerDiac)

QUADRAC = "32_thyristor_quadrac_q4006lttp.json"


def _diac(doc):
    return _di(doc)["electrical"]["integratedTriggerDiac"]


@pytest.mark.parametrize("name", [n for n in NEW_KIND_EXAMPLES if "_quadrac_" in n])
def test_quadrac_example_is_told_apart_from_a_plain_triac(name):
    di = _di(_ex(name))
    assert di["part"]["subType"] == "triac"
    assert di["electrical"]["integratedTriggerDiac"]["breakoverVoltage"] == {"minimum": 33, "maximum": 43}
    assert "integratedTriggerDiac" not in _di(_ex("09_thyristor_triac_bta16_600b.json"))["electrical"]


@pytest.mark.parametrize("member", ["scr", "sidac", "diac", "surgeProtector"])
def test_trigger_diac_is_triac_only(sas_validator, member):
    doc = _ex(QUADRAC)
    _di(doc)["part"]["subType"] = member
    assert_invalid(sas_validator, doc, contains="'triac' was expected")


def test_trigger_diac_requires_the_part_to_say_triac(sas_validator):
    doc = _ex(QUADRAC)
    _di(doc)["part"].pop("subType")
    assert_invalid(sas_validator, doc, contains="'subType' is a required property")
    _di(doc)["electrical"].pop("integratedTriggerDiac")
    assert_valid(sas_validator, doc)          # without the block subType stays optional


def test_trigger_diac_requires_its_breakover_voltage(sas_validator):
    doc = _ex(QUADRAC)
    _diac(doc).pop("breakoverVoltage")
    _diac(doc)["breakoverVoltageSymmetry"] = {"maximum": 3}
    assert_invalid(sas_validator, doc, contains="'breakoverVoltage' is a required property")


@pytest.mark.parametrize("field, value", [("breakoverVoltageSymmetry", {"maximum": 3}),
                                          ("breakoverCurrent", {"maximum": 25e-6}),
                                          ("breakbackVoltage", {"minimum": 5})])
def test_trigger_diac_optional_figures(sas_validator, field, value):
    """Synthetic STRUCTURE fixture: the bounds are not printed on the product page."""
    doc = _ex(QUADRAC)
    _diac(doc)[field] = value
    assert_valid(sas_validator, doc)
    _diac(doc)[field] = 5                     # a bare number is not a dimensionWithTolerance
    assert_invalid(sas_validator, doc, contains="is not of type 'object'")


def test_trigger_diac_breakover_voltage_is_a_dimension(sas_validator):
    doc = _ex(QUADRAC)
    _diac(doc)["breakoverVoltage"] = 38
    assert_invalid(sas_validator, doc, contains="is not of type 'object'")


def test_trigger_diac_must_be_an_object(sas_validator):
    doc = _ex(QUADRAC)
    _di(doc)["electrical"]["integratedTriggerDiac"] = True
    assert_invalid(sas_validator, doc, contains="is not of type 'object'")


def test_trigger_diac_closed(sas_validator):
    doc = _ex(QUADRAC)
    _diac(doc)["gateTriggerCurrent"] = {"maximum": 0.05}
    assert_invalid(sas_validator, doc, contains="Additional properties are not allowed")


@pytest.mark.parametrize("field", ["breakoverVoltage", "breakoverCurrent", "breakbackVoltage"])
def test_diac_figures_refused_on_the_main_terminals_of_a_quadrac(sas_validator, field):
    doc = _ex(QUADRAC)
    _di(doc)["electrical"][field] = {"maximum": 43}
    assert_invalid(sas_validator, doc, contains="should not be valid under")
    _di(doc)["electrical"].pop("integratedTriggerDiac")
    assert_valid(sas_validator, doc)          # the rule acts only beside the block


def test_jfet_requires_a_drain_voltage_rating(sas_validator):
    doc = _ex("12_jfet_jfe150.json")
    el = _di(doc)["electrical"]
    el.pop("drainSourceVoltage")
    assert_valid(sas_validator, doc)          # V_DG alone is enough (small-signal JFETs)
    el.pop("gateDrainVoltageMax")
    assert_invalid_deep(sas_validator, doc, contains="is a required property")


def _dual_jfet():
    """Synthetic STRUCTURE fixture: the JFE150 die block twice, with one matching spec."""
    doc = _ex("12_jfet_jfe150.json")
    di = _di(doc)
    di["part"]["dieConfiguration"] = "dual"
    di["dies"] = [{"name": n, "electrical": copy.deepcopy(di["electrical"])} for n in ("Q1", "Q2")]
    di.pop("electrical")
    di["matching"] = [{"gateSourceVoltageMatch": {"maximum": 0.02}, "testDrainCurrent": 1e-3}]
    return doc


def test_dual_jfet_with_matching_valid(sas_validator):
    assert_valid(sas_validator, _dual_jfet())


def test_jfet_matching_requires_dies(sas_validator):
    doc = _ex("12_jfet_jfe150.json")
    _di(doc)["matching"] = [{"gateSourceVoltageMatch": {"maximum": 0.02}}]
    assert_invalid(sas_validator, doc, contains="'dies' is a required property")


def test_jfet_internal_connection_narrowed(sas_validator):
    doc = _dual_jfet()
    _di(doc)["part"]["internalConnection"] = "commonSource"
    assert_invalid(sas_validator, doc, contains="is not one of")


def test_jfet_matching_entry_needs_a_quantity(sas_validator):
    doc = _dual_jfet()
    _di(doc)["matching"] = [{"testDrainCurrent": 1e-3}]
    assert_invalid_deep(sas_validator, doc, contains="is a required property")


def test_optocoupler_requires_isolation_voltage(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    _di(doc)["electrical"]["isolation"].pop("withstandVoltageRms")
    assert_invalid(sas_validator, doc, contains="'withstandVoltageRms' is a required property")


def test_optocoupler_requires_electrical(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    _di(doc).pop("electrical")
    assert_invalid(sas_validator, doc, contains="'electrical' is a required property")


def test_phototransistor_requires_ctr(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    el = _di(doc)["electrical"]
    for k in ("currentTransferRatio", "currentTransferRatioForwardCurrent", "currentTransferRatioVce"):
        el.pop(k)
    assert_invalid(sas_validator, doc, contains="'currentTransferRatio' is a required property")


def test_bipolar_output_fields_refused_on_logic_output(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    _di(doc)["part"]["subType"] = "logicOutput"
    assert_invalid(sas_validator, doc, contains="should not be valid under")


def test_zero_crossing_is_photothyristor_only(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    _di(doc)["electrical"]["zeroCrossing"] = True
    assert_invalid(sas_validator, doc, contains="should not be valid under")


def test_optocoupler_has_no_die_configuration(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    _di(doc)["part"]["dieConfiguration"] = "dual"
    assert_invalid(sas_validator, doc, contains="should not be valid under {}")


def test_optocoupler_isolation_is_the_shared_peas_block(sas_validator):
    doc = _ex("11_optocoupler_vo617a_3.json")
    _di(doc)["electrical"]["isolation"]["isolationVoltage"] = 5300
    assert_invalid(sas_validator, doc, contains="'isolationVoltage' was unexpected")


def test_optocoupler_ctr_is_a_fraction_in_the_example():
    """CTR is stored as a fraction (100 % = 1.0); the schema cannot tell percent from fraction,
    so the ingest gate bounds it. The example must follow the rule."""
    ctr = _di(_ex("11_optocoupler_vo617a_3.json"))["electrical"]["currentTransferRatio"]
    assert ctr == {"minimum": 1.0, "maximum": 2.0}


@pytest.mark.parametrize("kind, extra", [
    ("thyristor", {"thyristorType": "triac", "ratedOffStateVoltage": 600}),
    ("jfet", {"channel": "nChannel", "ratedDrainSourceVoltage": 30}),
    ("optocoupler", {"outputType": "phototransistor", "minimumIsolationVoltage": 5000,
                     "role": "isolatedFeedback"}),
])
def test_design_requirements_new_kinds(sas_validator, mosfet_doc, kind, extra):
    mosfet_doc["inputs"]["designRequirements"] = {"deviceType": kind, **extra}
    assert_valid(sas_validator, mosfet_doc)


def test_design_requirements_thyristor_type_anchored(sas_validator, mosfet_doc):
    mosfet_doc["inputs"]["designRequirements"] = {"deviceType": "thyristor", "thyristorType": "tvs"}
    assert_invalid_deep(sas_validator, mosfet_doc, contains="is not one of")


# ---------------------------------------------------------------------------
# MOSFET ambient-temperature (T_A) ratings: electrical.ambientRatings[]
# ---------------------------------------------------------------------------

AMBIENT_EXAMPLES = ("13_mosfet_ambient_only_si4896dy.json",
                    "14_mosfet_ambient_single_column_si3440dv.json",
                    "15_mosfet_case_and_ambient_si7450dp.json",
                    "16_mosfet_junction_held_csd13302w.json")


def _mel(doc):
    return doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"]


@pytest.mark.parametrize("name", AMBIENT_EXAMPLES)
def test_ambient_example_validates(sas_validator, name):
    assert_valid(sas_validator, _ex(name))


def test_ambient_only_part_needs_no_case_current(sas_validator):
    """SO-8 / SOT-23 / TSOP-6 parts print I_D only at T_A: an ambient point with I_D stands in
    for the case-referred continuousDrainCurrent."""
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    assert "continuousDrainCurrent" not in _mel(doc)
    assert_valid(sas_validator, doc)


def test_ambient_block_without_any_current_does_not_satisfy_the_rule(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    for r in _mel(doc)["ambientRatings"]:
        for p in r["points"]:
            p.pop("continuousDrainCurrent", None)
    assert_invalid(sas_validator, doc, contains="'continuousDrainCurrent' is a required property")


def test_case_rated_part_without_ambient_block_is_unchanged(sas_validator):
    doc = _ex("15_mosfet_case_and_ambient_si7450dp.json")
    _mel(doc).pop("ambientRatings")
    assert_valid(sas_validator, doc)
    _mel(doc).pop("continuousDrainCurrent")
    assert_invalid(sas_validator, doc, contains="'continuousDrainCurrent' is a required property")


def test_ambient_transient_rating_requires_duration(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    _mel(doc)["ambientRatings"][0].pop("duration")
    assert_invalid_deep(sas_validator, doc, contains="'duration' is a required property")


def test_ambient_steady_state_rating_rejects_duration(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    _mel(doc)["ambientRatings"][1]["duration"] = 10
    assert_invalid(sas_validator, doc)


def test_ambient_point_requires_a_rating(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    _mel(doc)["ambientRatings"][0]["points"].append({"ambientTemperature": 85})
    assert_invalid(sas_validator, doc)


def test_ambient_unstated_time_base_is_storable(sas_validator):
    """Si3440DV prints one LIMIT column with no duration: timeBase stays absent, never inferred."""
    doc = _ex("14_mosfet_ambient_single_column_si3440dv.json")
    assert "timeBase" not in _mel(doc)["ambientRatings"][0]
    assert_valid(sas_validator, doc)


# ---------------------------------------------------------------------------
# Junction condition on an ambient point: ambientRatingPoint.junctionTemperature
# ---------------------------------------------------------------------------

JUNCTION_EXAMPLE = "16_mosfet_junction_held_csd13302w.json"


def _jpoint(doc):
    """The CSD13302W I_D point: T_A 25, junction held at 105 degC."""
    return _mel(doc)["ambientRatings"][0]["points"][0]


def test_junction_example_carries_the_condition_on_the_point():
    doc = _ex(JUNCTION_EXAMPLE)
    assert _jpoint(doc) == {"ambientTemperature": 25, "junctionTemperature": 105,
                            "continuousDrainCurrent": 1.6}
    assert "continuousDrainCurrent" not in _mel(doc)


def test_junction_held_point_is_allowed(sas_validator):
    """TI's footnote 'Device operating at a temperature of 105 C' is stored on the I_D point."""
    assert_valid(sas_validator, _ex(JUNCTION_EXAMPLE))


def test_junction_held_point_stands_in_for_the_case_current(sas_validator):
    doc = _ex(JUNCTION_EXAMPLE)
    _mel(doc)["ambientRatings"].pop(0)
    assert_invalid(sas_validator, doc, contains="'continuousDrainCurrent' is a required property")


def test_junction_condition_on_a_die_point_is_allowed(sas_validator):
    """Per-die ambient ratings take the same point shape (electricalBase scope)."""
    doc = _ex("04_mosfet_dual_iaucn04s7l025ah.json")
    die = doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]
    die["electrical"]["ambientRatings"] = [
        {"points": [{"ambientTemperature": 25, "junctionTemperature": 105,
                     "continuousDrainCurrent": 1.0}]}]
    assert_valid(sas_validator, doc)


def test_same_heading_split_by_junction_condition_is_valid(sas_validator):
    """One 'T_A = 25 C' heading: I_D held at 105 C and P_D at T_j(max) are separate points."""
    doc = _ex(JUNCTION_EXAMPLE)
    _mel(doc)["ambientRatings"][0]["points"].append(
        {"ambientTemperature": 25, "continuousDrainCurrent": 2.0})
    assert_valid(sas_validator, doc)
    _mel(doc)["ambientRatings"][0]["points"][1] = dict(_jpoint(doc))
    assert_invalid_deep(sas_validator, doc, contains="has non-unique elements")


@pytest.mark.parametrize("bad", ["105 C", None, True])
def test_junction_temperature_must_be_a_number(sas_validator, bad):
    doc = _ex(JUNCTION_EXAMPLE)
    _jpoint(doc)["junctionTemperature"] = bad
    assert_invalid_deep(sas_validator, doc, contains="is not of type 'number'")


def test_junction_temperature_is_rejected_on_the_header(sas_validator):
    doc = _ex(JUNCTION_EXAMPLE)
    entry = _mel(doc)["ambientRatings"][0]
    entry["junctionTemperature"] = entry["points"][0].pop("junctionTemperature")
    assert_invalid_deep(sas_validator, doc, contains="'junctionTemperature' was unexpected")


def test_junction_temperature_is_rejected_on_case_referred_electrical(sas_validator):
    doc = _ex("15_mosfet_case_and_ambient_si7450dp.json")
    _mel(doc)["junctionTemperature"] = 105
    assert_invalid_deep(sas_validator, doc, contains="'junctionTemperature' was unexpected")


def test_junction_temperature_alone_is_not_a_rating(sas_validator):
    doc = _ex(JUNCTION_EXAMPLE)
    _mel(doc)["ambientRatings"][0]["points"] = [
        {"ambientTemperature": 25, "junctionTemperature": 105}]
    assert_invalid(sas_validator, doc, contains="'continuousDrainCurrent' is a required property")


# ---------------------------------------------------------------------------
# TVS/ESD clamping direction (electrical.polarity)
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("value", ["unidirectional", "bidirectional"])
def test_tvs_polarity_accepted(sas_validator, tvs_doc, value):
    _tvs_electrical(tvs_doc)["polarity"] = value
    assert_valid(sas_validator, tvs_doc)


@pytest.mark.parametrize("bad", ["bi", "Bidirectional", "uni", "CA", ""])
def test_tvs_polarity_unknown_rejected(sas_validator, tvs_doc, bad):
    _tvs_electrical(tvs_doc)["polarity"] = bad
    assert_invalid(sas_validator, tvs_doc, contains="is not one of")


def test_tvs_polarity_absent_still_valid(sas_validator, tvs_doc):
    """Absent = not stated; existing TVS/ESD rows without it stay valid."""
    assert "polarity" not in _tvs_electrical(tvs_doc)
    assert_valid(sas_validator, tvs_doc)


# ---------------------------------------------------------------------------
# LED kind (Alf 2026-11-29 approval, TAS/docs/proposals/2026-11-29-leds.md)
# ---------------------------------------------------------------------------

LED_EXAMPLE = "17_led_ir_vsmb10941x01.json"


def test_led_example_validates(sas_validator):
    doc = _ex(LED_EXAMPLE)
    assert list(doc) == ["led"]
    assert_valid(sas_validator, doc)


def test_led_seed_valid(sas_validator):
    assert_valid(sas_validator, {"led": {}})


def test_led_requires_emitters(sas_validator):
    doc = _ex(LED_EXAMPLE)
    del _di(doc)["emitters"]
    assert_invalid_deep(sas_validator, doc, contains="'emitters' is a required property")


def test_led_part_rejects_the_shared_sas_technology(sas_validator):
    # led.json composes PEAS datasheetInfoPartBase, not the SAS part (Si/SiC/GaN/GaAs/Ge technology).
    doc = _ex(LED_EXAMPLE)
    _di(doc)["part"]["technology"] = "GaAs"
    assert_invalid_deep(sas_validator, doc, contains="Unevaluated properties are not allowed")


def test_led_half_intensity_angle_is_degrees_off_axis(sas_validator):
    # The full viewing angle 2*phi can reach 180+; the stored half angle phi cannot exceed 180.
    doc = _ex(LED_EXAMPLE)
    _di(doc)["emitters"][0]["optical"]["halfIntensityAngle"] = 200
    assert_invalid_deep(sas_validator, doc, contains="200 is greater than the maximum of 180")


def test_led_and_diode_in_one_document_rejected(sas_validator):
    doc = {"led": _ex(LED_EXAMPLE)["led"], "diode": _ex("02_diode_stps30l60ct.json")["diode"]}
    assert_invalid(sas_validator, doc, contains="is valid under each of")



# --- Bridge rectifier: internalConnection 'bridge' (Alf 2026-12-01 approval) ---

def _diode_di(doc):
    return doc["diode"]["manufacturerInfo"]["datasheetInfo"]


def _make_bridge(doc):
    di = _diode_di(doc)
    di["part"]["dieConfiguration"] = "array"
    di["part"]["internalConnection"] = "bridge"
    di["electrical"]["numberOfElements"] = 4
    di["electrical"]["rectifiedOutputCurrent"] = 4.0
    return doc


def test_bridge_rectifier_validates(sas_validator, diode_doc):
    assert_valid(sas_validator, _make_bridge(diode_doc))


def test_bridge_must_declare_array(sas_validator, diode_doc):
    di = _diode_di(_make_bridge(diode_doc))
    di["part"].pop("dieConfiguration")
    di["electrical"].pop("numberOfElements")
    assert_invalid(sas_validator, diode_doc)


def test_bridge_count_is_four(sas_validator, diode_doc):
    _diode_di(_make_bridge(diode_doc))["electrical"]["numberOfElements"] = 6
    assert_invalid(sas_validator, diode_doc)


def test_bridge_is_diode_only(sas_validator, mosfet_doc):
    _mosfet_di(mosfet_doc)["part"]["internalConnection"] = "bridge"
    assert_invalid(sas_validator, mosfet_doc)


# --- Bridge output current (Alf 2026-12-01: SAS proposal bridge-rectified-output-current.md) ---

def test_bridge_without_per_diode_forward_current_validates(sas_validator, diode_doc):
    _diode_di(_make_bridge(diode_doc))["electrical"].pop("forwardCurrent", None)
    assert_valid(sas_validator, diode_doc)


def test_bridge_requires_rectified_output_current(sas_validator, diode_doc):
    el = _diode_di(_make_bridge(diode_doc))["electrical"]
    el.pop("rectifiedOutputCurrent")
    assert "forwardCurrent" in el  # a per-diode figure alone does not replace the printed output current
    assert_invalid(sas_validator, diode_doc)


def test_rectified_output_current_is_bridge_only(sas_validator, diode_doc):
    _diode_di(diode_doc)["electrical"]["rectifiedOutputCurrent"] = 4.0
    assert_invalid(sas_validator, diode_doc)


def test_rectifier_still_requires_forward_current(sas_validator, diode_doc):
    _diode_di(diode_doc)["electrical"].pop("forwardCurrent")
    assert_invalid(sas_validator, diode_doc)


# ---------------------------------------------------------------------------
# Reverse-recovery test conditions: reverseRecoveryTestConditions (Alf 2026-12-06 approval, S6)
# utils.json#/$defs/reverseRecoveryTestConditions, referenced from mosfet electricalBase and
# diode electrical; dependentSchemas: present only beside reverseRecoveryCharge or -Time.
# The numbers below are synthetic test values, not datasheet data.
# ---------------------------------------------------------------------------

RR_ALL_FOUR = {
    "forwardCurrent": 100.0,
    "currentSlope": 1e8,
    "reverseVoltage": 50.0,
    "junctionTemperature": 25,
}


def _rr_mosfet(doc, conditions, *, drop=()):
    el = _mosfet_di(doc)["electrical"]
    el["reverseRecoveryTestConditions"] = conditions
    for key in drop:
        el.pop(key, None)
    return doc


def _rr_diode(doc, conditions, *, qrr=True, trr=False):
    el = _diode_di(doc)["electrical"]
    if qrr:
        el["reverseRecoveryCharge"] = 2.0e-8
    if trr:
        el["reverseRecoveryTime"] = {"nominal": 3.5e-8}
    el["reverseRecoveryTestConditions"] = conditions
    return doc


def test_rr_conditions_on_mosfet_valid(sas_validator, mosfet_doc):
    assert "reverseRecoveryCharge" in _mosfet_di(mosfet_doc)["electrical"]
    assert_valid(sas_validator, _rr_mosfet(mosfet_doc, dict(RR_ALL_FOUR)))


def test_rr_conditions_on_diode_valid(sas_validator, diode_doc):
    conditions = {"forwardCurrent": 1.0, "currentSlope": 5e7, "reverseVoltage": 30.0}
    assert_valid(sas_validator, _rr_diode(diode_doc, conditions))


def test_rr_conditions_beside_trr_only_valid(sas_validator, diode_doc):
    _rr_diode(diode_doc, {"forwardCurrent": 1.0}, qrr=False, trr=True)
    assert_valid(sas_validator, diode_doc)


def test_rr_conditions_on_a_die_valid(sas_validator, multi_die_doc):
    el = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]["electrical"]
    el["reverseRecoveryCharge"] = 1.2e-8
    el["reverseRecoveryTestConditions"] = {"forwardCurrent": 20.0, "currentSlope": 1e8}
    assert_valid(sas_validator, multi_die_doc)


def build_rr_negatives(mosfet_doc, diode_doc):
    """Negative S6 cases as (rule, doc). The rule names the schema keyword that alone rejects the doc."""
    return [
        ("minProperties", _rr_mosfet(copy.deepcopy(mosfet_doc), {})),
        ("minProperties", _rr_diode(copy.deepcopy(diode_doc), {})),
        ("additionalProperties", _rr_mosfet(copy.deepcopy(mosfet_doc), {"forwardCurrent": 100.0, "diDt": 1e8})),
        ("additionalProperties", _rr_diode(copy.deepcopy(diode_doc), {"forwardCurrent": 1.0, "diDt": 5e7})),
        ("dependentSchemas", _rr_mosfet(copy.deepcopy(mosfet_doc), dict(RR_ALL_FOUR),
                                        drop=("reverseRecoveryCharge", "reverseRecoveryTime"))),
        ("dependentSchemas", _rr_diode(copy.deepcopy(diode_doc), {"forwardCurrent": 1.0}, qrr=False)),
        ("exclusiveMinimum", _rr_mosfet(copy.deepcopy(mosfet_doc), {"currentSlope": -1e8})),
    ]


@pytest.mark.parametrize("index", range(7))
def test_rr_conditions_negative_cases_rejected(sas_validator, mosfet_doc, diode_doc, index):
    rule, doc = build_rr_negatives(mosfet_doc, diode_doc)[index]
    errs = list(sas_validator.iter_errors(doc))
    assert errs, f"expected the {rule} rule to reject case {index}"


# ---------------------------------------------------------------------------
# Gate plateau voltage and internal gate resistance (Alf 2026-12-06 approval, S7)
# mosfet electricalBase; dependentRequired: a condition cannot exist without its value.
# The numbers below are synthetic test values, not datasheet data.
# ---------------------------------------------------------------------------

GATE_FULL_SET = {
    "gatePlateauVoltage": 4.6,
    "gatePlateauVoltageVds": 50.0,
    "gatePlateauVoltageId": 100.0,
    "internalGateResistance": {"minimum": 0.6, "nominal": 1.3, "maximum": 2.0},
    "internalGateResistanceFrequency": 1e6,
}


def _gate(doc, fields):
    _mosfet_di(doc)["electrical"].update(copy.deepcopy(fields))
    return doc


def test_gate_plateau_and_rg_full_set_valid(sas_validator, mosfet_doc):
    assert_valid(sas_validator, _gate(mosfet_doc, GATE_FULL_SET))


def test_distributor_price_breaks_example_valid(sas_validator):
    # CSD13302W: TI "Approx. price" USD 0.077 at 1ku (2026-12-06).
    assert_valid(sas_validator, _load(EXAMPLES_DIR / "16_mosfet_junction_held_csd13302w.json"))


def test_gate_plateau_p_channel_alone_valid(sas_validator, mosfet_doc):
    assert_valid(sas_validator, _gate(mosfet_doc, {"gatePlateauVoltage": -2.9}))


def test_internal_gate_resistance_nominal_only_valid(sas_validator, mosfet_doc):
    assert_valid(sas_validator, _gate(mosfet_doc, {"internalGateResistance": {"nominal": 1.3}}))


def build_gate_negatives(mosfet_doc):
    """Negative S7 cases as (rule, doc)."""
    def without(*drop):
        fields = {k: v for k, v in GATE_FULL_SET.items() if k not in drop}
        return _gate(copy.deepcopy(mosfet_doc), fields)
    return [
        ("dependentRequired", without("gatePlateauVoltage", "gatePlateauVoltageId")),   # Vds alone
        ("dependentRequired", without("gatePlateauVoltage", "gatePlateauVoltageVds")),  # Id alone
        ("dependentRequired", without("internalGateResistance")),                       # frequency alone
        ("$ref dimensionWithTolerance", _gate(copy.deepcopy(mosfet_doc), {"internalGateResistance": 1.3})),
        ("exclusiveMinimum", _gate(copy.deepcopy(mosfet_doc),
                                   {"internalGateResistance": {"nominal": 1.3},
                                    "internalGateResistanceFrequency": 0})),
    ]


@pytest.mark.parametrize("index", range(5))
def test_gate_negative_cases_rejected(sas_validator, mosfet_doc, index):
    rule, doc = build_gate_negatives(mosfet_doc)[index]
    errs = list(sas_validator.iter_errors(doc))
    assert errs, f"expected the {rule} rule to reject case {index}"


# ---------------------------------------------------------------------------
# Curve families (proposal 2026-12-07): a curve slot holds one curve or a list of
# conditioned curves, e.g. V_F(I_F) at several Tj.
# ---------------------------------------------------------------------------

def test_diode_vf_family_example_valid(sas_validator):
    # Vishay VS-3C12ET07S2L-M3, Figure 1: Tj = -55, 25, 125, 150, 175 C.
    assert_valid(sas_validator, _load(EXAMPLES_DIR / "18_diode_vf_family_vs_3c12et07s2l_m3.json"))


def test_single_curve_slots_stay_valid(sas_validator, mosfet_doc, diode_doc):
    assert_valid(sas_validator, mosfet_doc)
    assert_valid(sas_validator, diode_doc)


def test_every_sas_curve_slot_takes_a_family(schemas):
    for f in ("diode.json", "mosfet.json", "igbt.json", "module.json"):
        slots = schemas[f"https://psma.com/sas/{f}"]["$defs"]["curves"]["properties"]
        for name, slot in slots.items():
            assert slot["$ref"] == "https://psma.com/peas/utils.json#/$defs/curveOrFamily", (f, name)


def test_vf_family_member_without_conditions_rejected(sas_validator):
    doc = _load(EXAMPLES_DIR / "18_diode_vf_family_vs_3c12et07s2l_m3.json")
    del doc["diode"]["manufacturerInfo"]["datasheetInfo"]["curves"]["forwardVoltageVsCurrent"][0]["conditions"]
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# Body-diode forward voltage: bodyDiodeForwardVoltage as number OR dimensionWithTolerance,
# plus bodyDiodeForwardVoltageTestConditions (Alf approved 2026-12-07).
# mosfet electricalBase; dependentRequired: the conditions cannot exist without V_SD.
# The numbers below are synthetic test values, except the IRF8736 example (its datasheet row).
# ---------------------------------------------------------------------------

VSD_EXAMPLE = "19_mosfet_vsd_max_only_irf8736.json"
VSD_CONDITIONS = {"sourceCurrent": 14.4, "gateSourceVoltage": 0, "junctionTemperature": 25}


def _vsd(doc, value, conditions=None):
    el = _mosfet_di(doc)["electrical"]
    if value is None:
        el.pop("bodyDiodeForwardVoltage", None)
    else:
        el["bodyDiodeForwardVoltage"] = value
    if conditions is not None:
        el["bodyDiodeForwardVoltageTestConditions"] = conditions
    return doc


def test_vsd_example_irf8736_valid(sas_validator):
    assert_valid(sas_validator, _load(EXAMPLES_DIR / VSD_EXAMPLE))


@pytest.mark.parametrize("value", [
    {"maximum": 1.0},
    {"nominal": 0.85, "maximum": 1.2},
    {"minimum": 0.6, "nominal": 0.8, "maximum": 1.1},
    {"nominal": -0.85, "minimum": -1.2},
])
def test_vsd_dimension_forms_valid(sas_validator, mosfet_doc, value):
    assert_valid(sas_validator, _vsd(mosfet_doc, value, dict(VSD_CONDITIONS)))


def test_vsd_conditions_on_a_die_valid(sas_validator, multi_die_doc):
    el = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]["electrical"]
    el["bodyDiodeForwardVoltage"] = {"maximum": 1.2}
    el["bodyDiodeForwardVoltageTestConditions"] = {"sourceCurrent": 2.0}
    assert_valid(sas_validator, multi_die_doc)


def build_vsd_negatives(mosfet_doc):
    """Negative cases as (rule, doc). The rule names the schema keyword that alone rejects the doc."""
    return [
        ("minProperties", _vsd(copy.deepcopy(mosfet_doc), {"nominal": 0.85}, {})),
        ("additionalProperties", _vsd(copy.deepcopy(mosfet_doc), {"nominal": 0.85}, {"sourceCurrent": 1.0, "drainCurrent": 1.0})),
        ("dependentRequired", _vsd(copy.deepcopy(mosfet_doc), None, dict(VSD_CONDITIONS))),
        ("exclusiveMinimum", _vsd(copy.deepcopy(mosfet_doc), {"nominal": 0.85}, {"sourceCurrent": -2.0})),
        ("dimensionWithTolerance type", _vsd(copy.deepcopy(mosfet_doc), "0.85 V")),
        ("dimensionWithTolerance anyOf", _vsd(copy.deepcopy(mosfet_doc), {})),
        ("dimensionWithTolerance additionalProperties", _vsd(copy.deepcopy(mosfet_doc), {"nominal": 0.85, "typical": 0.85})),
    ]


@pytest.mark.parametrize("index", range(7))
def test_vsd_negative_cases_rejected(sas_validator, mosfet_doc, index):
    rule, doc = build_vsd_negatives(mosfet_doc)[index]
    errs = list(sas_validator.iter_errors(doc))
    assert errs, f"expected the {rule} rule to reject case {index}"


def test_design_requirements_mosfet_design_values(sas_validator):
    # A MOSFET that is not selected yet states the R_DS(on) and V_GS(th) it is simulated with
    # (design values, not selection limits).
    seed = _load(EXAMPLES_DIR / "20_mosfet_seed_design_values.json")
    assert_valid(sas_validator, seed)
    pch = copy.deepcopy(seed)
    pch["inputs"]["designRequirements"]["channel"] = "pChannel"
    pch["inputs"]["designRequirements"]["gateThresholdVoltage"] = -2.5   # part-side sign convention
    assert_valid(sas_validator, pch)
    zero = copy.deepcopy(seed)
    zero["inputs"]["designRequirements"]["onResistance"] = 0
    assert_invalid(sas_validator, zero)
    text = copy.deepcopy(seed)
    text["inputs"]["designRequirements"]["gateThresholdVoltage"] = "2.5"
    assert_invalid(sas_validator, text)


def test_design_requirements_mosfet_design_values_are_mosfet_only(sas_validator, diode_doc):
    for field, value in (("onResistance", 0.01), ("gateThresholdVoltage", 2.5)):
        bad = copy.deepcopy(diode_doc)
        bad["inputs"]["designRequirements"][field] = value
        assert_invalid(sas_validator, bad)


# ---------------------------------------------------------------------------
# part.darlington (ABT #3045, approved 2026-12-07): bjt only, boolean, optional
# ---------------------------------------------------------------------------
def _bjt(**part):
    return {"bjt": {"manufacturerInfo": {"name": "X", "datasheetInfo": {
        "part": {"partNumber": "X1", "technology": "Si", "subType": "npn", **part},
        "electrical": {"collectorEmitterVoltage": 45, "collectorCurrent": 4}}}}}


@pytest.mark.parametrize("value", [True, False])
def test_bjt_darlington_boolean(sas_validator, value):
    assert_valid(sas_validator, _bjt(darlington=value))


def test_bjt_darlington_is_optional(sas_validator):
    assert_valid(sas_validator, _bjt())


@pytest.mark.parametrize("value", ["yes", 1, None])
def test_bjt_darlington_non_boolean_rejected(sas_validator, value):
    assert_invalid(sas_validator, _bjt(darlington=value))


@pytest.mark.parametrize("device, example", [
    ("mosfet", "01_mosfet_ipb017n10n5.json"), ("diode", "02_diode_stps30l60ct.json"),
    ("module", "03_module_ff2mr12w3m1h.json"), ("thyristor", "08_thyristor_scr_bt151_500r.json"),
    ("optocoupler", "11_optocoupler_vo617a_3.json"), ("jfet", "12_jfet_jfe150.json"),
    ("led", "17_led_ir_vsmb10941x01.json")])
def test_darlington_rejected_on_other_devices(sas_validator, device, example):
    doc = _ex(example)
    assert_valid(sas_validator, doc)
    doc[device]["manufacturerInfo"]["datasheetInfo"]["part"]["darlington"] = False
    assert_invalid(sas_validator, doc)


def test_darlington_rejected_on_igbt(sas_validator):
    doc = {"igbt": {"manufacturerInfo": {"name": "X", "datasheetInfo": {
        "part": {"partNumber": "X1", "technology": "Si"},
        "electrical": {"collectorEmitterVoltage": 1200, "collectorEmitterSaturation": 1.7,
                       "continuousCollectorCurrent": 40}}}}}
    assert_valid(sas_validator, doc)
    doc["igbt"]["manufacturerInfo"]["datasheetInfo"]["part"]["darlington"] = False
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# part.antiParallelDiode (ABT #2886, approved 2026-12-03): igbt and (2026-12-26) bjt only, boolean, optional
# ---------------------------------------------------------------------------
def _igbt(**part):
    return {"igbt": {"manufacturerInfo": {"name": "X", "datasheetInfo": {
        "part": {"partNumber": "X1", "technology": "Si", **part},
        "electrical": {"collectorEmitterVoltage": 1200, "collectorEmitterSaturation": 1.7,
                       "continuousCollectorCurrent": 40}}}}}


@pytest.mark.parametrize("value", [True, False])
def test_igbt_anti_parallel_diode_boolean(sas_validator, value):
    assert_valid(sas_validator, _igbt(antiParallelDiode=value))


def test_igbt_anti_parallel_diode_is_optional(sas_validator):
    assert_valid(sas_validator, _igbt())


@pytest.mark.parametrize("value", ["yes", 1, None])
def test_igbt_anti_parallel_diode_non_boolean_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt(antiParallelDiode=value))


@pytest.mark.parametrize("device, example", [
    ("mosfet", "01_mosfet_ipb017n10n5.json"), ("diode", "02_diode_stps30l60ct.json"),
    ("module", "03_module_ff2mr12w3m1h.json"), ("thyristor", "08_thyristor_scr_bt151_500r.json"),
    ("optocoupler", "11_optocoupler_vo617a_3.json"), ("jfet", "12_jfet_jfe150.json"),
    ("led", "17_led_ir_vsmb10941x01.json")])
def test_anti_parallel_diode_rejected_on_other_devices(sas_validator, device, example):
    doc = _ex(example)
    assert_valid(sas_validator, doc)
    doc[device]["manufacturerInfo"]["datasheetInfo"]["part"]["antiParallelDiode"] = False
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("value", [True, False])
def test_bjt_anti_parallel_diode_boolean(sas_validator, value):
    # Allowed since 2026-12-26: the integrated collector-emitter diode of a BJT.
    assert_valid(sas_validator, _bjt(antiParallelDiode=value))


@pytest.mark.parametrize("value", ["yes", 1, None])
def test_bjt_anti_parallel_diode_non_boolean_rejected(sas_validator, value):
    assert_invalid(sas_validator, _bjt(antiParallelDiode=value))


# ---------------------------------------------------------------------------
# igbt part.isolatedPackage / part.isolationVoltage and electrical.collectorEmitterClampVoltage
# (approved 2026-12-20): optional; the two part fields also on mosfet and diode since 2026-12-26
# ---------------------------------------------------------------------------
@pytest.mark.parametrize("value", [True, False])
def test_igbt_isolated_package_boolean(sas_validator, value):
    assert_valid(sas_validator, _igbt(isolatedPackage=value))


@pytest.mark.parametrize("value", ["yes", 1, None])
def test_igbt_isolated_package_non_boolean_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt(isolatedPackage=value))


def test_igbt_isolation_voltage_number_with_flag(sas_validator):
    assert_valid(sas_validator, _igbt(isolatedPackage=True, isolationVoltage=2500))


@pytest.mark.parametrize("value", ["2500", True, None])
def test_igbt_isolation_voltage_non_number_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt(isolatedPackage=True, isolationVoltage=value))


@pytest.mark.parametrize("field, value", [("isolatedPackage", True), ("isolationVoltage", 2500)])
@pytest.mark.parametrize("device, example", [
    ("module", "03_module_ff2mr12w3m1h.json"), ("thyristor", "08_thyristor_scr_bt151_500r.json"),
    ("optocoupler", "11_optocoupler_vo617a_3.json"), ("jfet", "12_jfet_jfe150.json"),
    ("rfTransistor", "21_rftransistor_mrf101an.json")])
def test_igbt_isolation_part_fields_rejected_on_other_devices(sas_validator, field, value, device, example):
    doc = _ex(example)
    assert_valid(sas_validator, doc)
    doc[device]["manufacturerInfo"]["datasheetInfo"]["part"][field] = value
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("field, value", [("isolatedPackage", True), ("isolationVoltage", 2500)])
def test_igbt_isolation_part_fields_rejected_on_bjt(sas_validator, field, value):
    assert_invalid(sas_validator, _bjt(**{field: value}))


def _igbt_el(**el):
    doc = _igbt()
    doc["igbt"]["manufacturerInfo"]["datasheetInfo"]["electrical"].update(el)
    return doc


def test_igbt_clamp_voltage_number_and_optional(sas_validator):
    assert_valid(sas_validator, _igbt_el(collectorEmitterClampVoltage=400))
    assert_valid(sas_validator, _igbt())


@pytest.mark.parametrize("value", ["400", True, None])
def test_igbt_clamp_voltage_non_number_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt_el(collectorEmitterClampVoltage=value))


# ---------------------------------------------------------------------------
# RF power transistor kind (SAS-RFC 0004, approved by Alf 2026-12-21)
# ---------------------------------------------------------------------------

RF_EXAMPLE = "21_rftransistor_mrf101an.json"


def _rf():
    return _ex(RF_EXAMPLE)


def _rf_dual():
    """Synthetic STRUCTURE fixture (not a catalogue part): the MRF101AN DC block stated twice, as
    the carrier and peaking die of a Doherty package."""
    doc = _rf()
    di = _di(doc)
    di["part"]["dieConfiguration"] = "dual"
    el = di.pop("electrical")
    di["dies"] = [{"name": n, "electrical": copy.deepcopy(el)} for n in ("Carrier", "Peaking")]
    return doc


def test_rf_requires_rf_characteristics(sas_validator):
    doc = _rf()
    _di(doc).pop("rfCharacteristics")
    assert_invalid_deep(sas_validator, doc, contains="'rfCharacteristics' is a required property")


def test_rf_requires_frequency_range(sas_validator):
    doc = _rf()
    _di(doc)["rfCharacteristics"].pop("frequencyRange")
    assert_invalid_deep(sas_validator, doc, contains="'frequencyRange' is a required property")


def test_rf_ldmos_must_be_silicon(sas_validator):
    doc = _rf()
    _di(doc)["part"]["technology"] = "GaN"
    assert_invalid_deep(sas_validator, doc, contains="'Si' was expected")


def test_rf_hemt_must_be_gan_or_gaas(sas_validator):
    doc = _rf()
    _di(doc)["part"]["subType"] = "hemt"
    assert_invalid_deep(sas_validator, doc, contains="is not one of ['GaN', 'GaAs']")


def test_rf_gan_without_subtype_valid(sas_validator):
    # A sheet that says only "GaN" states the technology and leaves subType absent (Alf 2026-12-21).
    doc = _rf()
    _di(doc)["part"]["technology"] = "GaN"
    _di(doc)["part"].pop("subType")
    assert_valid(sas_validator, doc)


def test_rf_technology_narrowed(sas_validator):
    doc = _rf()
    _di(doc)["part"]["technology"] = "SiC"
    _di(doc)["part"].pop("subType")
    assert_invalid_deep(sas_validator, doc, contains="is not one of ['Si', 'GaN', 'GaAs']")


def test_rf_dual_without_dies_rejected(sas_validator):
    doc = _rf()
    _di(doc)["part"]["dieConfiguration"] = "dual"
    assert_invalid_deep(sas_validator, doc, contains="'dies' is a required property")


def test_rf_dual_with_dies_valid(sas_validator):
    assert_valid(sas_validator, _rf_dual())


def test_rf_dies_beside_electrical_rejected(sas_validator):
    doc = _rf_dual()
    _di(doc)["electrical"] = copy.deepcopy(_di(doc)["dies"][0]["electrical"])
    assert_invalid_deep(sas_validator, doc, contains="should not be valid under")


def test_rf_dies_need_a_multi_die_package(sas_validator):
    doc = _rf_dual()
    _di(doc)["part"].pop("dieConfiguration")
    assert_invalid_deep(sas_validator, doc, contains="'dieConfiguration' is a required property")


def test_rf_page_only_record_rejected(sas_validator):
    # A datasheet is required: part + rfCharacteristics from a product page alone is not a record
    # (Alf 2026-12-21).
    doc = _rf()
    _di(doc).pop("electrical")
    assert_invalid_deep(sas_validator, doc, contains="'electrical' is a required property")


def test_rf_has_no_on_resistance_slot(sas_validator):
    doc = _rf()
    _di(doc)["electrical"]["onResistance"] = 0.45
    assert_invalid_deep(sas_validator, doc, contains="Additional properties are not allowed")


def test_rf_has_no_gate_charge_slot(sas_validator):
    doc = _rf()
    _di(doc)["electrical"]["totalGateCharge"] = 1e-9
    assert_invalid_deep(sas_validator, doc, contains="Additional properties are not allowed")


def test_rf_electrical_needs_a_drain_voltage_rating(sas_validator):
    doc = _rf()
    el = _di(doc)["electrical"]
    for k in ("drainSourceBreakdownVoltage", "drainSourceBreakdownVoltageId", "drainSourceVoltageRating"):
        del el[k]
    assert_invalid_deep(sas_validator, doc, contains="'drainSourceVoltageRating' is a required property")


def test_rf_test_condition_needs_its_value(sas_validator):
    doc = _rf()
    _di(doc)["electrical"].pop("gateQuiescentVoltage")
    assert_invalid_deep(sas_validator, doc, contains="'gateQuiescentVoltage' is a dependency")


def test_rf_duty_cycle_needs_pulse_width(sas_validator):
    doc = _rf()
    _di(doc)["rfPerformance"][0].pop("pulseWidth")
    assert_invalid_deep(sas_validator, doc, contains="'pulseWidth' is a dependency of 'dutyCycle'")


def test_rf_performance_row_needs_a_result(sas_validator):
    doc = _rf()
    _di(doc)["rfPerformance"].append({"frequency": {"nominal": 1e8}, "supplyVoltage": 50})
    assert_invalid_deep(sas_validator, doc, contains="'outputPower' is a required property")


def test_rf_efficiency_is_a_dimension(sas_validator):
    doc = _rf()
    _di(doc)["rfPerformance"][0]["drainEfficiency"] = 0.767
    assert_invalid_deep(sas_validator, doc, contains="is not of type 'object'")


def test_rf_load_mismatch_requires_vswr(sas_validator):
    doc = _rf()
    _di(doc)["loadMismatch"][0].pop("vswr")
    assert_invalid_deep(sas_validator, doc, contains="'vswr' is a required property")


def test_rf_arrangement_closed(sas_validator):
    doc = _rf()
    _di(doc)["rfCharacteristics"]["arrangement"] = "balanced"
    assert_invalid_deep(sas_validator, doc, contains="is not one of")


def test_rf_beside_mosfet_rejected(sas_validator):
    doc = {"rfTransistor": _rf()["rfTransistor"], "mosfet": {}}
    assert_invalid(sas_validator, doc, contains="is valid under each of")


def _rf_with_requirements(mosfet_doc, dr):
    doc = {"inputs": copy.deepcopy(mosfet_doc["inputs"]), "rfTransistor": _rf()["rfTransistor"],
           "outputs": copy.deepcopy(mosfet_doc["outputs"])}
    doc["inputs"]["designRequirements"] = dr
    return doc


def test_rf_design_requirements_branch(sas_validator, mosfet_doc):
    assert_valid(sas_validator, _rf_with_requirements(mosfet_doc, {
        "deviceType": "rfTransistor", "allowedStructures": ["ldmos"],
        "frequencyRange": {"minimum": 88e6, "maximum": 108e6}, "supplyVoltage": 50,
        "minimumOutputPower": 100, "outputPowerKind": "continuousWave"}))
    assert_valid(sas_validator, _rf_with_requirements(mosfet_doc, {"deviceType": "rfTransistor"}))


def test_rf_design_requirements_power_kind_needs_power(sas_validator, mosfet_doc):
    doc = _rf_with_requirements(mosfet_doc, {"deviceType": "rfTransistor", "outputPowerKind": "peak"})
    assert_invalid_deep(sas_validator, doc, contains="'minimumOutputPower' is a dependency")


def test_rf_design_requirements_structure_anchor(sas_validator, mosfet_doc):
    doc = _rf_with_requirements(mosfet_doc, {"deviceType": "rfTransistor", "allowedStructures": ["nChannel"]})
    assert_invalid_deep(sas_validator, doc, contains="is not one of ['ldmos', 'vdmos', 'hemt']")


def test_rf_design_requirements_fields_are_rf_only(sas_validator, mosfet_doc):
    doc = _rf_with_requirements(mosfet_doc, {"deviceType": "jfet", "minimumOutputPower": 100})
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# mosfet part.integratedTemperatureSensor (Alf 2026-12-22, Qarlos r49 #34): MOSFET only
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("value", [True, False])
def test_mosfet_integrated_temperature_sensor_boolean(sas_validator, mosfet_doc, value):
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["integratedTemperatureSensor"] = value
    assert_valid(sas_validator, mosfet_doc)


def test_mosfet_integrated_temperature_sensor_not_a_string(sas_validator, mosfet_doc):
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["integratedTemperatureSensor"] = "yes"
    assert_invalid(sas_validator, mosfet_doc)


@pytest.mark.parametrize("device, example", [
    ("diode", "02_diode_stps30l60ct.json"), ("module", "03_module_ff2mr12w3m1h.json"),
    ("thyristor", "08_thyristor_scr_bt151_500r.json"), ("optocoupler", "11_optocoupler_vo617a_3.json"),
    ("jfet", "12_jfet_jfe150.json")])
def test_integrated_temperature_sensor_rejected_on_other_devices(sas_validator, device, example):
    doc = _ex(example)
    assert_valid(sas_validator, doc)
    doc[device]["manufacturerInfo"]["datasheetInfo"]["part"]["integratedTemperatureSensor"] = True
    assert_invalid(sas_validator, doc)


def test_integrated_temperature_sensor_rejected_on_igbt_and_bjt(sas_validator):
    assert_invalid(sas_validator, _igbt(integratedTemperatureSensor=True))
    assert_invalid(sas_validator, _bjt(integratedTemperatureSensor=True))


# ---------------------------------------------------------------------------
# mosfet part.gateInterface (Alf ruling 216, 2026-12-22): integrated-driver GaN FETs.
# Under 'integratedDriver' V_GS(th), Q_g and the package continuous-drain-current rule are
# not required (TI prints none of them for LMG3624); the fields stay allowed. Every other
# value (absent, 'externalGate') keeps the rules that applied before the field existed.
# ---------------------------------------------------------------------------

LMG3624_EXAMPLE = "22_mosfet_integrated_driver_lmg3624.json"
LMG2610_EXAMPLE = "23_mosfet_integrated_driver_halfbridge_lmg2610.json"


def test_integrated_driver_single_die_example_validates(sas_validator):
    assert_valid(sas_validator, _ex(LMG3624_EXAMPLE))


def test_integrated_driver_two_die_example_validates(sas_validator):
    assert_valid(sas_validator, _ex(LMG2610_EXAMPLE))


@pytest.mark.parametrize("value", [None, "externalGate"])
def test_gate_pin_part_still_needs_gate_and_current(sas_validator, value):
    doc = _ex(LMG3624_EXAMPLE)
    part = _di(doc)["part"]
    if value is None:
        del part["gateInterface"]
    else:
        part["gateInterface"] = value
    errs = " | ".join(e.message for e in sas_validator.iter_errors(doc))
    assert "'gateThresholdVoltage' is a required property" in errs
    assert "'totalGateCharge' is a required property" in errs
    assert "'continuousDrainCurrent' is a required property" in errs


@pytest.mark.parametrize("value", [None, "externalGate"])
def test_gate_pin_dies_still_need_gate(sas_validator, value):
    doc = _ex(LMG2610_EXAMPLE)
    part = _di(doc)["part"]
    if value is None:
        del part["gateInterface"]
    else:
        part["gateInterface"] = value
    assert_invalid(sas_validator, doc, contains="'gateThresholdVoltage' is a required property")


def test_integrated_driver_allows_printed_gate_charge(sas_validator):
    # LMG3100R017 (SLUSF82C p5) prints the internal FET's Q_g 20 nC at V_GS = 5 V but no V_GS(th).
    doc = _ex(LMG3624_EXAMPLE)
    el = _di(doc)["electrical"]
    el["totalGateCharge"] = 2.0e-08
    el["totalGateChargeVgs"] = 5
    assert_valid(sas_validator, doc)


def test_gate_interface_unknown_value_rejected(sas_validator):
    doc = _ex(LMG3624_EXAMPLE)
    _di(doc)["part"]["gateInterface"] = "logicInput"
    assert_invalid(sas_validator, doc)


def test_existing_mosfet_examples_accept_external_gate(sas_validator, mosfet_doc, multi_die_doc):
    for doc in (mosfet_doc, multi_die_doc):
        doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["gateInterface"] = "externalGate"
        assert_valid(sas_validator, doc)


def test_integrated_driver_does_not_lift_module_switch_gate(sas_validator, module_doc):
    # A MOSFET module switch position still requires V_GS(th): module.json refs mosfet electrical.
    assert_valid(sas_validator, module_doc)
    del _module_electrical(module_doc)["switch"]["gateThresholdVoltage"]
    assert_invalid(sas_validator, module_doc, contains="'gateThresholdVoltage' is a required property")


@pytest.mark.parametrize("device, example", [
    ("diode", "02_diode_stps30l60ct.json"), ("module", "03_module_ff2mr12w3m1h.json"),
    ("thyristor", "08_thyristor_scr_bt151_500r.json"), ("optocoupler", "11_optocoupler_vo617a_3.json"),
    ("jfet", "12_jfet_jfe150.json"), ("rfTransistor", "21_rftransistor_mrf101an.json")])
def test_gate_interface_rejected_on_other_devices(sas_validator, device, example):
    doc = _ex(example)
    assert_valid(sas_validator, doc)
    doc[device]["manufacturerInfo"]["datasheetInfo"]["part"]["gateInterface"] = "integratedDriver"
    assert_invalid(sas_validator, doc)


def test_gate_interface_rejected_on_igbt_and_bjt(sas_validator):
    assert_valid(sas_validator, _igbt())
    assert_valid(sas_validator, _bjt())
    assert_invalid(sas_validator, _igbt(gateInterface="integratedDriver"))
    assert_invalid(sas_validator, _bjt(gateInterface="integratedDriver"))


# ---------------------------------------------------------------------------
# Switching and recovery times as PEAS dimensionWithTolerance (Alf ruling 218, 2026-12-23)
# mosfet td(on)/tr/td(off)/tf + body-diode t_rr (package, dies[], module switch positions),
# diode t_rr, thyristor t_gt/t_q: typical in nominal, a MAX-column-only value as {"maximum": x}.
# ---------------------------------------------------------------------------

SWITCHING_FIELDS_MOSFET = ("turnOnDelay", "riseTime", "turnOffDelay", "fallTime", "reverseRecoveryTime")
THYRISTOR_TIME_FIELDS = ("gateControlledTurnOnTime", "circuitCommutatedTurnOffTime")


def _thyristor_electrical(doc):
    return doc["thyristor"]["manufacturerInfo"]["datasheetInfo"]["electrical"]


def test_every_example_validates(sas_validator):
    names = sorted(p.name for p in EXAMPLES_DIR.glob("*.json"))
    assert len(names) >= 24
    for name in names:
        assert_valid(sas_validator, _ex(name))


def test_max_only_fall_time_example_lmg3422r030(sas_validator):
    doc = _ex("24_mosfet_gan_switching_times_lmg3422r030.json")
    assert _mosfet_di(doc)["electrical"]["fallTime"] == {"maximum": 2.1e-8}
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("field", SWITCHING_FIELDS_MOSFET)
def test_mosfet_time_accepts_max_only_and_min_typ_max(sas_validator, mosfet_doc, field):
    el = _mosfet_di(mosfet_doc)["electrical"]
    el[field] = {"maximum": 2.1e-8}
    assert_valid(sas_validator, mosfet_doc)
    el[field] = {"minimum": 1e-8, "nominal": 2e-8, "maximum": 3e-8}
    assert_valid(sas_validator, mosfet_doc)


@pytest.mark.parametrize("field", SWITCHING_FIELDS_MOSFET)
def test_mosfet_time_rejects_bare_number_empty_and_extra_key(sas_validator, mosfet_doc, field):
    el = _mosfet_di(mosfet_doc)["electrical"]
    for bad in (2.1e-8, {}, {"nominal": 2e-8, "typical": 2e-8}):
        el[field] = bad
        assert_invalid(sas_validator, mosfet_doc)


def test_die_time_is_a_dimension(sas_validator, multi_die_doc):
    el = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]["electrical"]
    assert el["turnOnDelay"] == {"nominal": 4.5e-09}
    assert_valid(sas_validator, multi_die_doc)
    el["turnOnDelay"] = 4.5e-09
    assert_invalid(sas_validator, multi_die_doc)


def test_module_switch_time_is_a_dimension(sas_validator, module_doc):
    sw = _module_electrical(module_doc)["switch"]
    assert sw["fallTime"] == {"nominal": 3.22e-08}
    sw["fallTime"] = {"maximum": 4e-08}
    assert_valid(sas_validator, module_doc)
    sw["fallTime"] = 3.22e-08
    assert_invalid(sas_validator, module_doc)


def test_diode_trr_dimension(sas_validator, diode_doc):
    el = _diode_di(diode_doc)["electrical"]
    for good in ({"maximum": 4e-9}, {"minimum": 1e-9, "nominal": 2e-9, "maximum": 4e-9}, {"nominal": 3.5e-8}):
        el["reverseRecoveryTime"] = good
        assert_valid(sas_validator, diode_doc)
    for bad in (4e-9, {}, {"maximum": 4e-9, "typical": 2e-9}):
        el["reverseRecoveryTime"] = bad
        assert_invalid(sas_validator, diode_doc)


@pytest.mark.parametrize("field", THYRISTOR_TIME_FIELDS)
def test_thyristor_times_dimension(sas_validator, field):
    doc = _ex("08_thyristor_scr_bt151_500r.json")
    el = _thyristor_electrical(doc)
    assert isinstance(el[field], dict) and "nominal" in el[field]
    assert_valid(sas_validator, doc)
    el[field] = {"maximum": 1e-4}
    assert_valid(sas_validator, doc)
    for bad in (7e-5, {}, {"maximum": 1e-4, "typical": 7e-5}):
        el[field] = bad
        assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# Shared blocks are PEAS bases extended by allOf and sealed with unevaluatedProperties: false
# ---------------------------------------------------------------------------

DEVICE_EXAMPLES = [
    ("mosfet", "01_mosfet_ipb017n10n5.json"), ("diode", "02_diode_stps30l60ct.json"),
    ("module", "03_module_ff2mr12w3m1h.json"), ("bjt", "06_bjt_dual_matched_ssm2212.json"),
    ("thyristor", "08_thyristor_scr_bt151_500r.json"), ("optocoupler", "11_optocoupler_vo617a_3.json"),
    ("jfet", "12_jfet_jfe150.json"), ("led", "17_led_ir_vsmb10941x01.json"),
    ("rfTransistor", "21_rftransistor_mrf101an.json"), ("igbt", None)]


def _device(device, example):
    """The document of one device type and its manufacturerInfo (there is no IGBT example file)."""
    doc = _ex(example) if example else _igbt()
    return doc, doc[device]["manufacturerInfo"]


PINOUT = [{"pin": "1", "name": "G", "function": "gate"}]


@pytest.mark.parametrize("device, example", DEVICE_EXAMPLES)
def test_shared_blocks_reject_unknown_keys(sas_validator, device, example):
    for block in ("manufacturerInfo", "part", "mechanical"):
        doc, mi = _device(device, example)
        target = {"manufacturerInfo": lambda: mi,
                  "part": lambda: mi["datasheetInfo"]["part"],
                  "mechanical": lambda: mi["datasheetInfo"].setdefault("mechanical", {})}[block]()
        assert_valid(sas_validator, doc)
        target["madeUpKey"] = "x"
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("device, example", DEVICE_EXAMPLES)
def test_facts_with_another_home_rejected_in_manufacturer_info(sas_validator, device, example):
    for key, value in (("series", "OptiMOS 5"), ("provenance", [{"source": "datasheet"}])):
        doc, mi = _device(device, example)
        assert_valid(sas_validator, doc)
        mi[key] = value
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("device, example", DEVICE_EXAMPLES)
def test_manufacturer_info_still_requires_name_and_datasheet(sas_validator, device, example):
    for key in ("name", "datasheetInfo"):
        doc, mi = _device(device, example)
        mi.pop(key)
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("device, example", DEVICE_EXAMPLES)
def test_base_fields_accepted_by_every_device(sas_validator, device, example):
    doc, mi = _device(device, example)
    di = mi["datasheetInfo"]
    di["part"]["aecQualification"] = {"standard": "Q101", "grade": 1}
    mechanical = di.setdefault("mechanical", {})
    mechanical.update(pinout=copy.deepcopy(PINOUT), assemblyType="pressPack")
    assert_valid(sas_validator, doc)
    di["part"]["aecQualification"] = "Q101"
    assert_invalid(sas_validator, doc)
    di["part"]["aecQualification"] = {"standard": "Q101", "grade": 1}
    mechanical["pinout"] = [{"pin": 1}]
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# schemaVersion, and the vocabularies that are stated once
# ---------------------------------------------------------------------------

def test_schema_version_optional_on_design_document_and_bare_part(sas_validator, mosfet_doc):
    bare = {"mosfet": copy.deepcopy(mosfet_doc["mosfet"])}
    for doc in (mosfet_doc, bare):
        assert_valid(sas_validator, doc)
        doc["schemaVersion"] = "1.2.0"
        assert_valid(sas_validator, doc)
        doc["schemaVersion"] = "latest"
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("missing", ["inputs", "outputs"])
def test_schema_version_does_not_excuse_half_a_design_document(sas_validator, mosfet_doc, missing):
    mosfet_doc["schemaVersion"] = "1.2.0"
    assert_valid(sas_validator, mosfet_doc)
    del mosfet_doc[missing]
    assert_invalid(sas_validator, mosfet_doc)


def test_schema_version_alone_is_not_a_document(sas_validator):
    assert_invalid(sas_validator, {"schemaVersion": "1.2.0"})


@pytest.mark.parametrize("value, ok", [("Ge", True), ("GaAs", True), ("InP", False)])
def test_material_list_is_the_same_for_part_and_requirement(sas_validator, mosfet_doc, value, ok):
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["technology"] = value
    mosfet_doc["inputs"]["designRequirements"]["allowedTechnologies"] = ["Si"]
    (assert_valid if ok else assert_invalid)(sas_validator, mosfet_doc)
    mosfet_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["technology"] = "Si"
    mosfet_doc["inputs"]["designRequirements"]["allowedTechnologies"] = [value]
    (assert_valid if ok else assert_invalid)(sas_validator, mosfet_doc)


def test_rf_power_kind_values(schemas, registry):
    kind = Draft202012Validator(
        {"$ref": "https://psma.com/sas/rfTransistor.json#/$defs/powerKind"}, registry=registry)
    for value in ("continuousWave", "peak", "average"):
        assert_valid(kind, value)
    assert_invalid(kind, "pulsed")


# ---------------------------------------------------------------------------
# continuousDrainCurrent: a number (T_C = 25 C) or points at stated case temperatures, as the IGBT's
# ---------------------------------------------------------------------------

GOOD_CURRENTS = [195, [{"value": 9, "temperature": 140}],
                 [{"value": 195, "temperature": 25}, {"value": 138, "temperature": 100}]]
# [{"value": 9}] (a point without temperature) left BAD_CURRENTS on 2026-12-30: the ruling "Optional on every point"
# makes it valid; it is asserted valid in test_point_without_temperature_accepted_reversed_base_cases.
BAD_CURRENTS = [[], [{"temperature": 140}], [9], "9", None, {"value": 9, "temperature": 140},
                [{"value": 9, "temperature": 140, "note": "x"}],
                [{"value": 9, "temperature": 140}, {"value": 9, "temperature": 140}]]


def _current_slots(mosfet_doc, multi_die_doc, module_doc):
    """Every block that carries a MOSFET continuousDrainCurrent: part, die, module switch position."""
    return [(mosfet_doc, _mosfet_di(mosfet_doc)["electrical"]),
            (multi_die_doc, _mosfet_di(multi_die_doc)["dies"][0]["electrical"]),
            (module_doc, _module_electrical(module_doc)["switch"])]


@pytest.mark.parametrize("value", GOOD_CURRENTS)
def test_drain_current_number_or_points(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_CURRENTS)
def test_drain_current_malformed_points_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        assert_valid(sas_validator, doc)
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


def test_ambient_point_drain_current_stays_a_number(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    assert_valid(sas_validator, doc)
    point = _mel(doc)["ambientRatings"][0]["points"][0]
    point["continuousDrainCurrent"] = [{"value": 9, "temperature": 25}]
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# Fields approved 2026-12-26: isolated package on MOSFET and diode, ratedOperatingModes,
# collectorEmitterSaturationVge, antiParallelDiodeTechnology
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("device, example", [
    ("mosfet", "01_mosfet_ipb017n10n5.json"), ("diode", "02_diode_stps30l60ct.json")])
def test_isolated_package_on_mosfet_and_diode(sas_validator, device, example):
    for good in ({"isolatedPackage": True, "isolationVoltage": 2500}, {"isolatedPackage": False}):
        doc, mi = _device(device, example)
        mi["datasheetInfo"]["part"].update(good)
        assert_valid(sas_validator, doc)
    for bad in ({"isolatedPackage": "yes"}, {"isolatedPackage": True, "isolationVoltage": "2500"}):
        doc, mi = _device(device, example)
        mi["datasheetInfo"]["part"].update(bad)
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("modes, ok", [
    (["switching"], True), (["linear"], True), (["switching", "linear"], True),
    ([], False), (["avalanche"], False), (["linear", "linear"], False), ("linear", False)])
def test_mosfet_rated_operating_modes(sas_validator, mosfet_doc, modes, ok):
    _mosfet_di(mosfet_doc)["part"]["ratedOperatingModes"] = modes
    (assert_valid if ok else assert_invalid)(sas_validator, mosfet_doc)


@pytest.mark.parametrize("device, example", [d for d in DEVICE_EXAMPLES if d[0] != "mosfet"])
def test_rated_operating_modes_mosfet_only(sas_validator, device, example):
    doc, mi = _device(device, example)
    assert_valid(sas_validator, doc)
    mi["datasheetInfo"]["part"]["ratedOperatingModes"] = ["linear"]
    assert_invalid(sas_validator, doc)


def test_igbt_saturation_gate_voltage(sas_validator):
    assert_valid(sas_validator, _igbt_el(collectorEmitterSaturationVge=15))
    for bad in ("15", None, {"nominal": 15}):
        assert_invalid(sas_validator, _igbt_el(collectorEmitterSaturationVge=bad))


@pytest.mark.parametrize("part, ok", [
    ({"antiParallelDiode": True, "antiParallelDiodeTechnology": "SiC"}, True),
    ({"antiParallelDiode": True, "antiParallelDiodeTechnology": "Si"}, True),
    ({"antiParallelDiode": True, "antiParallelDiodeTechnology": "GaN"}, False),
    ({"antiParallelDiode": False, "antiParallelDiodeTechnology": "SiC"}, False),
    ({"antiParallelDiodeTechnology": "SiC"}, False)])
def test_igbt_anti_parallel_diode_technology(sas_validator, part, ok):
    (assert_valid if ok else assert_invalid)(sas_validator, _igbt(**part))


def test_anti_parallel_diode_technology_igbt_only(sas_validator):
    assert_valid(sas_validator, _bjt(antiParallelDiode=True))
    assert_invalid(sas_validator, _bjt(antiParallelDiode=True, antiParallelDiodeTechnology="SiC"))


# ---------------------------------------------------------------------------
# Diode V_F / I_R and the PEAS semiconductor thermal resistances as PEAS dimensionWithTolerance, with the
# V_F / I_R / I_FSM test-condition slots and R_th(j-l) (Alf ruling 231, 2026-12-26). MOSFET V_SD is dwt only.
# ---------------------------------------------------------------------------

DWT_GOOD = ({"maximum": 1.8}, {"nominal": 1.5, "maximum": 1.8}, {"minimum": 1.2, "nominal": 1.5, "maximum": 1.8})
DWT_BAD = (1.5, {}, {"nominal": 1.5, "typical": 1.5})
RTH_FIELDS = ("thermalResistanceJunctionCase", "thermalResistanceJunctionAmbient", "thermalResistanceCaseSink",
              "thermalResistanceJunctionSolderPoint", "thermalResistanceJunctionLead")
C4D = "25_diode_sic_vf_leakage_c4d40120d.json"


def test_sic_vf_leakage_example_c4d40120d(sas_validator):
    # Wolfspeed C4D40120D Rev. 10 p2: V_F 1.5 typ / 1.8 max at I_F 20 A, T_j 25 C; I_R 35 uA / 200 uA at 1200 V.
    doc = _ex(C4D)
    el = _diode_di(doc)["electrical"]
    assert el["forwardVoltage"] == {"nominal": 1.5, "maximum": 1.8}
    assert el["reverseLeakageCurrent"] == {"nominal": 3.5e-05, "maximum": 0.0002}
    assert el["surgeCurrentShape"] == "halfSine"
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("field", ("forwardVoltage", "reverseLeakageCurrent"))
def test_diode_vf_ir_are_dimensions(sas_validator, diode_doc, field):
    el = _diode_di(diode_doc)["electrical"]
    for good in DWT_GOOD:
        el[field] = good
        assert_valid(sas_validator, diode_doc)
    for bad in DWT_BAD:
        el[field] = bad
        assert_invalid(sas_validator, diode_doc)


def test_module_diode_vf_is_a_dimension(sas_validator, module_doc):
    el = _module_electrical(module_doc)
    el["diode"] = {"forwardVoltage": {"nominal": 1.5, "maximum": 1.8}, "forwardVoltageAt": 20}
    assert_valid(sas_validator, module_doc)
    el["diode"]["forwardVoltage"] = 1.5
    assert_invalid(sas_validator, module_doc)


@pytest.mark.parametrize("field,parent,value", [
    ("forwardVoltageJunctionTemperature", "forwardVoltage", 25),
    ("reverseLeakageCurrentVoltage", "reverseLeakageCurrent", 1200),
    ("reverseLeakageCurrentJunctionTemperature", "reverseLeakageCurrent", 25),
    ("surgeCurrentDuration", "surgeCurrent", 0.01),
    ("surgeCurrentShape", "surgeCurrent", "halfSine"),
])
def test_diode_condition_slots_need_their_value(schemas, registry, field, parent, value):
    # Checked on the electrical block alone, so the rectifier "V_F required" rule cannot be what rejects it.
    v = Draft202012Validator({"$ref": "https://psma.com/sas/diode.json#/$defs/electrical"}, registry=registry)
    el = dict(_diode_di(_ex(C4D))["electrical"])
    el[field] = value
    assert_valid(v, el)
    del el[parent]
    assert_invalid(v, el)


@pytest.mark.parametrize("field,bad", [
    ("surgeCurrentDuration", 0), ("surgeCurrentDuration", -0.01), ("reverseLeakageCurrentVoltage", 0),
    ("surgeCurrentShape", "sine"), ("surgeCurrentShape", "triangle"),
])
def test_diode_condition_slots_bounds(sas_validator, field, bad):
    doc = _ex(C4D)
    assert_valid(sas_validator, doc)
    _diode_di(doc)["electrical"][field] = bad
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("shape", ("halfSine", "fullSine", "square"))
def test_surge_shape_shared_by_diode_and_thyristor(sas_validator, shape):
    doc = _ex(C4D)
    _diode_di(doc)["electrical"]["surgeCurrentShape"] = shape
    assert_valid(sas_validator, doc)
    th = _ex("08_thyristor_scr_bt151_500r.json")
    surges = _thyristor_electrical(th)["surgeOnStateCurrent"]
    surges[0]["shape"] = shape
    assert_valid(sas_validator, th)
    surges[0]["shape"] = "sine"
    assert_invalid(sas_validator, th)


@pytest.mark.parametrize("field", RTH_FIELDS)
def test_thermal_resistances_are_dimensions(sas_validator, diode_doc, field):
    th = _diode_di(diode_doc)["thermal"]
    for good in ({"nominal": 7.72}, {"maximum": 2.0}, {"nominal": 1.5, "maximum": 2.0}):
        th[field] = good
        assert_valid(sas_validator, diode_doc)
    for bad in (7.72, {}, {"nominal": 7.72, "typical": 7.72}):
        th[field] = bad
        assert_invalid(sas_validator, diode_doc)


def test_die_thermal_resistance_is_a_dimension(sas_validator, multi_die_doc):
    th = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]["thermal"]
    assert th["thermalResistanceJunctionCase"] == {"nominal": 2.0}
    assert_valid(sas_validator, multi_die_doc)
    th["thermalResistanceJunctionCase"] = 2.0
    assert_invalid(sas_validator, multi_die_doc)


def test_vsd_bare_number_refused(sas_validator, mosfet_doc):
    # Ruling 231 Q3: bodyDiodeForwardVoltage is a dimensionWithTolerance only (the plain-number branch is gone).
    assert_invalid(sas_validator, _vsd(mosfet_doc, 0.85))
    assert_valid(sas_validator, _vsd(mosfet_doc, {"nominal": 0.85}))


# ---------------------------------------------------------------------------
# Diode junction capacitance as a PEAS dimensionWithTolerance (DRAFT, not approved): a TYP-column-only
# value is {"nominal": x}, a MAX-column-only value {"maximum": x}; a bare number no longer validates.
# The design-requirement junctionCapacitance (inputs.designRequirements) stays a plain design value.
# ---------------------------------------------------------------------------

def test_typical_only_cj_example_pesd5v0l2bt_q(sas_validator):
    doc = _ex("29_esd_typical_only_cj_pesd5v0l2bt_q.json")
    el = _diode_di(doc)["electrical"]
    assert el["junctionCapacitance"] == {"nominal": 7.5e-11}
    assert el["junctionCapacitanceVr"] == 0.0
    assert_valid(sas_validator, doc)


def test_diode_cj_dimension(sas_validator, diode_doc):
    el = _diode_di(diode_doc)["electrical"]
    for good in ({"nominal": 7.5e-11}, {"maximum": 1.2e-10},
                 {"minimum": 5e-11, "nominal": 7.5e-11, "maximum": 1e-10}):
        el["junctionCapacitance"] = good
        assert_valid(sas_validator, diode_doc)
    for bad in (7.5e-11, {}, {"nominal": 7.5e-11, "typical": 7.5e-11}, "75p"):
        el["junctionCapacitance"] = bad
        assert_invalid(sas_validator, diode_doc)


def test_diode_cj_vr_stays_a_number(sas_validator, diode_doc):
    el = _diode_di(diode_doc)["electrical"]
    el["junctionCapacitance"] = {"maximum": 1.2e-10}
    el["junctionCapacitanceVr"] = 4.0
    assert_valid(sas_validator, diode_doc)
    el["junctionCapacitanceVr"] = {"nominal": 4.0}
    assert_invalid(sas_validator, diode_doc)


# ---------------------------------------------------------------------------
# MOSFET onResistance as a PEAS dimensionWithTolerance (DRAFT, not approved): the printed typical in nominal, the
# printed maximum in maximum; a MAX-column-only value is {"maximum": x}. A bare number no longer validates, on the
# package block, on a die, or on a MOSFET module switch position. The design value
# inputs.designRequirements.onResistance and the limit maximumOnResistance stay plain numbers.
# ---------------------------------------------------------------------------

def test_rdson_typ_and_max_example_r6002end3tl1(sas_validator):
    doc = _ex("26_mosfet_rdson_typ_and_max_r6002end3tl1.json")
    el = _mosfet_di(doc)["electrical"]
    assert el["onResistance"] == {"nominal": 2.8, "maximum": 3.4}
    assert el["onResistanceVgs"] == 10.0
    assert_valid(sas_validator, doc)


def test_mosfet_rdson_dimension(sas_validator, mosfet_doc):
    el = _mosfet_di(mosfet_doc)["electrical"]
    for good in ({"maximum": 0.0017}, {"nominal": 0.0014}, {"nominal": 0.0014, "maximum": 0.0017},
                 {"minimum": 0.001, "nominal": 0.0014, "maximum": 0.0017}):
        el["onResistance"] = good
        assert_valid(sas_validator, mosfet_doc)
    for bad in (0.0017, {}, {"maximum": 0.0017, "typical": 0.0014}, "1.7m", None):
        el["onResistance"] = bad
        assert_invalid(sas_validator, mosfet_doc)


def test_mosfet_rdson_still_required(sas_validator, mosfet_doc):
    del _mosfet_di(mosfet_doc)["electrical"]["onResistance"]
    assert_invalid(sas_validator, mosfet_doc)


def test_die_rdson_is_a_dimension(sas_validator, multi_die_doc):
    el = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]["electrical"]
    assert el["onResistance"] == {"maximum": 0.00256}
    assert_valid(sas_validator, multi_die_doc)
    el["onResistance"] = 0.00256
    assert_invalid(sas_validator, multi_die_doc)


def test_module_switch_rdson_is_a_dimension(sas_validator, module_doc):
    sw = _module_electrical(module_doc)["switch"]
    assert sw["onResistance"] == {"maximum": 0.00144}
    sw["onResistance"] = {"nominal": 0.00144}
    assert_valid(sas_validator, module_doc)
    sw["onResistance"] = 0.00144
    assert_invalid(sas_validator, module_doc)


def test_rdson_design_values_stay_numbers(sas_validator):
    doc = _ex("20_mosfet_seed_design_values.json")
    dr = doc["inputs"]["designRequirements"]
    assert dr["onResistance"] == 0.01 and dr["maximumOnResistance"] == 0.02
    assert_valid(sas_validator, doc)
    for key in ("onResistance", "maximumOnResistance"):
        saved = dr[key]
        dr[key] = {"nominal": saved}
        assert_invalid(sas_validator, doc)
        dr[key] = saved


# ---------------------------------------------------------------------------
# MOSFET onResistancePoints[] and gateChargePoints[] (Alf 2026-12-27, folded into the R_DS(on) landing): R_DS(on)
# and the gate charges at every printed gate drive, beside the unchanged headline scalars. Each point requires its
# gateSourceVoltage; values are PEAS dimensionWithTolerance; closed objects. Headline-equals-a-point, uniqueness
# per condition and the R_DS(on)-vs-V_GS trend are Blade Runner checks, not schema.
# ---------------------------------------------------------------------------

def test_points_example_si4896dy(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    el = _mosfet_di(doc)["electrical"]
    assert [p["gateSourceVoltage"] for p in el["onResistancePoints"]] == [10, 6.0]
    assert el["onResistancePoints"][0]["onResistance"] == {"nominal": 0.0135, "maximum": 0.0165}
    assert el["gateChargePoints"][0]["totalGateCharge"] == {"nominal": 3.4e-08, "maximum": 4.1e-08}
    # the headline scalars stay as they were
    assert el["onResistance"] == {"maximum": 0.0165} and el["totalGateCharge"] == 3.4e-08
    assert_valid(sas_validator, doc)


def test_on_resistance_points_shapes(sas_validator, mosfet_doc):
    el = _mosfet_di(mosfet_doc)["electrical"]
    for good in ([{"gateSourceVoltage": 10, "onResistance": {"maximum": 0.0017}}],
                 [{"gateSourceVoltage": 10, "drainCurrent": 100, "junctionTemperature": 25,
                   "onResistance": {"nominal": 0.0014, "maximum": 0.0017}},
                  {"gateSourceVoltage": 6, "drainCurrent": 50, "onResistance": {"maximum": 0.0023}}],
                 [{"gateSourceVoltage": -4.5, "onResistance": {"nominal": 0.02}}]):
        el["onResistancePoints"] = good
        assert_valid(sas_validator, mosfet_doc)
    for bad in ([],
                [{"onResistance": {"maximum": 0.0017}}],
                [{"gateSourceVoltage": 10}],
                [{"gateSourceVoltage": 10, "onResistance": 0.0017}],
                [{"gateSourceVoltage": 10, "onResistance": {}}],
                [{"gateSourceVoltage": 10, "onResistance": {"maximum": 0.0017}, "temperature": 25}],
                [{"gateSourceVoltage": "10 V", "onResistance": {"maximum": 0.0017}}],
                [{"gateSourceVoltage": 10, "onResistance": {"maximum": 0.0017}}] * 2,
                {"gateSourceVoltage": 10, "onResistance": {"maximum": 0.0017}}):
        el["onResistancePoints"] = bad
        assert_invalid(sas_validator, mosfet_doc)


def test_gate_charge_points_shapes(sas_validator, mosfet_doc):
    el = _mosfet_di(mosfet_doc)["electrical"]
    for good in ([{"gateSourceVoltage": 10, "totalGateCharge": {"nominal": 1.82e-07}}],
                 [{"gateSourceVoltage": 10, "drainSourceVoltage": 50, "drainCurrent": 100,
                   "totalGateCharge": {"nominal": 1.82e-07, "maximum": 2.4e-07},
                   "gateSourceCharge": {"nominal": 5.6e-08}, "gateDrainCharge": {"nominal": 3.4e-08}},
                  {"gateSourceVoltage": 4.5, "totalGateCharge": {"nominal": 9e-08}}],
                 [{"gateSourceVoltage": 10, "gateDrainCharge": {"maximum": 3.4e-08}}]):
        el["gateChargePoints"] = good
        assert_valid(sas_validator, mosfet_doc)
    for bad in ([],
                [{"totalGateCharge": {"nominal": 1.82e-07}}],
                [{"gateSourceVoltage": 10}],
                [{"gateSourceVoltage": 10, "drainSourceVoltage": 50}],
                [{"gateSourceVoltage": 10, "totalGateCharge": 1.82e-07}],
                [{"gateSourceVoltage": 10, "gateSourceCharge": 5.6e-08}],
                [{"gateSourceVoltage": 10, "totalGateCharge": {"nominal": 1.82e-07}, "outputCharge": {"nominal": 1e-7}}],
                [{"gateSourceVoltage": 10, "totalGateCharge": {"typical": 1.82e-07}}]):
        el["gateChargePoints"] = bad
        assert_invalid(sas_validator, mosfet_doc)


def test_points_headline_scalars_unchanged(sas_validator, mosfet_doc):
    """The arrays are optional and add nothing to the required set: the headline fields keep their types, and a
    record carrying points still needs its headline onResistance and totalGateCharge."""
    el = _mosfet_di(mosfet_doc)["electrical"]
    el["onResistancePoints"] = [{"gateSourceVoltage": 10, "onResistance": el["onResistance"]}]
    el["gateChargePoints"] = [{"gateSourceVoltage": 10, "totalGateCharge": {"nominal": el["totalGateCharge"]}}]
    assert_valid(sas_validator, mosfet_doc)
    for key in ("onResistance", "totalGateCharge"):
        saved = el.pop(key)
        assert_invalid(sas_validator, mosfet_doc)
        el[key] = saved
    el["totalGateCharge"] = {"nominal": el["totalGateCharge"]}
    assert_invalid(sas_validator, mosfet_doc)


def test_die_points(sas_validator, multi_die_doc):
    el = multi_die_doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]["dies"][0]["electrical"]
    el["onResistancePoints"] = [{"gateSourceVoltage": 10.0, "drainCurrent": 50.0, "onResistance": {"maximum": 0.00256}}]
    el["gateChargePoints"] = [{"gateSourceVoltage": 10.0, "totalGateCharge": {"nominal": 2.9e-08}}]
    assert_valid(sas_validator, multi_die_doc)
    el["gateChargePoints"] = [{"gateSourceVoltage": 10.0, "totalGateCharge": 2.9e-08}]
    assert_invalid(sas_validator, multi_die_doc)


def test_module_switch_points(sas_validator, module_doc):
    sw = _module_electrical(module_doc)["switch"]
    sw["onResistancePoints"] = [{"gateSourceVoltage": 18, "onResistance": {"maximum": 0.00144}}]
    assert_valid(sas_validator, module_doc)
    sw["onResistancePoints"] = [{"onResistance": {"maximum": 0.00144}}]
    assert_invalid(sas_validator, module_doc)


# ---------------------------------------------------------------------------
# currentRatingPoint.reference: case (default) | heatsink (Alf 2026-12-27). Infineon XHP modules print
# "I_D 1000 A at T_H = 45 C": a heatsink-referred point, never a case rating.
# ---------------------------------------------------------------------------

HEATSINK_EXAMPLE = "27_module_heatsink_rating_ff1300uxtr23t2m1p.json"


def test_heatsink_example_validates(sas_validator):
    doc = _ex(HEATSINK_EXAMPLE)
    assert_valid(sas_validator, doc)
    assert _di(doc)["electrical"]["switch"]["continuousDrainCurrent"] == [
        {"value": 1000, "temperature": 45, "reference": "heatsink"}]
    assert _di(doc)["electrical"]["switch"]["bodyDiodeContinuousCurrent"] == [
        {"value": 870, "temperature": 45, "reference": "heatsink"}]


GOOD_REFERENCED = [[{"value": 1000, "temperature": 45, "reference": "heatsink"}],
                   [{"value": 9, "temperature": 140, "reference": "case"}],
                   [{"value": 195, "temperature": 25}, {"value": 1000, "temperature": 45, "reference": "heatsink"}]]
BAD_REFERENCED = [[{"value": 1000, "temperature": 45, "reference": "ambient"}],
                  [{"value": 1000, "temperature": 45, "reference": "Heatsink"}],
                  [{"value": 1000, "temperature": 45, "reference": None}],
                  [{"value": 1000, "reference": "heatsink"}]]


@pytest.mark.parametrize("value", GOOD_REFERENCED)
def test_current_point_reference_accepted(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_REFERENCED)
def test_current_point_reference_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


def _igbt_with_current(current):
    return {"igbt": {"manufacturerInfo": {"name": "X", "reference": "X", "datasheetInfo": {
        "part": {"partNumber": "X", "technology": "Si"},
        "electrical": {"collectorEmitterVoltage": 1200, "collectorEmitterSaturation": 1.7,
                       "gateThresholdVoltage": {"nominal": 5.8}, "continuousCollectorCurrent": current},
        "provenance": [{"source": "manufacturerDatasheet", "sourceUrl": "https://example.com/x.pdf",
                        "retrievedDate": "2026-12-27"}]}}}}


@pytest.mark.parametrize("value", GOOD_REFERENCED)
def test_igbt_collector_current_point_reference_accepted(sas_validator, value):
    assert_valid(sas_validator, _igbt_with_current(value))


@pytest.mark.parametrize("value", BAD_REFERENCED)
def test_igbt_collector_current_point_reference_rejected(sas_validator, value):
    assert_valid(sas_validator, _igbt_with_current([{"value": 300, "temperature": 25}]))
    assert_invalid(sas_validator, _igbt_with_current(value))


# ---------------------------------------------------------------------------
# currentRatingPoint.reference: junction (Alf 2026-12-27). TI LMG3410R070 prints "continuous drain current 40 A at
# T_J = 25 C, 30 A at T_J = 100 C": junction-referred points, never a case rating.
# ---------------------------------------------------------------------------

JUNCTION_REF_EXAMPLE = "28_mosfet_junction_rating_lmg3410r070.json"


def test_junction_reference_example_validates(sas_validator):
    doc = _ex(JUNCTION_REF_EXAMPLE)
    assert_valid(sas_validator, doc)
    electrical = _di(doc)["electrical"]
    assert electrical["continuousDrainCurrent"] == [
        {"value": 40, "temperature": 25, "reference": "junction"},
        {"value": 30, "temperature": 100, "reference": "junction"}]
    assert "continuousDrainCurrentAt100C" not in electrical


GOOD_JUNCTION = [[{"value": 40, "temperature": 25, "reference": "junction"},
                  {"value": 30, "temperature": 100, "reference": "junction"}],
                 [{"value": 17, "temperature": 25, "reference": "junction"}],
                 [{"value": 195, "temperature": 25}, {"value": 40, "temperature": 25, "reference": "junction"}]]
BAD_JUNCTION = [[{"value": 40, "temperature": 25, "reference": "Junction"}],
                [{"value": 40, "temperature": 25, "reference": "tj"}],
                [{"value": 40, "temperature": 25, "reference": "junction", "note": "Tj"}],
                [{"value": 40, "reference": "junction"}]]


@pytest.mark.parametrize("value", GOOD_JUNCTION)
def test_current_point_junction_accepted(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_JUNCTION)
def test_current_point_junction_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("value", GOOD_JUNCTION)
def test_igbt_collector_current_point_junction_accepted(sas_validator, value):
    assert_valid(sas_validator, _igbt_with_current(value))


@pytest.mark.parametrize("value", BAD_JUNCTION)
def test_igbt_collector_current_point_junction_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt_with_current(value))


# ---------------------------------------------------------------------------
# bodyDiodeContinuousCurrent takes the continuousCurrentRating shape (Alf 2026-12-27): Infineon XHP prints
# "I_S 870 A at T_H = 45 C". The ambientRatings point keeps its number-only I_S (a T_A row).
# ---------------------------------------------------------------------------

GOOD_BODY_DIODE = [46, [{"value": 870, "temperature": 45, "reference": "heatsink"}],
                   [{"value": 46, "temperature": 25}, {"value": 30, "temperature": 100, "reference": "case"}],
                   [{"value": 40, "temperature": 25, "reference": "junction"}]]
BAD_BODY_DIODE = [[], "46", [{"value": 870, "temperature": 45, "reference": "ambient"}],
                  [{"value": 870, "reference": "heatsink"}], [{"value": 870, "temperature": 45, "note": "x"}]]


@pytest.mark.parametrize("value", GOOD_BODY_DIODE)
def test_body_diode_current_number_or_points(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["bodyDiodeContinuousCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_BODY_DIODE)
def test_body_diode_current_malformed_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["bodyDiodeContinuousCurrent"] = value
        assert_invalid(sas_validator, doc)


def test_ambient_point_body_diode_current_stays_a_number(sas_validator):
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    assert_valid(sas_validator, doc)
    pts = _mel(doc)["ambientRatings"][0]["points"]
    pts[0]["bodyDiodeContinuousCurrent"] = 2.8
    assert_valid(sas_validator, doc)
    pts[0]["bodyDiodeContinuousCurrent"] = [{"value": 2.8, "temperature": 25}]
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# part.technologyNotStated: bjt, diode, igbt and optocoupler only, in the place of technology, with maker's evidence
# ---------------------------------------------------------------------------
NO_TECH = {"source": "manufacturerDatasheet", "sourceName": "X data sheet", "fields": ["part.technology"],
           "verification": "partNamed", "verificationDate": "2026-12-29"}
NO_TECH_EXAMPLES = [("bjt", "30_bjt_quad_no_technology_mat14.json"),
                    ("diode", "29_esd_typical_only_cj_pesd5v0l2bt_q.json"),
                    ("optocoupler", "11_optocoupler_vo617a_3.json"),
                    ("igbt", "37_igbt_ignition_clamped_energy_fgb3236_f085.json")]


def _no_tech(device, example, **evidence):
    """The example with the marker instead of technology and one evidence entry; None drops a key of it."""
    doc = _ex(example)
    di = doc[device]["manufacturerInfo"]["datasheetInfo"]
    di["part"].pop("technology", None)
    di["part"]["technologyNotStated"] = True
    di["provenance"] = [{k: v for k, v in {**NO_TECH, **evidence}.items() if v is not None}]
    return doc, di


def test_mat14_example_states_no_technology(sas_validator):
    doc = _ex("30_bjt_quad_no_technology_mat14.json")
    part = doc["bjt"]["manufacturerInfo"]["datasheetInfo"]["part"]
    assert part["technologyNotStated"] is True and "technology" not in part
    assert_valid(sas_validator, doc)


def test_tlp383_example_states_no_detector_technology(sas_validator):
    doc = _ex("31_optocoupler_no_technology_tlp383.json")
    part = doc["optocoupler"]["manufacturerInfo"]["datasheetInfo"]["part"]
    assert part["technologyNotStated"] is True and "technology" not in part
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("device, example", NO_TECH_EXAMPLES)
@pytest.mark.parametrize("evidence", [
    {}, {"fields": ["datasheetInfo.part.technology"]}, {"retracted": False},
    {"source": "manufacturerParametric", "verification": "seriesConfirmed"}])
def test_technology_not_stated_with_evidence(sas_validator, device, example, evidence):
    assert_valid(sas_validator, _no_tech(device, example, **evidence)[0])


@pytest.mark.parametrize("device, example", NO_TECH_EXAMPLES)
@pytest.mark.parametrize("evidence", [
    {"source": "distributor"}, {"source": "convention", "derivation": "x"}, {"fields": ["part.subType"]},
    {"fields": None}, {"verification": "notAttempted"}, {"verification": None, "verificationDate": None},
    {"retracted": True, "retractionReason": "superseded"}])
def test_technology_not_stated_needs_maker_evidence(sas_validator, device, example, evidence):
    assert_invalid(sas_validator, _no_tech(device, example, **evidence)[0])


@pytest.mark.parametrize("device, example", NO_TECH_EXAMPLES)
def test_technology_not_stated_without_provenance_rejected(sas_validator, device, example):
    doc, di = _no_tech(device, example)
    del di["provenance"]
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("device, example", NO_TECH_EXAMPLES)
def test_technology_or_marker_exactly_one(sas_validator, device, example):
    doc, di = _no_tech(device, example)
    di["part"]["technology"] = "Si"
    assert_invalid(sas_validator, doc)      # both
    del di["part"]["technologyNotStated"]
    assert_valid(sas_validator, doc)        # technology alone
    del di["part"]["technology"]
    assert_invalid(sas_validator, doc)      # neither
    di["part"]["technologyNotStated"] = False
    assert_invalid(sas_validator, doc)      # false states nothing


OTHER_DEVICES = [
    ("mosfet", "01_mosfet_ipb017n10n5.json"), ("module", "03_module_ff2mr12w3m1h.json"),
    ("thyristor", "08_thyristor_scr_bt151_500r.json"),
    ("jfet", "12_jfet_jfe150.json"), ("rfTransistor", "21_rftransistor_mrf101an.json")]


@pytest.mark.parametrize("device, example", OTHER_DEVICES)
def test_technology_still_required_on_other_devices(sas_validator, device, example):
    doc = _ex(example)
    assert_valid(sas_validator, doc)
    del doc[device]["manufacturerInfo"]["datasheetInfo"]["part"]["technology"]
    assert_invalid(sas_validator, doc)
    assert_invalid(sas_validator, _no_tech(device, example)[0])


def test_igbt_technology_or_marker(sas_validator):
    """Alf 2027-01-02: an IGBT whose sheet names no material carries the marker, with the maker's evidence."""
    doc = _igbt()
    assert_valid(sas_validator, doc)
    di = doc["igbt"]["manufacturerInfo"]["datasheetInfo"]
    del di["part"]["technology"]
    assert_invalid(sas_validator, doc)      # neither
    di["part"]["technologyNotStated"] = True
    assert_invalid(sas_validator, doc)      # marker without evidence
    di["provenance"] = [NO_TECH]
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("device", ["bjt", "diode", "igbt", "optocoupler"])
def test_seed_needs_no_technology(sas_validator, device):
    assert_valid(sas_validator, {device: {}})


# ---------------------------------------------------------------------------
# currentRatingPoint.limitedBy: silicon | package (DRAFT 2026-12-30, Alf: "Draft a typed limit field"). Datasheets
# print two continuous ratings at one case temperature: onsemi FDB016N04AL7 "306 A (T_C = 25 C, Silicon Limited)",
# "216 A (T_C = 100 C, Silicon Limited)", "160 A (T_C = 25 C, Package Limited)". One point per temperature AND kind.
# ---------------------------------------------------------------------------

LIMITED_BY_EXAMPLE = "34_mosfet_silicon_and_package_limit_fdb016n04al7.json"


def test_limited_by_example_validates(sas_validator):
    doc = _ex(LIMITED_BY_EXAMPLE)
    assert_valid(sas_validator, doc)
    electrical = _di(doc)["electrical"]
    assert electrical["continuousDrainCurrent"] == [
        {"value": 306, "temperature": 25, "limitedBy": "silicon"},
        {"value": 216, "temperature": 100, "limitedBy": "silicon"},
        {"value": 160, "temperature": 25, "limitedBy": "package"}]
    assert "continuousDrainCurrentAt100C" not in electrical


# onsemi FDD8770 (35 A Package Limited, 210 A Die Limited); onsemi FDB088N08 (package figure ABOVE the silicon one);
# onsemi FCB20N60_F085 (one figure, "limited by bondwire configuration"); Vishay SiB5215DK (P-channel, -9 A package
# limited at T_C = 25 C and 70 C); an unlabelled figure beside a package figure at 25 C (a shape of the schema: no
# sheet is named for it; onsemi FDB8870's "Package current limitation is 80A" has no temperature and is a case of
# GOOD_NO_TEMPERATURE below); one point of each kind at 25 C (Infineon IAUCN08S5L160T prints "42 A DC current" and
# "42 A Chip limitation"); the same kind at 25 C under another reference; the same kind twice away from 25 C.
GOOD_LIMITED = [
    [{"value": 35, "temperature": 25, "limitedBy": "package"}, {"value": 210, "temperature": 25, "limitedBy": "silicon"}],
    [{"value": 85, "temperature": 25, "limitedBy": "silicon"}, {"value": 60, "temperature": 100, "limitedBy": "silicon"},
     {"value": 120, "temperature": 25, "limitedBy": "package"}],
    [{"value": 20, "temperature": 25, "limitedBy": "package"}],
    [{"value": -9, "temperature": 25, "limitedBy": "package"}, {"value": -9, "temperature": 70, "limitedBy": "package"}],
    [{"value": 160, "temperature": 25}, {"value": 80, "temperature": 25, "limitedBy": "package"}],
    [{"value": 42, "temperature": 25}, {"value": 42, "temperature": 25, "limitedBy": "silicon"},
     {"value": 30, "temperature": 25, "limitedBy": "package"}],
    [{"value": 306, "temperature": 25, "reference": "case", "limitedBy": "silicon"},
     {"value": 160, "temperature": 25, "reference": "case", "limitedBy": "package"}],
    [{"value": 306, "temperature": 25, "limitedBy": "silicon"},
     {"value": 250, "temperature": 25, "reference": "heatsink", "limitedBy": "silicon"}],
    [{"value": 306, "temperature": 25, "limitedBy": "package"},
     {"value": 40, "temperature": 25, "reference": "junction", "limitedBy": "package"}],
    [{"value": 216, "temperature": 100, "limitedBy": "silicon"}, {"value": 200, "temperature": 100, "limitedBy": "silicon"}],
]
# not an enum value (a printed label, another spelling, a third kind, null, a list); a free-text companion key.
# ([{"value": 160, "limitedBy": "package"}], a point without its temperature, stood here in the first commit of this
# draft; the ruling "Optional on every point" makes it valid: it is a case of GOOD_NO_TEMPERATURE below.)
BAD_LIMITED = [
    [{"value": 120, "temperature": 25, "limitedBy": "bondWire"}],
    [{"value": 306, "temperature": 25, "limitedBy": "Silicon"}],
    [{"value": 160, "temperature": 25, "limitedBy": "Package Limited"}],
    [{"value": 306, "temperature": 25, "limitedBy": "junction"}],
    [{"value": 306, "temperature": 25, "limitedBy": None}],
    [{"value": 306, "temperature": 25, "limitedBy": ["silicon", "package"]}],
    [{"value": 160, "temperature": 25, "limitedBy": "package", "limitNote": "bond wires"}],
]
# At a case temperature of 25 C a list holds at most one point of each kind: none, silicon, package.
BAD_TWINS_AT_25C = [
    [{"value": 306, "temperature": 25}, {"value": 160, "temperature": 25}],
    [{"value": 306, "temperature": 25}, {"value": 160, "temperature": 25, "reference": "case"}],
    [{"value": 306, "temperature": 25, "limitedBy": "silicon"}, {"value": 300, "temperature": 25, "limitedBy": "silicon"}],
    [{"value": 160, "temperature": 25, "limitedBy": "package"},
     {"value": 120, "temperature": 25.0, "reference": "case", "limitedBy": "package"}],
    [{"value": 306, "temperature": 25, "limitedBy": "silicon"}, {"value": 216, "temperature": 100, "limitedBy": "silicon"},
     {"value": 160, "temperature": 25, "limitedBy": "package"}, {"value": 150, "temperature": 25, "limitedBy": "package"}],
]


@pytest.mark.parametrize("value", GOOD_LIMITED)
def test_current_point_limited_by_accepted(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_LIMITED)
def test_current_point_limited_by_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_TWINS_AT_25C)
def test_one_case_point_at_25c_per_kind_of_limit(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value[:1]
        assert_valid(sas_validator, doc)
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


# Vishay SiE822DF prints I_S "50 A at T_C = 25 C" under the note "Package limited is 50 A".
@pytest.mark.parametrize("value", GOOD_LIMITED)
def test_body_diode_current_limited_by_accepted(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["bodyDiodeContinuousCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_LIMITED + BAD_TWINS_AT_25C)
def test_body_diode_current_limited_by_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["bodyDiodeContinuousCurrent"] = value
        assert_invalid(sas_validator, doc)


# Infineon AIGB50N65H5: "DC collector current, limited by Tvjmax: T_c = 25 C value limited by bondwire 80.0 A;
# T_c = 100 C 56.0 A".
def test_igbt_collector_current_limited_by_bondwire(sas_validator):
    assert_valid(sas_validator, _igbt_with_current([{"value": 80, "temperature": 25, "limitedBy": "package"},
                                                    {"value": 56, "temperature": 100, "limitedBy": "silicon"}]))


@pytest.mark.parametrize("value", GOOD_LIMITED)
def test_igbt_collector_current_limited_by_accepted(sas_validator, value):
    assert_valid(sas_validator, _igbt_with_current(value))


@pytest.mark.parametrize("value", BAD_LIMITED + BAD_TWINS_AT_25C)
def test_igbt_collector_current_limited_by_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt_with_current(value))


def test_limited_by_belongs_to_a_point_only(sas_validator, mosfet_doc):
    """limitedBy is a key of a rating point: not of electrical beside a plain number, not of an ambient point."""
    electrical = _mosfet_di(mosfet_doc)["electrical"]
    assert_valid(sas_validator, mosfet_doc)
    electrical["limitedBy"] = "package"
    assert_invalid(sas_validator, mosfet_doc, contains="'limitedBy' was unexpected")
    del electrical["limitedBy"]
    doc = _ex("13_mosfet_ambient_only_si4896dy.json")
    assert_valid(sas_validator, doc)
    _mel(doc)["ambientRatings"][0]["points"][0]["limitedBy"] = "package"
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# currentRatingPoint.temperature is optional (Alf 2026-12-30: "Optional on every point"). Absent = the datasheet
# prints no temperature for the figure; never 25 C. AOS AOT1404L prints "I_D 220 A at T_C = 25 C, 157 A at
# T_C = 100 C" and note G "The maximum current limited by package is 120A."; onsemi FDB8870 prints "160 A
# (T_C = 25 C, V_GS = 10 V) (Note 1)" and "Notes: 1: Package current limitation is 80A."
# ---------------------------------------------------------------------------

NO_TEMPERATURE_EXAMPLE = "35_mosfet_package_limit_without_temperature_aot1404l.json"


def test_example_without_temperature_validates(sas_validator):
    doc = _ex(NO_TEMPERATURE_EXAMPLE)
    assert_valid(sas_validator, doc)
    electrical = _di(doc)["electrical"]
    assert electrical["continuousDrainCurrent"] == [
        {"value": 220, "temperature": 25},
        {"value": 157, "temperature": 100},
        {"value": 120, "limitedBy": "package"}]
    assert "continuousDrainCurrentAt100C" not in electrical


# AOS AOT1404L; onsemi FDB8870; a lone package figure; a lone silicon figure; a lone figure without temperature and
# without kind; one point of each kind without temperature; a 25 C point and a point without temperature of one kind
# (package, none, silicon) are two different figures; P-channel sign; beside a heatsink point; beside a labelled twin.
GOOD_NO_TEMPERATURE = [
    [{"value": 220, "temperature": 25}, {"value": 157, "temperature": 100}, {"value": 120, "limitedBy": "package"}],
    [{"value": 160, "temperature": 25}, {"value": 80, "limitedBy": "package"}],
    [{"value": 80, "limitedBy": "package"}],
    [{"value": 80, "limitedBy": "silicon"}],
    [{"value": 9}],
    [{"value": 9}, {"value": 12, "limitedBy": "silicon"}, {"value": 8, "limitedBy": "package"}],
    [{"value": 160, "temperature": 25, "limitedBy": "package"}, {"value": 80, "limitedBy": "package"}],
    [{"value": 160, "temperature": 25}, {"value": 150}],
    [{"value": 306, "temperature": 25, "limitedBy": "silicon"}, {"value": 300, "limitedBy": "silicon"}],
    [{"value": -14, "temperature": 25}, {"value": -13.5, "limitedBy": "package"}],
    [{"value": 1000, "temperature": 45, "reference": "heatsink"}, {"value": 800, "limitedBy": "package"}],
    [{"value": 306, "temperature": 25, "limitedBy": "silicon"}, {"value": 160, "temperature": 25, "limitedBy": "package"},
     {"value": 150, "limitedBy": "package"}],
]
# reference without temperature (every value, with and without a kind); a temperature that is not a number; a point
# without value; an empty point; a free-text companion key.
BAD_NO_TEMPERATURE = [
    [{"value": 80, "reference": "case", "limitedBy": "package"}],
    [{"value": 80, "reference": "case"}],
    [{"value": 80, "reference": "heatsink", "limitedBy": "package"}],
    [{"value": 80, "reference": "junction", "limitedBy": "silicon"}],
    [{"value": 80, "temperature": None, "limitedBy": "package"}],
    [{"value": 80, "temperature": "notPrinted", "limitedBy": "package"}],
    [{"limitedBy": "package"}],
    [{}],
    [{"value": 80, "limitedBy": "package", "condition": "note 1"}],
]
# Among the points without temperature a list holds at most one of each kind: none, silicon, package.
BAD_TWINS_NO_TEMPERATURE = [
    [{"value": 9}, {"value": 10}],
    [{"value": 80, "limitedBy": "package"}, {"value": 35, "limitedBy": "package"}],
    [{"value": 80, "limitedBy": "silicon"}, {"value": 35, "limitedBy": "silicon"}],
    [{"value": 160, "temperature": 25}, {"value": 80, "limitedBy": "package"}, {"value": 35, "limitedBy": "package"}],
    [{"value": 160, "temperature": 25}, {"value": 150}, {"value": 80, "limitedBy": "package"}, {"value": 140}],
]


@pytest.mark.parametrize("value", GOOD_NO_TEMPERATURE)
def test_current_point_without_temperature_accepted(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_NO_TEMPERATURE)
def test_current_point_without_temperature_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        assert_valid(sas_validator, doc)
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_TWINS_NO_TEMPERATURE)
def test_one_point_without_temperature_per_kind_of_limit(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = value[:-1]
        assert_valid(sas_validator, doc)
        electrical["continuousDrainCurrent"] = value
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("value", GOOD_NO_TEMPERATURE)
def test_body_diode_current_without_temperature_accepted(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["bodyDiodeContinuousCurrent"] = value
        assert_valid(sas_validator, doc)


@pytest.mark.parametrize("value", BAD_NO_TEMPERATURE + BAD_TWINS_NO_TEMPERATURE)
def test_body_diode_current_without_temperature_rejected(sas_validator, mosfet_doc, multi_die_doc, module_doc, value):
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["bodyDiodeContinuousCurrent"] = value
        assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("value", GOOD_NO_TEMPERATURE)
def test_igbt_collector_current_without_temperature_accepted(sas_validator, value):
    assert_valid(sas_validator, _igbt_with_current(value))


@pytest.mark.parametrize("value", BAD_NO_TEMPERATURE + BAD_TWINS_NO_TEMPERATURE)
def test_igbt_collector_current_without_temperature_rejected(sas_validator, value):
    assert_invalid(sas_validator, _igbt_with_current(value))


def test_point_without_temperature_accepted_reversed_base_cases(sas_validator, mosfet_doc, multi_die_doc, module_doc):
    """The two documents that tests older than this draft refused for a missing temperature, now valid by the ruling:
    [{"value": 9}] (was test_drain_current_malformed_points_rejected[value1]) and [{"value": 115}] on an IGBT module
    switch (was test_igbt_collector_current_rejects_malformed_points[bad1])."""
    for doc, electrical in _current_slots(mosfet_doc, multi_die_doc, module_doc):
        electrical["continuousDrainCurrent"] = [{"value": 9}]
        assert_valid(sas_validator, doc)
    _igbt_module(module_doc)["continuousCollectorCurrent"] = [{"value": 115}]
    assert_valid(sas_validator, module_doc)


# ---------------------------------------------------------------------------
# IGBT rows as printed: switchingPoints, saturationPoints, coPackedDiode, selfClampedEnergyPoints (approved 2027-01-02)
# ---------------------------------------------------------------------------
IGBT_FULL = "36_igbt_switching_points_fgh40t65upd.json"
IGBT_IGNITION = "37_igbt_ignition_clamped_energy_fgb3236_f085.json"


def _igbt_di(example=IGBT_FULL):
    doc = _ex(example)
    return doc, doc["igbt"]["manufacturerInfo"]["datasheetInfo"]


@pytest.mark.parametrize("example", [IGBT_FULL, IGBT_IGNITION])
def test_igbt_printed_rows_examples(sas_validator, example):
    assert_valid(sas_validator, _igbt_di(example)[0])


@pytest.mark.parametrize("flag", [None, False])
def test_igbt_diode_block_needs_the_diode_flag(sas_validator, flag):
    doc, di = _igbt_di()
    di["part"].pop("antiParallelDiode")
    if flag is not None:
        di["part"]["antiParallelDiode"] = flag
    assert_invalid(sas_validator, doc)
    del di["electrical"]["coPackedDiode"]
    assert_valid(sas_validator, doc)


@pytest.mark.parametrize("block, change", [
    ("switchingPoints", {"remark": "typical"}), ("switchingPoints", {"load": "half bridge"}),
    ("switchingPoints", {"gateResistance": -1}), ("switchingPoints", {"supplyVoltage": 0}),
    ("switchingPoints", {"turnOnEnergy": None, "turnOnEnergyIncludesDiodeRecovery": True}),
    ("saturationPoints", {"remark": "x"}), ("saturationPoints", {"temperatureReference": "board"})])
def test_igbt_point_rejects(sas_validator, block, change):
    doc, di = _igbt_di()
    row = di["electrical"][block][0]
    for k, v in change.items():
        if v is None:
            row.pop(k)
        else:
            row[k] = v
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("block, field", [
    ("switchingPoints", "temperatureReference"), ("switchingPoints", "temperature"),
    ("saturationPoints", "collectorCurrent"), ("saturationPoints", "gateEmitterVoltage"),
    ("saturationPoints", "collectorEmitterSaturation")])
def test_igbt_point_needs(sas_validator, block, field):
    doc, di = _igbt_di()
    del di["electrical"][block][0][field]
    assert_invalid(sas_validator, doc)


def test_igbt_switching_point_needs_a_measured_value(sas_validator):
    doc, di = _igbt_di()
    di["electrical"]["switchingPoints"][0] = {"collectorCurrent": 40.0}
    assert_invalid(sas_validator, doc)


def test_igbt_clamped_energy_point_needs_the_energy(sas_validator):
    doc, di = _igbt_di(IGBT_IGNITION)
    del di["electrical"]["selfClampedEnergyPoints"][0]["energy"]
    assert_invalid(sas_validator, doc)


# ---------------------------------------------------------------------------
# electrical.gateChargeNotPublished: in the place of totalGateCharge, with maker's evidence (Alf 2027-01-02, ruling 282)
# ---------------------------------------------------------------------------
NO_QG = "38_mosfet_no_gate_charge_printed_2n7002l.json"


def _no_qg():
    doc = _ex(NO_QG)
    return doc, doc["mosfet"]["manufacturerInfo"]["datasheetInfo"]


def test_gate_charge_not_published_example(sas_validator):
    doc, di = _no_qg()
    assert di["electrical"]["gateChargeNotPublished"] is True and "totalGateCharge" not in di["electrical"]
    assert_valid(sas_validator, doc)


def test_gate_charge_or_marker(sas_validator):
    doc, di = _no_qg()
    di["electrical"]["gateChargeNotPublished"] = False
    assert_invalid(sas_validator, doc)      # false states nothing
    del di["electrical"]["gateChargeNotPublished"]
    assert_invalid(sas_validator, doc)      # neither
    di["electrical"]["totalGateCharge"] = 1e-9
    assert_valid(sas_validator, doc)        # the value alone


@pytest.mark.parametrize("field, value", [
    ("totalGateCharge", 1e-9), ("totalGateChargeVgs", 10), ("gateSourceCharge", 1e-10), ("gateDrainCharge", 1e-10),
    ("gateChargePoints", [{"gateSourceVoltage": 10, "totalGateCharge": {"nominal": 1e-9}}])])
def test_gate_charge_not_published_excludes_gate_charge(sas_validator, field, value):
    doc, di = _no_qg()
    di["electrical"][field] = value
    assert_invalid(sas_validator, doc)


def test_gate_charge_not_published_still_needs_threshold(sas_validator):
    doc, di = _no_qg()
    del di["electrical"]["gateThresholdVoltage"]
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("change", [
    {"source": "distributor"}, {"fields": ["electrical.onResistance"]}, {"fields": None},
    {"verification": "notAttempted"}, {"retracted": True, "retractionReason": "superseded"}])
def test_gate_charge_not_published_needs_maker_evidence(sas_validator, change):
    doc, di = _no_qg()
    di["provenance"][1] = {k: v for k, v in {**di["provenance"][1], **change}.items() if v is not None}
    assert_invalid(sas_validator, doc)


def test_gate_charge_not_published_contradicts_a_curve(sas_validator):
    doc, di = _no_qg()
    curve = _ex("26_mosfet_rdson_typ_and_max_r6002end3tl1.json")["mosfet"]["manufacturerInfo"]["datasheetInfo"]["curves"]["gateCharge"]
    di["curves"] = {"gateCharge": curve}
    assert_invalid(sas_validator, doc)


@pytest.mark.parametrize("path, ok", [("dies.0.electrical.totalGateCharge", True), ("electrical.onResistance", False)])
def test_gate_charge_not_published_per_die(sas_validator, path, ok):
    doc, di = _no_qg()
    e = di.pop("electrical")
    e.pop("continuousDrainCurrent")
    di["part"]["dieConfiguration"] = "dual"
    di["dies"] = [{"name": n, "subType": "nChannel", "electrical": e} for n in ("Q1", "Q2")]
    di["provenance"][1]["fields"] = [path]
    (assert_valid if ok else assert_invalid)(sas_validator, doc)


def test_gate_charge_not_published_refused_in_a_module(sas_validator, module_doc):
    assert_valid(sas_validator, module_doc)
    e = _module_electrical(module_doc)["switch"]
    for k in ("totalGateCharge", "totalGateChargeVgs", "gateSourceCharge", "gateDrainCharge", "gateChargePoints"):
        e.pop(k, None)
    e["gateChargeNotPublished"] = True
    assert_invalid(sas_validator, module_doc)
