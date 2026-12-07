// Minimal dependency-free unit tests for sas_to_cias.
#include "SasConverter.hpp"
#include "Fidelity.hpp"
#include "CiasConverter.hpp"          // sibling CIAS: the leaves' real consumer (test-only dependency)
#include "CiasCircuitConverter.hpp"
#include <nlohmann/json.hpp>
#include <iostream>
#include <optional>
#include <set>
#include <vector>

using nlohmann::json;
using PEAS::Fidelity;

#include <catch2/catch_test_macros.hpp>
#define CHECK_MSG(cond, ...) do { INFO(__VA_ARGS__); CHECK(cond); } while (0)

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
    json mleaf = SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::DATASHEET));
    CHECK_MSG(mleaf.at("ports").size() == 3, "mosfet: 3 ports (drain/gate/source)");
    CHECK_MSG(mleaf.at("ports").at(0).at("name") == "drain", "mosfet: port[0]=drain");
    CHECK_MSG(mosfet_ron(mleaf) == 0.07, "mosfet real: Ron from electrical (0.07)");
    CHECK_MSG(mosfet_vth(mleaf) == 3.0, "mosfet real: Vth from electrical (3.0)");

    // allowStored -> Vth from modelParams.vto (3.5)
    json mleafStored = SAS::sas_to_cias(mosfetDoc, Fidelity(Fidelity::Origin::DATASHEET, true));
    CHECK_MSG(mosfet_vth(mleafStored) == 3.5, "mosfet real+allowStored: Vth from modelParams.vto (3.5)");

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
    json dleaf = SAS::sas_to_cias(diodeDoc, Fidelity(Fidelity::Origin::DATASHEET));
    CHECK_MSG(dleaf.at("ports").size() == 2, "diode: 2 ports (anode/cathode)");
    CHECK_MSG(diode_vf(dleaf) == 1.5, "diode real: Vf from electrical (1.5)");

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
    CHECK_FALSE(SAS::sas_to_cias(real, Fidelity(Fidelity::Origin::DATASHEET))
                    .at("components").at(0).at("data").contains("inputs"));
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
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET));
    REQUIRE(leaf.at("components").size() == 3);
    bool hasQ = false, hasCoss = false, hasDbody = false;
    for (const auto& c : leaf.at("components")) {
        const std::string n = c.at("name");
        if (n == "Q") hasQ = true;
        if (n == "Coss") hasCoss = true;
        if (n == "Dbody") hasDbody = true;
    }
    CHECK_MSG(hasQ, "switch atom Q present");
    CHECK_MSG(hasCoss, "output-capacitance atom Coss present");
    CHECK_MSG(hasDbody, "body-diode atom Dbody present");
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
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "D6");
    CHECK(port_names(leaf) == std::vector<std::string>{"anode1", "anode2", "cathode"});
    REQUIRE(leaf.at("components").size() == 2);
    for (const char* d : {"D1", "D2"}) {
        const json& el = atom_of(leaf, d).at("semiconductor").at("diode").at("manufacturerInfo")
                             .at("datasheetInfo").at("electrical");
        CHECK(el.at("forwardVoltage") == 0.56);          // the per-diode block, as the record states it
        CHECK(el.at("forwardVoltageAt") == 15);
        CHECK_FALSE(el.contains("numberOfElements"));
    }
    using EP = std::set<std::pair<std::string, std::string>>;
    CHECK(port_net(leaf, "cathode") == EP{{"D1", "cathode"}, {"D2", "cathode"}});
    CHECK(port_net(leaf, "anode1") == EP{{"D1", "anode"}});
    CHECK(port_net(leaf, "anode2") == EP{{"D2", "anode"}});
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
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "D11");
    CHECK(port_names(leaf) == std::vector<std::string>{"anode", "common", "cathode"});
    using EP = std::set<std::pair<std::string, std::string>>;
    CHECK(port_net(leaf, "anode") == EP{{"D1", "anode"}});
    CHECK(port_net(leaf, "common") == EP{{"D1", "cathode"}, {"D2", "anode"}});
    CHECK(port_net(leaf, "cathode") == EP{{"D2", "cathode"}});
    CHECK(atom_of(leaf, "D2").at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo")
              .at("electrical").at("junctionCapacitance") == 1e-11);
    // The PMP10035 control brick wires D11 by package pins '1', '2', '3'; this record has no pinout.
    for (const char* p : {"1", "2", "3"}) {
        auto e = expect_sas_error([&] { SAS::leaf_port_for_pin(doc, p); });
        CHECK(e.reason() == SAS::SasErrorReason::PinoutRequired);
        CHECK(has_field(e, "mechanical.pinout"));
    }
}

TEST_CASE("SAS commonAnode BAT54A and independent VS-UFB130FA20 duals", "[sas][diode][dual][abt2705]") {
    using EP = std::set<std::pair<std::string, std::string>>;
    json a = SAS::sas_to_cias(json::parse(kBAT54A), Fidelity(Fidelity::Origin::DATASHEET));
    CHECK(port_names(a) == std::vector<std::string>{"anode", "cathode1", "cathode2"});
    CHECK(port_net(a, "anode") == EP{{"D1", "anode"}, {"D2", "anode"}});
    CHECK(port_net(a, "cathode2") == EP{{"D2", "cathode"}});
    json i = SAS::sas_to_cias(json::parse(kUFB130FA20), Fidelity(Fidelity::Origin::DATASHEET));
    CHECK(port_names(i) == std::vector<std::string>{"anode1", "cathode1", "anode2", "cathode2"});
    CHECK(port_net(i, "cathode1") == EP{{"D1", "cathode"}});
    CHECK(port_net(i, "anode2") == EP{{"D2", "anode"}});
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
    json leaf = SAS::sas_to_cias(doc, Fidelity(Fidelity::Origin::DATASHEET), "D1");
    CHECK(port_names(leaf) == std::vector<std::string>{"ac1", "ac2", "dcPlus", "dcMinus"});
    REQUIRE(leaf.at("components").size() == 4);
    using EP = std::set<std::pair<std::string, std::string>>;
    CHECK(port_net(leaf, "dcPlus")  == EP{{"D1", "cathode"}, {"D2", "cathode"}});
    CHECK(port_net(leaf, "dcMinus") == EP{{"D3", "anode"}, {"D4", "anode"}});
    CHECK(port_net(leaf, "ac1")     == EP{{"D1", "anode"}, {"D3", "cathode"}});
    CHECK(port_net(leaf, "ac2")     == EP{{"D2", "anode"}, {"D4", "cathode"}});
    CHECK(atom_of(leaf, "D3").at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo")
              .at("electrical").at("forwardVoltage") == 1.0);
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
