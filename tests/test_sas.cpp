// Minimal dependency-free unit tests for sas_to_cias.
#include "SasConverter.hpp"
#include "Fidelity.hpp"
#include "CiasConverter.hpp"          // sibling CIAS: the leaves' real consumer (test-only dependency)
#include "CiasCircuitConverter.hpp"
#include <nlohmann/json.hpp>
#include <cmath>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <vector>

using nlohmann::json;
using PEAS::Fidelity;

#include <catch2/catch_test_macros.hpp>
#define CHECK_MSG(cond, ...) do { INFO(__VA_ARGS__); CHECK(cond); } while (0)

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

static double mosfet_ron(const json& leaf) {
    return leaf.at("components").at(0).at("data").at("semiconductor").at("mosfet")
               .at("manufacturerInfo").at("datasheetInfo").at("electrical").at("onResistance").get<double>();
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
    return leaf.at("components").at(0).at("data").at("semiconductor").at("diode")
               .at("manufacturerInfo").at("datasheetInfo").at("electrical").at("forwardVoltage").get<double>();
}

TEST_CASE("SAS sas_to_cias", "[sas]") {
    // --- mosfet, real (DATASHEET): Ron + Vth from electrical ---
    json mosfetDoc = json::parse(R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Infineon", "datasheetInfo": {
            "part": { "partNumber": "IPW60R070", "technology": "Si" },
            "electrical": { "drainSourceVoltage": 650, "onResistance": 0.07,
                "continuousDrainCurrent": 30, "gateThresholdVoltage": { "nominal": 3.0 },
                "totalGateCharge": 1.5e-7 },
            "modelParams": { "vto": 3.5 } } } } }
    })");
    // ABT #3021 (Alf 2026-12-07, "assertions follow the new rule"; fixture unchanged): a DATASHEET MOSFET needs
    // its curves.cossVsVds (proposal §6.6, D9). This document states none, so it is refused, with and without
    // stored model params. Was: lowered, Ron 0.07 / Vth 3.0 (3 ports), Vth 3.5 from modelParams.vto.
    CHECK(refusal([&] { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::DATASHEET)); })
          == SAS::SasErrorReason::CossCurveMissing);
    CHECK(refusal([&] { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::DATASHEET, true)); })
          == SAS::SasErrorReason::CossCurveMissing);

    // ideal mosfet -> the ideal switch (the atom is the requirements seed; CIAS realizes it as MKF SW1)
    json mleafIdeal = SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::REQUIREMENTS));
    CHECK_MSG(emits(mleafIdeal, "SW(Vt=2.5 Vh=0.5 Ron=0.01 Roff=1e6)"),
              "mosfet ideal: Ron = 10m, Vt = 2.5 (= MKF SW1)");

    // --- diode, real ---
    json diodeDoc = json::parse(R"({
        "semiconductor": { "diode": { "manufacturerInfo": { "name": "Wolfspeed", "datasheetInfo": {
            "part": { "partNumber": "C3D10065A", "technology": "SiC" },
            "electrical": { "reverseVoltage": 650, "forwardVoltage": 1.5, "forwardCurrent": 10 } } } } }
    })");
    // ABT #3021 (D11): a DATASHEET diode needs its V_F(I_F) curve; one Vf point cannot give Rd. Was: lowered,
    // 2 ports, Vf 1.5 from electrical.
    CHECK(refusal([&] { SAS::sas_to_cias(diodeDoc, Fidelity(Fidelity::Origin::DATASHEET)); })
          == SAS::SasErrorReason::DiodeCurveMissing);

    json dleafIdeal = SAS::sas_to_cias(diodeDoc, Fidelity(Fidelity::Origin::REQUIREMENTS));
    CHECK_MSG(emits(dleafIdeal, "D(IS=1e-14 N=1 RS=1e-6)"), "diode ideal: IS=1e-14 (= MKF DIDEAL)");

    // --- MKF_MODEL throws ---
    bool threw = false;
    try { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::MKF_MODEL)); }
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
    json ideal = SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS));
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
    const json noCj = SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS));
    CHECK(noCj.at("components").at(0).at("data").at("inputs") == seed.at("inputs"));
    CHECK(emits(noCj, "D(IS=1e-14 N=1 RS=1e-6)"));

    // A real part: its datasheet alone, the requirement is not carried.
    json real = json::parse(R"({
        "semiconductor": { "diode": { "manufacturerInfo": { "name": "Wolfspeed", "datasheetInfo": {
            "part": { "partNumber": "C3D10065A", "technology": "SiC" },
            "electrical": { "reverseVoltage": 650, "forwardVoltage": 1.5, "forwardCurrent": 10 } } } } },
        "inputs": { "designRequirements": { "deviceType": "diode",
            "junctionCapacitance": 1e-10, "junctionCapacitanceVr": 10 } }
    })");
    // ABT #3021 (D11): this real part states one Vf point and no V_F(I_F) curve, so it is refused at DATASHEET.
    // Was: lowered, atom without inputs. The "real atom does not carry the requirement" premise is checked on
    // MUR460 (a real part with a curve) in "SAS DATASHEET diode MUR460 ...".
    CHECK(refusal([&] { SAS::sas_to_cias(real, Fidelity(Fidelity::Origin::DATASHEET)); })
          == SAS::SasErrorReason::DiodeCurveMissing);
}

TEST_CASE("SAS real MOSFET -> multi-atom (switch + Coss + body diode)", "[sas][real][mosfet]") {
    json doc = json::parse(R"({
        "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "Infineon", "datasheetInfo": {
            "part": { "partNumber": "IPP60R099", "technology": "Si" },
            "electrical": { "drainSourceVoltage": 600, "onResistance": 0.099,
                "continuousDrainCurrent": 30, "gateThresholdVoltage": { "nominal": 3.5 },
                "totalGateCharge": 1.5e-7,
                "outputCapacitance": 1.9e-10, "bodyDiodeForwardVoltage": 0.9 } } } } }
    })");
    // ABT #3021 (§6.6, D9): the single-point outputCapacitance is not a Coss model; without curves.cossVsVds the
    // part is refused at DATASHEET. Was: lowered to Q + Coss (linear 190 pF) + Dbody (0.9 V). The multi-atom
    // premise is checked on IPP65R045C7 in "SAS DATASHEET MOSFET IPP65R045C7 ...".
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET)); })
          == SAS::SasErrorReason::CossCurveMissing);
    CHECK_MSG(SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS)).at("components").size() == 1,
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
    try { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET)); }
    catch (const std::exception& e) { threw = true; what = e.what(); }
    CHECK_MSG(threw, "real MOSFET without electrical throws");
    CHECK_MSG(what.find("no package-level electrical") != std::string::npos, "the message names the gap: " << what);
    // ideal fidelity never reads the datasheet, so it still converts
    json ideal = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS));
    CHECK_MSG(emits(ideal, "Ron=0.01"), "ideal fidelity unaffected");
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
        try { SAS::sas_to_cias(doc, Fidelity(origin)); }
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
static const char* kVS30CPQ060 = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Vishay", "reference": "VS-30CPQ060", "status": "production", "datasheetUrl": "https://www.vishay.com/docs/96454/vs-30cpq050-n3.pdf", "datasheetInfo": {"part": {"partNumber": "VS-30CPQ060", "series": "30CPQ", "technology": "Si", "subType": "schottky", "case": "TO-247AC", "dieConfiguration": "dual", "internalConnection": "commonCathode"}, "electrical": {"reverseVoltage": 60, "forwardCurrent": 15.0, "surgeCurrent": 325, "forwardVoltage": 0.56, "forwardVoltageAt": 15, "reverseLeakageCurrent": 0.0005, "junctionCapacitance": 1.8e-09, "junctionCapacitanceVr": 5, "powerDissipation": 100}, "modelParams": {"is": 1.5e-05, "n": 1.05, "rs": 0.01, "cj0": 1.8e-09, "vj": 0.5, "m": 0.5, "bv": 60}, "thermal": {"thermalResistanceJunctionCase": 1.5, "thermalResistanceJunctionAmbient": 40, "junctionTemperatureMax": 150, "junctionTemperatureMin": -65}, "mechanical": {"assemblyType": "tht", "case": "TO-247AC", "length": {"nominal": 0.021}, "width": {"nominal": 0.016}, "height": {"nominal": 0.005}, "landPattern": {"pattern": "singleRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.00545, "y": 0.0, "shape": "rectangle", "width": 0.0025, "height": 0.0045, "drill": 0.0015, "plated": true}, {"id": "2", "x": 0.00545, "y": 0.0, "shape": "oval", "width": 0.0025, "height": 0.0045, "drill": 0.0015, "plated": true}]}, "pinout": [{"pin": "1", "name": "K", "function": "cathode"}, {"pin": "2", "name": "A", "function": "anode"}]}, "provenance": [{"source": "manufacturerParametric", "verification": "partNamed", "verificationDate": "2026-08-01", "sourceName": "Vishay parametric search", "sourceUrl": "https://www.vishay.com/docs/96454/vs-30cpq050-n3.pdf", "retrievedDate": "2026-08-01"}, {"source": "derived", "sourceName": "JEDEC TO-247-2 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the TO-247-2 package"}, {"source": "manual", "sourceName": "JEDEC TO-247-2 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.pinout"], "derivation": "pinout for the TO-247-2 package"}, {"source": "manufacturerDatasheet", "sourceName": "Vishay datasheet", "sourceUrl": "https://www.vishay.com/docs/96454/vs-30cpq050-n3.pdf", "retrievedDate": "2026-10-10", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-10"}]}}, "distributorsInfo": [{"name": "Digi-Key", "reference": "30CPQ060-ND", "cost": {"value": 2.5, "currency": "USD"}, "stock": 8000}, {"name": "Vishay", "packaging": "Tube", "moq": 1, "vpe": 30, "cost": {"value": 2.5, "currency": "USD"}}]}}})JSON";
static const char* kBAT54S = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Nexperia", "reference": "BAT54S", "status": "production", "datasheetInfo": {"part": {"partNumber": "BAT54S", "series": "BAT54", "technology": "Si", "subType": "schottky", "case": "SOT-23", "dieConfiguration": "dual", "internalConnection": "series"}, "electrical": {"reverseVoltage": 30.0, "forwardCurrent": 0.2, "surgeCurrent": 0.6, "forwardVoltage": 0.8, "forwardVoltageAt": 0.1, "reverseLeakageCurrent": 2e-06, "junctionCapacitance": 1e-11, "junctionCapacitanceVr": 1.0, "reverseRecoveryTime": 5e-09}, "thermal": {"junctionTemperatureMax": 150.0, "thermalResistanceJunctionAmbient": 500.0}, "mechanical": {"assemblyType": "smt", "case": "SOT-23", "landPattern": {"pattern": "dualRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.000625, "y": -0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "2", "x": -0.000625, "y": 0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "3", "x": 0.00125, "y": 0.0, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}]}}, "provenance": [{"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54S.pdf", "retrievedDate": "2026-09-24", "verification": "valuesReadFromSource", "verificationDate": "2026-09-24", "fields": ["electrical.reverseVoltage", "electrical.forwardCurrent", "electrical.surgeCurrent", "electrical.powerDissipation", "electrical.forwardVoltage", "electrical.forwardVoltageAt", "electrical.reverseLeakageCurrent", "electrical.junctionCapacitance", "electrical.junctionCapacitanceVr", "electrical.reverseRecoveryTime", "thermal.junctionTemperatureMax", "thermal.thermalResistanceJunctionAmbient", "part.case", "mechanical.case"]}, {"source": "derived", "sourceName": "JEDEC SOT-23 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the SOT-23 package"}, {"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54S.pdf", "retrievedDate": "2026-10-10", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent", "electrical.surgeCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-10"}]}, "datasheetUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54S.pdf"}}}})JSON";
static const char* kBAT54A = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Nexperia", "reference": "BAT54A", "status": "production", "datasheetInfo": {"part": {"partNumber": "BAT54A", "series": "BAT54", "technology": "Si", "subType": "schottky", "case": "SOT-23", "dieConfiguration": "dual", "internalConnection": "commonAnode"}, "electrical": {"reverseVoltage": 30.0, "forwardCurrent": 0.2, "surgeCurrent": 0.6, "forwardVoltage": 0.8, "forwardVoltageAt": 0.1, "reverseLeakageCurrent": 2e-06, "junctionCapacitance": 1e-11, "junctionCapacitanceVr": 1.0, "reverseRecoveryTime": 5e-09}, "thermal": {"junctionTemperatureMax": 150.0, "thermalResistanceJunctionAmbient": 500.0}, "mechanical": {"assemblyType": "smt", "case": "SOT-23", "landPattern": {"pattern": "dualRow", "originDatum": "padCentroid", "pads": [{"id": "1", "x": -0.000625, "y": -0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "2", "x": -0.000625, "y": 0.00095, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}, {"id": "3", "x": 0.00125, "y": 0.0, "shape": "roundedRectangle", "width": 0.001475, "height": 0.0006}]}}, "provenance": [{"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54A.pdf", "retrievedDate": "2026-09-24", "verification": "valuesReadFromSource", "verificationDate": "2026-09-24", "fields": ["electrical.reverseVoltage", "electrical.forwardCurrent", "electrical.surgeCurrent", "electrical.powerDissipation", "electrical.forwardVoltage", "electrical.forwardVoltageAt", "electrical.reverseLeakageCurrent", "electrical.junctionCapacitance", "electrical.junctionCapacitanceVr", "electrical.reverseRecoveryTime", "thermal.junctionTemperatureMax", "thermal.thermalResistanceJunctionAmbient", "part.case", "mechanical.case"]}, {"source": "derived", "sourceName": "JEDEC SOT-23 package outline", "retrievedDate": "2026-08-02", "fields": ["mechanical.landPattern"], "derivation": "land pattern for the SOT-23 package"}, {"source": "manufacturerDatasheet", "sourceName": "Nexperia datasheet", "sourceUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54A.pdf", "retrievedDate": "2026-10-10", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent", "electrical.surgeCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-10"}]}, "datasheetUrl": "https://assets.nexperia.com/documents/data-sheet/BAT54A.pdf"}}}})JSON";
static const char* kUFB130FA20 = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Vishay", "reference": "VS-UFB130FA20", "status": "production", "family": "VS-UFB130FA20", "datasheetUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "datasheetInfo": {"part": {"partNumber": "VS-UFB130FA20", "series": "VS-UFB130FA20", "technology": "Si", "subType": "rectifier", "case": "SOT-227", "dieConfiguration": "dual", "internalConnection": "independent"}, "electrical": {"reverseVoltage": 200.0, "forwardCurrent": 65.0, "forwardVoltage": 0.75, "surgeCurrent": 890.0}, "provenance": [{"source": "manufacturerParametric", "verification": "partNamed", "verificationDate": "2026-08-01", "sourceName": "Vishay parametric search", "sourceUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "retrievedDate": "2026-08-01"}, {"source": "manufacturerDatasheet", "sourceName": "Vishay datasheet", "sourceUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "retrievedDate": "2026-09-24", "verification": "valuesReadFromSource", "verificationDate": "2026-09-24", "fields": ["datasheetInfo.electrical.reverseVoltage", "datasheetInfo.electrical.forwardCurrent"]}, {"source": "manufacturerDatasheet", "sourceName": "Vishay datasheet", "sourceUrl": "https://www.vishay.com/docs/93606/vsufb130fa20.pdf", "retrievedDate": "2026-10-17", "fields": ["part.dieConfiguration", "part.internalConnection", "electrical.forwardCurrent", "electrical.surgeCurrent"], "verification": "valuesReadFromSource", "verificationDate": "2026-10-17"}]}}}}})JSON";
static const char* kGBU4K = R"JSON({"semiconductor": {"diode": {"manufacturerInfo": {"name": "Vishay", "reference": "GBU4K", "status": "production", "datasheetInfo": {"part": {"partNumber": "GBU4K", "series": "GBU", "technology": "Si", "subType": "rectifier", "case": "GBU"}, "electrical": {"reverseVoltage": 800, "forwardCurrent": 4.0, "forwardVoltage": 1.0, "forwardVoltageAt": 4.0, "surgeCurrent": 120, "reverseLeakageCurrent": 5e-06, "powerDissipation": 8.0}, "thermal": {"junctionTemperatureMax": 150, "junctionTemperatureMin": -65, "thermalResistanceJunctionCase": 5, "thermalResistanceJunctionAmbient": 30}, "mechanical": {"assemblyType": "tht", "case": "GBU"}, "provenance": [{"source": "manufacturerParametric", "verification": "inferredNotVerified", "verificationDate": "2026-07-31", "sourceName": "Vishay parametric search"}]}}}}})JSON";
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
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "Q3");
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
    auto e = expect_sas_error([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET)); });
    CHECK(e.reason() == SAS::SasErrorReason::MissingField);
    CHECK(has_field(e, "electrical.dcCurrentGain"));
    CHECK(e.fields().size() == 1);
}

TEST_CASE("SAS BJT seed: polarity + minimumDcCurrentGain define it, either missing throws", "[sas][bjt][abt2705]") {
    json seed = json::parse(R"({ "semiconductor": { "bjt": {} },
        "inputs": { "designRequirements": { "deviceType": "bjt", "polarity": "pnp", "minimumDcCurrentGain": 80 } } })");
    json leaf = SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS));
    const json& atom = atom_of(leaf, "Q");
    CHECK(atom.at("semiconductor").at("bjt").empty());
    CHECK(atom.at("inputs").at("designRequirements").at("polarity") == "pnp");
    CHECK(atom.at("inputs").at("designRequirements").at("minimumDcCurrentGain") == 80);

    json noPol = seed; noPol["inputs"]["designRequirements"].erase("polarity");
    auto e1 = expect_sas_error([&] { SAS::sas_to_cias(noPol, Fidelity(Fidelity::Origin::REQUIREMENTS)); });
    CHECK(e1.reason() == SAS::SasErrorReason::MissingField);
    CHECK(has_field(e1, "designRequirements.polarity"));
    json noGain = seed; noGain["inputs"]["designRequirements"].erase("minimumDcCurrentGain");
    auto e2 = expect_sas_error([&] { SAS::sas_to_cias(noGain, Fidelity(Fidelity::Origin::REQUIREMENTS)); });
    CHECK(has_field(e2, "designRequirements.minimumDcCurrentGain"));
}

TEST_CASE("SAS commonCathode dual VS-30CPQ060 -> two diode atoms on anode1/anode2/cathode", "[sas][diode][dual][abt2705]") {
    json doc = json::parse(kVS30CPQ060);
    // ABT #3021 (D11): the record states one Vf point (0.56 V at 15 A) and no V_F(I_F) curve, so it is refused
    // at DATASHEET. Was: lowered, ports anode1/anode2/cathode, D1/D2 with Vf 0.56 V at 15 A, common cathode.
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "D6"); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    // ideal fidelity keeps the package wiring, idealises the values
    json ideal = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS));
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
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "D11"); })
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
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kBAT54A), Fidelity(Fidelity::Origin::DATASHEET)); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kUFB130FA20), Fidelity(Fidelity::Origin::DATASHEET)); })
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
    CHECK(refusal([&] { SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "D1"); })
          == SAS::SasErrorReason::DiodeCurveMissing);
    // a bridge whose count disagrees is refused
    json bad = doc; bad["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"]["numberOfElements"] = 3;
    auto e = expect_sas_error([&] { SAS::sas_to_cias(bad, Fidelity(Fidelity::Origin::DATASHEET)); });
    CHECK(e.reason() == SAS::SasErrorReason::UnsupportedConfiguration);
    // package pin numbers of a bridge cannot be mapped from pin functions
    auto p = expect_sas_error([&] { SAS::leaf_port_for_pin(doc, "1"); });
    CHECK(p.reason() == SAS::SasErrorReason::PinoutRequired);
}

TEST_CASE("SAS optocoupler VO617A-3 -> LED + CTR-controlled collector current", "[sas][optocoupler][abt2705]") {
    json doc = json::parse(kVO617A3);
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "U3");
    CHECK(port_names(leaf) == std::vector<std::string>{"anode", "cathode", "collector", "emitter"});
    const json& led = atom_of(leaf, "LED").at("semiconductor").at("diode").at("manufacturerInfo")
                          .at("datasheetInfo").at("electrical");
    CHECK(led.at("forwardVoltage") == 1.35);       // inputForwardVoltage nominal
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
    auto e = expect_sas_error([&] { SAS::sas_to_cias(noCtr, Fidelity(Fidelity::Origin::DATASHEET)); });
    CHECK(e.reason() == SAS::SasErrorReason::MissingField);
    CHECK(has_field(e, "electrical.currentTransferRatio"));
    CHECK(has_field(e, "electrical.saturationVoltageCollectorCurrent"));
    CHECK(e.fields().size() == 2);
    // the PMP10035 seed (no part bound) has no ideal realization
    json seed = json::parse(R"({ "semiconductor": { "optocoupler": {} },
        "inputs": { "designRequirements": { "deviceType": "optocoupler" } } })");
    auto s = expect_sas_error([&] { SAS::sas_to_cias(seed, Fidelity(Fidelity::Origin::REQUIREMENTS)); });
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
            "electrical": { "drainSourceVoltage": 650, "onResistance": 0.07,
                "continuousDrainCurrent": 30, "gateThresholdVoltage": { "nominal": 3.0 },
                "totalGateCharge": 1.5e-7 } } } } }
    })");
    CHECK(reason_of(catch_error([&] { SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::MKF_MODEL)); })) == R::OriginNotSupported);

    const json notSemi = json::parse(R"({ "capacitor": {} })");
    auto e1 = catch_error([&] { SAS::sas_to_cias(notSemi, Fidelity(Fidelity::Origin::DATASHEET)); });
    CHECK(reason_of(e1) == R::MissingField);
    CHECK(fields_of(e1) == std::vector<std::string>{"semiconductor"});
    auto e2 = catch_error([&] { SAS::leaf_ports(notSemi); });
    CHECK(reason_of(e2) == R::MissingField);
    CHECK(fields_of(e2) == std::vector<std::string>{"semiconductor"});

    const json mosfetSeed = json::parse(R"({ "semiconductor": { "mosfet": {} } })");
    auto e3 = catch_error([&] { SAS::sas_to_cias(mosfetSeed, Fidelity(Fidelity::Origin::DATASHEET)); });
    CHECK(reason_of(e3) == R::MissingField);
    CHECK(fields_of(e3) == std::vector<std::string>{"manufacturerInfo.datasheetInfo"});

    json mosfetPerDie = mosfetDoc;
    mosfetPerDie["semiconductor"]["mosfet"]["manufacturerInfo"]["datasheetInfo"].erase("electrical");
    CHECK(reason_of(catch_error([&] { SAS::sas_to_cias(mosfetPerDie, Fidelity(Fidelity::Origin::DATASHEET)); })) == R::PerDieElectricalNotLowerable);

    const json diodeDoc = json::parse(R"({
        "semiconductor": { "diode": { "manufacturerInfo": { "name": "Wolfspeed", "datasheetInfo": {
            "part": { "partNumber": "C3D10065A", "technology": "SiC" },
            "electrical": { "reverseVoltage": 650, "forwardVoltage": 1.5, "forwardCurrent": 10 } } } } }
    })");
    const json diodeSeed = json::parse(R"({ "semiconductor": { "diode": {} } })");
    auto e4 = catch_error([&] { SAS::sas_to_cias(diodeSeed, Fidelity(Fidelity::Origin::DATASHEET)); });
    CHECK(reason_of(e4) == R::MissingField);
    CHECK(fields_of(e4) == std::vector<std::string>{"manufacturerInfo.datasheetInfo"});

    json diodePerDie = diodeDoc;
    diodePerDie["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"].erase("electrical");
    CHECK(reason_of(catch_error([&] { SAS::sas_to_cias(diodePerDie, Fidelity(Fidelity::Origin::DATASHEET)); })) == R::PerDieElectricalNotLowerable);

    json noVf = diodeDoc;
    noVf["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["electrical"].erase("forwardVoltage");
    auto e5 = catch_error([&] { SAS::sas_to_cias(noVf, Fidelity(Fidelity::Origin::DATASHEET)); });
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
                                        "inputs":{"designRequirements":{"deviceType":"mosfet"}}})")},
        {"diode seed", json::parse(R"({"semiconductor":{"diode":{}},
                                       "inputs":{"designRequirements":{"deviceType":"diode",
                                           "junctionCapacitance":1e-10,"junctionCapacitanceVr":10}}})")},
        {"bare switch (no inputs)", json::parse(R"({"semiconductor":{"mosfet":{}}})")},
        {"bare diode (no inputs)", json::parse(R"({"semiconductor":{"diode":{}}})")},
        {"bound MOSFET rendered ideal", json::parse(R"({"semiconductor":{"mosfet":{"manufacturerInfo":{
            "name":"Infineon","datasheetInfo":{"part":{"partNumber":"IPW60R070","technology":"Si"},
            "electrical":{"drainSourceVoltage":650,"onResistance":0.07,"continuousDrainCurrent":30,
                "gateThresholdVoltage":{"nominal":3.0},"totalGateCharge":1.5e-7,"outputCapacitance":1e-10,
                "bodyDiodeForwardVoltage":0.9}}}}},
            "inputs":{"designRequirements":{"deviceType":"mosfet"}}})")},
        {"commonCathode dual", json::parse(kVS30CPQ060)},
        {"bridge", json::parse(kGBU4K)},
        {"bjt seed", json::parse(R"({"semiconductor":{"bjt":{}},"inputs":{"designRequirements":{
            "deviceType":"bjt","polarity":"pnp","minimumDcCurrentGain":80}}})")},
    };
    for (const auto& [label, doc] : docs) {
        INFO(label);
        const json leaf = SAS::sas_to_cias(doc, ideal, "U1");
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
            // A requirements seed: the empty discriminator body, no fabricated part data.
            for (const auto& [kind, body] : d.at("semiconductor").items()) CHECK(body == json::object());
            if (doc.contains("inputs")) CHECK(d.at("inputs") == doc.at("inputs"));
            else CHECK(d.at("inputs") == json{{"designRequirements", {{"deviceType",
                                                   d.at("semiconductor").begin().key()}}}});
        }
        CHECK_NOTHROW(emitted(leaf));
    }

    // Inputs without a usable designRequirements are refused with the field named, not patched.
    using R = SAS::SasErrorReason;
    const json noDr = json::parse(R"({"semiconductor":{"mosfet":{}},"inputs":{}})");
    auto e1 = expect_sas_error([&] { SAS::sas_to_cias(noDr, ideal); });
    CHECK(e1.reason() == R::MissingField);
    CHECK(e1.fields() == std::vector<std::string>{"inputs.designRequirements"});
    const json noType = json::parse(R"({"semiconductor":{"diode":{}},"inputs":{"designRequirements":{}}})");
    auto e2 = expect_sas_error([&] { SAS::sas_to_cias(noType, ideal); });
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
// V_SD 0.9 V typ at IF = 24.9 A. x = V_SD [V], y = I_SD [A] (SAS docs/schema.md, bodyDiodeVf).
const std::vector<double> kBd25V = {0.6189, 0.6199, 0.6259, 0.6389, 0.6539, 0.6689, 0.6839, 0.6978, 0.7108, 0.7248,
    0.7378, 0.7508, 0.7658, 0.7798, 0.7958, 0.8118, 0.8298, 0.8488, 0.8698, 0.8918, 0.9158, 0.9417, 0.9697, 0.9997,
    1.0317, 1.0667, 1.1037, 1.1427, 1.1846, 1.2296, 1.2776};
const std::vector<double> kBd25I = {0.1, 0.1037, 0.1296, 0.1999, 0.3368, 0.5625, 0.8991, 1.369, 1.9943, 2.7971,
    3.7997, 5.0244, 6.4932, 8.2284, 10.2521, 12.5867, 15.2542, 18.2769, 21.6771, 25.4767, 29.6982, 34.3636, 39.4952,
    45.1152, 51.2457, 57.9091, 65.1274, 72.9228, 81.3178, 90.3339, 99.9942};
// The same diagram's 125 C curve (same digitisation), for the curve-family refusal.
const std::vector<double> kBd125V = {0.426, 0.427, 0.436, 0.453, 0.4729, 0.4939, 0.5139, 0.5329, 0.5509, 0.5689,
    0.5869, 0.6059, 0.6249, 0.6459, 0.6679, 0.6909, 0.7158, 0.7428, 0.7728, 0.8038, 0.8378, 0.8748, 0.9148, 0.9577,
    1.0037, 1.0527, 1.1057, 1.1627, 1.2226, 1.2876, 1.3566};

json bd_curve(const std::vector<double>& v, const std::vector<double>& i, double tj) {
    return json{{"xLabel", "Source-drain voltage [V]"}, {"xData", v}, {"yLabel", "Source-drain current [A]"},
                {"yData", i}, {"conditions", {{"temperature", tj}}}};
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
    ds["curves"]["bodyDiodeVf"] = bd_curve(kBd25V, kBd25I, 25.0);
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
    // TEST INPUT, not data of any part: small curves that exercise one rule each.
    return json::parse(R"({ "semiconductor": { "mosfet": { "manufacturerInfo": { "name": "test input",
        "datasheetInfo": { "part": { "partNumber": "TEST-INPUT", "technology": "Si" },
            "electrical": { "drainSourceVoltage": 100, "onResistance": 0.01, "continuousDrainCurrent": 10,
                "gateThresholdVoltage": { "nominal": 3.0 }, "totalGateCharge": 1e-8,
                "bodyDiodeContinuousCurrent": 10 },
            "curves": {
                "cossVsVds": { "xData": [0.5, 10, 100], "yData": [1e-9, 5e-10, 1e-10] },
                "bodyDiodeVf": { "xData": [0.7, 1.0], "yData": [1, 10] } } } } } } })");
}
} // namespace wp0a2

TEST_CASE("SAS DATASHEET MOSFET IPP65R045C7 -> PWL-charge Coss (D9/D39) + fitted body diode", "[sas][wp0a2][mosfet]") {
    using namespace wp0a2;
    const json doc = ipp045_with_body_diode();
    SAS::SasLowering low = SAS::sas_lower(doc, Fidelity(Fidelity::Origin::DATASHEET), "Q1");
    CHECK(low.leaf == SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "Q1"));

    // Body diode fit (OLS of V_SD on I_SD over the 31 points): Vf 0.695143 V, Rd 6.27551 mOhm.
    REQUIRE(low.bodyDiode.has_value());
    CHECK(near(low.bodyDiode->forwardVoltage, 0.6951431918, 1e-6));
    CHECK(near(low.bodyDiode->resistance, 0.0062755053, 1e-6));
    CHECK(low.bodyDiode->points == 31);
    CHECK(low.bodyDiode->currentMin == 0.1);
    CHECK(low.bodyDiode->currentMax == 99.9942);
    CHECK_FALSE(low.diode.has_value());

    // Coss: curve from 0 V (FROM_ZERO) to 477 V; v_min = -(Vf + Rd * 46 A) = -0.983816 V; C0 = (C1 + C2) / 2.
    REQUIRE(low.coss.has_value());
    CHECK(low.coss->coverage == SAS::CossChargeCoverage::FROM_ZERO);
    CHECK(low.coss->belowZeroModel == SAS::CossBelowZeroModel::LINEAR_FIRST_SEGMENT);
    CHECK(low.coss->firstCurveVoltage == 0.0);
    CHECK(low.coss->lastCurveVoltage == 477.0);
    CHECK(near(low.coss->belowZeroVoltage, -0.9838164366, 1e-6));
    CHECK(near(low.coss->belowZeroCapacitance, 5.5715e-8, 1e-9));
    CHECK(low.coss->ratedBodyDiodeCurrent == 46.0);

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
    CHECK(near(pts.at(0).at("voltage").get<double>(), -0.9838164366, 1e-6));
    CHECK(near(pts.at(0).at("charge").get<double>(), -5.4813332767e-8, 1e-6));
    CHECK(pts.at(1).at("voltage") == 0.0);
    CHECK(pts.at(1).at("charge") == 0.0);
    CHECK(pts.at(30).at("voltage") == 477.0);
    CHECK(near(pts.at(30).at("charge").get<double>(), 7.59362428e-7, 1e-6));

    const json* dbody = find_component(leaf, "Dbody");
    REQUIRE(dbody != nullptr);
    const json& dds = dbody->at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo");
    CHECK(near(dds.at("electrical").at("forwardVoltage").get<double>(), 0.9838164366, 1e-6));
    CHECK(dds.at("electrical").at("forwardVoltageAt") == 46.0);
    const json& fc = dds.at("curves").at("forwardVoltageVsCurrent");
    CHECK(fc.at("xData").get<std::vector<double>>() == kBd25I);   // transposed to the diode's I_F -> V_F
    CHECK(fc.at("yData").get<std::vector<double>>() == kBd25V);
    CHECK(fc.at("conditions").at("temperature") == 25.0);

    // REQUIREMENTS is unchanged: the ideal switch alone.
    CHECK(SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::REQUIREMENTS)).at("components").size() == 1);
}

TEST_CASE("SAS DATASHEET MOSFET refusals on real records (Coss curve, body diode, I_rated, families)", "[sas][wp0a2][mosfet][typed]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // IPP65R045C7 as TAS holds it: Coss curve from 0 V, no body-diode curve.
    const json asIs = json::parse(kIPP65R045C7);
    CHECK(refusal([&] { SAS::sas_to_cias(asIs, real); }) == R::BodyDiodeCurveMissing);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(asIs, real); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.bodyDiodeVf"});

    // With the curve but without I_S: v_min cannot be built.
    json noIs = ipp045_with_body_diode();
    ds_of(noIs, "mosfet")["electrical"].erase("bodyDiodeContinuousCurrent");
    CHECK(refusal([&] { SAS::sas_to_cias(noIs, real); }) == R::MissingField);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(noIs, real); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.electrical.bodyDiodeContinuousCurrent"});

    // The datasheet diagram's two curves (25 C and 125 C) as a PEAS curveFamily: no schema field marks the member.
    json fam = ipp045_with_body_diode();
    ds_of(fam, "mosfet")["curves"]["bodyDiodeVf"] =
        json::array({bd_curve(kBd25V, kBd25I, 25.0), bd_curve(kBd125V, kBd25I, 125.0)});
    CHECK(refusal([&] { SAS::sas_to_cias(fam, real); }) == R::BodyDiodeCurveFamilyNeedsSelection);

    // IPP65R065C7 (TAS, verbatim): its cossVsVds starts at 5 V, above the D10 limit.
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kIPP65R065C7), real); }) == R::CossCurveStartsAbove1V);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(json::parse(kIPP65R065C7), real); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.cossVsVds"});

    // IPW60R060P7 (TAS, verbatim): its cossVsVds starts at 0.107 V, so it passes the D10 rule and the lowering goes
    // on to the body diode, which the record does not carry. (Its UNKNOWN_BELOW_FIRST_POINT lowering on real data
    // needs the datasheet's body-diode diagram: open question, see the synthetic case below.)
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kIPW60R060P7), real); }) == R::BodyDiodeCurveMissing);
}

TEST_CASE("SAS DATASHEET MOSFET Coss curve from above 0 V (D10) on a synthetic test input", "[sas][wp0a2][mosfet]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    const json base = synthetic_mosfet();

    // UNKNOWN_BELOW_FIRST_POINT (D10, first point in (0, 1] V). Fit through two points: Rd = 0.3 V / 9 A,
    // Vf = 0.7 - Rd; v_min = -(Vf + Rd * 10 A) = -1.0 V; C0 = 7.5e-10 F; Q(v_min) = -C0 * (0.5 + 1.0).
    SAS::SasLowering low = SAS::sas_lower(base, real);
    REQUIRE(low.coss.has_value());
    CHECK(low.coss->coverage == SAS::CossChargeCoverage::UNKNOWN_BELOW_FIRST_POINT);
    CHECK(low.coss->firstCurveVoltage == 0.5);
    CHECK(near(low.coss->belowZeroVoltage, -1.0, 1e-12));
    CHECK(near(low.coss->belowZeroCapacitance, 7.5e-10, 1e-12));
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
    // CossCurveInvalid: not ascending, a negative C, a start below 0 V, a single point.
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["cossVsVds"]["xData"] = {0.5, 0.4, 100}; }), real); })
          == R::CossCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["cossVsVds"]["yData"] = {1e-9, -5e-10, 1e-10}; }), real); })
          == R::CossCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["cossVsVds"]["xData"] = {-0.5, 10, 100}; }), real); })
          == R::CossCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) {
              ds["curves"]["cossVsVds"] = json{{"xData", {0.5}}, {"yData", {1e-9}}}; }), real); })
          == R::CossCurveInvalid);
    // CossCurveFamilyNeedsSelection: a two-member family (distinct conditions, as the PEAS curveFamily requires).
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) {
              json a = ds["curves"]["cossVsVds"]; a["conditions"] = {{"temperature", 25.0}};
              json b = a; b["conditions"] = {{"temperature", 125.0}}; b["yData"] = {1.1e-9, 5.5e-10, 1.1e-10};
              ds["curves"]["cossVsVds"] = json::array({a, b}); }), real); })
          == R::CossCurveFamilyNeedsSelection);
    // CossCurveMissing: no curves at all.
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds.erase("curves"); }), real); }) == R::CossCurveMissing);
    // BodyDiodeCurveInvalid: a current <= 0; unequal lengths.
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["yData"] = {0, 10}; }), real); })
          == R::BodyDiodeCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["yData"] = {1, 10, 20}; }), real); })
          == R::BodyDiodeCurveInvalid);
    // DiodeFitNotPhysical on the body diode: V_SD falling with I_SD gives Rd < 0.
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& ds) { ds["curves"]["bodyDiodeVf"]["xData"] = {1.0, 1.1};
                                                             ds["curves"]["bodyDiodeVf"]["yData"] = {10, 1}; }), real); })
          == R::DiodeFitNotPhysical);
}

TEST_CASE("SAS DATASHEET diode MUR460 -> Vf + Rd fit, curve carried (D11)", "[sas][wp0a2][diode]") {
    using namespace wp0a2;
    const json doc = json::parse(kMUR460);   // Vishay MUR460, TAS verbatim; curve digitised from mur440-e3.pdf
    SAS::SasLowering low = SAS::sas_lower(doc, Fidelity(Fidelity::Origin::DATASHEET), "D1");
    REQUIRE(low.diode.has_value());
    CHECK(near(low.diode->forwardVoltage, 0.8729104815, 1e-6));
    CHECK(near(low.diode->resistance, 0.0446856557, 1e-6));
    CHECK(low.diode->points == 11);
    CHECK(low.diode->currentMin == 0.01015);
    CHECK(low.diode->currentMax == 20.51);
    CHECK_FALSE(low.coss.has_value());
    REQUIRE(low.leaf.at("components").size() == 1);
    const json& dds = low.leaf.at("components").at(0).at("data").at("semiconductor").at("diode")
                          .at("manufacturerInfo").at("datasheetInfo");
    CHECK(dds.at("electrical").at("forwardVoltage") == 1.28);     // the record's own point, as before
    CHECK(dds.at("electrical").at("forwardVoltageAt") == 4);
    CHECK(dds.at("curves").at("forwardVoltageVsCurrent") ==
          doc.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo").at("curves")
              .at("forwardVoltageVsCurrent"));

    // A real part lowers its datasheet alone: a requirement C_j in the document (TEST INPUT) is not carried.
    json withReq = doc;
    withReq["inputs"]["designRequirements"] = json{{"deviceType", "diode"}, {"junctionCapacitance", 1e-10},
                                                   {"junctionCapacitanceVr", 10}};
    CHECK_FALSE(SAS::sas_to_cias(withReq, Fidelity(Fidelity::Origin::DATASHEET))
                    .at("components").at(0).at("data").contains("inputs"));
}

TEST_CASE("SAS DATASHEET bridge GBU8K -> four diodes carrying the curve", "[sas][wp0a2][diode][bridge]") {
    using namespace wp0a2;
    const json doc = json::parse(kGBU8K);   // Vishay GBU8K, TAS verbatim (bridge tagging in the record)
    SAS::SasLowering low = SAS::sas_lower(doc, Fidelity(Fidelity::Origin::DATASHEET), "D1");
    REQUIRE(low.diode.has_value());
    CHECK(near(low.diode->forwardVoltage, 0.7459514314, 1e-6));
    CHECK(near(low.diode->resistance, 0.0079340272, 1e-6));
    CHECK(low.diode->points == 6);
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
        CHECK(dds.at("electrical").at("forwardVoltage") == 1.0);
        CHECK(dds.at("curves").at("forwardVoltageVsCurrent") == curve);
    }
}

TEST_CASE("SAS DATASHEET diode curve refusals (family, invalid, fit)", "[sas][wp0a2][diode][typed]") {
    using namespace wp0a2;
    using R = SAS::SasErrorReason;
    const Fidelity real(Fidelity::Origin::DATASHEET);
    // SAS worked example 18 (Vishay VS-3C12ET07S2L-M3, V_F(I_F) at several Tj as a curveFamily), wrapped in
    // {"semiconductor": ...}: no schema field marks the member to lower.
    CHECK(refusal([&] { SAS::sas_to_cias(json::parse(kExample18), real); }) == R::DiodeCurveFamilyNeedsSelection);
    CHECK(refusal_fields([&] { SAS::sas_to_cias(json::parse(kExample18), real); })
          == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.forwardVoltageVsCurrent"});
    // TEST INPUTS on the MUR460 record: a current <= 0, a non-ascending current, a falling V_F (Rd < 0).
    auto with = [&](const std::function<void(json&)>& edit) {
        json d = json::parse(kMUR460); edit(ds_of(d, "diode")["curves"]["forwardVoltageVsCurrent"]); return d; };
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& c) { c["xData"][0] = 0.0; }), real); }) == R::DiodeCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& c) { c["xData"][1] = 0.001; }), real); }) == R::DiodeCurveInvalid);
    CHECK(refusal([&] { SAS::sas_to_cias(with([](json& c) {
              c["xData"] = {1.0, 2.0}; c["yData"] = {1.0, 0.9}; }), real); }) == R::DiodeFitNotPhysical);
    // The topology / forwardVoltage checks still come first: GBU8K with a disagreeing count is refused for that.
    json bad = json::parse(kGBU8K);
    ds_of(bad, "diode")["electrical"]["numberOfElements"] = 3;
    CHECK(refusal([&] { SAS::sas_to_cias(bad, real); }) == R::UnsupportedConfiguration);
}
