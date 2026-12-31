// Minimal dependency-free unit tests for sas_to_cias.
#include "SasConverter.hpp"
#include "Fidelity.hpp"
#include "CiasConverter.hpp"          // sibling CIAS: the leaves' real consumer (test-only dependency)
#include "CiasCircuitConverter.hpp"
#include "DimensionJson.hpp"         // PEAS::resolve_dimensional_values (V_F is a dimensionWithTolerance, ruling 231)
#include <nlohmann/json.hpp>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <tuple>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <vector>

using nlohmann::json;
using PEAS::Fidelity;

#include <catch2/catch_test_macros.hpp>
#define CHECK_MSG(cond, ...) do { INFO(__VA_ARGS__); CHECK(cond); } while (0)

// Every lowering states its request (decisions of 2026-12-08, no default). The tests written before the request
// existed describe the SPICE diode card lowering (Kirchhoff's) at 25 degC (D19's v1 temperature) with the
// piecewiseLinearCharge Coss (the only Coss model before decision 1 of 2026-12-08 evening); they state it here.
static const SAS::SasLoweringRequest kCard =
    SAS::SasLoweringRequest::spice_diode_card(25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);

// ABT #3021 (WP0 A part 2) helper. Non-aborting: the reason enum of the SasConversionError the call throws, or an
// empty optional when it does not throw one (that fails the CHECK it feeds, and the test case goes on), so every
// refusal is checked on its own. Assertions are on the enum, never on the message text.
template <class F>
static std::optional<SAS::SasErrorReason> refusal(F&& f) {
    try {
        f();
    } catch (const SAS::SasConversionError& e) {
        return e.reason();
    } catch (const std::exception&) {
        return std::nullopt;
    }
    return std::nullopt;
}

static double mosfet_ron(const json& leaf) {   // a dimensionWithTolerance since the SAS R_DS(on) change
    return PEAS::resolve_dimensional_values(leaf.at("components").at(0).at("data").at("semiconductor").at("mosfet")
               .at("manufacturerInfo").at("datasheetInfo").at("electrical").at("onResistance"));
}
static double mosfet_vth(const json& leaf) {
    return leaf.at("components").at(0).at("data").at("semiconductor").at("mosfet")
               .at("manufacturerInfo").at("datasheetInfo").at("electrical")
               .at("gateThresholdVoltage").at("nominal").get<double>();
}
// The ngspice subckt the CIAS emitter renders for a leaf: an ideal (REQUIREMENTS) atom is a requirements
// seed with no electrical block, so its ideal values exist only in what CIAS emits from it.
static std::string emitted(const json& leaf) {
    json brick = leaf;
    if (!brick.contains("name") || brick.at("name").get<std::string>().empty()) brick["name"] = "leaf";
    return CIAS::CiasCircuitConverter().to_subckt(CIAS::CiasCircuit::from_json(brick));
}
static bool emits(const json& leaf, const std::string& card) {
    const std::string sub = emitted(leaf);
    INFO("emitted subckt:\n" << sub);
    return sub.find(card) != std::string::npos;
}
static double diode_vf(const json& leaf) {
    return PEAS::resolve_dimensional_values(leaf.at("components").at(0).at("data").at("semiconductor").at("diode")
               .at("manufacturerInfo").at("datasheetInfo").at("electrical").at("forwardVoltage"));
}

TEST_CASE("SAS sas_to_cias", "[sas]") {
    // --- mosfet, real (DATASHEET): Ron + Vth from electrical ---
    json mosfetDoc = json::parse(R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Infineon", "datasheetInfo": {
            "part": { "partNumber": "IPW60R070", "technology": "Si", "subType": "nChannel" },
            "electrical": { "drainSourceVoltage": 650, "onResistance": {"maximum": 0.07},
                "continuousDrainCurrent": 30, "gateThresholdVoltage": { "nominal": 3.0 },
                "totalGateCharge": 1.5e-7 },
            "modelParams": { "vto": 3.5 } } } } }
    })");
    // ABT #3021 (Alf 2026-12-07, "assertions follow the new rule"; fixture unchanged): a DATASHEET MOSFET needs
    // its curves.cossVsVds (proposal §6.6, D9). This document states none, so it is refused, with and without
    // stored model params. Was: lowered, Ron 0.07 / Vth 3.0 (3 ports), Vth 3.5 from modelParams.vto.
    CHECK(refusal([&] { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == SAS::SasErrorReason::CossCurveMissing);
    CHECK(refusal([&] { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::DATASHEET, true), kCard); })
          == SAS::SasErrorReason::CossCurveMissing);

    // REQUIREMENTS on a bound part -> an ideal switch (no Coss, no body diode) with the part's OWN datasheet values
    // (Alf 2026-12-03, every fidelity; rewrite approved 2026-12-08). Was: the requirements seed, emitted as MKF SW1
    // (Vt=2.5 Ron=0.01).
    json mleafIdeal = SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    CHECK(mleafIdeal.at("components").size() == 1);
    CHECK(mosfet_ron(mleafIdeal) == 0.07);
    CHECK(mosfet_vth(mleafIdeal) == 3.0);
    CHECK_MSG(emits(mleafIdeal, "SW(Vt=3 Vh=0.5 Ron=0.07 Roff=1e6)"),
              "mosfet ideal, bound part: Ron = its onResistance 0.07, Vt = its gateThresholdVoltage 3.0");

    // --- diode, real ---
    json diodeDoc = json::parse(R"({
        "semiconductor": { "diode": { "manufacturerInfo": { "name": "Wolfspeed", "datasheetInfo": {
            "part": { "partNumber": "C3D10065A", "technology": "SiC" },
            "electrical": { "reverseVoltage": 650, "forwardVoltage": {"nominal": 1.5}, "forwardCurrent": 10 } } } } }
    })");
    // ABT #3021 (D11): a DATASHEET diode needs its V_F(I_F) curve; one Vf point cannot give Rd. Was: lowered,
    // 2 ports, Vf 1.5 from electrical.
    CHECK(refusal([&] { SAS::sas_to_cias(diodeDoc, Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == SAS::SasErrorReason::DiodeCurveMissing);

    json dleafIdeal = SAS::sas_to_cias(diodeDoc, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    CHECK_MSG(emits(dleafIdeal, "D(IS=1e-14 N=1 RS=1e-6)"), "diode ideal: IS=1e-14 (= MKF DIDEAL)");

    // --- MKF_MODEL throws ---
    bool threw = false;
    try { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::MKF_MODEL), kCard); }
    catch (const std::exception&) { threw = true; }
    CHECK_MSG(threw, "MKF_MODEL origin throws for SAS");
}

TEST_CASE("SAS ideal diode carries the requirement junction capacitance; a real one does not", "[sas][diode][cj]") {
    // A not-yet-selected diode states the C_j it is designed with in its design requirements. The ideal
    // atom is the requirements seed (ideal forward characteristic) and carries the inputs, so CIAS emits
    // that C_j.
    json seed = json::parse(R"({
        "semiconductor": { "diode": {} },
        "inputs": { "designRequirements": { "deviceType": "diode", "ratedReverseVoltage": 600,
            "junctionCapacitance": 1e-10, "junctionCapacitanceVr": 10 } }
    })");
    json ideal = SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    const json& atom = ideal.at("components").at(0).at("data");
    CHECK(emits(ideal, "D(IS=1e-14 N=1 RS=1e-6 CJO="));
    CHECK_FALSE(atom.at("semiconductor").at("diode").contains("manufacturerInfo"));
    REQUIRE(atom.contains("inputs"));
    CHECK(atom.at("inputs").at("designRequirements").at("junctionCapacitance") == 1e-10);
    CHECK(atom.at("inputs").at("designRequirements").at("junctionCapacitanceVr") == 10);

    // No requirement C_j: the seed still carries the document's inputs (peas.json requires them), and
    // the ideal model has no junction capacitance.
    seed["inputs"]["designRequirements"].erase("junctionCapacitance");
    seed["inputs"]["designRequirements"].erase("junctionCapacitanceVr");
    const json noCj = SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    CHECK(noCj.at("components").at(0).at("data").at("inputs") == seed.at("inputs"));
    CHECK(emits(noCj, "D(IS=1e-14 N=1 RS=1e-6)"));

    // A real part: its datasheet alone, the requirement is not carried.
    json real = json::parse(R"({
        "semiconductor": { "diode": { "manufacturerInfo": { "name": "Wolfspeed", "datasheetInfo": {
            "part": { "partNumber": "C3D10065A", "technology": "SiC" },
            "electrical": { "reverseVoltage": 650, "forwardVoltage": {"nominal": 1.5}, "forwardCurrent": 10 } } } } },
        "inputs": { "designRequirements": { "deviceType": "diode",
            "junctionCapacitance": 1e-10, "junctionCapacitanceVr": 10 } }
    })");
    // ABT #3021 (D11): this real part states one Vf point and no V_F(I_F) curve, so it is refused at DATASHEET.
    // Was: lowered, atom without inputs. The "real atom does not carry the requirement" premise is checked on
    // MUR460 (a real part with a curve) in "SAS DATASHEET diode MUR460 ...".
    CHECK(refusal([&] { SAS::sas_to_cias(real, Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == SAS::SasErrorReason::DiodeCurveMissing);
}

TEST_CASE("SAS real MOSFET -> multi-atom (switch + Coss + body diode)", "[sas][real][mosfet]") {
    json doc = json::parse(R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Infineon", "datasheetInfo": {
            "part": { "partNumber": "IPP60R099", "technology": "Si", "subType": "nChannel" },
            "electrical": { "drainSourceVoltage": 600, "onResistance": {"maximum": 0.099},
                "continuousDrainCurrent": 30, "gateThresholdVoltage": { "nominal": 3.5 },
                "totalGateCharge": 1.5e-7,
                "outputCapacitance": 1.9e-10, "bodyDiodeForwardVoltage": {"nominal": 0.9} } } } } }
    })");
    // ABT #3021 (§6.6, D9): the single-point outputCapacitance is not a Coss model; without curves.cossVsVds the
    // part is refused at DATASHEET. Was: lowered to Q + Coss (linear 190 pF) + Dbody (0.9 V). The multi-atom
    // premise is checked on IPP65R045C7 in "SAS DATASHEET MOSFET IPP65R045C7 ...".
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == SAS::SasErrorReason::CossCurveMissing);
    CHECK_MSG(SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard).at("components").size() == 1,
              "ideal MOSFET = single switch atom");
}

TEST_CASE("SAS real MOSFET without package-level electrical is refused, not guessed", "[sas][real][mosfet][dies]") {
    // SAS-RFC 0002: a multi-die package carries per-die electricals (dies[]) and no package-level ones. The
    // single-switch leaf has no die to pick on the caller's behalf, so a real-fidelity conversion throws.
    json doc = json::parse(R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "onsemi", "datasheetInfo": {
            "part": { "partNumber": "DUAL-DIE-EXAMPLE", "technology": "Si" } } } } }
    })");
    bool threw = false;
    std::string what;
    try { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard); }
    catch (const std::exception& e) { threw = true; what = e.what(); }
    CHECK_MSG(threw, "real MOSFET without electrical throws");
    CHECK_MSG(what.find("no package-level electrical") != std::string::npos, "the message names the gap: " << what);
    // A bound part is simulated with its own datasheet values at every fidelity (Alf 2026-12-03; rewrite approved
    // 2026-12-08), so REQUIREMENTS needs the package-level electrical too: the same gap is a typed refusal there.
    // Was: "ideal fidelity never reads the datasheet, so it still converts" (emitted Ron=0.01).
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard); })
          == SAS::SasErrorReason::PerDieElectricalNotLowerable);
}

TEST_CASE("SAS BJT, per-die or without h_FE, throws a typed error", "[sas][bjt]") {
    // ABT #2705 added BJT lowering, so the old premise ("BJT is not lowered") is retired; the fixtures are
    // unchanged. A multi-die BJT (dies[], no package electrical) must keep failing loudly at every
    // fidelity: there is no package block to fall back to, and picking one die on the caller's behalf
    // would invent a part. The single-die fixture states no h_FE, so it cannot be modelled either; and
    // neither document carries the seed requirements (polarity, minimumDcCurrentGain).
    json perDie = json::parse(R"({
        "semiconductor": { "bjt": { "manufacturerInfo": { "name": "Analog Devices", "datasheetInfo": {
            "part": { "partNumber": "SSM2212RZ", "technology": "Si", "dieConfiguration": "dual" },
            "dies": [
                { "name": "Channel 1", "subType": "npn", "electrical": { "collectorEmitterVoltage": 40, "collectorCurrent": 0.02 } },
                { "name": "Channel 2", "subType": "npn", "electrical": { "collectorEmitterVoltage": 40, "collectorCurrent": 0.02 } } ] } } } }
    })");
    json single = json::parse(R"({
        "semiconductor": { "bjt": { "manufacturerInfo": { "name": "onsemi", "datasheetInfo": {
            "part": { "partNumber": "2N3904", "technology": "Si", "subType": "npn" },
            "electrical": { "collectorEmitterVoltage": 40, "collectorCurrent": 0.2 } } } } }
    })");
    auto reason = [](const json& doc, Fidelity::Origin origin) {
        try { SAS::sas_to_cias(doc, Fidelity(origin), kCard); }
        catch (const SAS::SasConversionError& e) { return e.reason(); }
        FAIL("expected SAS::SasConversionError");
        return SAS::SasErrorReason::UnknownPin;
    };
    CHECK(reason(perDie, Fidelity::Origin::DATASHEET) == SAS::SasErrorReason::PerDieElectricalNotLowerable);
    CHECK(reason(single, Fidelity::Origin::DATASHEET) == SAS::SasErrorReason::MissingField);
    CHECK(reason(perDie, Fidelity::Origin::REQUIREMENTS) == SAS::SasErrorReason::MissingField);
    CHECK(reason(single, Fidelity::Origin::REQUIREMENTS) == SAS::SasErrorReason::MissingField);
}

// ═══ ABT #2705: BJT, multi-diode packages, optocoupler ═════════════════════════════════════════
// Fixtures are real catalogue records, copied verbatim from TAS/data (diodes.ndjson / bjts.ndjson, looked
// up by exact part number on 2026-12-01), except where a comment says a test input was added. The
// optocoupler is the SAS worked example 11_optocoupler_vo617a_3.json (Vishay VO617A-3, values read from the
// datasheet): TAS/data holds no optocoupler record yet.
namespace abt2705 {
static const char* kCMPT3904 = R"JSON({"semiconductor": {"bjt": {"manufacturerInfo": {"name": "Central Semiconductor", "reference": "CMPT3904", "datasheetUrl": "https://central.aeminc.com/datasheets/CMPT3904_06.PDF", "datasheetInfo": {"part": {"partNumber": "CMPT3904", "case": "SOT-23 (TO-236AB)", "package": "SOT-23 (TO-236AB)", "subType": "npn", "technology": "Si"}, "electrical": {"collectorCurrent": 0.2, "powerDissipation": 0.35, "collectorEmitterVoltage": 40.0, "dcCurrentGain": {"minimum": 100.0, "maximum": 350.0}, "saturationVoltage": 0.2, "transitionFrequency": 300000000.0, "saturationVoltageIc": 0.01, "dcCurrentGainIc": 0.01}, "thermal": {"junctionTemperatureMin": -65.0, "junctionTemperatureMax": 150.0}, "mechanical": {"assemblyType": "smt", "case": "SOT-23 (TO-236AB)"}, "provenance": [{"source": "manufacturerParametric", "sourceName": "Central Semiconductor parametric search", "sourceUrl": "https://my.centralsemi.com/paraSearch/parametricSearch_v1_1.php?task=bldPartTable2&PGroup=20&subGroup=10&rcdPerPage=9999&currPage=1", "retrievedDate": "2026-11-13", "fields": ["part.partNumber", "part.case", "part.package", "part.subType", "part.technology", "electrical.collectorCurrent", "electrical.powerDissipation", "electrical.collectorEmitterVoltage", "electrical.dcCurrentGain", "electrical.saturationVoltage", "electrical.transitionFrequency", "mechanical.assemblyType", "mechanical.case"], "verification": "valuesReadFromSource", "verificationDate": "2026-11-13", "verificationMethod": "Values taken from this part's row of the vendor's own parametric table for its product group, as printed with units; converted to SI units only, none derived or added."}, {"source": "manufacturerDatasheet", "sourceName": "Central Semiconductor datasheet", "sourceUrl": "https://central.aeminc.com/datasheets/CMPT3904_06.PDF", "retrievedDate": "2026-11-13", "fields": ["thermal.junctionTemperatureMin", "thermal.junctionTemperatureMax", "part.technology"], "verification": "valuesReadFromSource", "verificationMethod": "Read from the datasheet's own text: the material named in its title, the junction temperature range and rating-temperature header of its maximum-ratings table, and the threshold voltage row of its electrical-characteristics table.", "verificationDate": "2026-11-13"}, {"source": "manufacturerParametric", "sourceName": "Central Semiconductor parametric search", "sourceUrl": "https://my.centralsemi.com/paraSearch/parametricSearch_v1_1.php?task=bldPartTable2&PGroup=20&subGroup=10&rcdPerPage=9999&currPage=1", "retrievedDate": "2026-11-13", "fields": ["electrical.saturationVoltageIc"], "verification": "valuesReadFromSource", "verificationDate": "2026-11-15", "verificationMethod": "V_CE(sat) 200mV max at I_C = 10mA, I_B = 1mA"}, {"source": "manufacturerParametric", "sourceName": "Central Semiconductor parametric search", "sourceUrl": "https://my.centralsemi.com/paraSearch/parametricSearch_v1_1.php?task=bldPartTable2&PGroup=20&subGroup=10&rcdPerPage=9999&currPage=1", "retrievedDate": "2026-11-13", "fields": ["electrical.dcCurrentGainIc"], "verification": "valuesReadFromSource", "verificationDate": "2026-11-15", "verificationMethod": "h_FE min 100 max 350 at I_C = 10mA"}]}}}}})JSON";
static const char* kBU406G = R"JSON({"semiconductor": {"bjt": {"manufacturerInfo": {"name": "onsemi", "reference": "BU406G", "status": "production", "datasheetInfo": {"part": {"partNumber": "BU406G", "subType": "npn", "technology": "Si", "case": "TO-220-3"}, "electrical": {"collectorEmitterVoltage": 200.0, "collectorCurrent": 7.0, "collectorBaseVoltage": 400.0, "saturationVoltage": 1.0, "transitionFrequency": 10000000.0, "powerDissipation": 60.0, "saturationVoltageIc": 5.0}, "provenance": [{"source": "manufacturerParametric", "sourceName": "onsemi parametric search", "retrievedDate": "2026-06-24"}, {"source": "derived", "sourceName": "JEDEC TO-220 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the TO-220 package"}, {"source": "manufacturerParametric", "sourceName": "onsemi product page", "sourceUrl": "https://www.onsemi.com/products/discrete-power-modules/general-purpose-and-low-vcesat-transistors/bu406", "retrievedDate": "2026-10-09", "verification": "partNamed", "verificationDate": "2026-10-09"}, {"source": "manufacturerDatasheet", "sourceName": "onsemi BU406G datasheet", "sourceUrl": "https://www.onsemi.com/pdf/datasheet/bu406-d.pdf", "retrievedDate": "2026-11-15", "fields": ["electrical.saturationVoltageIc"], "verification": "valuesReadFromSource", "verificationDate": "2026-11-15", "verificationMethod": "V_CE(sat) 1 V at I_C = 5 A"}], "mechanical": {"landPattern": {"pattern": "singleRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.00254, "y": 0.0, "shape": "rectangle", "width": 0.001905, "height": 0.002, "drill": 0.0011, "plated": true}, {"id": "2", "x": 0.0, "y": 0.0, "shape": "oval", "width": 0.001905, "height": 0.002, "drill": 0.0011, "plated": true}, {"id": "3", "x": 0.00254, "y": 0.0, "shape": "oval", "width": 0.001905, "height": 0.002, "drill": 0.0011, "plated": true}]}}}}}}})JSON";
static const char* kVS30CPQ060 = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Vishay", "reference": "VS-30CPQ060", "status": "production", "datasheetUrl": "https://www.vishay.com/docs/96454/vs-30cpq050-n3.pdf", "datasheetInfo": {"part": {"partNumber": "VS-30CPQ060", "series": "30CPQ", "technology": "Si", "subType": "schottky", "case": "TO-247AC", "dieConfiguration": "dual", "internalConnection": "commonCathode"}, "electrical": {"reverseVoltage": 60, "forwardCurrent": 15.0, "surgeCurrent": 325, "forwardVoltage": {"nominal": 0.56}, "forwardVoltageAt": 15, "reverseLeakageCurrent": {"nominal": 0.0005}, "junctionCapacitance": {"nominal": 1.8e-09}, "junctionCapacitanceVr": 5, "powerDissipation": 100}, "modelParams": {"is": 1.5e-05, "n": 1.05, "rs": 0.01, "cj0": 1.8e-09, "vj": 0.5, "m": 0.5, "bv": 60}, "thermal": {"thermalResistanceJunctionCase": {"nominal": 1.5}, "thermalResistanceJunctionAmbient": {"nominal": 40}, "junctionTemperatureMax": 150, "junctionTemperatureMin": -65}, "mechanical": {"assemblyType": "tht", "case": "TO-247AC", "length": {"nominal": 0.021}, "width": {"nominal": 0.016}, "height": {"nominal": 0.005}, "landPattern": {"pattern": "singleRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.00545, "y": 0.0, "shape": "rectangle", "width": 0.0025, "height": 0.0045, "drill": 0.0015, "plated": true}, {"id": "2", "x": 0.00545, "y": 0.0, "shape": "oval", "width": 0.0025, "height": 0.0045, "drill": 0.0015, "plated": true}]}, "pinout": [{"pin": "1", "name": "K", "function": "cathode"}, {"pin": "2", "name": "A", "function": "anode"}]}, "provenance": [{"source": "manufacturerParametric", "verification": "partNamed", "verificationDate": "2026-08-01", "sourceName": "Vishay parametric search", "sourceUrl": "https://www.vishay.com/docs/96454/vs-30cpq050-n3.pdf", "retrievedDate": "2026-08-01"}, {"source": "derived", "sourceName": "JEDEC TO-247-2 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the TO-247-2 package"}, {"source": "manual", "sourceName": "JEDEC TO-247-2 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.pinout"], "derivation": "pinout for the TO-247-2 package"}, {"source": "manufacturerDatasheet", "sourceName": "Vishay datasheet", "sourceUrl": "https://www.vishay.com/docs/96454/vs-30cpq050-n3.pdf", "retrievedDate": "2026-10-10", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-10"}]}}, "distributorsInfo": [{"name": "Digi-Key", "reference": "30CPQ060-ND", "cost": {"value": 2.5, "currency": "USD"}, "stock": 8000}, {"name": "Vishay", "packaging": "Tube", "moq": 1, "vpe": 30, "cost": {"value": 2.5, "currency": "USD"}}]}}})JSON";
static const char* kBAT54S = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Nexperia", "reference": "BAT54S", "status": "production", "datasheetInfo": {"part": {"partNumber": "BAT54S", "series": "BAT54", "technology": "Si", "subType": "schottky", "case": "SOT-23", "dieConfiguration": "dual", "internalConnection": "series"}, "electrical": {"reverseVoltage": 30.0, "forwardCurrent": 0.2, "surgeCurrent": 0.6, "forwardVoltage": {"nominal": 0.8}, "forwardVoltageAt": 0.1, "reverseLeakageCurrent": {"nominal": 2e-06}, "junctionCapacitance": {"nominal": 1e-11}, "junctionCapacitanceVr": 1.0, "reverseRecoveryTime": {"nominal": 5e-09}}, "thermal": {"junctionTemperatureMax": 150.0, "thermalResistanceJunctionAmbient": {"nominal": 500.0}}, "mechanical": {"assemblyType": "smt", "case": "SOT-23", "landPattern": {"pattern": "dualRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.000625, "y": -0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "2", "x": -0.000625, "y": 0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "3", "x": 0.00125, "y": 0.0, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}]}}, "provenance": [{"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54S.pdf", "retrievedDate": "2026-09-24", "verification": "valuesReadFromSource", "verificationDate": "2026-09-24", "fields": ["electrical.reverseVoltage", "electrical.forwardCurrent", "electrical.surgeCurrent", "electrical.powerDissipation", "electrical.forwardVoltage", "electrical.forwardVoltageAt", "electrical.reverseLeakageCurrent", "electrical.junctionCapacitance", "electrical.junctionCapacitanceVr", "electrical.reverseRecoveryTime", "thermal.junctionTemperatureMax", "thermal.thermalResistanceJunctionAmbient", "part.case", "mechanical.case"]}, {"source": "derived", "sourceName": "JEDEC SOT-23 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the SOT-23 package"}, {"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54S.pdf", "retrievedDate": "2026-10-10", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent", "electrical.surgeCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-10"}]}, "datasheetUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54S.pdf"}}}})JSON";
static const char* kBAT54A = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Nexperia", "reference": "BAT54A", "status": "production", "datasheetInfo": {"part": {"partNumber": "BAT54A", "series": "BAT54", "technology": "Si", "subType": "schottky", "case": "SOT-23", "dieConfiguration": "dual", "internalConnection": "commonAnode"}, "electrical": {"reverseVoltage": 30.0, "forwardCurrent": 0.2, "surgeCurrent": 0.6, "forwardVoltage": {"nominal": 0.8}, "forwardVoltageAt": 0.1, "reverseLeakageCurrent": {"nominal": 2e-06}, "junctionCapacitance": {"nominal": 1e-11}, "junctionCapacitanceVr": 1.0, "reverseRecoveryTime": {"nominal": 5e-09}}, "thermal": {"junctionTemperatureMax": 150.0, "thermalResistanceJunctionAmbient": {"nominal": 500.0}}, "mechanical": {"assemblyType": "smt", "case": "SOT-23", "landPattern": {"pattern": "dualRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.000625, "y": -0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "2", "x": -0.000625, "y": 0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "3", "x": 0.00125, "y": 0.0, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}]}}, "provenance": [{"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54A.pdf", "retrievedDate": "2026-09-24", "verification": "valuesReadFromSource", "verificationDate": "2026-09-24", "fields": ["electrical.reverseVoltage", "electrical.forwardCurrent", "electrical.surgeCurrent", "electrical.powerDissipation", "electrical.forwardVoltage", "electrical.forwardVoltageAt", "electrical.reverseLeakageCurrent", "electrical.junctionCapacitance", "electrical.junctionCapacitanceVr", "electrical.reverseRecoveryTime", "thermal.junctionTemperatureMax", "thermal.thermalResistanceJunctionAmbient", "part.case", "mechanical.case"]}, {"source": "derived", "sourceName": "JEDEC SOT-23 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the SOT-23 package"}, {"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54A.pdf", "retrievedDate": "2026-10-10", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent", "electrical.surgeCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-10"}]}, "datasheetUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54A.pdf"}}}})JSON";
static const char* kUFB130FA20 = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Vishay", "reference": "VS-UFB130FA20", "status": "production", "family": "VS-UFB130FA20", "datasheetUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "datasheetInfo": {"part": {"partNumber": "VS-UFB130FA20", "series": "VS-UFB130FA20", "technology": "Si", "subType": "rectifier", "case": "SOT-227", "dieConfiguration": "dual", "internalConnection": "independent"}, "electrical": {"reverseVoltage": 200.0, "forwardCurrent": 65.0, "forwardVoltage": {"nominal": 0.75}, "surgeCurrent": 890.0}, "provenance": [{"source": "manufacturerParametric", "verification": "partNamed", "verificationDate": "2026-08-01", "sourceName": "Vishay parametric search", "sourceUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "retrievedDate": "2026-08-01"}, {"source": "manufacturerDatasheet", "sourceName": "Vishay datasheet", "sourceUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "retrievedDate": "2026-09-24", "verification": "valuesReadFromSource", "verificationDate": "2026-09-24", "fields": ["datasheetInfo.electrical.reverseVoltage", "datasheetInfo.electrical.forwardCurrent"]}, {"source": "manufacturerDatasheet", "sourceName": "Vishay datasheet", "sourceUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "retrievedDate": "2026-10-17", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent", "electrical.surgeCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-17"}]}}}}})JSON";
static const char* kGBU4K = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Vishay", "reference": "GBU4K", "status": "production", "datasheetInfo": {"part": {"partNumber": "GBU4K", "series": "GBU", "technology": "Si", "subType": "rectifier", "case": "GBU"}, "electrical": {"reverseVoltage": 800, "forwardCurrent": 4.0, "forwardVoltage": {"nominal": 1.0}, "forwardVoltageAt": 4.0, "surgeCurrent": 120, "reverseLeakageCurrent": {"nominal": 5e-06}, "powerDissipation": 8.0}, "thermal": {"junctionTemperatureMax": 150, "junctionTemperatureMin": -65, "thermalResistanceJunctionCase": {"nominal": 5}, "thermalResistanceJunctionAmbient": {"nominal": 30}}, "mechanical": {"assemblyType": "tht", "case": "GBU"}, "provenance": [{"source": "manufacturerParametric", "verification": "inferredNotVerified", "verificationDate": "2026-07-31", "sourceName": "Vishay parametric search"}]}}}}})JSON";
static const char* kVO617A3 = R"JSON({"semiconductor": {"optocoupler": {"manufacturerInfo": {"name": "Vishay", "reference": "VO617A-3", "status": "production", "description": "Optocoupler, phototransistor output, 5300 VRMS, CTR 100-200 %, DIP-4", "datasheetUrl": "https://www.vishay.com/docs/83430/vo617a.pdf", "datasheetInfo": {"part": {"partNumber": "VO617A-3", "series": "VO617A", "technology": "Si", "subType": "phototransistor", "case": "DIP-4"}, "electrical": {"numberOfChannels": 1, "inputForwardCurrentMax": 0.06, "inputReverseVoltageMax": 6, "inputSurgeCurrent": 1.5, "inputSurgeCurrentDuration": 1e-05, "inputPowerDissipation": 0.07, "inputForwardVoltage": {"minimum": 1.0, "nominal": 1.35, "maximum": 1.65}, "inputForwardVoltageCurrent": 0.06, "collectorEmitterVoltage": 80, "emitterCollectorVoltage": 7, "collectorCurrent": 0.05, "collectorPeakCurrent": 0.1, "collectorDarkCurrent": {"nominal": 5e-09, "maximum": 1e-07}, "collectorDarkCurrentVce": 10, "saturationVoltage": {"nominal": 0.25, "maximum": 0.4}, "saturationVoltageForwardCurrent": 0.005, "saturationVoltageCollectorCurrent": 0.001, "currentTransferRatio": {"minimum": 1.0, "maximum": 2.0}, "currentTransferRatioForwardCurrent": 0.005, "currentTransferRatioVce": 5, "outputPowerDissipation": 0.15, "totalPowerDissipation": 0.2, "riseTime": {"nominal": 2e-06}, "fallTime": {"nominal": 2e-06}, "turnOnTime": {"nominal": 3e-06}, "turnOffTime": {"nominal": 2.3e-06}, "switchingLoadResistance": 75, "switchingSaturated": false, "cutoffFrequency": 190000.0, "isolation": {"withstandVoltageRms": 5300, "withstandVoltageDuration": 60, "workingVoltage": 890, "transientVoltage": 8000, "barrierCapacitance": 4e-13, "creepage": 0.007, "clearance": 0.007, "distanceThroughInsulation": 0.0004, "comparativeTrackingIndex": 175, "materialGroup": "IIIa", "pollutionDegree": "PD2"}}, "mechanical": {"case": "DIP-4", "pinout": [{"pin": "1", "name": "A", "function": "anode"}, {"pin": "2", "name": "C", "function": "cathode"}, {"pin": "3", "name": "E", "function": "emitter"}, {"pin": "4", "name": "C", "function": "collector"}]}, "provenance": [{"source": "manufacturerDatasheet", "sourceName": "Vishay VO617A data sheet, document 83430 Rev. 2.8 (22-Jan-2025)", "sourceUrl": "https://www.vishay.com/docs/83430/vo617a.pdf", "retrievedDate": "2026-10-18", "verification": "valuesReadFromSource", "verificationDate": "2026-10-18", "verificationMethod": "CTR at IF 5 mA, VCE 5 V; non-saturated switching at IF 5 mA, VCC 5 V, RL 75 ohm; RIO given only at 115 C and 175 C"}]}}}}})JSON";

static const json& atom_of(const json& leaf, const std::string& comp) {
    for (const auto& c : leaf.at("components")) if (c.at("name") == comp) return c.at("data");
    throw std::runtime_error("no component " + comp);
}
static std::vector<std::string> port_names(const json& leaf) {
    std::vector<std::string> v;
    for (const auto& p : leaf.at("ports")) v.push_back(p.at("name").get<std::string>());
    return v;
}
// The (component, pin) endpoints of the leaf net exposed at `port`.
static std::set<std::pair<std::string, std::string>> port_net(const json& leaf, const std::string& port) {
    for (const auto& c : leaf.at("connections")) {
        bool exposed = false;
        std::set<std::pair<std::string, std::string>> eps;
        for (const auto& e : c.at("endpoints")) {
            if (e.contains("port") && e.at("port") == port) exposed = true;
            if (e.contains("component")) eps.insert({e.at("component").get<std::string>(), e.at("pin").get<std::string>()});
        }
        if (exposed) return eps;
    }
    throw std::runtime_error("no net at port " + port);
}
template <class F>
static SAS::SasConversionError expect_sas_error(F&& f) {
    try { f(); }
    catch (const SAS::SasConversionError& e) { return e; }
    FAIL("expected SAS::SasConversionError");
    throw std::logic_error("unreachable");
}
static bool has_field(const SAS::SasConversionError& e, const std::string& suffix) {
    for (const auto& f : e.fields())
        if (f.size() >= suffix.size() && f.compare(f.size() - suffix.size(), suffix.size(), suffix) == 0) return true;
    return false;
}
} // namespace abt2705
using namespace abt2705;

TEST_CASE("SAS BJT CMPT3904 (Central) -> transistor leaf carrying polarity and h_FE", "[sas][bjt][abt2705]") {
    json doc = json::parse(kCMPT3904);
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "Q3");
    CHECK(port_names(leaf) == std::vector<std::string>{"collector", "base", "emitter"});
    REQUIRE(leaf.at("components").size() == 1);
    const json& bjt = atom_of(leaf, "Q").at("semiconductor").at("bjt");
    const json& ds = bjt.at("manufacturerInfo").at("datasheetInfo");
    CHECK(ds.at("part").at("subType") == "npn");
    CHECK(ds.at("electrical").at("dcCurrentGain").at("minimum") == 100.0);
    CHECK(ds.at("electrical").at("dcCurrentGain").at("maximum") == 350.0);
    CHECK(ds.at("electrical").at("transitionFrequency") == 3e8);
    CHECK(atom_of(leaf, "Q").at("inputs").at("designRequirements").at("deviceType") == "bjt");
    CHECK(port_net(leaf, "base") == std::set<std::pair<std::string, std::string>>{{"Q", "base"}});
}

TEST_CASE("SAS BJT BU406G (onsemi) without h_FE throws MissingField naming dcCurrentGain", "[sas][bjt][abt2705]") {
    json doc = json::parse(kBU406G);
    auto e = expect_sas_error([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(e.reason() == SAS::SasErrorReason::MissingField);
    CHECK(has_field(e, "electrical.dcCurrentGain"));
    CHECK(e.fields().size() == 1);
}

TEST_CASE("SAS BJT seed: polarity + minimumDcCurrentGain define it, either missing throws", "[sas][bjt][abt2705]") {
    json seed = json::parse(R"({ "semiconductor": { "bjt": {} },
        "inputs": { "designRequirements": { "deviceType": "bjt", "polarity": "pnp", "minimumDcCurrentGain": 80 } } })");
    json leaf = SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    const json& atom = atom_of(leaf, "Q");
    CHECK(atom.at("semiconductor").at("bjt").empty());
    CHECK(atom.at("inputs").at("designRequirements").at("polarity") == "pnp");
    CHECK(atom.at("inputs").at("designRequirements").at("minimumDcCurrentGain") == 80);

    json noPol = seed; noPol["inputs"]["designRequirements"].erase("polarity");
    auto e1 = expect_sas_error([&] { SAS::sas_to_cias(noPol, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard); });
    CHECK(e1.reason() == SAS::SasErrorReason::MissingField);
    CHECK(has_field(e1, "designRequirements.polarity"));
    json noGain = seed; noGain["inputs"]["designRequirements"].erase("minimumDcCurrentGain");
    auto e2 = expect_sas_error([&] { SAS::sas_to_cias(noGain, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard); });
    CHECK(has_field(e2, "designRequirements.minimumDcCurrentGain"));
}

TEST_CASE("SAS commonCathode dual VS-30CPQ060 -> two diode atoms on anode1/anode2/cathode", "[sas][diode][dual][abt2705]") {
    json doc = json::parse(kVS30CPQ060);
    // ABT #3021 (D11): the record states one Vf point (0.56 V at 15 A) and no V_F(I_F) curve, so it is refused
    // at DATASHEET. Was: lowered, ports anode1/anode2/cathode, D1/D2 with Vf 0.56 V at 15 A, common cathode.
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "D6"); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    // ideal fidelity keeps the package wiring, idealises the values
    json ideal = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    CHECK(ideal.at("components").size() == 2);
    CHECK_FALSE(atom_of(ideal, "D1").at("semiconductor").at("diode").contains("manufacturerInfo"));
    CHECK(emits(ideal, "D(IS=1e-14 N=1 RS=1e-6)"));
}

TEST_CASE("SAS commonCathode pin numbers map through mechanical.pinout, strictly", "[sas][diode][pinout][abt2705]") {
    json doc = json::parse(kVS30CPQ060);
    // The record's own pinout lists two pins (1 = cathode, 2 = anode) for a three-terminal dual, so its
    // anodes cannot be told apart: the mapping refuses instead of guessing.
    CHECK(SAS::leaf_port_for_pin(doc, "anode2") == "anode2");   // a leaf port name passes through
    auto e = expect_sas_error([&] { SAS::leaf_port_for_pin(doc, "2"); });
    CHECK(e.reason() == SAS::SasErrorReason::PinoutInconsistent);
    auto u = expect_sas_error([&] { SAS::leaf_port_for_pin(doc, "3"); });
    CHECK(u.reason() == SAS::SasErrorReason::UnknownPin);
    // Test input, not catalogue data: the same record with a three-pin pinout (two anode pins, one cathode
    // pin) to exercise the mapping rule. The anodes take anode1/anode2 in ascending pin order.
    json three = doc;
    three["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["mechanical"]["pinout"] = json::parse(R"([
        {"pin": "1", "name": "A1", "function": "anode"}, {"pin": "2", "name": "K", "function": "cathode"},
        {"pin": "3", "name": "A2", "function": "anode"}])");
    CHECK(SAS::leaf_port_for_pin(three, "1") == "anode1");
    CHECK(SAS::leaf_port_for_pin(three, "2") == "cathode");
    CHECK(SAS::leaf_port_for_pin(three, "3") == "anode2");
}

TEST_CASE("SAS series dual BAT54S (Nexperia) -> anode/common/cathode; pin numbers need a pinout", "[sas][diode][dual][abt2705]") {
    json doc = json::parse(kBAT54S);
    // ABT #3021 (D11): one Vf point (0.8 V at 0.1 A), no V_F(I_F) curve: refused at DATASHEET. Was: lowered,
    // ports anode/common/cathode in series, D2 carrying C_j 10 pF.
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "D11"); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    // The PMP10035 control brick wires D11 by package pins '1', '2', '3'; this record has no pinout.
    for (const char* p : {"1", "2", "3"}) {
        auto e = expect_sas_error([&] { SAS::leaf_port_for_pin(doc, p); });
        CHECK(e.reason() == SAS::SasErrorReason::PinoutRequired);
        CHECK(has_field(e, "mechanical.pinout"));
    }
}

TEST_CASE("SAS commonAnode BAT54A and independent VS-UFB130FA20 duals", "[sas][diode][dual][abt2705]") {
    // ABT #3021 (D11): neither record states a V_F(I_F) curve, so both are refused at DATASHEET. Was: lowered,
    // BAT54A ports anode/cathode1/cathode2 (common anode), VS-UFB130FA20 ports anode1/cathode1/anode2/cathode2.
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kBAT54A), Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kUFB130FA20), Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == SAS::SasErrorReason::DiodeCurveMissing);
}

TEST_CASE("SAS bridge GBU4K -> four diodes on ac1/ac2/dcPlus/dcMinus", "[sas][diode][bridge][abt2705]") {
    json doc = json::parse(kGBU4K);
    // The catalogue's GBU4K record (Vishay) does not carry the bridge tagging yet. Test input: the same
    // record with ONLY the bridge tagging added (dieConfiguration "array", internalConnection "bridge",
    // electrical.numberOfElements 4); every value is the record's own.
    auto& ds = doc["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"];
    ds["part"]["dieConfiguration"] = "array";
    ds["part"]["internalConnection"] = "bridge";
    ds["electrical"]["numberOfElements"] = 4;
    // ABT #3021 (D11): one Vf point (1.0 V at 4 A), no V_F(I_F) curve: refused at DATASHEET. Was: lowered, ports
    // ac1/ac2/dcPlus/dcMinus, four diodes with Vf 1.0 V. The bridge wiring is checked on GBU8K (a real bridge
    // with a curve) in "SAS DATASHEET bridge GBU8K ...".
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "D1"); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    // a bridge whose count disagrees is refused
    json bad = doc; bad["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["numberOfElements"] = 3;
    auto e = expect_sas_error([&] { SAS::sas_to_cias(bad, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(e.reason() == SAS::SasErrorReason::UnsupportedConfiguration);
    // package pin numbers of a bridge cannot be mapped from pin functions
    auto p = expect_sas_error([&] { SAS::leaf_port_for_pin(doc, "1"); });
    CHECK(p.reason() == SAS::SasErrorReason::PinoutRequired);
}

TEST_CASE("SAS optocoupler VO617A-3 -> LED + CTR-controlled collector current", "[sas][optocoupler][abt2705]") {
    json doc = json::parse(kVO617A3);
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "U3");
    CHECK(port_names(leaf) == std::vector<std::string>{"anode", "cathode", "collector", "emitter"});
    const json& led = atom_of(leaf, "LED").at("semiconductor").at("diode").at("manufacturerInfo")
                          .at("datasheetInfo").at("electrical");
    CHECK(PEAS::resolve_dimensional_values(led.at("forwardVoltage")) == 1.35);       // inputForwardVoltage nominal
    CHECK(led.at("forwardVoltage") == json{{"nominal", 1.35}});   // the atom is schema-valid: V_F is a dwt (ruling 231)
    CHECK(led.at("forwardVoltageAt") == 0.06);     // at inputForwardVoltageCurrent
    const json& out = atom_of(leaf, "CTR").at("behavioral").at("output");
    CHECK(out.at("quantity") == "current");
    CHECK(out.at("across") == json::array({"c", "e"}));
    // CTR {min 1.0, max 2.0} (a FRACTION) resolves to 1.5; Ic(sat)/Vce(sat) = 1 mA / 0.25 V = 4 mS.
    CHECK(out.at("expression") == "min(1.5*i(sp,sn),max(v(c,e),0)*0.004)");
    using EP = std::set<std::pair<std::string, std::string>>;
    CHECK(port_net(leaf, "anode") == EP{{"LED", "anode"}});
    CHECK(port_net(leaf, "cathode") == EP{{"CTR", "sn"}});   // the LED current returns through the sense
    CHECK(port_net(leaf, "collector") == EP{{"CTR", "c"}});
    bool ledToSense = false;
    for (const auto& c : leaf.at("connections"))
        if (c.at("name") == "led_k") ledToSense = c.at("endpoints").size() == 2;
    CHECK(ledToSense);
}

TEST_CASE("SAS optocoupler without the fields its model needs throws MissingField", "[sas][optocoupler][abt2705]") {
    json doc = json::parse(kVO617A3);
    json noCtr = doc;
    auto& el = noCtr["semiconductor"]["optocoupler"]["manufacturerInfo"]["datasheetInfo"]["electrical"];
    el.erase("currentTransferRatio");
    el.erase("saturationVoltageCollectorCurrent");
    auto e = expect_sas_error([&] { SAS::sas_to_cias(noCtr, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(e.reason() == SAS::SasErrorReason::MissingField);
    CHECK(has_field(e, "electrical.currentTransferRatio"));
    CHECK(has_field(e, "electrical.saturationVoltageCollectorCurrent"));
    CHECK(e.fields().size() == 2);
    // the PMP10035 seed (no part bound) has no ideal realization
    json seed = json::parse(R"({ "semiconductor": { "optocoupler": {} },
        "inputs": { "designRequirements": { "deviceType": "optocoupler" } } })");
    auto s = expect_sas_error([&] { SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard); });
    CHECK(s.reason() == SAS::SasErrorReason::MissingField);
}

// WP0 A helpers. Non-aborting: a call that does not throw a SasConversionError leaves an empty optional,
// which fails its own CHECK, and the test case goes on, so every refusal is checked on its own.
namespace wp0a {
template <class F>
std::optional<SAS::SasConversionError> catch_error(F&& f) {
    try {
        f();
    } catch (const SAS::SasConversionError& e) {
        return e;
    } catch (const std::exception&) {
        return std::nullopt;   // an untyped refusal fails the CHECK on the reason, not the whole test case
    }
    return std::nullopt;
}
std::optional<SAS::SasErrorReason> reason_of(const std::optional<SAS::SasConversionError>& e) {
    if (!e) return std::nullopt;
    return e->reason();
}
std::optional<std::vector<std::string>> fields_of(const std::optional<SAS::SasConversionError>& e) {
    if (!e) return std::nullopt;
    return e->fields();
}
} // namespace wp0a

// WP0 A: the mosfet/diode/dispatch refusals carry a reason enum (and the field they name); the assertions
// are on the enum, never on the message text.
TEST_CASE("SAS mosfet, diode and dispatch refusals carry a reason enum", "[sas][typed]") {
    using R = SAS::SasErrorReason;
    using wp0a::catch_error, wp0a::reason_of, wp0a::fields_of;
    const json mosfetDoc = json::parse(R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Infineon", "datasheetInfo": {
            "part": { "partNumber": "IPW60R070", "technology": "Si" },
            "electrical": { "drainSourceVoltage": 650, "onResistance": {"maximum": 0.07},
                "continuousDrainCurrent": 30, "gateThresholdVoltage": { "nominal": 3.0 },
                "totalGateCharge": 1.5e-7 } } } } }
    })");
    CHECK(reason_of(catch_error([&] { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::MKF_MODEL), kCard); })) == R::OriginNotSupported);

    const json notSemi = json::parse(R"({ "capacitor": {} })");
    auto e1 = catch_error([&] { SAS::sas_to_cias(notSemi, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(reason_of(e1) == R::MissingField);
    CHECK(fields_of(e1) == std::vector<std::string>{"semiconductor"});
    auto e2 = catch_error([&] { SAS::leaf_ports(notSemi); });
    CHECK(reason_of(e2) == R::MissingField);
    CHECK(fields_of(e2) == std::vector<std::string>{"semiconductor"});

    const json mosfetSeed = json::parse(R"({ "semiconductor": { "mosfet": {} } })");
    auto e3 = catch_error([&] { SAS::sas_to_cias(mosfetSeed, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(reason_of(e3) == R::MissingField);
    CHECK(fields_of(e3) == std::vector<std::string>{"manufacturerInfo.datasheetInfo"});

    json mosfetPerDie = mosfetDoc;
    mosfetPerDie["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"].erase("electrical");
    CHECK(reason_of(catch_error([&] { SAS::sas_to_cias(mosfetPerDie, Fidelity(Fidelity::Origin::DATASHEET), kCard); })) == R::PerDieElectricalNotLowerable);

    const json diodeDoc = json::parse(R"({
        "semiconductor": { "diode": { "manufacturerInfo": { "name": "Wolfspeed", "datasheetInfo": {
            "part": { "partNumber": "C3D10065A", "technology": "SiC" },
            "electrical": { "reverseVoltage": 650, "forwardVoltage": {"nominal": 1.5}, "forwardCurrent": 10 } } } } }
    })");
    const json diodeSeed = json::parse(R"({ "semiconductor": { "diode": {} } })");
    auto e4 = catch_error([&] { SAS::sas_to_cias(diodeSeed, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(reason_of(e4) == R::MissingField);
    CHECK(fields_of(e4) == std::vector<std::string>{"manufacturerInfo.datasheetInfo"});

    json diodePerDie = diodeDoc;
    diodePerDie["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"].erase("electrical");
    CHECK(reason_of(catch_error([&] { SAS::sas_to_cias(diodePerDie, Fidelity(Fidelity::Origin::DATASHEET), kCard); })) == R::PerDieElectricalNotLowerable);

    json noVf = diodeDoc;
    noVf["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"].erase("forwardVoltage");
    auto e5 = catch_error([&] { SAS::sas_to_cias(noVf, Fidelity(Fidelity::Origin::DATASHEET), kCard); });
    CHECK(reason_of(e5) == R::MissingField);
    CHECK(fields_of(e5) == std::vector<std::string>{"manufacturerInfo.datasheetInfo.electrical.forwardVoltage"});
}

// ABT #3046: every leaf lowered at REQUIREMENTS is made of valid PEAS atoms. The ideal switch and diode
// atoms used to carry a fabricated datasheet part (manufacturerInfo "ideal", partial electrical, no
// inputs): not valid PEAS (peas.json requires inputs; SAS requires drainSourceVoltage etc. once
// manufacturerInfo is present), and CIAS's validate_cias_structure refused the leaf ("has no inputs").
TEST_CASE("SAS REQUIREMENTS leaves are valid PEAS atoms that CIAS accepts", "[sas][requirements][abt3046]") {
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    const std::vector<std::pair<std::string, json>> docs = {
        {"switch seed", json::parse(R"({"semiconductor":{"mosfet":{}},
                                        "inputs":{"designRequirements":{"deviceType":"mosfet","channel":"nChannel",
                                            "onResistance":0.02,"gateThresholdVoltage":3.0}}})")},
        {"diode seed", json::parse(R"({"semiconductor":{"diode":{}},
                                       "inputs":{"designRequirements":{"deviceType":"diode",
                                           "junctionCapacitance":1e-10,"junctionCapacitanceVr":10}}})")},
        {"bare diode (no inputs)", json::parse(R"({"semiconductor":{"diode":{}}})")},
        {"bound MOSFET rendered ideal", json::parse(R"({"semiconductor":{"mosfet":{"manufacturerInfo":{
            "name":"Infineon","datasheetInfo":{"part":{"partNumber":"IPW60R070","technology":"Si","subType":"nChannel"},
            "electrical":{"drainSourceVoltage":650,"onResistance":{"maximum": 0.07},"continuousDrainCurrent":30,
                "gateThresholdVoltage":{"nominal":3.0},"totalGateCharge":1.5e-7,"outputCapacitance":1e-10,
                "bodyDiodeForwardVoltage":{"nominal": 0.9}}}}}},
            "inputs":{"designRequirements":{"deviceType":"mosfet"}}})")},
        {"commonCathode dual", json::parse(kVS30CPQ060)},
        {"bridge", json::parse(kGBU4K)},
        {"bjt seed", json::parse(R"({"semiconductor":{"bjt":{}},"inputs":{"designRequirements":{
            "deviceType":"bjt","polarity":"pnp","minimumDcCurrentGain":80}}})")},
    };
    for (const auto& [label, doc] : docs) {
        INFO(label);
        const json leaf = SAS::sas_to_cias(doc, ideal, kCard, "U1");
        const auto problems = CIAS::validate_cias_structure(CIAS::CiasCircuit::from_json(leaf));
        std::string why;
        for (const auto& p : problems) why += p + "; ";
        INFO(why);
        CHECK(problems.empty());
        for (const auto& c : leaf.at("components")) {
            INFO("atom " << c.at("name"));
            const json& d = c.at("data");
            REQUIRE(d.contains("inputs"));
            CHECK(d.at("inputs").at("designRequirements").contains("deviceType"));
            // A requirements seed: the empty discriminator body, no fabricated part data. A BOUND MOSFET is the
            // exception (Alf 2026-12-03; rewrite approved 2026-12-08): its atom is its own record, so it is simulated
            // with its own R_DS(on) / V_GS(th). Was: every body == {}, the bound MOSFET's included.
            if (label == "bound MOSFET rendered ideal") {
                CHECK(d.at("semiconductor").at("mosfet") == doc.at("semiconductor").at("mosfet"));
                CHECK(mosfet_ron(leaf) == 0.07);
                CHECK(mosfet_vth(leaf) == 3.0);
            } else {
                for (const auto& [kind, body] : d.at("semiconductor").items()) CHECK(body == json::object());
            }
            if (doc.contains("inputs")) CHECK(d.at("inputs") == doc.at("inputs"));
            else CHECK(d.at("inputs") == json{{"designRequirements", {{"deviceType",
                                                   d.at("semiconductor").begin().key()}}}});
        }
        CHECK_NOTHROW(emitted(leaf));
    }

    using R = SAS::SasErrorReason;
    // A bare switch with no inputs states no design values: refused with the field named (Alf 2026-12-03; rewrite
    // approved 2026-12-08). Was: listed above as "bare switch (no inputs)", lowered to the seed with a synthesized
    // inputs.designRequirements.deviceType. That premise stays covered by "bare diode (no inputs)".
    auto e0 = expect_sas_error([&] { SAS::sas_to_cias(json::parse(R"({"semiconductor":{"mosfet":{}}})"), ideal, kCard); });
    CHECK(e0.reason() == R::MissingField);
    CHECK(e0.fields() == std::vector<std::string>{"inputs.designRequirements.onResistance"});

    // Inputs without a usable designRequirements are refused with the field named, not patched.
    const json noDr = json::parse(R"({"semiconductor":{"mosfet":{}},"inputs":{}})");
    auto e1 = expect_sas_error([&] { SAS::sas_to_cias(noDr, ideal, kCard); });
    CHECK(e1.reason() == R::MissingField);
    CHECK(e1.fields() == std::vector<std::string>{"inputs.designRequirements"});
    const json noType = json::parse(R"({"semiconductor":{"diode":{}},"inputs":{"designRequirements":{}}})");
    auto e2 = expect_sas_error([&] { SAS::sas_to_cias(noType, ideal, kCard); });
    CHECK(e2.reason() == R::MissingField);
    CHECK(e2.fields() == std::vector<std::string>{"inputs.designRequirements.deviceType"});
}

// ═══ ABT #3021 (WP0 A part 2): DATASHEET Coss / body diode / diode curves ═══════════════════════════════════
// Proposal §6.5-§6.6, decisions D9 (PEAS piecewiseLinearCharge atom), D10 (1 V start rule), D11 (one-point diode
// refused), D39 (one breakpoint at v_min = -(Vf + Rd * I_rated), first segment's C carried down).
// Fixtures: real catalogue records copied verbatim from TAS/data (mosfets.ndjson / diodes.ndjson, 2026-12-07)
// unless a comment says a test input was added; the expected numbers were computed independently in Python
// (numpy.polyfit for Vf + Rd, trapezoidal Q(v)) from the same data.
namespace wp0a2 {
#include "wp0a2_fixtures.inc"

// IPP65R045C7 body diode, 25 C: Infineon datasheet
// https://www.infineon.com/assets/row/public/documents/24/49/infineon-ipp65r045c7-datasheet-en.pdf (Rev. 2.1),
// PDF page 10, Diagram 11 "Forward characteristics of reverse diode", IF = f(VSD), parameter Tj. Digitised from
// the PDF's own vector paths (not by eye): x calibrated on the tick labels 0.0 V at 80.85 pt, 144.1 pt/V; y log,
// 0.1 A at 715.41 pt, 74.597 pt/decade. 31 points; the curve gives 0.892 V at 25.5 A, the datasheet table states
// V_SD 0.9 V typ at IF = 24.9 A. Stated in the test input as x = I_SD [A], y = V_SD [V] (SAS docs/schema.md,
// bodyDiodeVf, as fixed on SAS main 3b7fba8; the digitised data are unchanged, only the axis convention).
// Alf 2026-12-08: the x/y swap of this test input is approved (was x = V_SD, y = I_SD).
const std::vector<double> kBd25V = {0.6189, 0.6199, 0.6259, 0.6389, 0.6539, 0.6689, 0.6839, 0.6978, 0.7108, 0.7248,
    0.7378, 0.7508, 0.7658, 0.7798, 0.7958, 0.8118, 0.8298, 0.8488, 0.8698, 0.8918, 0.9158, 0.9417, 0.9697, 0.9997,
    1.0317, 1.0667, 1.1037, 1.1427, 1.1846, 1.2296, 1.2776};
const std::vector<double> kBd25I = {0.1, 0.1037, 0.1296, 0.1999, 0.3368, 0.5625, 0.8991, 1.369, 1.9943, 2.7971,
    3.7997, 5.0244, 6.4932, 8.2284, 10.2521, 12.5867, 15.2542, 18.2769, 21.6771, 25.4767, 29.6982, 34.3636, 39.4952,
    45.1152, 51.2457, 57.9091, 65.1274, 72.9228, 81.3178, 90.3339, 99.9942};
// The same diagram's 125 C curve (same digitisation, at the same currents kBd25I), for the curve-family tests.
const std::vector<double> kBd125V = {0.426, 0.427, 0.436, 0.453, 0.4729, 0.4939, 0.5139, 0.5329, 0.5509, 0.5689,
    0.5869, 0.6059, 0.6249, 0.6459, 0.6679, 0.6909, 0.7158, 0.7428, 0.7728, 0.8038, 0.8378, 0.8748, 0.9148, 0.9577,
    1.0037, 1.0527, 1.1057, 1.1627, 1.2226, 1.2876, 1.3566};

json bd_curve(const std::vector<double>& i, const std::vector<double>& v, double tj) {
    return json{{"xLabel", "Source-drain current [A]"}, {"xData", i}, {"yLabel", "Source-drain voltage [V]"},
                {"yData", v}, {"conditions", {{"temperature", tj}}}};
}
json& ds_of(json& doc, const char* dev) {
    return doc["semiconductor"][dev]["manufacturerInfo"]["datasheetInfo"];
}
// IPP65R045C7 as TAS holds it, plus two TEST INPUTS the record does not carry yet: curves.bodyDiodeVf (the 25 C
// curve above) and electrical.bodyDiodeContinuousCurrent = 46 A (I_S, "Continuous diode forward current", same
// datasheet, PDF page 4, maximum ratings table, TC = 25 C).
json ipp045_with_body_diode() {
    json doc = json::parse(kIPP65R045C7);
    json& ds = ds_of(doc, "mosfet");
    ds["curves"]["bodyDiodeVf"] = bd_curve(kBd25I, kBd25V, 25.0);
    ds["electrical"]["bodyDiodeContinuousCurrent"] = 46.0;
    return doc;
}
bool near(double a, double b, double rel) { return std::fabs(a - b) <= rel * std::fabs(b); }
const json* find_component(const json& leaf, const std::string& n) {
    for (const auto& c : leaf.at("components")) if (c.at("name") == n) return &c.at("data");
    return nullptr;
}
template <class F>
std::optional<std::vector<std::string>> refusal_fields(F&& f) {
    try { f(); } catch (const SAS::SasConversionError& e) { return e.fields(); } catch (const std::exception&) {}
    return std::nullopt;
}
json synthetic_mosfet() {
    // TEST INPUT, not data of any part: small curves that exercise one rule each. bodyDiodeVf is x = I_SD [A],
    // y = V_SD [V] (Alf 2026-12-08: x/y swap approved; was xData [0.7, 1.0] V, yData [1, 10] A, same points).
    return json::parse(R"({ "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "test input",
        "datasheetInfo": { "part": { "partNumber": "TEST-INPUT", "technology": "Si", "subType": "nChannel" },
            "electrical": { "drainSourceVoltage": 100, "onResistance": {"maximum": 0.01}, "continuousDrainCurrent": 10,
                "gateThresholdVoltage": { "nominal": 3.0 }, "totalGateCharge": 1e-8,
                "bodyDiodeContinuousCurrent": 10 },
            "curves": {
                "cossVsVds": { "xData": [0.5, 10, 100], "yData": [1e-9, 5e-10, 1e-10] },
                "bodyDiodeVf": { "xData": [1, 10], "yData": [0.7, 1.0] } } } } } } })");
}
} // namespace wp0a2

TEST_CASE("SAS DATASHEET MOSFET IPP65R045C7 -> PWL-charge Coss (D9/D39) + fitted body diode", "[sas][wp0a2][mosfet]") {
    using namespace wp0a2;
    const json doc = ipp045_with_body_diode();
    SAS::SasLowering low = SAS::sas_lower(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "Q1");
    CHECK(low.leaf == SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "Q1"));

    // Body diode fit (decision 2026-12-08): least squares of V_SD on I_SD over [0.1 I_S, I_S] = [4.6, 46] A, the
    // curve resampled at 101 uniform currents. Recomputed independently (numpy: np.interp + np.polyfit,
    // .wp0a/scripts/wp0a3_expected.py): Vf 0.7348155064 V, Rd 6.000719745 mOhm. Alf 2026-12-08 approved the change.
    // Was (OLS over all 31 points, x = V_SD read as the voltage axis): Vf 0.6951431918, Rd 0.0062755053, points 31,
    // currentMin 0.1, currentMax 99.9942.
    REQUIRE(low.bodyDiode.has_value());
    CHECK(near(low.bodyDiode->forwardVoltage, 0.7348155064, 1e-6));
    CHECK(near(low.bodyDiode->resistance, 0.006000719745, 1e-6));
    CHECK(low.bodyDiode->points == 101);
    CHECK(low.bodyDiode->curvePoints == 31);
    CHECK(near(low.bodyDiode->currentMin, 4.6, 1e-12));
    CHECK(low.bodyDiode->currentMax == 46.0);
    CHECK(low.bodyDiode->ratedCurrent == 46.0);
    CHECK(low.bodyDiode->ratedCurrentSource == SAS::FitCurrentSource::BODY_DIODE_CONTINUOUS_CURRENT);
    CHECK(low.bodyDiode->curve.source == SAS::CurveSource::SINGLE_CURVE);
    CHECK(low.bodyDiode->curve.temperature == std::optional<double>(25.0));
    CHECK_FALSE(low.diode.has_value());

    // Coss: curve from 0 V (FROM_ZERO) to 477 V; v_min = -(Vf + Rd * 46 A) = -1.010848615 V (was -0.9838164366);
    // C0 = (C1 + C2) / 2 (unchanged).
    REQUIRE(low.coss.has_value());
    CHECK(low.coss->coverage == SAS::CossChargeCoverage::FROM_ZERO);
    CHECK(low.coss->belowZeroModel == SAS::CossBelowZeroModel::LINEAR_FIRST_SEGMENT);
    CHECK(low.coss->firstCurveVoltage == 0.0);
    CHECK(low.coss->lastCurveVoltage == 477.0);
    CHECK(near(low.coss->belowZeroVoltage, -1.010848615, 1e-6));
    REQUIRE(low.coss->belowZeroCapacitance.has_value());
    CHECK(near(*low.coss->belowZeroCapacitance, 5.5715e-8, 1e-9));
    CHECK(low.coss->ratedBodyDiodeCurrent == 46.0);
    CHECK(low.coss->curve.source == SAS::CurveSource::SINGLE_CURVE);

    // The leaf: Q + Coss + Dbody, all across drain-source.
    const json& leaf = low.leaf;
    REQUIRE(leaf.at("components").size() == 3);
    CHECK(mosfet_ron(leaf) == 0.045);
    CHECK(mosfet_vth(leaf) == 3.5);
    using EP = std::set<std::pair<std::string, std::string>>;
    CHECK(port_net(leaf, "drain") == EP{{"Q", "drain"}, {"Coss", "1"}, {"Dbody", "cathode"}});
    CHECK(port_net(leaf, "source") == EP{{"Q", "source"}, {"Coss", "2"}, {"Dbody", "anode"}});

    const json* coss = find_component(leaf, "Coss");
    REQUIRE(coss != nullptr);
    CHECK(coss->at("behavioral").at("nature") == "piecewiseLinearCharge");
    const json& pts = coss->at("behavioral").at("points");
    REQUIRE(pts.size() == 31);   // the D39 breakpoint + the 30 curve points
    CHECK(near(pts.at(0).at("voltage").get<double>(), -1.010848615, 1e-6));        // was -0.9838164366
    CHECK(near(pts.at(0).at("charge").get<double>(), -5.631943057e-8, 1e-6));      // was -5.4813332767e-8
    CHECK(pts.at(1).at("voltage") == 0.0);
    CHECK(pts.at(1).at("charge") == 0.0);
    CHECK(pts.at(30).at("voltage") == 477.0);
    CHECK(near(pts.at(30).at("charge").get<double>(), 7.59362428e-7, 1e-6));

    const json* dbody = find_component(leaf, "Dbody");
    REQUIRE(dbody != nullptr);
    const json& dds = dbody->at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo");
    CHECK(near(PEAS::resolve_dimensional_values(dds.at("electrical").at("forwardVoltage")), 1.010848615, 1e-6));   // was 0.9838164366
    CHECK(dds.at("electrical").at("forwardVoltage").size() == 1);   // {"nominal": V_F}: a schema-valid dwt (ruling 231)
    CHECK(dds.at("electrical").at("forwardVoltage").contains("nominal"));
    CHECK(dds.at("electrical").at("forwardVoltageAt") == 46.0);
    CHECK(dds.at("electrical").at("forwardCurrent") == 46.0);
    CHECK(dds.at("electrical").at("reverseVoltage") == 650);   // BV = the part's V_DSS (decision (4))
    const json& fc = dds.at("curves").at("forwardVoltageVsCurrent");
    CHECK(fc.at("xData").get<std::vector<double>>() == kBd25I);   // the diode's I_F -> V_F
    CHECK(fc.at("yData").get<std::vector<double>>() == kBd25V);
    CHECK(fc.at("conditions").at("temperature") == 25.0);

    // REQUIREMENTS is unchanged: the ideal switch alone.
    CHECK(SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard).at("components").size() == 1);
}

TEST_CASE("SAS DATASHEET MOSFET refusals on real records (Coss curve, body diode, I_rated, families)", "[sas][wp0a2][mosfet][typed]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // IPP65R045C7 as TAS holds it: Coss curve from 0 V, no body-diode curve.
    const json asIs = json::parse(kIPP65R045C7);
    CHECK(refusal([&] { SAS::sas_to_cias(asIs, real, kCard); }) == R::BodyDiodeCurveMissing);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(asIs, real, kCard); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.bodyDiodeVf"});

    // With the curve but without I_S: accepted, the fit runs to the curve's last drawn point (Alf 2026-12-14,
    // follows ruling 146). Was refused MissingField {electrical.bodyDiodeContinuousCurrent}.
    json noIs = ipp045_with_body_diode();
    ds_of(noIs, "mosfet")["electrical"].erase("bodyDiodeContinuousCurrent");
    CHECK_NOTHROW(SAS::sas_to_cias(noIs, real, kCard));
    CHECK(SAS::sas_lower(noIs, real, kCard).bodyDiode->ratedCurrentSource
          == SAS::FitCurrentSource::BODY_DIODE_CURVE_LAST_POINT);

    // The datasheet diagram's two curves (25 C and 125 C) as a PEAS curveFamily. Decision 2026-12-08 ("Curve
    // families"): lowered at the request's junction temperature, here 25 C, the member stated at 25 C. Alf
    // 2026-12-08 approved the change; was refused BodyDiodeCurveFamilyNeedsSelection (an enum value now removed).
    json fam = ipp045_with_body_diode();
    ds_of(fam, "mosfet")["curves"]["bodyDiodeVf"] =
        json::array({bd_curve(kBd25I, kBd25V, 25.0), bd_curve(kBd25I, kBd125V, 125.0)});
    {
        const SAS::SasLowering f = SAS::sas_lower(fam, real, kCard);
        REQUIRE(f.bodyDiode.has_value());
        CHECK(f.bodyDiode->curve.source == SAS::CurveSource::FAMILY_MEMBER);
        CHECK(f.bodyDiode->curve.temperature == std::optional<double>(25.0));
        CHECK(near(f.bodyDiode->forwardVoltage, 0.7348155064, 1e-6));   // = the single 25 C curve's fit
        CHECK(near(f.bodyDiode->resistance, 0.006000719745, 1e-6));
    }

    // IPP65R065C7 (TAS, verbatim): its cossVsVds starts at 5 V, above the D10 limit.
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kIPP65R065C7), real, kCard); }) == R::CossCurveStartsAbove1V);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(json::parse(kIPP65R065C7), real, kCard); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.cossVsVds"});

    // IPW60R060P7 (TAS, verbatim): its cossVsVds starts at 0.107 V, so it passes the D10 rule and the lowering goes
    // on to the body diode, which the record does not carry. (Its UNKNOWN_BELOW_FIRST_POINT lowering on real data
    // needs the datasheet's body-diode diagram: open question, see the synthetic case below.)
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kIPW60R060P7), real, kCard); }) == R::BodyDiodeCurveMissing);
}

TEST_CASE("SAS DATASHEET MOSFET Coss curve from above 0 V (D10) on a synthetic test input", "[sas][wp0a2][mosfet]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const json base = synthetic_mosfet();

    // UNKNOWN_BELOW_FIRST_POINT (D10, first point in (0, 1] V). Fit through two points: Rd = 0.3 V / 9 A,
    // Vf = 0.7 - Rd; v_min = -(Vf + Rd * 10 A) = -1.0 V; C0 = 7.5e-10 F; Q(v_min) = -C0 * (0.5 + 1.0).
    SAS::SasLowering low = SAS::sas_lower(base, real, kCard);
    REQUIRE(low.coss.has_value());
    CHECK(low.coss->coverage == SAS::CossChargeCoverage::UNKNOWN_BELOW_FIRST_POINT);
    CHECK(low.coss->firstCurveVoltage == 0.5);
    CHECK(near(low.coss->belowZeroVoltage, -1.0, 1e-12));
    REQUIRE(low.coss->belowZeroCapacitance.has_value());
    CHECK(near(*low.coss->belowZeroCapacitance, 7.5e-10, 1e-12));
    CHECK(low.coss->belowZeroModel == SAS::CossBelowZeroModel::LINEAR_FIRST_SEGMENT);
    REQUIRE(low.bodyDiode.has_value());   // fit range [1, 10] A covered by the curve [1, 10] A
    CHECK(low.bodyDiode->currentMin == 1.0);
    CHECK(low.bodyDiode->currentMax == 10.0);
    const json& pts = find_component(low.leaf, "Coss")->at("behavioral").at("points");
    REQUIRE(pts.size() == 4);
    CHECK(near(pts.at(0).at("charge").get<double>(), -1.125e-9, 1e-12));
    CHECK(pts.at(1).at("voltage") == 0.5);
    CHECK(pts.at(1).at("charge") == 0.0);
}

TEST_CASE("SAS DATASHEET MOSFET curve refusals on synthetic test inputs", "[sas][wp0a2][mosfet][typed]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const json base = synthetic_mosfet();
    auto with = [&](const std::function<void(json&)>& edit) { json d = base; edit(ds_of(d, "mosfet")); return d; };
    // CossCurveInvalid: not ascending, a negative C, a single point. (A start below 0 V is no longer refused:
    // decision (d) 2026-12-08 uses a measured Q(v<0); see "SAS DATASHEET MOSFET Coss curve below 0 V ...". Alf
    // 2026-12-08 approved the change; was CossCurveInvalid.)
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["cossVsVds"]["xData"] = {0.5, 0.4, 100}; }), real, kCard); })
          == R::CossCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["cossVsVds"]["yData"] = {1e-9, -5e-10, 1e-10}; }), real, kCard); })
          == R::CossCurveInvalid);
    CHECK_NOTHROW(SAS::sas_to_cias(with([](json& ds) { ds["curves"]["cossVsVds"]["xData"] = {-0.5, 10, 100}; }), real, kCard));
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) {
              ds["curves"]["cossVsVds"] = json{{"xData", {0.5}}, {"yData", {1e-9}}}; }), real, kCard); })
          == R::CossCurveInvalid);
    // A two-member Coss family (distinct conditions, as the PEAS curveFamily requires) is lowered at the request's
    // 25 C, the member stated at 25 C (decision 2026-12-08; was refused CossCurveFamilyNeedsSelection, now removed).
    {
        const SAS::SasLowering f = SAS::sas_lower(with([](json& ds) {
              json a = ds["curves"]["cossVsVds"]; a["conditions"] = {{"temperature", 25.0}};
              json b = a; b["conditions"] = {{"temperature", 125.0}}; b["yData"] = {1.1e-9, 5.5e-10, 1.1e-10};
              ds["curves"]["cossVsVds"] = json::array({a, b}); }), real, kCard);
        REQUIRE(f.coss.has_value());
        CHECK(f.coss->curve.source == SAS::CurveSource::FAMILY_MEMBER);
        CHECK(near(*f.coss->belowZeroCapacitance, 7.5e-10, 1e-12));   // the 25 C member's first segment
    }
    // CossCurveMissing: no curves at all.
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds.erase("curves"); }), real, kCard); }) == R::CossCurveMissing);
    // BodyDiodeCurveInvalid: a current <= 0; unequal lengths. (x = I_SD since the 2026-12-08 axis swap; was the
    // same edits on yData.)
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["xData"] = {0, 10}; }), real, kCard); })
          == R::BodyDiodeCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["xData"] = {1, 10, 20}; }), real, kCard); })
          == R::BodyDiodeCurveInvalid);
    // A voltage <= 0 is refused too.
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["yData"] = {0.0, 1.0}; }), real, kCard); })
          == R::BodyDiodeCurveInvalid);
    // DiodeFitNotPhysical on the body diode: V_SD falling with I_SD gives Rd < 0 (same points as before the swap:
    // 1 A at 1.1 V, 10 A at 1.0 V).
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["xData"] = {1, 10};
                                                             ds["curves"]["bodyDiodeVf"]["yData"] = {1.1, 1.0}; }), real, kCard); })
          == R::DiodeFitNotPhysical);

}

TEST_CASE("SAS DATASHEET diode MUR460 -> Vf + Rd fit, curve carried (D11)", "[sas][wp0a2][diode]") {
    using namespace wp0a2;
    const json doc = json::parse(kMUR460);   // Vishay MUR460, TAS verbatim; curve digitised from mur440-e3.pdf
    SAS::SasLowering low = SAS::sas_lower(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "D1");
    // Fit over [0.1 I_F, I_F] = [0.4, 4] A (forwardCurrent 4 A), 101 resampled points; recomputed independently
    // (numpy, .wp0a/scripts/wp0a3_expected.py). Alf 2026-12-08 approved the change. Was (OLS over all 11 points):
    // Vf 0.8729104815, Rd 0.0446856557, points 11, currentMin 0.01015, currentMax 20.51.
    REQUIRE(low.diode.has_value());
    CHECK(near(low.diode->forwardVoltage, 0.8432457028, 1e-6));
    CHECK(near(low.diode->resistance, 0.0880172783, 1e-6));
    CHECK(low.diode->points == 101);
    CHECK(low.diode->curvePoints == 11);
    CHECK(near(low.diode->currentMin, 0.4, 1e-12));
    CHECK(low.diode->currentMax == 4.0);
    CHECK(low.diode->ratedCurrentSource == SAS::FitCurrentSource::FORWARD_CURRENT);
    CHECK(low.diode->curve.source == SAS::CurveSource::SINGLE_CURVE);
    CHECK_FALSE(low.coss.has_value());
    REQUIRE(low.leaf.at("components").size() == 1);
    const json& dds = low.leaf.at("components").at(0).at("data").at("semiconductor").at("diode")
                          .at("manufacturerInfo").at("datasheetInfo");
    CHECK(PEAS::resolve_dimensional_values(dds.at("electrical").at("forwardVoltage")) == 1.28);     // the record's own point, as before
    CHECK(dds.at("electrical").at("forwardVoltageAt") == 4);
    CHECK(dds.at("curves").at("forwardVoltageVsCurrent") ==
          doc.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo").at("curves")
              .at("forwardVoltageVsCurrent"));

    // A real part lowers its datasheet alone: a requirement C_j in the document (TEST INPUT) is not carried. The
    // atom states only its device type (decision (g) 2026-12-08: every atom is a valid PEAS document). Alf
    // 2026-12-08 approved the change; was: the atom carries no inputs at all.
    json withReq = doc;
    withReq["inputs"]["designRequirements"] = json{{"deviceType", "diode"}, {"junctionCapacitance", 1e-10},
                                                   {"junctionCapacitanceVr", 10}};
    CHECK(SAS::sas_to_cias(withReq, Fidelity(Fidelity::Origin::DATASHEET), kCard)
              .at("components").at(0).at("data").at("inputs") == json{{"designRequirements", {{"deviceType", "diode"}}}});
}

TEST_CASE("SAS DATASHEET bridge GBU8K -> four diodes carrying the curve", "[sas][wp0a2][diode][bridge]") {
    using namespace wp0a2;
    const json doc = json::parse(kGBU8K);   // Vishay GBU8K, TAS verbatim (bridge tagging in the record)
    SAS::SasLowering low = SAS::sas_lower(doc, Fidelity(Fidelity::Origin::DATASHEET), kCard, "D1");
    // No forwardCurrent: the fit range is [0.1, 1] x rectifiedOutputCurrent = [0.8, 8] A (decision (2) 2026-12-08),
    // recomputed independently (numpy). Alf 2026-12-08 approved the change. Was (OLS over all 6 points):
    // Vf 0.7459514314, Rd 0.0079340272, points 6.
    REQUIRE(low.diode.has_value());
    CHECK(near(low.diode->forwardVoltage, 0.7765105438, 1e-6));
    CHECK(near(low.diode->resistance, 0.02057561241, 1e-6));
    CHECK(low.diode->points == 101);
    CHECK(low.diode->curvePoints == 6);
    CHECK(low.diode->ratedCurrentSource == SAS::FitCurrentSource::RECTIFIED_OUTPUT_CURRENT);
    CHECK(near(low.diode->currentMin, 0.8, 1e-12));
    CHECK(low.diode->currentMax == 8.0);
    const json& leaf = low.leaf;
    CHECK(port_names(leaf) == std::vector<std::string>{"ac1", "ac2", "dcPlus", "dcMinus"});
    REQUIRE(leaf.at("components").size() == 4);
    using EP = std::set<std::pair<std::string, std::string>>;
    CHECK(port_net(leaf, "dcPlus")  == EP{{"D1", "cathode"}, {"D2", "cathode"}});
    CHECK(port_net(leaf, "dcMinus") == EP{{"D3", "anode"}, {"D4", "anode"}});
    CHECK(port_net(leaf, "ac1")     == EP{{"D1", "anode"}, {"D3", "cathode"}});
    CHECK(port_net(leaf, "ac2")     == EP{{"D2", "anode"}, {"D4", "cathode"}});
    const json& curve = doc.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo").at("curves")
                            .at("forwardVoltageVsCurrent");
    for (const char* d : {"D1", "D2", "D3", "D4"}) {
        const json& dds = atom_of(leaf, d).at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo");
        CHECK(PEAS::resolve_dimensional_values(dds.at("electrical").at("forwardVoltage")) == 1.0);
        CHECK(dds.at("curves").at("forwardVoltageVsCurrent") == curve);
    }
}

TEST_CASE("SAS DATASHEET diode curve refusals (family, invalid, fit)", "[sas][wp0a2][diode][typed]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // SAS worked example 18 (Vishay VS-3C12ET07S2L-M3, V_F(I_F) at -55/25/125/150/175 C as a curveFamily), wrapped
    // in {"semiconductor": ...}: lowered at the request's 25 C, the 25 C member, fit over [1.2, 12] A (forwardCurrent
    // 12 A), recomputed independently (numpy). Alf 2026-12-08 approved the change; was refused
    // DiodeCurveFamilyNeedsSelection (an enum value now removed).
    {
        const SAS::SasLowering low = SAS::sas_lower(json::parse(kExample18), real, kCard);
        REQUIRE(low.diode.has_value());
        CHECK(low.diode->curve.source == SAS::CurveSource::FAMILY_MEMBER);
        CHECK(low.diode->curve.temperature == std::optional<double>(25.0));
        CHECK(near(low.diode->forwardVoltage, 1.028816965, 1e-6));
        CHECK(near(low.diode->resistance, 0.02788252483, 1e-6));
    }
    // TEST INPUTS on the MUR460 record: a current <= 0, a non-ascending current, a falling V_F (Rd < 0).
    auto with = [&](const std::function<void(json&)>& edit) {
        json d = json::parse(kMUR460); edit(ds_of(d, "diode")["curves"]["forwardVoltageVsCurrent"]); return d; };
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& c) { c["xData"][0] = 0.0; }), real, kCard); }) == R::DiodeCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& c) { c["xData"][1] = 0.001; }), real, kCard); }) == R::DiodeCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& c) {
              // Alf 2026-12-08: input covers the [0.1 I, I] = [0.4, 4] A fit range (was {1, 2} A, which the new
              // fit range refuses FitRangeNotCovered before the fit); V_F still falls, expected reason unchanged.
              c["xData"] = {0.4, 4.0}; c["yData"] = {1.0, 0.9}; }), real, kCard); }) == R::DiodeFitNotPhysical);
    // The topology / forwardVoltage checks still come first: GBU8K with a disagreeing count is refused for that.
    json bad = json::parse(kGBU8K);
    ds_of(bad, "diode")["electrical"]["numberOfElements"] = 3;
    CHECK(refusal([&] { SAS::sas_to_cias(bad, real, kCard); }) == R::UnsupportedConfiguration);
}

// ═══ Decisions of 2026-12-08 (proposal §19, S10): curve families, fit range, Q(v<0), diode model, ideal drop ═══

TEST_CASE("SAS curve family at the junction temperature: member, interpolation, refusals", "[sas][wp0a2][family]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // Real datasheet data: IPP65R045C7 Diagram 11, the 25 C and 125 C curves (same digitisation, same currents),
    // as a PEAS curveFamily on the TAS record (test input: the record does not carry the curve yet).
    json fam = ipp045_with_body_diode();
    ds_of(fam, "mosfet")["curves"]["bodyDiodeVf"] =
        json::array({bd_curve(kBd25I, kBd25V, 25.0), bd_curve(kBd25I, kBd125V, 125.0)});

    // 75 C: linear in temperature between the two members at every current of either (here the same currents),
    // fit over [4.6, 46] A. Expected values recomputed independently (numpy, .wp0a/scripts/wp0a3_expected.py).
    const SAS::SasLowering i75 = SAS::sas_lower(fam, real, SAS::SasLoweringRequest::spice_diode_card(75.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE));
    REQUIRE(i75.bodyDiode.has_value());
    CHECK(i75.bodyDiode->curve.source == SAS::CurveSource::FAMILY_INTERPOLATED);
    CHECK(i75.bodyDiode->curve.temperature == std::optional<double>(75.0));
    CHECK(i75.bodyDiode->curve.lowerMemberTemperature == std::optional<double>(25.0));
    CHECK(i75.bodyDiode->curve.upperMemberTemperature == std::optional<double>(125.0));
    CHECK(near(i75.bodyDiode->forwardVoltage, 0.6581356702, 1e-6));
    CHECK(near(i75.bodyDiode->resistance, 0.007256262527, 1e-6));
    REQUIRE(i75.coss.has_value());
    CHECK(near(i75.coss->belowZeroVoltage, -0.9919237464, 1e-6));
    const json& fc = find_component(i75.leaf, "Dbody")->at("semiconductor").at("diode").at("manufacturerInfo")
                         .at("datasheetInfo").at("curves").at("forwardVoltageVsCurrent");
    CHECK(fc.at("conditions").at("temperature") == 75.0);
    CHECK(fc.at("xData").get<std::vector<double>>() == kBd25I);
    for (size_t k = 0; k < kBd25I.size(); ++k)
        CHECK(near(fc.at("yData").at(k).get<double>(), 0.5 * (kBd25V[k] + kBd125V[k]), 1e-12));

    // At a member's own temperature: that member.
    const SAS::SasLowering m125 = SAS::sas_lower(fam, real, SAS::SasLoweringRequest::spice_diode_card(125.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE));
    CHECK(m125.bodyDiode->curve.source == SAS::CurveSource::FAMILY_MEMBER);
    CHECK(near(m125.bodyDiode->forwardVoltage, 0.581455834, 1e-6));
    CHECK(near(m125.bodyDiode->resistance, 0.008511805308, 1e-6));

    // Outside the measured range [25, 125] C: refused, no extrapolation.
    for (double tj : {150.0, 0.0}) {
        auto e = wp0a::catch_error([&] { SAS::sas_lower(fam, real, SAS::SasLoweringRequest::spice_diode_card(tj, SAS::CossModel::PIECEWISE_LINEAR_CHARGE)); });
        CHECK(wp0a::reason_of(e) == R::CurveFamilyTemperatureOutsideRange);
        CHECK(wp0a::fields_of(e) == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.bodyDiodeVf"});
    }
    // TEST INPUTS on the same family: a member whose conditions state no temperature (PEAS requires every member to
    // state conditions); a member stating two different ones; two members at one temperature; members that share
    // no current range.
    json noT = fam;
    ds_of(noT, "mosfet")["curves"]["bodyDiodeVf"][1]["conditions"] = {{"gateSourceVoltage", 0.0}};
    CHECK(refusal([&] { SAS::sas_to_cias(noT, real, kCard); }) == R::CurveFamilyTemperatureNotStated);
    json twoT = fam;
    ds_of(twoT, "mosfet")["curves"]["bodyDiodeVf"][1]["conditions"]["junctionTemperature"] = 100.0;
    CHECK(refusal([&] { SAS::sas_to_cias(twoT, real, kCard); }) == R::CurveFamilyTemperatureNotStated);
    json same = fam;
    ds_of(same, "mosfet")["curves"]["bodyDiodeVf"][1]["conditions"]["temperature"] = 25.0;
    CHECK(refusal([&] { SAS::sas_to_cias(same, real, kCard); }) == R::CurveFamilyMembersAmbiguous);
    json apart = fam;
    ds_of(apart, "mosfet")["curves"]["bodyDiodeVf"] =
        json::array({bd_curve({1.0, 2.0}, {0.7, 0.8}, 25.0), bd_curve({3.0, 4.0}, {0.6, 0.7}, 125.0)});
    CHECK(refusal([&] { SAS::sas_lower(apart, real, SAS::SasLoweringRequest::spice_diode_card(75.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE)); })
          == R::CurveFamilyMembersDoNotOverlap);
    // A family member's temperature may be stated as conditions.junctionTemperature.
    json tjKey = fam;
    for (auto& m : ds_of(tjKey, "mosfet")["curves"]["bodyDiodeVf"]) {
        const double t = m["conditions"]["temperature"].get<double>();
        m["conditions"] = {{"junctionTemperature", t}};
    }
    CHECK(SAS::sas_lower(tjKey, real, kCard).bodyDiode->curve.source == SAS::CurveSource::FAMILY_MEMBER);
}

TEST_CASE("SAS Vf + Rd fit range [0.1 I, I]: FitRangeNotCovered and the rated current", "[sas][wp0a2][fit]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // TEST INPUT: IPP65R045C7 with I_S = 200 A; its curve reaches 99.9942 A, short of the fit range [20, 200] A.
    json bigIs = ipp045_with_body_diode();
    ds_of(bigIs, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = 200.0;
    auto e1 = wp0a::catch_error([&] { SAS::sas_to_cias(bigIs, real, kCard); });
    CHECK(wp0a::reason_of(e1) == R::FitRangeNotCovered);
    CHECK(wp0a::fields_of(e1) == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.bodyDiodeVf"});
    // TEST INPUTS on MUR460 (curve 0.01015 .. 20.51 A): I_F = 30 A (upper end not covered), I_F = 0.05 A (the fit
    // range starts at 0.005 A, below the curve's first point).
    for (double iF : {30.0, 0.05}) {
        json d = json::parse(kMUR460);
        ds_of(d, "diode")["electrical"]["forwardCurrent"] = iF;
        auto e = wp0a::catch_error([&] { SAS::sas_to_cias(d, real, kCard); });
        CHECK(wp0a::reason_of(e) == R::FitRangeNotCovered);
        CHECK(wp0a::fields_of(e) == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.forwardVoltageVsCurrent"});
    }
    // No rated current: refused with the field, never a default.
    json noIf = json::parse(kMUR460);
    ds_of(noIf, "diode")["electrical"].erase("forwardCurrent");
    auto e2 = wp0a::catch_error([&] { SAS::sas_to_cias(noIf, real, kCard); });
    CHECK(wp0a::reason_of(e2) == R::MissingField);
    CHECK(wp0a::fields_of(e2) == std::vector<std::string>{"manufacturerInfo.datasheetInfo.electrical.forwardCurrent"});
    json bridgeNoI = json::parse(kGBU8K);
    ds_of(bridgeNoI, "diode")["electrical"].erase("rectifiedOutputCurrent");
    auto e3 = wp0a::catch_error([&] { SAS::sas_to_cias(bridgeNoI, real, kCard); });
    CHECK(wp0a::reason_of(e3) == R::MissingField);
    CHECK(wp0a::fields_of(e3) == std::vector<std::string>{"manufacturerInfo.datasheetInfo.electrical.rectifiedOutputCurrent"});
    // A bridge that states forwardCurrent fits at it (TEST INPUT: GBU8K with I_F = 4 A -> range [0.4, 4] A).
    json bridgeIf = json::parse(kGBU8K);
    ds_of(bridgeIf, "diode")["electrical"]["forwardCurrent"] = 4.0;
    const SAS::SasLowering b = SAS::sas_lower(bridgeIf, real, kCard);
    CHECK(b.diode->ratedCurrentSource == SAS::FitCurrentSource::FORWARD_CURRENT);
    CHECK(b.diode->currentMax == 4.0);
}

TEST_CASE("SAS Coss curve below 0 V: measured Q(v<0) (synthetic test input)", "[sas][wp0a2][mosfet][coss]") {
    // Decision (d) 2026-12-08: a measured Q(v<0) replaces the linear extension. TAS holds no MOSFET whose cossVsVds
    // goes below 0 V (2026-12-07), so this is covered by a labelled synthetic test input only (Alf's choice (6)).
    using namespace wp0a2;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    auto with_x = [](std::vector<double> x) {
        json d = synthetic_mosfet(); ds_of(d, "mosfet")["curves"]["cossVsVds"]["xData"] = x; return d; };
    // v_min = -1.0 V (synthetic body diode). Curve from -0.5 V: measured down to -0.5 V, C0 = 7.5e-10 F on to -1 V.
    // Q = 0 at 0 V on the atom's linear Q: the first segment (C 7.5e-10 F) gives Q(-0.5) = -3.75e-10 C.
    const SAS::SasLowering a = SAS::sas_lower(with_x({-0.5, 10, 100}), real, kCard);
    REQUIRE(a.coss.has_value());
    CHECK(a.coss->belowZeroModel == SAS::CossBelowZeroModel::MEASURED_THEN_LINEAR_FIRST_SEGMENT);
    CHECK(a.coss->coverage == SAS::CossChargeCoverage::FROM_ZERO);
    REQUIRE(a.coss->belowZeroCapacitance.has_value());
    CHECK(near(*a.coss->belowZeroCapacitance, 7.5e-10, 1e-12));
    const json& pa = find_component(a.leaf, "Coss")->at("behavioral").at("points");
    REQUIRE(pa.size() == 4);
    CHECK(near(pa.at(0).at("voltage").get<double>(), -1.0, 1e-12));
    CHECK(near(pa.at(0).at("charge").get<double>(), -7.5e-10, 1e-9));
    CHECK(pa.at(1).at("voltage") == -0.5);
    CHECK(near(pa.at(1).at("charge").get<double>(), -3.75e-10, 1e-9));
    CHECK(near(pa.at(2).at("charge").get<double>(), 7.5e-9, 1e-9));
    // Curve from -2 V, below v_min: the measured curve only, no extension, no carried capacitance.
    const SAS::SasLowering b = SAS::sas_lower(with_x({-2.0, 10, 100}), real, kCard);
    CHECK(b.coss->belowZeroModel == SAS::CossBelowZeroModel::MEASURED);
    CHECK_FALSE(b.coss->belowZeroCapacitance.has_value());
    const json& pb = find_component(b.leaf, "Coss")->at("behavioral").at("points");
    REQUIRE(pb.size() == 3);
    CHECK(pb.at(0).at("voltage") == -2.0);
    CHECK(near(pb.at(0).at("charge").get<double>(), -1.5e-9, 1e-9));
    CHECK(near(pb.at(1).at("charge").get<double>(), 7.5e-9, 1e-9));
}

// ═══ Decisions 1 and 2 of 2026-12-08 evening: the Coss model is a request enum; piecewiseLinearCapacitance ═════
// (PEAS nature piecewiseLinearCapacitance: the measured C(v) points, C linear between them). Below the curve the FIRST
// MEASURED C is carried on to the D39 v_min. Fixtures: IPW60R024CFD7 (600 V superjunction, the 21.83 -> 22.15 V
// cliff) and C3M0021120K (1200 V SiC), TAS records verbatim (plcap_fixtures.inc). Expected numbers recomputed
// independently in Python from the same records (numpy: np.interp + np.polyfit over 101 uniform currents on
// [0.1 I_S, I_S] of the 25 degC body-diode member; trapezoid Q).
namespace plcap {
#include "plcap_fixtures.inc"
using wp0a2::near;
using wp0a2::find_component;
const SAS::SasLoweringRequest kCap =
    SAS::SasLoweringRequest::spice_diode_card(25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE);
struct Expect { const char* label; const char* record; double vMin; double cFirst; double qLast; double qMinCharge;
                double qMinCapacitance; };
// vMin = -(Vf + Rd * I_S); qMinCharge = the piecewiseLinearCharge D39 point's charge (first-segment mean carried
// down); qMinCapacitance = -C_first * (v_first - v_min), the charge the new model gives at v_min.
const std::vector<Expect> kParts = {
    {"IPW60R024CFD7", kIPW60R024CFD7, -1.203751078, 1.216e-07, 1.09143988e-06, -1.315425709e-07, -1.591441311e-07},
    {"C3M0021120K", kC3M0021120K, -6.064688492, 4.882e-09, 3.2205294e-07, -2.95617786e-08, -2.988622968e-08},
};
// The record's own cossVsVds (x = V_DS [V], y = C_oss [F]).
std::pair<std::vector<double>, std::vector<double>> measured(const json& doc) {
    const json& c = doc.at("semiconductor").at("mosfet").at("manufacturerInfo").at("datasheetInfo")
                        .at("curves").at("cossVsVds");
    return {c.at("xData").get<std::vector<double>>(), c.at("yData").get<std::vector<double>>()};
}
} // namespace plcap

TEST_CASE("SAS Coss model PIECEWISE_LINEAR_CAPACITANCE on real parts: the measured C(v), first C below the curve", "[sas][plcap][mosfet]") {
    using namespace plcap;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const char* dump = std::getenv("SAS_DUMP_PLCAP_LEAVES");
    std::ofstream out;
    if (dump) out.open(dump);
    for (const auto& e : kParts) {
        INFO(e.label);
        const json doc = json::parse(e.record);
        const auto [mx, my] = measured(doc);
        const SAS::SasLowering cap = SAS::sas_lower(doc, real, kCap, "Q1");
        const SAS::SasLowering chg = SAS::sas_lower(doc, real, kCard, "Q1");

        // What the lowering decided.
        REQUIRE(cap.coss.has_value());
        CHECK(cap.coss->model == SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE);
        CHECK(chg.coss->model == SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
        CHECK(cap.coss->coverage == SAS::CossChargeCoverage::UNKNOWN_BELOW_FIRST_POINT);   // both start above 0 V
        CHECK(cap.coss->belowZeroModel == SAS::CossBelowZeroModel::FIRST_POINT_CAPACITANCE);
        CHECK(chg.coss->belowZeroModel == SAS::CossBelowZeroModel::LINEAR_FIRST_SEGMENT);
        CHECK(near(cap.coss->belowZeroVoltage, e.vMin, 1e-6));
        CHECK(cap.coss->belowZeroVoltage == chg.coss->belowZeroVoltage);   // the same v_min as D39
        REQUIRE(cap.coss->belowZeroCapacitance.has_value());
        CHECK(*cap.coss->belowZeroCapacitance == my.front());              // the FIRST MEASURED C ...
        CHECK(*cap.coss->belowZeroCapacitance == e.cFirst);                // ... 121.6 nF on IPW60R024CFD7
        CHECK(*chg.coss->belowZeroCapacitance != e.cFirst);                // (the charge model carries the mean)

        // The atom: piecewiseLinearCapacitance, (v_min, C_first) then exactly the measured points.
        const json* coss = find_component(cap.leaf, "Coss");
        REQUIRE(coss != nullptr);
        CHECK(coss->at("behavioral").at("nature") == "piecewiseLinearCapacitance");
        CHECK(coss->at("inputs") == json{{"designRequirements", json::object()}});
        const json& pts = coss->at("behavioral").at("points");
        REQUIRE(pts.size() == mx.size() + 1);
        CHECK(pts.at(0).at("voltage").get<double>() == cap.coss->belowZeroVoltage);
        CHECK(pts.at(0).at("capacitance").get<double>() == my.front());
        for (size_t k = 0; k < mx.size(); ++k) {
            INFO("measured point " << k);
            CHECK(pts.at(k + 1).at("voltage").get<double>() == mx[k]);
            CHECK(pts.at(k + 1).at("capacitance").get<double>() == my[k]);
            CHECK(pts.at(k + 1).size() == 2);
        }

        // Q at the measured points: the exact integral of the linear C (the trapezoid of the atom's own points),
        // referenced to the first measured point, equals today's piecewiseLinearCharge table to rounding.
        const json& qp = find_component(chg.leaf, "Coss")->at("behavioral").at("points");
        REQUIRE(qp.size() == pts.size());
        double q = 0.0;
        for (size_t k = 1; k < pts.size(); ++k) {
            INFO("point " << k);
            if (k > 1)
                q += 0.5 * (pts.at(k - 1).at("capacitance").get<double>() + pts.at(k).at("capacitance").get<double>()) *
                     (pts.at(k).at("voltage").get<double>() - pts.at(k - 1).at("voltage").get<double>());
            CHECK(qp.at(k).at("voltage").get<double>() == pts.at(k).at("voltage").get<double>());
            CHECK(std::fabs(q - qp.at(k).at("charge").get<double>()) <= 1e-12 * e.qLast);
        }
        CHECK(near(q, e.qLast, 1e-9));   // and the independent Python trapezoid
        // Below the curve the two models differ by decision 2: the charge at v_min.
        const double cv0 = pts.at(0).at("capacitance").get<double>() *
                           (pts.at(1).at("voltage").get<double>() - pts.at(0).at("voltage").get<double>());
        CHECK(near(-cv0, e.qMinCapacitance, 1e-6));
        CHECK(near(qp.at(0).at("charge").get<double>(), e.qMinCharge, 1e-6));

        // Only the Coss atom depends on the Coss model.
        CHECK(*find_component(cap.leaf, "Q") == *find_component(chg.leaf, "Q"));
        CHECK(*find_component(cap.leaf, "Dbody") == *find_component(chg.leaf, "Dbody"));
        CHECK(cap.leaf.at("connections") == chg.leaf.at("connections"));
        CHECK(cap.leaf == SAS::sas_to_cias(doc, real, kCap, "Q1"));
        // The same with the S10 diode model.
        const auto openCap = SAS::SasLoweringRequest::piecewise_linear_diode(
            SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE);
        CHECK(*find_component(SAS::sas_to_cias(doc, real, openCap, "Q1"), "Coss") == *coss);

        // The CIAS emitter renders the leaf (it learnt piecewiseLinearCapacitance first, landing order; Alf
        // 2026-12-10, D2): the Coss is the Norton charge element with Q(v) as two exact pwl() tables,
        // v*pwl(v; C/2) + pwl(v; Q - v*C/2) (Alf 2026-12-12; was the closed quadratic as a uramp sum), and the deck
        // states the atom's range [v_min, last point].
        std::string sub;
        CHECK_NOTHROW(sub = emitted(cap.leaf));
        INFO("emitted subckt:\n" << sub);
        CHECK(sub.find("* piecewiseLinearCapacitance Coss: C(v) is defined only for") != std::string::npos);
        CHECK(sub.find("GCoss ") != std::string::npos);
        CHECK(sub.find("pwl(") != std::string::npos);
        CHECK(sub.find("uramp(") == std::string::npos);
        CHECK(sub.find("ddt(") == std::string::npos);

        // PEAS JSON-Schema check of every atom: validate_atoms.py on the file this writes when set.
        if (dump) {
            out << json{{"label", std::string(e.label) + " capacitance"}, {"leaf", cap.leaf}}.dump() << "\n";
            out << json{{"label", std::string(e.label) + " capacitance pwl-diode"},
                        {"leaf", SAS::sas_to_cias(doc, real, openCap, "Q1")}}.dump() << "\n";
            out << json{{"label", std::string(e.label) + " charge"}, {"leaf", chg.leaf}}.dump() << "\n";
        }
    }
}

TEST_CASE("SAS Coss model PIECEWISE_LINEAR_CAPACITANCE below 0 V and zero C (synthetic test input)", "[sas][plcap][mosfet]") {
    using namespace plcap;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    auto with = [](const std::function<void(json&)>& edit) {
        json d = wp0a2::synthetic_mosfet(); edit(wp0a2::ds_of(d, "mosfet")); return d; };
    // v_min = -1.0 V (synthetic body diode). Curve from -0.5 V: measured down to -0.5 V, C 1e-9 F (its first point)
    // carried on to -1 V.
    const SAS::SasLowering a = SAS::sas_lower(with([](json& ds) { ds["curves"]["cossVsVds"]["xData"] = {-0.5, 10, 100}; }),
                                              real, kCap);
    CHECK(a.coss->belowZeroModel == SAS::CossBelowZeroModel::MEASURED_THEN_FIRST_POINT_CAPACITANCE);
    CHECK(a.coss->coverage == SAS::CossChargeCoverage::FROM_ZERO);
    CHECK(a.coss->belowZeroCapacitance == std::optional<double>(1e-9));
    const json& pa = find_component(a.leaf, "Coss")->at("behavioral").at("points");
    REQUIRE(pa.size() == 4);
    CHECK(near(pa.at(0).at("voltage").get<double>(), -1.0, 1e-12));
    CHECK(pa.at(0).at("capacitance") == 1e-9);
    CHECK(pa.at(1) == json{{"voltage", -0.5}, {"capacitance", 1e-9}});
    CHECK(pa.at(3) == json{{"voltage", 100}, {"capacitance", 1e-10}});
    // Curve from -2 V, below v_min: the measured curve only, no extension, no carried capacitance.
    const SAS::SasLowering b = SAS::sas_lower(with([](json& ds) { ds["curves"]["cossVsVds"]["xData"] = {-2.0, 10, 100}; }),
                                              real, kCap);
    CHECK(b.coss->belowZeroModel == SAS::CossBelowZeroModel::MEASURED);
    CHECK_FALSE(b.coss->belowZeroCapacitance.has_value());
    const json& pb = find_component(b.leaf, "Coss")->at("behavioral").at("points");
    REQUIRE(pb.size() == 3);
    CHECK(pb.at(0) == json{{"voltage", -2.0}, {"capacitance", 1e-9}});
    // From 0.5 V (D10): the first C carried from 0.5 V down to v_min.
    const SAS::SasLowering c = SAS::sas_lower(wp0a2::synthetic_mosfet(), real, kCap);
    CHECK(c.coss->belowZeroModel == SAS::CossBelowZeroModel::FIRST_POINT_CAPACITANCE);
    CHECK(c.coss->coverage == SAS::CossChargeCoverage::UNKNOWN_BELOW_FIRST_POINT);
    const json& pc = find_component(c.leaf, "Coss")->at("behavioral").at("points");
    REQUIRE(pc.size() == 4);
    CHECK(pc.at(0).at("capacitance") == 1e-9);
    CHECK(pc.at(1) == json{{"voltage", 0.5}, {"capacitance", 1e-9}});

    // A zero capacitance: the charge model takes it (C >= 0), the capacitance atom cannot (C > 0).
    const json zero = with([](json& ds) { ds["curves"]["cossVsVds"]["yData"] = {1e-9, 5e-10, 0.0}; });
    CHECK(refusal([&] { SAS::sas_to_cias(zero, real, kCap); }) == R::CossCapacitanceNotPositive);
    CHECK(wp0a2::refusal_fields([&] { SAS::sas_to_cias(zero, real, kCap); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.cossVsVds"});
    CHECK_NOTHROW(SAS::sas_to_cias(zero, real, kCard));
    // A negative one is refused by both, as before.
    const json neg = with([](json& ds) { ds["curves"]["cossVsVds"]["yData"] = {1e-9, -5e-10, 1e-10}; });
    CHECK(refusal([&] { SAS::sas_to_cias(neg, real, kCap); }) == R::CossCurveInvalid);
}

TEST_CASE("SAS Coss model: stated in the request, required by DATASHEET MOSFETs with a Coss curve only", "[sas][plcap][request]") {
    using namespace plcap;
    using R = SAS::SasErrorReason;
    // request_from_json: both names; absent -> not stated; anything else -> InvalidRequest naming cossModel.
    CHECK(SAS::request_from_json(json::parse(R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25,
              "cossModel":"PIECEWISE_LINEAR_CAPACITANCE"})")).cossModel()
          == std::optional<SAS::CossModel>(SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE));
    CHECK(SAS::request_from_json(json::parse(R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25,
              "cossModel":"PIECEWISE_LINEAR_CHARGE","offState":{"kind":"open"}})")).cossModel()
          == std::optional<SAS::CossModel>(SAS::CossModel::PIECEWISE_LINEAR_CHARGE));
    const auto noCossJson = SAS::request_from_json(json::parse(R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25})"));
    CHECK_FALSE(noCossJson.cossModel().has_value());
    for (const char* text : {R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25,"cossModel":"PWL"})",
                             R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25,"cossModel":1})",
                             R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25,"cossModel":null})",
                             R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25,"offState":{"kind":"open"},
                                 "cossModel":"piecewiseLinearCapacitance"})"}) {
        INFO(text);
        auto e = wp0a::catch_error([&] { SAS::request_from_json(json::parse(text)); });
        CHECK(wp0a::reason_of(e) == R::InvalidRequest);
        CHECK(wp0a::fields_of(e) == std::vector<std::string>{"cossModel"});
    }

    // A DATASHEET MOSFET with a Coss curve refuses a request without a Coss model (no default), naming the field.
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const auto cardNoCoss = SAS::SasLoweringRequest::spice_diode_card(25.0, std::nullopt);
    const auto openNoCoss = SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, std::nullopt);
    for (const char* rec : {kIPW60R024CFD7, kC3M0021120K}) {
        for (const auto* rq : {&cardNoCoss, &openNoCoss, &noCossJson}) {
            auto e = wp0a::catch_error([&] { SAS::sas_lower(json::parse(rec), real, *rq, "Q1"); });
            CHECK(wp0a::reason_of(e) == R::CossModelNotStated);
            CHECK(wp0a::fields_of(e) == std::vector<std::string>{"cossModel"});
        }
    }
    // Without a Coss curve the curve is what is missing, not the model.
    json noCurve = json::parse(kIPW60R024CFD7);
    wp0a2::ds_of(noCurve, "mosfet")["curves"].erase("cossVsVds");
    CHECK(refusal([&] { SAS::sas_to_cias(noCurve, real, cardNoCoss); }) == R::CossCurveMissing);
    // Lowerings that never read it: a DATASHEET diode, a REQUIREMENTS (ideal) MOSFET of the same record.
    CHECK(SAS::sas_to_cias(json::parse(wp0a2::kMUR460), real, cardNoCoss, "D1")
          == SAS::sas_to_cias(json::parse(wp0a2::kMUR460), real, kCard, "D1"));
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    CHECK(SAS::sas_to_cias(json::parse(kIPW60R024CFD7), ideal, cardNoCoss, "Q1")
          == SAS::sas_to_cias(json::parse(kIPW60R024CFD7), ideal, kCard, "Q1"));
}

TEST_CASE("SAS diode model PIECEWISE_LINEAR: the S10 atom, emitted as an exact B-source", "[sas][wp0a2][pwl]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const auto open = SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
    const auto gpar = SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::parallel_conductance(1e-9), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
    auto check_pwl = [](const json& atom, double vf, double rd) {
        const json& b = atom.at("behavioral");
        CHECK(b.at("nature") == "piecewiseLinearDiode");
        CHECK(near(b.at("thresholdVoltage").get<double>(), vf, 1e-6));
        CHECK(near(b.at("slopeResistance").get<double>(), rd, 1e-6));
        CHECK(atom.at("inputs") == json{{"designRequirements", json::object()}});
    };
    // IPP65R045C7: the body diode is the fitted (Vf, Rd); the switch and Coss atoms are those of the card lowering.
    const json ipp = ipp045_with_body_diode();
    const json lo = SAS::sas_to_cias(ipp, real, open, "Q1");
    const json lc = SAS::sas_to_cias(ipp, real, kCard, "Q1");
    check_pwl(*find_component(lo, "Dbody"), 0.7348155064, 0.006000719745);
    CHECK(find_component(lo, "Dbody")->at("behavioral").at("offState") == json{{"kind", "open"}});
    CHECK(*find_component(lo, "Coss") == *find_component(lc, "Coss"));
    CHECK(*find_component(lo, "Q") == *find_component(lc, "Q"));
    CHECK(emits(lo, "max(V("));
    CHECK(emits(lo, "off state open"));
    const json lg = SAS::sas_to_cias(ipp, real, gpar, "Q1");
    CHECK(find_component(lg, "Dbody")->at("behavioral").at("offState") ==
          json{{"kind", "parallelConductance"}, {"conductance", 1e-9}});
    CHECK(emits(lg, "off state parallelConductance G="));
    // MUR460 and GBU8K (every bridge diode the same fitted atom).
    const json m = SAS::sas_to_cias(json::parse(kMUR460), real, open, "D1");
    REQUIRE(m.at("components").size() == 1);
    check_pwl(m.at("components").at(0).at("data"), 0.8432457028, 0.0880172783);
    CHECK(emits(m, "max(V("));
    const json g = SAS::sas_to_cias(json::parse(kGBU8K), real, open, "BR1");
    REQUIRE(g.at("components").size() == 4);
    for (const auto& c : g.at("components")) check_pwl(c.at("data"), 0.7765105438, 0.02057561241);
    CHECK(emits(g, "max(V("));

    // Choice (1) 2026-12-08: no curve to fit -> PiecewiseLinearDiodeNotAvailable (ideal diode, ideal bridge,
    // optocoupler LED). The ideal MOSFET has no diode and still lowers. (Its seed states its design values and channel,
    // Alf 2026-12-03; rewrite approved 2026-12-08. Was: a bare {"mosfet":{}}.)
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(R"({"semiconductor":{"diode":{}}})"), ideal, open); })
          == R::PiecewiseLinearDiodeNotAvailable);
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kGBU4K), ideal, open); }) == R::PiecewiseLinearDiodeNotAvailable);
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kVO617A3), real, open); }) == R::PiecewiseLinearDiodeNotAvailable);
    CHECK(SAS::sas_to_cias(json::parse(R"({"semiconductor":{"mosfet":{}},"inputs":{"designRequirements":{"deviceType":"mosfet","channel":"nChannel","onResistance":0.02,"gateThresholdVoltage":3.0}}})"), ideal, open).at("components").size() == 1);
}

TEST_CASE("SAS lowering request: named constructors and request_from_json refusals", "[sas][wp0a2][request]") {
    using R = SAS::SasErrorReason;
    const auto pl = SAS::request_from_json(json::parse(R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":75,
                                                           "offState":{"kind":"parallelConductance","conductance":1e-9}})"));
    CHECK(pl.diodeModel() == SAS::DiodeModel::PIECEWISE_LINEAR);
    CHECK(pl.junctionTemperature() == 75.0);
    CHECK(pl.offState().kind == SAS::DiodeOffStateKind::PARALLEL_CONDUCTANCE);
    CHECK(pl.offState().conductance == std::optional<double>(1e-9));
    const auto card = SAS::request_from_json(json::parse(R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25})"));
    CHECK(card.diodeModel() == SAS::DiodeModel::SPICE_DIODE_CARD);
    CHECK(refusal([&] { (void)card.offState(); }) == R::InvalidRequest);
    const std::vector<std::pair<const char*, std::vector<std::string>>> bad = {
        {R"([])", {}},
        // The temperature is optional since Alf's decision of 2026-12-08 (required by DATASHEET lowerings only, see
        // the next test case); was: {"diodeModel":"SPICE_DIODE_CARD"} refused InvalidRequest. Present, it is a number.
        {R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":"hot"})", {"junctionTemperature"}},
        {R"({"junctionTemperature":25})", {"diodeModel"}},
        {R"({"diodeModel":"EXPONENTIAL","junctionTemperature":25})", {"diodeModel"}},
        {R"({"diodeModel":"SPICE_DIODE_CARD","junctionTemperature":25,"offState":{"kind":"open"}})", {"offState"}},
        {R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25})", {"offState"}},
        {R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25,"offState":{"kind":"open","conductance":1}})", {"offState"}},
        {R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25,"offState":{"kind":"parallelConductance"}})", {"offState.conductance"}},
        {R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25,"offState":{"kind":"parallelConductance","conductance":0}})", {"offState.conductance"}},
        {R"({"diodeModel":"PIECEWISE_LINEAR","junctionTemperature":25,"offState":{"kind":"leaky"}})", {"offState.kind"}},
    };
    for (const auto& [text, fields] : bad) {
        INFO(text);
        auto e = wp0a::catch_error([&] { SAS::request_from_json(json::parse(text)); });
        CHECK(wp0a::reason_of(e) == R::InvalidRequest);
        CHECK(wp0a::fields_of(e) == fields);
    }
    CHECK(refusal([&] { SAS::SasLoweringRequest::spice_diode_card(std::nan(""), SAS::CossModel::PIECEWISE_LINEAR_CHARGE); }) == R::InvalidRequest);
    CHECK(refusal([&] { SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), INFINITY, SAS::CossModel::PIECEWISE_LINEAR_CHARGE); })
          == R::InvalidRequest);
}

TEST_CASE("SAS junction temperature: optional for ideal lowerings, required by DATASHEET ones", "[sas][wp0a2][request][tj]") {
    // Alf 2026-12-08: the request's junction temperature is std::optional; a DATASHEET lowering without it is refused
    // with JunctionTemperatureNotStated, a REQUIREMENTS (ideal) lowering never reads it.
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const auto cardNoTj = SAS::SasLoweringRequest::spice_diode_card(std::nullopt, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
    const auto openNoTj = SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), std::nullopt, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
    CHECK_FALSE(cardNoTj.junctionTemperature().has_value());
    const auto fromJson = SAS::request_from_json(json::parse(R"({"diodeModel":"SPICE_DIODE_CARD"})"));
    CHECK_FALSE(fromJson.junctionTemperature().has_value());

    // Ideal lowerings with no temperature lower, to the same leaf as with one (the temperature is not read).
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    const std::vector<std::pair<std::string, json>> seeds = {
        {"switch seed", json::parse(R"({"semiconductor":{"mosfet":{}},
                                        "inputs":{"designRequirements":{"deviceType":"mosfet","channel":"nChannel",
                                            "onResistance":0.02,"gateThresholdVoltage":3.0}}})")},
        {"diode seed", json::parse(R"({"semiconductor":{"diode":{}},
                                       "inputs":{"designRequirements":{"deviceType":"diode"}}})")},
        {"bridge rendered ideal", json::parse(kGBU4K)},
        {"MOSFET with curves rendered ideal", json::parse(kIPP65R045C7)},
    };
    for (const auto& [label, doc] : seeds) {
        INFO(label);
        CHECK(SAS::sas_to_cias(doc, ideal, cardNoTj, "U1") == SAS::sas_to_cias(doc, ideal, kCard, "U1"));
        CHECK(SAS::sas_to_cias(doc, ideal, fromJson, "U1") == SAS::sas_to_cias(doc, ideal, kCard, "U1"));
    }
    // The seed states its design values and channel (Alf 2026-12-03; rewrite approved 2026-12-08). Was: a bare
    // {"mosfet":{}}.
    CHECK(SAS::sas_to_cias(json::parse(R"({"semiconductor":{"mosfet":{}},"inputs":{"designRequirements":{"deviceType":"mosfet","channel":"nChannel","onResistance":0.02,"gateThresholdVoltage":3.0}}})"), ideal, openNoTj).at("components").size() == 1);

    // DATASHEET lowerings without it are refused with the enum, naming the request field; every device kind.
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const std::vector<std::pair<std::string, json>> parts = {
        {"diode MUR460", json::parse(kMUR460)},
        {"MOSFET IPP65R045C7", json::parse(kIPP65R045C7)},
        {"bridge GBU8K", json::parse(kGBU8K)},
        {"bjt CMPT3904", json::parse(kCMPT3904)},
        {"optocoupler VO617A-3", json::parse(kVO617A3)},
    };
    for (const auto& [label, doc] : parts) {
        INFO(label);
        for (const auto* rq : {&cardNoTj, &openNoTj, &fromJson}) {
            auto e = wp0a::catch_error([&] { SAS::sas_lower(doc, real, *rq, "X1"); });
            CHECK(wp0a::reason_of(e) == R::JunctionTemperatureNotStated);
            CHECK(wp0a::fields_of(e) == std::vector<std::string>{"junctionTemperature"});
        }
    }
    // The same parts lower once the temperature is stated (MUR460: its single 25 degC curve).
    CHECK(SAS::sas_lower(json::parse(kMUR460), real, kCard, "D1").diode.has_value());
    // A stated temperature must still be finite.
    CHECK(refusal([&] { SAS::SasLoweringRequest::spice_diode_card(std::optional<double>(NAN), SAS::CossModel::PIECEWISE_LINEAR_CHARGE); }) == R::InvalidRequest);
}

TEST_CASE("SAS DATASHEET leaves are well-formed CIAS bricks and emit", "[sas][wp0a2][valid]") {
    // Decision (g) 2026-12-08: every atom of a DATASHEET leaf is a PEAS document (inputs included). CIAS's
    // structural validator and emitter run on each; the PEAS JSON-Schema check of the same atoms is
    // .wp0a/bench/validate (validate_atoms.py), fed by the SAS_DUMP_LEAVES file this test writes when set.
    using namespace wp0a2;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const auto open = SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
    const std::vector<std::tuple<std::string, json, SAS::SasLoweringRequest>> cases = {
        {"IPP65R045C7 card", ipp045_with_body_diode(), kCard},
        {"IPP65R045C7 pwl", ipp045_with_body_diode(), open},
        {"MUR460 card", json::parse(kMUR460), kCard},
        {"MUR460 pwl", json::parse(kMUR460), open},
        {"GBU8K card", json::parse(kGBU8K), kCard},
        {"GBU8K pwl", json::parse(kGBU8K), open},
        {"Example18 card", json::parse(kExample18), kCard},
        {"VO617A-3 card", json::parse(kVO617A3), kCard},
    };
    const char* dump = std::getenv("SAS_DUMP_LEAVES");
    std::ofstream out;
    if (dump) out.open(dump);
    for (const auto& [label, doc, rq] : cases) {
        INFO(label);
        const json leaf = SAS::sas_to_cias(doc, real, rq, "U1");
        const auto problems = CIAS::validate_cias_structure(CIAS::CiasCircuit::from_json(leaf));
        std::string why;
        for (const auto& p : problems) why += p + "; ";
        INFO(why);
        CHECK(problems.empty());
        for (const auto& c : leaf.at("components")) {
            INFO("atom " << c.at("name"));
            CHECK(c.at("data").contains("inputs"));
            CHECK(c.at("data").at("inputs").contains("designRequirements"));
        }
        CHECK_NOTHROW(emitted(leaf));
        if (dump) out << json{{"label", label}, {"leaf", leaf}}.dump() << "\n";
    }
    // Decision (4): the body-diode card and the optocoupler LED carry BV (the part's V_DSS / V_R(max)).
    CHECK(emits(SAS::sas_to_cias(ipp045_with_body_diode(), real, kCard), "BV=650"));
    CHECK(emits(SAS::sas_to_cias(json::parse(kVO617A3), real, kCard), "BV=6"));
}

TEST_CASE("SAS ideal_diode_drop is the emitted ideal diode card's forward characteristic", "[sas][wp0a2][ideal]") {
    // Choice (5) 2026-12-08: the ideal drop is derived from the card CIAS emits for the ideal (seed) diode,
    // V = N Vt ln(1 + I/IS) + RS I, so it is 0 V at 0 A.
    using wp0a2::near;
    const json leaf = SAS::sas_to_cias(json::parse(R"({"semiconductor":{"diode":{}}})"),
                                       Fidelity(Fidelity::Origin::REQUIREMENTS), kCard);
    const std::string sub = emitted(leaf);
    INFO(sub);
    auto param = [&](const std::string& key) {
        const auto p = sub.find(" " + key + "=", sub.find(" D("));
        REQUIRE(p != std::string::npos);
        return std::stod(sub.substr(p + key.size() + 2));
    };
    CHECK(sub.find(" D(IS=") != std::string::npos);
    const auto isPos = sub.find("D(IS=");
    REQUIRE(isPos != std::string::npos);
    CHECK(std::stod(sub.substr(isPos + 5)) == SAS::IDEAL_DIODE_IS);
    CHECK(param("N") == SAS::IDEAL_DIODE_N);
    CHECK(param("RS") == SAS::IDEAL_DIODE_RS);
    CHECK(SAS::ideal_diode_drop(0.0) == 0.0);
    for (double i : {1e-3, 1.0, 10.0}) {
        const double v = SAS::ideal_diode_drop(i);
        // The card's own equation at that drop gives back the current.
        const double back = SAS::IDEAL_DIODE_IS *
            std::expm1((v - SAS::IDEAL_DIODE_RS * i) / (SAS::IDEAL_DIODE_N * SAS::IDEAL_DIODE_VT));
        CHECK(near(back, i, 1e-9));
    }
    CHECK(near(SAS::ideal_diode_drop(1.0), 0.025852 * std::log1p(1e14) + 1e-6, 1e-12));
    CHECK_THROWS_AS(SAS::ideal_diode_drop(-1.0), std::invalid_argument);
    CHECK_THROWS_AS(SAS::ideal_diode_drop(std::nan("")), std::invalid_argument);
}

// ═══ The 2026-12-03 MOSFET rule (Alf; on top of ABT #3046 and #3021, approved 2026-12-08; ABT #3016) ═══════════════
// The channel sets the polarity of the switch's gate-to-source control in the CIAS emitter, so every MOSFET states it
// at every fidelity: a bound part in part.subType, a bare one in designRequirements.channel. Neither -> MissingField
// naming the field; a powerBlock (several switches) -> UnsupportedConfiguration.
TEST_CASE("SAS mosfet states its channel at every fidelity; one that states none is refused", "[sas][mosfet][channel]") {
    using R = SAS::SasErrorReason;
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    json seed = json::parse(R"({ "semiconductor": { "mosfet": {} },
        "inputs": { "designRequirements": { "deviceType": "mosfet", "channel": "pChannel",
                                            "onResistance": 0.01, "gateThresholdVoltage": -2.5 } } })");
    const json sl = SAS::sas_to_cias(seed, ideal, kCard, "Q1");
    CHECK(sl.at("components").at(0).at("data").at("inputs").at("designRequirements").at("channel") == "pChannel");
    CHECK(emits(sl, "SW(Vt=2.5 Vh=0.5 Ron=0.01 Roff=1e6)"));   // p-channel: |V_GS(th)|, control nodes (source, gate)

    json part = json::parse(R"({ "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Diodes", "datasheetInfo": {
        "part": { "partNumber": "DMP4050SSS", "technology": "Si", "subType": "pChannel" },
        "electrical": { "drainSourceVoltage": 40, "onResistance": {"maximum": 0.05}, "continuousDrainCurrent": 6,
                        "gateThresholdVoltage": { "nominal": -1.8 }, "totalGateCharge": 1.2e-8 } } } } } })");
    const json pl = SAS::sas_to_cias(part, ideal, kCard, "Q1");
    CHECK(pl.at("components").at(0).at("data").at("semiconductor").at("mosfet").at("manufacturerInfo")
              .at("datasheetInfo").at("part").at("subType") == "pChannel");
    CHECK(emits(pl, "SW(Vt=1.8 Vh=0.5 Ron=0.05 Roff=1e6)"));

    auto refused = [&](const json& doc, const Fidelity& f, R reason, const std::vector<std::string>& fields) {
        auto e = expect_sas_error([&] { SAS::sas_to_cias(doc, f, kCard); });
        CHECK(e.reason() == reason);
        CHECK(e.fields() == fields);
    };
    json noCh = seed; noCh["inputs"]["designRequirements"].erase("channel");
    refused(noCh, ideal, R::MissingField, {"inputs.designRequirements.channel"});
    json partNoCh = part;
    partNoCh["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"].erase("subType");
    refused(partNoCh, ideal, R::MissingField, {"manufacturerInfo.datasheetInfo.part.subType"});
    // DATASHEET: the IPP65R045C7 record (TAS, with its body-diode test input) lowers; without its subType it is refused.
    json real = wp0a2::ipp045_with_body_diode();
    CHECK_NOTHROW(SAS::sas_to_cias(real, Fidelity(Fidelity::Origin::DATASHEET), kCard));
    real["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"].erase("subType");
    refused(real, Fidelity(Fidelity::Origin::DATASHEET), R::MissingField, {"manufacturerInfo.datasheetInfo.part.subType"});
    json block = part;
    block["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["subType"] = "powerBlock";
    refused(block, ideal, R::UnsupportedConfiguration, {"manufacturerInfo.datasheetInfo.part.subType"});
}

// A BARE MOSFET at REQUIREMENTS is simulated with the R_DS(on) / V_GS(th) its designRequirements state; there is no
// ideal-switch default, so one stating either not is refused with MissingField naming the field. A bound part takes
// its own electrical values at every fidelity, never the document's design values.
TEST_CASE("SAS ideal mosfet takes its stated design values; one stating none is refused", "[sas][mosfet][design-values]") {
    using R = SAS::SasErrorReason;
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    json seed = json::parse(R"({ "semiconductor": { "mosfet": {} },
        "inputs": { "designRequirements": { "deviceType": "mosfet", "channel": "nChannel",
                                            "onResistance": 0.02, "gateThresholdVoltage": 3.0 } } })");
    CHECK(emits(SAS::sas_to_cias(seed, ideal, kCard, "Q1"), "SW(Vt=3 Vh=0.5 Ron=0.02 Roff=1e6)"));
    for (const char* key : {"onResistance", "gateThresholdVoltage"}) {
        INFO(key);
        json d = seed; d["inputs"]["designRequirements"].erase(key);
        auto e = expect_sas_error([&] { SAS::sas_to_cias(d, ideal, kCard); });
        CHECK(e.reason() == R::MissingField);
        CHECK(e.fields() == std::vector<std::string>{std::string("inputs.designRequirements.") + key});
    }
    json part = json::parse(R"({ "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Infineon", "datasheetInfo": {
        "part": { "partNumber": "IPW60R070", "technology": "Si", "subType": "nChannel" },
        "electrical": { "drainSourceVoltage": 650, "onResistance": {"maximum": 0.07}, "continuousDrainCurrent": 30,
                        "gateThresholdVoltage": { "nominal": 3.0 }, "totalGateCharge": 1.5e-7 } } } } },
        "inputs": { "designRequirements": { "deviceType": "mosfet", "onResistance": 0.02, "gateThresholdVoltage": 4.0 } } })");
    CHECK(emits(SAS::sas_to_cias(part, ideal, kCard, "Q1"), "SW(Vt=3 Vh=0.5 Ron=0.07 Roff=1e6)"));
}

// Ruling 216 (2026-12-22, ABT #3049): an integrated-driver MOSFET (SAS part.gateInterface 'integratedDriver') has no
// gate pin. The drain/gate/source leaf is a gate-driven switch, so every fidelity refuses it with the typed reason
// IntegratedDriverNoGate naming part.gateInterface, before any gate field is read (the record, TI LMG3624 as SAS
// example 22 stores it, prints no V_GS(th)). 'externalGate' keeps the previous behaviour; an unknown value is
// InvalidValue.
TEST_CASE("SAS integratedDriver MOSFET (LMG3624) refuses with IntegratedDriverNoGate at every fidelity",
          "[sas][mosfet][gateInterface][ruling216]") {
    using R = SAS::SasErrorReason;
    const json lmg = json::parse(R"J({ "semiconductor": { "mosfet": { "manufacturerInfo": {
        "name": "Texas Instruments", "reference": "LMG3624", "datasheetUrl": "https://www.ti.com/lit/ds/symlink/lmg3624.pdf",
        "datasheetInfo": {
          "part": { "partNumber": "LMG3624", "technology": "GaN", "subType": "nChannel", "case": "VQFN-38 (REQ)",
                    "gateInterface": "integratedDriver" },
          "electrical": { "drainSourceVoltage": 700, "onResistance": {"maximum": 0.155}, "onResistanceId": 3,
                          "outputCapacitance": 2.9e-11, "capacitanceMeasurementVds": 400, "outputCharge": 2e-08 } } } } } })J");
    for (const auto origin : {Fidelity::Origin::REQUIREMENTS, Fidelity::Origin::DATASHEET}) {
        auto e = expect_sas_error([&] { SAS::sas_to_cias(lmg, Fidelity(origin), kCard, "Q1"); });
        CHECK(e.reason() == R::IntegratedDriverNoGate);
        CHECK(e.fields() == std::vector<std::string>{"manufacturerInfo.datasheetInfo.part.gateInterface"});
    }
    CHECK(refusal([&] { SAS::sas_to_cias(lmg, Fidelity(Fidelity::Origin::DATASHEET, true), kCard, "Q1"); })
          == R::IntegratedDriverNoGate);

    // A value the schema does not define is not silently read as either interface.
    json odd = lmg;
    odd["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["part"]["gateInterface"] = "cascode";
    CHECK(refusal([&] { SAS::sas_to_cias(odd, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard, "Q1"); })
          == R::InvalidValue);

    // Control: the same record as an external-gate part with its V_GS(th) lowers at REQUIREMENTS as before.
    json ext = lmg;
    auto& ds = ext["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"];
    ds["part"]["gateInterface"] = "externalGate";
    ds["electrical"]["gateThresholdVoltage"] = json{{"nominal", 1.7}};
    ds["electrical"]["totalGateCharge"] = 6e-9;
    ds["electrical"]["continuousDrainCurrent"] = 10;
    CHECK(emits(SAS::sas_to_cias(ext, Fidelity(Fidelity::Origin::REQUIREMENTS), kCard, "Q1"),
                "SW(Vt=1.7 Vh=0.5 Ron=0.155 Roff=1e6)"));
}

// SAS onResistance as a PEAS dimensionWithTolerance (DRAFT): a bound MOSFET's ideal switch is emitted by CIAS with
// the resolved value (NOMINAL preference: the typical where printed, else the one printed bound).
TEST_CASE("SAS mosfet onResistance as a dimensionWithTolerance reaches the emitted switch", "[sas][rdson]") {
    const char* base = R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "ROHM", "datasheetInfo": {
            "part": { "partNumber": "R6002END3TL1", "technology": "Si", "subType": "nChannel" },
            "electrical": { "drainSourceVoltage": 600, "onResistance": {"nominal": 2.8, "maximum": 3.4},
                "continuousDrainCurrent": 2, "gateThresholdVoltage": { "minimum": 2.0, "maximum": 4.0 },
                "totalGateCharge": 6.5e-9 } } } } }
    })";
    const Fidelity ideal(Fidelity::Origin::REQUIREMENTS);
    json doc = json::parse(base);
    json leaf = SAS::sas_to_cias(doc, ideal, kCard);
    CHECK(mosfet_ron(leaf) == 2.8);
    CHECK_MSG(emits(leaf, "Ron=2.8 "), "typ and max printed: the typical is simulated");

    json& el = doc["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"]["electrical"];
    el["onResistance"] = json{{"maximum", 3.4}};
    leaf = SAS::sas_to_cias(doc, ideal, kCard);
    CHECK(mosfet_ron(leaf) == 3.4);
    CHECK_MSG(emits(leaf, "Ron=3.4 "), "MAX-column-only: the printed maximum is simulated");

    el["onResistance"] = json::object();   // schema-invalid; the emitter refuses it rather than guessing
    leaf = SAS::sas_to_cias(doc, ideal, kCard);
    try {
        (void)emitted(leaf);
        FAIL("an onResistance object with no value was emitted");
    } catch (const CIAS::CiasConversionError& e) {
        CHECK(e.reason() == CIAS::CiasConversionReason::InvalidValue);
    }
}

// SAS mosfet bodyDiodeContinuousCurrent takes the continuousCurrentRating shape (Alf 2026-12-27): the I_S of the
// body-diode fit is the CASE rating at Tc = 25 C. A heatsink / junction point is never one, and is not substituted.
TEST_CASE("SAS DATASHEET MOSFET body-diode I_S from a point list: only the case point at 25 C", "[sas][wp0a2][mosfet][is-points]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // The same 46 A as a case point beside a heatsink and a junction point: the lowering is the bare-number one.
    json listed = ipp045_with_body_diode();
    ds_of(listed, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = json::parse(
        R"([{"value":46,"temperature":25},{"value":30,"temperature":100,"reference":"case"},
            {"value":80,"temperature":25,"reference":"heatsink"},{"value":90,"temperature":25,"reference":"junction"}])");
    const SAS::SasLowering l = SAS::sas_lower(listed, real, kCard);
    CHECK(l.bodyDiode->ratedCurrent == 46.0);
    CHECK(l.bodyDiode->ratedCurrentSource == SAS::FitCurrentSource::BODY_DIODE_CONTINUOUS_CURRENT);
    const SAS::SasLowering bare = SAS::sas_lower(ipp045_with_body_diode(), real, kCard);
    CHECK(l.bodyDiode->forwardVoltage == bare.bodyDiode->forwardVoltage);
    CHECK(l.bodyDiode->resistance == bare.bodyDiode->resistance);
    CHECK(l.coss->belowZeroVoltage == bare.coss->belowZeroVoltage);
    // Only heatsink / junction points (or a case point at 100 C): no case rating at 25 C, refused, never substituted.
    for (const char* only : {R"([{"value":46,"temperature":25,"reference":"heatsink"}])",
                             R"([{"value":46,"temperature":25,"reference":"junction"}])",
                             R"([{"value":46,"temperature":100}])"}) {
        json d = ipp045_with_body_diode();
        ds_of(d, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = json::parse(only);
        INFO(only);
        CHECK(refusal([&] { SAS::sas_to_cias(d, real, kCard); }) == R::InvalidValue);
        CHECK(refusal_fields([&] { SAS::sas_to_cias(d, real, kCard); })
              == std::vector<std::string>{"manufacturerInfo.datasheetInfo.electrical.bodyDiodeContinuousCurrent"});
    }
    // An unknown reference is schema-invalid: the record is refused (by the typed SAS parse), never lowered.
    json amb = ipp045_with_body_diode();
    ds_of(amb, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] =
        json::parse(R"([{"value":46,"temperature":25,"reference":"ambient"}])");
    CHECK_THROWS(SAS::sas_to_cias(amb, real, kCard));
}

// A MOSFET's I_S keeps the printed sign (Alf 2026-12-27, the TAS ingest gate's _channel_sign_wanted): negative on a
// pChannel part, positive on an nChannel one, either when no channel is stated. The lowering uses its magnitude. A
// zero or a sign that contradicts the stated channel is refused (bare number MissingField, point InvalidValue).
// TEST INPUT: IPP65R045C7 with its subType switched to pChannel where the case needs a P-channel record; the body
// diode curve and the 46 A are the same, so the P-channel lowering must equal the N-channel one.
TEST_CASE("SAS DATASHEET MOSFET body-diode I_S keeps the printed sign of its channel", "[sas][wp0a2][mosfet][is-sign]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const std::vector<std::string> isField{"manufacturerInfo.datasheetInfo.electrical.bodyDiodeContinuousCurrent"};
    const SAS::SasLowering n = SAS::sas_lower(ipp045_with_body_diode(), real, kCard);
    auto pchannel = [] {
        json d = ipp045_with_body_diode();
        ds_of(d, "mosfet")["part"]["subType"] = "pChannel";
        return d;
    };
    // P-channel, plain -46 A: accepted, I_S = 46 A.
    json pBare = pchannel();
    ds_of(pBare, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = -46.0;
    const SAS::SasLowering pb = SAS::sas_lower(pBare, real, kCard);
    CHECK(pb.bodyDiode->ratedCurrent == 46.0);
    CHECK(pb.bodyDiode->ratedCurrentSource == SAS::FitCurrentSource::BODY_DIODE_CONTINUOUS_CURRENT);
    CHECK(pb.bodyDiode->forwardVoltage == n.bodyDiode->forwardVoltage);
    CHECK(pb.bodyDiode->resistance == n.bodyDiode->resistance);
    CHECK(pb.coss->belowZeroVoltage == n.coss->belowZeroVoltage);
    // P-channel, point list with a -46 A case point at 25 C: accepted, I_S = 46 A.
    json pList = pchannel();
    ds_of(pList, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] =
        json::parse(R"([{"value":-46,"temperature":25},{"value":-30,"temperature":100}])");
    const SAS::SasLowering pl = SAS::sas_lower(pList, real, kCard);
    CHECK(pl.bodyDiode->ratedCurrent == 46.0);
    CHECK(pl.bodyDiode->forwardVoltage == n.bodyDiode->forwardVoltage);
    CHECK(pl.coss->belowZeroVoltage == n.coss->belowZeroVoltage);
    // P-channel with a positive I_S: refused, bare and as a point.
    json pPos = pchannel();
    CHECK(refusal([&] { SAS::sas_to_cias(pPos, real, kCard); }) == R::MissingField);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(pPos, real, kCard); }) == isField);
    ds_of(pPos, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = json::parse(R"([{"value":46,"temperature":25}])");
    CHECK(refusal([&] { SAS::sas_to_cias(pPos, real, kCard); }) == R::InvalidValue);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(pPos, real, kCard); }) == isField);
    // N-channel with a negative I_S: refused, bare and as a point.
    json nNeg = ipp045_with_body_diode();
    ds_of(nNeg, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = -46.0;
    CHECK(refusal([&] { SAS::sas_to_cias(nNeg, real, kCard); }) == R::MissingField);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(nNeg, real, kCard); }) == isField);
    ds_of(nNeg, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = json::parse(R"([{"value":-46,"temperature":25}])");
    CHECK(refusal([&] { SAS::sas_to_cias(nNeg, real, kCard); }) == R::InvalidValue);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(nNeg, real, kCard); }) == isField);
    // Zero: refused on either channel, bare and as a point.
    for (const char* ch : {"nChannel", "pChannel"}) {
        INFO(ch);
        json z = ipp045_with_body_diode();
        ds_of(z, "mosfet")["part"]["subType"] = ch;
        ds_of(z, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = 0.0;
        CHECK(refusal([&] { SAS::sas_to_cias(z, real, kCard); }) == R::MissingField);
        CHECK(refusal_fields([&] { SAS::sas_to_cias(z, real, kCard); }) == isField);
        ds_of(z, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = json::parse(R"([{"value":0,"temperature":25}])");
        CHECK(refusal([&] { SAS::sas_to_cias(z, real, kCard); }) == R::InvalidValue);
        CHECK(refusal_fields([&] { SAS::sas_to_cias(z, real, kCard); }) == isField);
    }
}

// ── SAS currentRatingPoint with limitedBy and without temperature (SAS 126f669; reader rule Alf 2026-12-31) ─────────
// The continuous rating at T_C = 25 C of a continuousCurrentRating list is THE LOWEST APPLICABLE FIGURE (Alf
// 2026-12-31, "The lowest applicable figure (Recommended)"): the smallest magnitude among the list's case points at
// 25 C (unlabelled, silicon, package) and its package-limited point printed without a temperature. A point without
// temperature is never a 25 C point by itself; an unlabelled or silicon-limited one takes no part in the rating.
// The lists below are the printed figures the SAS schema tests and examples 34 / 35 carry (tests/test_schemas.py,
// GOOD_LIMITED / GOOD_NO_TEMPERATURE), read through SAS::continuous_current_rating_case_25c, the reader the MOSFET
// lowering takes its body-diode I_S from. Assertions are on the value and on the reason enum, never on message text.
namespace ratingpoints {
using Field = SAS::ContinuousCurrentRatingField;
const std::vector<std::string> kDrainField{"manufacturerInfo.datasheetInfo.electrical.continuousDrainCurrent"};
const std::vector<std::string> kSourceField{"manufacturerInfo.datasheetInfo.electrical.bodyDiodeContinuousCurrent"};
const std::vector<std::string> kCollectorField{"manufacturerInfo.datasheetInfo.electrical.continuousCollectorCurrent"};

// A datasheetInfo that states one rating (TEST INPUT: only the field under test and, for a MOSFET, its channel).
json ds_with(const char* key, const std::string& rating, const char* subType) {
    json ds;
    if (subType) ds["part"]["subType"] = subType;
    ds["electrical"][key] = json::parse(rating);
    return ds;
}
json drain(const std::string& rating, const char* subType = "nChannel") {
    return ds_with("continuousDrainCurrent", rating, subType);
}
json source(const std::string& rating, const char* subType = "nChannel") {
    return ds_with("bodyDiodeContinuousCurrent", rating, subType);
}
json collector(const std::string& rating) { return ds_with("continuousCollectorCurrent", rating, nullptr); }

// The rating read, or an empty optional when the reader refuses (that fails the CHECK it feeds; the case goes on).
std::optional<double> rated(const json& ds, Field field) {
    try {
        return SAS::continuous_current_rating_case_25c(ds, field);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}
std::optional<SAS::SasErrorReason> refused(const json& ds, Field field) {
    return refusal([&] { SAS::continuous_current_rating_case_25c(ds, field); });
}
std::optional<std::vector<std::string>> refused_fields(const json& ds, Field field) {
    return wp0a2::refusal_fields([&] { SAS::continuous_current_rating_case_25c(ds, field); });
}
} // namespace ratingpoints

TEST_CASE("SAS continuous rating at Tc = 25 C: the lowest applicable figure (MOSFET drain current)",
          "[sas][rating-points][drain-current]") {
    using namespace ratingpoints;
    const Field iD = Field::MOSFET_CONTINUOUS_DRAIN_CURRENT;
    // A plain number is the rating at Tc = 25 C; one case point at 25 C is that point (a 100 C point takes no part).
    CHECK(rated(drain("46"), iD) == 46.0);
    CHECK(rated(drain(R"([{"value":220,"temperature":25},{"value":157,"temperature":100}])"), iD) == 220.0);
    // onsemi FDB8870: "160 A (T_C = 25 C, V_GS = 10 V) (Note 1)", "Notes: 1: Package current limitation is 80A".
    CHECK(rated(drain(R"([{"value":160,"temperature":25},{"value":80,"limitedBy":"package"}])"), iD) == 80.0);
    // onsemi FDB016N04AL7 (examples/34): 306 A / 216 A Silicon Limited at 25 / 100 C, 160 A Package Limited at 25 C.
    CHECK(rated(drain(R"([{"value":306,"temperature":25,"limitedBy":"silicon"},
                          {"value":216,"temperature":100,"limitedBy":"silicon"},
                          {"value":160,"temperature":25,"limitedBy":"package"}])"), iD) == 160.0);
    // AOS AOT1404L (examples/35): 220 A at 25 C, 157 A at 100 C, note G "limited by package is 120A".
    CHECK(rated(drain(R"([{"value":220,"temperature":25},{"value":157,"temperature":100},
                          {"value":120,"limitedBy":"package"}])"), iD) == 120.0);
    // onsemi FDD8770: 35 A Package Limited, 210 A Die Limited, both at 25 C. The order of the points carries nothing.
    CHECK(rated(drain(R"([{"value":35,"temperature":25,"limitedBy":"package"},
                          {"value":210,"temperature":25,"limitedBy":"silicon"}])"), iD) == 35.0);
    CHECK(rated(drain(R"([{"value":210,"temperature":25,"limitedBy":"silicon"},
                          {"value":35,"temperature":25,"limitedBy":"package"}])"), iD) == 35.0);
    // onsemi FDB088N08: the package figure (120 A) is ABOVE the silicon one (85 A): the lowest figure is the silicon one.
    CHECK(rated(drain(R"([{"value":85,"temperature":25,"limitedBy":"silicon"},
                          {"value":60,"temperature":100,"limitedBy":"silicon"},
                          {"value":120,"temperature":25,"limitedBy":"package"}])"), iD) == 85.0);
    // Shapes of the schema (GOOD_NO_TEMPERATURE; no sheet is named for them). A package figure at 25 C and another
    // without temperature are two figures: the lowest. A package limit above the 25 C figure does not raise it.
    CHECK(rated(drain(R"([{"value":160,"temperature":25,"limitedBy":"package"},{"value":80,"limitedBy":"package"}])"),
                iD) == 80.0);
    CHECK(rated(drain(R"([{"value":160,"temperature":25},{"value":200,"limitedBy":"package"}])"), iD) == 160.0);
    // An unlabelled or a silicon-limited point without temperature takes no part in the 25 C rating, and does not make
    // the reader fail: the rating is the 25 C point, even where the temperature-less figure is the lower one.
    CHECK(rated(drain(R"([{"value":160,"temperature":25},{"value":150}])"), iD) == 160.0);
    CHECK(rated(drain(R"([{"value":306,"temperature":25,"limitedBy":"silicon"},{"value":300,"limitedBy":"silicon"}])"),
                iD) == 306.0);
    // One point of each kind without temperature beside a 25 C point: only the package one takes part.
    CHECK(rated(drain(R"([{"value":20,"temperature":25},{"value":9},{"value":12,"limitedBy":"silicon"},
                          {"value":15,"limitedBy":"package"}])"), iD) == 15.0);
    // A heatsink or junction point at 25 C is not a case point (TI LMG3410R070 rates at T_J): it takes no part.
    CHECK(rated(drain(R"([{"value":160,"temperature":25},{"value":40,"temperature":25,"reference":"junction"},
                          {"value":50,"temperature":25,"reference":"heatsink"},
                          {"value":80,"limitedBy":"package"}])"), iD) == 80.0);
    // P-channel: the printed sign is kept on every point, the magnitude is compared and returned. Vishay SiB5215DK
    // prints -9 A package limited at T_C = 25 C and 70 C; the second list is the schema's P-channel shape.
    CHECK(rated(drain(R"([{"value":-9,"temperature":25,"limitedBy":"package"},
                          {"value":-9,"temperature":70,"limitedBy":"package"}])", "pChannel"), iD) == 9.0);
    CHECK(rated(drain(R"([{"value":-14,"temperature":25},{"value":-13.5,"limitedBy":"package"}])", "pChannel"), iD)
          == 13.5);
}

TEST_CASE("SAS continuous rating at Tc = 25 C: a point without temperature is never a 25 C point by itself",
          "[sas][rating-points][drain-current]") {
    using namespace ratingpoints;
    using R = SAS::SasErrorReason;
    const Field iD = Field::MOSFET_CONTINUOUS_DRAIN_CURRENT;
    // Schema-valid lists that state no case rating at 25 C: refused InvalidValue, never read as 25 C, never substituted.
    for (const char* none : {R"([{"value":80,"limitedBy":"package"}])", R"([{"value":80,"limitedBy":"silicon"}])",
                             R"([{"value":9}])",
                             R"([{"value":9},{"value":12,"limitedBy":"silicon"},{"value":8,"limitedBy":"package"}])",
                             R"([{"value":157,"temperature":100},{"value":120,"limitedBy":"package"}])",
                             R"([{"value":1000,"temperature":45,"reference":"heatsink"},{"value":800,"limitedBy":"package"}])",
                             R"([{"value":40,"temperature":25,"reference":"junction"},{"value":30,"limitedBy":"package"}])",
                             R"([])"}) {
        INFO(none);
        CHECK(refused(drain(none), iD) == R::InvalidValue);
        CHECK(refused_fields(drain(none), iD) == kDrainField);
    }
    // The field absent: MissingField, naming it.
    json absent = drain("46");
    absent["electrical"].erase("continuousDrainCurrent");
    CHECK(refused(absent, iD) == R::MissingField);
    CHECK(refused_fields(absent, iD) == kDrainField);
}

TEST_CASE("SAS continuous rating at Tc = 25 C: malformed points and two points of one kind are refused",
          "[sas][rating-points][drain-current]") {
    using namespace ratingpoints;
    using R = SAS::SasErrorReason;
    const Field iD = Field::MOSFET_CONTINUOUS_DRAIN_CURRENT;
    const char* bad[] = {
        // an unknown limitedBy value (a bond-wire limit is written 'package'), and one that is not a string
        R"([{"value":160,"temperature":25},{"value":80,"limitedBy":"bondwire"}])",
        R"([{"value":160,"temperature":25,"limitedBy":"Package"}])",
        R"([{"value":160,"temperature":25,"limitedBy":null}])",
        R"([{"value":160,"temperature":25},{"value":80,"limitedBy":1}])",
        // a reference without temperature: a point without temperature states no thermal condition
        R"([{"value":160,"temperature":25},{"value":80,"reference":"case","limitedBy":"package"}])",
        R"([{"value":160,"temperature":25},{"value":80,"reference":"heatsink"}])",
        // an unknown reference
        R"([{"value":160,"temperature":25,"reference":"ambient"}])",
        // a temperature that is present but not a number (absent is the only way to print none), a point without a
        // numeric value, a point that is not an object
        R"([{"value":160,"temperature":25},{"value":80,"temperature":null,"limitedBy":"package"}])",
        R"([{"value":160,"temperature":"25"}])",
        R"([{"temperature":25}])",
        R"([{"value":"160","temperature":25}])",
        R"([{"value":160,"temperature":25},{"limitedBy":"package"}])",
        R"([160])",
        // two points of the SAME kind at Tc = 25 C (the reference written or not), different or equal in value
        R"([{"value":160,"temperature":25},{"value":150,"temperature":25}])",
        R"([{"value":160,"temperature":25},{"value":150,"temperature":25,"reference":"case"}])",
        R"([{"value":160,"temperature":25},{"value":160,"temperature":25,"reference":"case"}])",
        R"([{"value":306,"temperature":25,"limitedBy":"silicon"},{"value":300,"temperature":25,"limitedBy":"silicon"}])",
        R"([{"value":160,"temperature":25,"limitedBy":"package"},{"value":150,"temperature":25,"limitedBy":"package"}])",
        // two points of the same kind without temperature
        R"([{"value":160,"temperature":25},{"value":80,"limitedBy":"package"},{"value":70,"limitedBy":"package"}])",
        R"([{"value":160,"temperature":25},{"value":150,"limitedBy":"silicon"},{"value":140,"limitedBy":"silicon"}])",
        R"([{"value":160,"temperature":25},{"value":150},{"value":140}])",
        // a figure that takes part in the rating with a zero value, or with the sign an nChannel part does not print
        R"([{"value":160,"temperature":25},{"value":0,"limitedBy":"package"}])",
        R"([{"value":160,"temperature":25},{"value":-80,"limitedBy":"package"}])",
        R"([{"value":-160,"temperature":25,"limitedBy":"silicon"},{"value":80,"temperature":25,"limitedBy":"package"}])"};
    for (const char* b : bad) {
        INFO(b);
        CHECK(refused(drain(b), iD) == R::InvalidValue);
        CHECK(refused_fields(drain(b), iD) == kDrainField);
    }
    // pChannel: a positive package limit beside a negative 25 C figure contradicts the channel.
    CHECK(refused(drain(R"([{"value":-14,"temperature":25},{"value":13.5,"limitedBy":"package"}])", "pChannel"), iD)
          == R::InvalidValue);
}

// The body-diode current (I_S) is the field the lowering reads. Through the reader: Infineon FF1300UXTR23T2M1P
// (examples/27) rates I_S at heatsink temperature only, so it has no case rating at 25 C. Through the lowering, on
// IPP65R045C7 (I_S = 46 A at T_C = 25 C, body-diode curve drawn to 99.99 A). TEST INPUT: the package limits beside
// the 46 A (40 A, 30 A, 60 A) are not figures of that datasheet; they put each point shape through sas_lower.
TEST_CASE("SAS DATASHEET MOSFET body-diode I_S from points with limitedBy and without temperature",
          "[sas][wp0a2][mosfet][is-points][rating-points]") {
    using namespace wp0a2;
    using namespace ratingpoints;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const Field iS = Field::MOSFET_BODY_DIODE_CONTINUOUS_CURRENT;
    CHECK(rated(source("46"), iS) == 46.0);
    CHECK(rated(source(R"([{"value":46,"temperature":25},{"value":40,"limitedBy":"package"}])"), iS) == 40.0);
    CHECK(refused(source(R"([{"value":870,"temperature":45,"reference":"heatsink"}])"), iS) == R::InvalidValue);
    CHECK(refused_fields(source(R"([{"value":46}])"), iS) == kSourceField);

    auto with_is = [](const char* rating) {
        json d = ipp045_with_body_diode();
        ds_of(d, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = json::parse(rating);
        return d;
    };
    const SAS::SasLowering bare46 = SAS::sas_lower(ipp045_with_body_diode(), real, kCard);
    json d40 = ipp045_with_body_diode();
    ds_of(d40, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = 40.0;
    const SAS::SasLowering bare40 = SAS::sas_lower(d40, real, kCard);
    CHECK(bare40.bodyDiode->ratedCurrent == 40.0);
    CHECK(bare40.coss->belowZeroVoltage != bare46.coss->belowZeroVoltage);   // the two ratings give different models

    // A package limit below the 25 C figure, without temperature or at 25 C: I_S is the package figure, and the
    // lowering is the one of the plain 40 A.
    for (const char* lower : {R"([{"value":46,"temperature":25},{"value":40,"limitedBy":"package"}])",
                              R"([{"value":46,"temperature":25,"limitedBy":"silicon"},
                                  {"value":40,"temperature":25,"limitedBy":"package"}])",
                              R"([{"value":46,"temperature":25},{"value":30,"temperature":100},
                                  {"value":40,"temperature":25,"limitedBy":"package"}])"}) {
        INFO(lower);
        const SAS::SasLowering l = SAS::sas_lower(with_is(lower), real, kCard);
        CHECK(l.bodyDiode->ratedCurrent == 40.0);
        CHECK(l.bodyDiode->ratedCurrentSource == SAS::FitCurrentSource::BODY_DIODE_CONTINUOUS_CURRENT);
        CHECK(l.bodyDiode->forwardVoltage == bare40.bodyDiode->forwardVoltage);
        CHECK(l.bodyDiode->resistance == bare40.bodyDiode->resistance);
        CHECK(l.coss->belowZeroVoltage == bare40.coss->belowZeroVoltage);
        CHECK(l.coss->ratedBodyDiodeCurrent == 40.0);
    }
    // An unlabelled or silicon-limited point without temperature, or a package limit above the 25 C figure: I_S stays
    // the 46 A of the 25 C point, the lowering is the plain-number one, and nothing is refused.
    for (const char* same : {R"([{"value":46,"temperature":25},{"value":30}])",
                             R"([{"value":46,"temperature":25},{"value":30,"limitedBy":"silicon"}])",
                             R"([{"value":46,"temperature":25},{"value":60,"limitedBy":"package"}])"}) {
        INFO(same);
        const SAS::SasLowering l = SAS::sas_lower(with_is(same), real, kCard);
        CHECK(l.bodyDiode->ratedCurrent == 46.0);
        CHECK(l.bodyDiode->forwardVoltage == bare46.bodyDiode->forwardVoltage);
        CHECK(l.bodyDiode->resistance == bare46.bodyDiode->resistance);
        CHECK(l.coss->belowZeroVoltage == bare46.coss->belowZeroVoltage);
    }
    // P-channel (TEST INPUT: the same record with its subType switched): printed signs kept, magnitude used.
    json p = with_is(R"([{"value":-46,"temperature":25},{"value":-40,"limitedBy":"package"}])");
    ds_of(p, "mosfet")["part"]["subType"] = "pChannel";
    CHECK(SAS::sas_lower(p, real, kCard).bodyDiode->ratedCurrent == 40.0);

    // Refused by the lowering with the reason enum, naming the field: no case point at 25 C (a point without
    // temperature is not one), a reference without temperature, two points of one kind at 25 C, a package limit of
    // the wrong sign.
    for (const char* bad : {R"([{"value":46}])", R"([{"value":40,"limitedBy":"package"}])",
                            R"([{"value":46,"limitedBy":"silicon"},{"value":40,"limitedBy":"package"}])",
                            R"([{"value":46,"temperature":25},{"value":40,"reference":"case","limitedBy":"package"}])",
                            R"([{"value":46,"temperature":25},{"value":44,"temperature":25}])",
                            R"([{"value":46,"temperature":25,"limitedBy":"package"},
                                {"value":40,"temperature":25,"limitedBy":"package"}])",
                            R"([{"value":46,"temperature":25},{"value":-40,"limitedBy":"package"}])"}) {
        INFO(bad);
        const json d = with_is(bad);
        CHECK(refusal([&] { SAS::sas_to_cias(d, real, kCard); }) == R::InvalidValue);
        CHECK(refusal_fields([&] { SAS::sas_to_cias(d, real, kCard); }) == kSourceField);
    }
    // An unknown limitedBy is schema-invalid: the record is refused (by the typed SAS parse, as an unknown reference
    // is), never lowered.
    CHECK_THROWS(SAS::sas_to_cias(with_is(R"([{"value":46,"temperature":25},{"value":40,"limitedBy":"bondwire"}])"),
                                  real, kCard));
}

// The lowering does not read continuousDrainCurrent: the switch atom is the record itself, so a point list reaches
// the leaf exactly as the record states it. A point without temperature stays without the key: a "temperature": null
// (what a typed round trip of an absent optional would write) is refused by the schema. TEST INPUT: IPP65R045C7 with
// its 46 A written as a point list beside a package limit that is not a figure of its datasheet.
TEST_CASE("SAS DATASHEET MOSFET leaf carries rating points as the record states them (no null temperature)",
          "[sas][wp0a2][mosfet][rating-points]") {
    using namespace wp0a2;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const json iD = json::parse(R"([{"value":46,"temperature":25,"limitedBy":"silicon"},{"value":40,"limitedBy":"package"}])");
    const json iS = json::parse(R"([{"value":46,"temperature":25},{"value":40,"limitedBy":"package"}])");
    json d = ipp045_with_body_diode();
    ds_of(d, "mosfet")["electrical"]["continuousDrainCurrent"] = iD;
    ds_of(d, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = iS;
    const json leaf = SAS::sas_to_cias(d, real, kCard);
    size_t atoms = 0;
    for (const auto& c : leaf.at("components")) {
        const json& data = c.at("data");
        if (!data.contains("semiconductor") || !data.at("semiconductor").contains("mosfet")) continue;
        ++atoms;
        const json& el = data.at("semiconductor").at("mosfet").at("manufacturerInfo").at("datasheetInfo").at("electrical");
        CHECK(el.at("continuousDrainCurrent") == iD);
        CHECK(el.at("bodyDiodeContinuousCurrent") == iS);
        CHECK(!el.at("continuousDrainCurrent").at(1).contains("temperature"));
        CHECK(!el.at("bodyDiodeContinuousCurrent").at(1).contains("temperature"));
    }
    CHECK(atoms == 1);
    // No atom of the leaf carries a null anywhere in a rating point.
    CHECK(leaf.dump().find("\"temperature\":null") == std::string::npos);
    // The leaf's real consumer still takes it.
    CHECK_NOTHROW(emitted(leaf));
}

// IGBT collector current: the converter does not lower an IGBT (UnsupportedConfiguration), so I_C is read through
// the reader only. Infineon AIGB50N65H5: "DC collector current, limited by Tvjmax: T_c = 25 C value limited by
// bondwire 80.0 A; T_c = 100 C 56.0 A" (a bond-wire limit is written 'package').
TEST_CASE("SAS continuous rating at Tc = 25 C: IGBT collector current", "[sas][rating-points][collector-current]") {
    using namespace ratingpoints;
    using R = SAS::SasErrorReason;
    const Field iC = Field::IGBT_CONTINUOUS_COLLECTOR_CURRENT;
    CHECK(rated(collector(R"([{"value":80,"temperature":25,"limitedBy":"package"},
                              {"value":56,"temperature":100,"limitedBy":"silicon"}])"), iC) == 80.0);
    CHECK(rated(collector("115"), iC) == 115.0);
    // Shapes of the schema: a silicon and a package figure at 25 C; a package limit without temperature.
    CHECK(rated(collector(R"([{"value":210,"temperature":25,"limitedBy":"silicon"},
                              {"value":35,"temperature":25,"limitedBy":"package"}])"), iC) == 35.0);
    CHECK(rated(collector(R"([{"value":160,"temperature":25},{"value":80,"limitedBy":"package"}])"), iC) == 80.0);
    CHECK(rated(collector(R"([{"value":160,"temperature":25},{"value":150}])"), iC) == 160.0);
    // A point without temperature alone ([{"value": 115}], schema-valid since SAS 126f669) is no 25 C rating.
    for (const char* bad : {R"([{"value":115}])", R"([{"value":80,"limitedBy":"package"}])",
                            R"([{"value":56,"temperature":100,"limitedBy":"silicon"}])",
                            R"([{"value":80,"temperature":25},{"value":70,"limitedBy":"tvjmax"}])",
                            R"([{"value":80,"temperature":25},{"value":70,"reference":"case"}])",
                            R"([{"value":80,"temperature":25},{"value":70,"temperature":25}])",
                            // an IGBT prints a positive collector current
                            R"([{"value":-80,"temperature":25}])",
                            R"([{"value":80,"temperature":25},{"value":-70,"limitedBy":"package"}])"}) {
        INFO(bad);
        CHECK(refused(collector(bad), iC) == R::InvalidValue);
        CHECK(refused_fields(collector(bad), iC) == kCollectorField);
    }
    CHECK(refused(collector("-115"), iC) == R::MissingField);   // a bare number that is no positive current
    // The lowering itself still refuses an IGBT document.
    const json igbt = json::parse(R"({"semiconductor": {"igbt": {}}})");
    CHECK(refusal([&] { SAS::sas_to_cias(igbt, Fidelity(Fidelity::Origin::DATASHEET), kCard); })
          == R::UnsupportedConfiguration);
}
