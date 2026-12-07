#include "SasConverter.hpp"
#include "SAS.hpp"        // quicktype-generated typed structs (build/SAS.hpp)
#include "Dimension.hpp"  // PEAS::resolve_dimensional_values
#include "DimensionJson.hpp"  // PEAS::resolve_dimensional_values (json overload)

#include <stdexcept>
#include <optional>
#include <variant>
#include <map>
#include <set>
#include <sstream>

namespace SAS {

using nlohmann::json;

namespace {

// The ideal (REQUIREMENTS) switch and diode are PEAS requirements seeds (seed_atom below). They carry
// no electrical block; the CIAS emitter realizes a seed switch as MKF's ideal switch and a seed diode
// as MKF's ideal diode, so a Kirchhoff simulation reproduces MKF's design+simulation with ideal
// components (see Kirchhoff/tests/test_mkf_equivalence.cpp):
//   MKF switch  : `.model SW1 SW VT=2.5 VH=0.5 RON=0.01 ROFF=1e6`
//   MKF diode   : `.model DIDEAL D(IS=1e-14 RS=1e-6)`

json pin_port_net(const std::string& net, const std::string& comp,
                  const std::string& pin, const std::string& port) {
    json endpoints = json::array();
    endpoints.push_back(json{{"component", comp}, {"pin", pin}});
    endpoints.push_back(json{{"port", port}});
    return json{{"name", net}, {"endpoints", endpoints}};
}

json make_diode_atom(const json& electrical);  // defined in the diode section below

// ── helpers shared by every leaf ──────────────────────────────────────────────────────

std::string num(double v) {
    std::ostringstream os;
    os.precision(10);
    os << v;
    return os.str();
}

[[noreturn]] void fail(SasErrorReason r, std::vector<std::string> fields, const std::string& msg) {
    throw SasConversionError(r, std::move(fields), "SAS: " + msg);
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : ", ") + x;
    return s;
}


// The atom of an ideal (REQUIREMENTS) switch or diode: the PEAS requirements seed of the device, i.e. the
// empty discriminator body (`semiconductor.<kind>: {}`, the SAS seed branch) plus inputs.designRequirements,
// which peas.json requires of every PEAS document. Same pattern as CAS/RAS's ideal passive atoms. It carries
// no fabricated part data: no manufacturerInfo, no datasheet ratings. The document's own inputs are carried
// as they are (an ideal diode's design junction capacitance among them); a document without inputs states
// no requirement beyond the device type, which its discriminator names.
json seed_atom(const json& peas, const char* kind, const std::string& name) {
    json atom;
    atom["semiconductor"][kind] = json::object();
    if (peas.contains("inputs")) {
        const json& in = peas.at("inputs");
        if (!in.is_object() || !in.contains("designRequirements") || !in.at("designRequirements").is_object())
            fail(SasErrorReason::MissingField, {"inputs.designRequirements"},
                 std::string(kind) + " '" + name + "': inputs has no designRequirements object");
        if (!in.at("designRequirements").contains("deviceType"))
            fail(SasErrorReason::MissingField, {"inputs.designRequirements.deviceType"},
                 std::string(kind) + " '" + name + "': inputs.designRequirements has no deviceType");
        atom["inputs"] = in;
    } else {
        atom["inputs"]["designRequirements"]["deviceType"] = kind;
    }
    return atom;
}

// --- MOSFET (real): switch atom carrying the part's onResistance + gateThresholdVoltage ---
json make_mosfet_atom(double ron, double vth) {
    json electrical;
    electrical["onResistance"] = ron;
    electrical["gateThresholdVoltage"]["nominal"] = vth;

    json atom;
    auto& mfg = atom["semiconductor"]["mosfet"]["manufacturerInfo"];
    mfg["name"] = "ideal";
    mfg["datasheetInfo"]["part"]["partNumber"] = "ideal";
    mfg["datasheetInfo"]["part"]["technology"] = "Si";
    mfg["datasheetInfo"]["electrical"] = electrical;
    return atom;
}

// A parasitic capacitor atom for the MOSFET's Coss. CIAS now reads the value from
// inputs.designRequirements.capacitance (the `capacitor` object is the empty discriminator it
// dispatches on), matching CAS/RAS's ideal-passive leaf atoms.
json make_cap_atom(double c) {
    json atom;
    atom["capacitor"] = json::object();
    atom["inputs"]["designRequirements"]["capacitance"]["nominal"] = c;
    return atom;
}

json mosfet_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    std::optional<double> coss, bodyVf;
    json switchAtom;
    if (fidelity.is_real()) {
        auto mosfet = peas.at("semiconductor").at("mosfet").get<Mosfet>();
        // manufacturerInfo is optional in the schema (seed parts have none); a REAL part must carry it.
        const auto& mfg = mosfet.get_manufacturer_info();
        if (!mfg) fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo"},
                       "real mosfet '" + name + "': manufacturerInfo.datasheetInfo missing");
        // SAS-RFC 0002: a multi-die package carries per-die electricals (dies[]) and NO package-level ones; a
        // single-switch leaf cannot pick a die on the caller's behalf.
        const auto& elecOpt = mfg->get_datasheet_info().get_electrical();
        if (!elecOpt)
            fail(SasErrorReason::PerDieElectricalNotLowerable, {"manufacturerInfo.datasheetInfo.electrical"},
                 "real mosfet '" + name + "': datasheetInfo has no package-level electrical "
                 "(a multi-die package carries per-die electricals in dies[]); a single-switch "
                 "leaf needs one switch's values");
        const auto& elec = *elecOpt;
        const double ron = elec.get_on_resistance();
        double vth;
        if (fidelity.allowStoredModelParams) {
            auto mp = mfg->get_datasheet_info().get_model_params();
            if (mp && mp->get_vto()) vth = *mp->get_vto();
            else vth = PEAS::resolve_dimensional_values(elec.get_gate_threshold_voltage());
        } else {
            vth = PEAS::resolve_dimensional_values(elec.get_gate_threshold_voltage());
        }
        if (elec.get_output_capacitance()) coss = *elec.get_output_capacitance();
        // bodyDiodeForwardVoltage is a plain number (typical) or a dimensionWithTolerance (SAS b0e028b).
        if (const auto& bv = elec.get_body_diode_forward_voltage())
            bodyVf = std::visit([](const auto& v) { return PEAS::resolve_dimensional_values(v); }, *bv);
        switchAtom = make_mosfet_atom(ron, vth);
    } else {
        switchAtom = seed_atom(peas, "mosfet", name);   // ideal: the requirements seed
    }

    json ports = json::array();
    for (auto p : {"drain", "gate", "source"}) ports.push_back(json{{"name", p}});
    json components = json::array({json{{"name", "Q"}, {"data", switchAtom}}});

    // The switch, plus (for a real part) its output capacitance Coss and body diode, all sit across
    // drain-source. The assembler inlines this multi-atom equivalent circuit into the stage subckt.
    json drainEps  = json::array({json{{"component", "Q"}, {"pin", "drain"}},  json{{"port", "drain"}}});
    json sourceEps = json::array({json{{"component", "Q"}, {"pin", "source"}}, json{{"port", "source"}}});
    if (coss) {
        components.push_back(json{{"name", "Coss"}, {"data", make_cap_atom(*coss)}});
        drainEps.push_back(json{{"component", "Coss"}, {"pin", "1"}});
        sourceEps.push_back(json{{"component", "Coss"}, {"pin", "2"}});
    }
    if (bodyVf) {
        json el; el["forwardVoltage"] = *bodyVf;
        components.push_back(json{{"name", "Dbody"}, {"data", make_diode_atom(el)}});
        drainEps.push_back(json{{"component", "Dbody"}, {"pin", "cathode"}});   // body diode S->D
        sourceEps.push_back(json{{"component", "Dbody"}, {"pin", "anode"}});
    }
    json connections = json::array({
        json{{"name", "drain"},  {"endpoints", drainEps}},
        json{{"name", "gate"},   {"endpoints", json::array({json{{"component", "Q"}, {"pin", "gate"}},
                                                            json{{"port", "gate"}}})}},
        json{{"name", "source"}, {"endpoints", sourceEps}}});

    json leaf;
    leaf["name"] = name;
    leaf["ports"] = ports;
    leaf["components"] = components;
    leaf["connections"] = connections;
    return leaf;
}

// --- DIODE: a real diode atom carries the datasheet electrical block; the CIAS converter builds the
// ngspice .model D() from it (IS from Vf@I, plus CJO/TT/BV). An ideal diode is a seed_atom. ---
json make_diode_atom(const json& electrical) {
    json atom;
    auto& mfg = atom["semiconductor"]["diode"]["manufacturerInfo"];
    mfg["name"] = "ideal";
    mfg["datasheetInfo"]["part"]["partNumber"] = "ideal";
    mfg["datasheetInfo"]["part"]["technology"] = "Si";
    mfg["datasheetInfo"]["electrical"] = electrical;
    return atom;
}

json diode_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    json atom;
    if (fidelity.is_real()) {
        auto diode = peas.at("semiconductor").at("diode").get<Diode>();   // validate structure
        const auto& mfg = diode.get_manufacturer_info();
        if (!mfg) fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo"},
                       "real diode '" + name + "': manufacturerInfo.datasheetInfo missing");
        // A package whose diodes differ carries per-diode electricals (dies[]) and NO package-level ones; a
        // single-diode leaf cannot pick a diode on the caller's behalf (same rule as mosfet_leaf).
        const auto& elecOpt = mfg->get_datasheet_info().get_electrical();
        if (!elecOpt)
            fail(SasErrorReason::PerDieElectricalNotLowerable, {"manufacturerInfo.datasheetInfo.electrical"},
                 "real diode '" + name + "': datasheetInfo has no package-level electrical "
                 "(a package of differing diodes carries per-diode electricals in dies[]); a "
                 "single-diode leaf needs one diode's values");
        if (!elecOpt->get_forward_voltage())
            fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical.forwardVoltage"},
                 "real diode '" + name + "': electrical.forwardVoltage missing");
        // Carry the datasheet electrical block forward (Vf, Vf@I, junctionCapacitance, trr, BV, ...).
        atom = make_diode_atom(peas.at("semiconductor").at("diode").at("manufacturerInfo")
                                   .at("datasheetInfo").at("electrical"));
    } else {
        // The requirements seed. A diode that is not selected yet may state the junction capacitance it is
        // designed with (inputs.designRequirements.junctionCapacitance at junctionCapacitanceVr); the seed
        // carries the document's inputs, so the CIAS emitter puts that capacitance on the ideal .model card.
        // A real part is described by its datasheet alone (its electrical.junctionCapacitance, above).
        atom = seed_atom(peas, "diode", name);
    }

    json ports = json::array();
    for (auto p : {"anode", "cathode"}) ports.push_back(json{{"name", p}});
    json components = json::array();
    components.push_back(json{{"name", "D"}, {"data", atom}});
    json connections = json::array();
    connections.push_back(pin_port_net("anode",   "D", "anode",   "anode"));
    connections.push_back(pin_port_net("cathode", "D", "cathode", "cathode"));

    json leaf;
    leaf["name"] = name;
    leaf["ports"] = ports;
    leaf["components"] = components;
    leaf["connections"] = connections;
    return leaf;
}

// The device body (`semiconductor.<kind>`) and its datasheetInfo (nullptr when the part is a seed).
const json* datasheet_info(const json& dev) {
    if (!dev.is_object() || !dev.contains("manufacturerInfo")) return nullptr;
    const json& m = dev.at("manufacturerInfo");
    if (!m.is_object() || !m.contains("datasheetInfo")) return nullptr;
    return &m.at("datasheetInfo");
}

// A leaf: ports + a list of components + nets. `nets` maps a net name to its endpoints; a net whose
// name is one of the ports is exposed at that port, any other net is internal to the leaf.
json build_leaf(const std::string& name, const std::vector<std::string>& ports, json components,
                const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>& nets) {
    json leaf;
    leaf["name"] = name;
    leaf["ports"] = json::array();
    for (const auto& p : ports) leaf["ports"].push_back(json{{"name", p}});
    leaf["components"] = std::move(components);
    leaf["connections"] = json::array();
    const std::set<std::string> portSet(ports.begin(), ports.end());
    for (const auto& [net, eps] : nets) {
        json conn{{"name", net}, {"endpoints", json::array()}};
        for (const auto& [comp, pin] : eps) conn["endpoints"].push_back(json{{"component", comp}, {"pin", pin}});
        if (portSet.count(net)) conn["endpoints"].push_back(json{{"port", net}});
        leaf["connections"].push_back(conn);
    }
    return leaf;
}

// ── multi-diode packages ────────────────────────────────────────────────────────────────────────

// One diode of a package, wired anode -> cathode between two leaf nets.
struct DiodeEdge { std::string atom, anode, cathode; };

struct MultiDiodeTopology {
    std::vector<std::string> ports;
    std::vector<DiodeEdge> diodes;
    const char* dieConfiguration;   // the dieConfiguration the schema pairs with this connection
    int count;                      // number of diodes
};

// Pin names fixed by Alf's decision (ABT #2705, 2026-12-01).
const std::map<std::string, MultiDiodeTopology>& multi_diode_topologies() {
    static const std::map<std::string, MultiDiodeTopology> t = {
        {"bridge", {{"ac1", "ac2", "dcPlus", "dcMinus"},
                    {{"D1", "ac1", "dcPlus"}, {"D2", "ac2", "dcPlus"},
                     {"D3", "dcMinus", "ac1"}, {"D4", "dcMinus", "ac2"}}, "array", 4}},
        {"commonCathode", {{"anode1", "anode2", "cathode"},
                           {{"D1", "anode1", "cathode"}, {"D2", "anode2", "cathode"}}, "dual", 2}},
        {"commonAnode", {{"anode", "cathode1", "cathode2"},
                         {{"D1", "anode", "cathode1"}, {"D2", "anode", "cathode2"}}, "dual", 2}},
        {"series", {{"anode", "common", "cathode"},
                    {{"D1", "anode", "common"}, {"D2", "common", "cathode"}}, "dual", 2}},
        {"independent", {{"anode1", "cathode1", "anode2", "cathode2"},
                         {{"D1", "anode1", "cathode1"}, {"D2", "anode2", "cathode2"}}, "dual", 2}},
    };
    return t;
}

// True when the record describes a package of more than one diode.
bool is_multi_diode(const json& diode) {
    const json* ds = datasheet_info(diode);
    if (!ds || !ds->contains("part")) return false;
    const json& part = ds->at("part");
    if (part.contains("internalConnection")) return true;
    if (part.contains("dieConfiguration")) {
        const std::string dc = part.at("dieConfiguration").get<std::string>();
        return dc == "dual" || dc == "array";
    }
    return ds->contains("dies");
}

const MultiDiodeTopology& multi_diode_topology(const json& diode, const std::string& name) {
    const json& ds = *datasheet_info(diode);
    const json& part = ds.at("part");
    const std::string P = "manufacturerInfo.datasheetInfo.";
    if (ds.contains("dies"))
        fail(SasErrorReason::PerDieElectricalNotLowerable, {P + "electrical"},
             "diode '" + name + "' is described per diode (dies[]): its diodes differ and dies[] carries no "
             "order, so which die sits where in the package cannot be read from the record");
    if (!part.contains("internalConnection"))
        fail(SasErrorReason::MissingField, {P + "part.internalConnection"},
             "multi-diode package '" + name + "' does not state part.internalConnection; how its diodes are "
             "wired cannot be guessed");
    const std::string conn = part.at("internalConnection").get<std::string>();
    const auto& tops = multi_diode_topologies();
    auto it = tops.find(conn);
    if (it == tops.end())
        fail(SasErrorReason::UnsupportedConfiguration, {P + "part.internalConnection"},
             "diode internalConnection '" + conn + "' of '" + name + "' has no leaf");
    const MultiDiodeTopology& t = it->second;
    if (!part.contains("dieConfiguration") || part.at("dieConfiguration").get<std::string>() != t.dieConfiguration)
        fail(SasErrorReason::UnsupportedConfiguration, {P + "part.dieConfiguration"},
             "diode '" + name + "' internalConnection '" + conn + "' needs dieConfiguration '" +
             t.dieConfiguration + "' (" + std::to_string(t.count) + " diodes)");
    if (ds.contains("electrical") && ds.at("electrical").contains("numberOfElements")) {
        const int n = ds.at("electrical").at("numberOfElements").get<int>();
        if (n != t.count)
            fail(SasErrorReason::UnsupportedConfiguration, {P + "electrical.numberOfElements"},
                 "diode '" + name + "' internalConnection '" + conn + "' is " + std::to_string(t.count) +
                 " diodes but numberOfElements = " + std::to_string(n));
    } else if (t.count > 2) {
        fail(SasErrorReason::MissingField, {P + "electrical.numberOfElements"},
             "diode array '" + name + "' does not state electrical.numberOfElements");
    }
    return t;
}

json multi_diode_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    const json& diode = peas.at("semiconductor").at("diode");
    const MultiDiodeTopology& t = multi_diode_topology(diode, name);
    // The per-diode electrical block: the record's (it describes ONE diode of the package, per the
    // schema), or none for the ideal leaf. The count is the leaf's structure, not an atom field.
    json electrical;   // real: the per-diode datasheet block; ideal: none (each diode is a seed_atom)
    if (fidelity.is_real()) {
        diode.get<Diode>();   // validate structure
        const json& ds = *datasheet_info(diode);
        if (!ds.contains("electrical"))
            fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical"},
                 "real diode '" + name + "' has no electrical block");
        electrical = ds.at("electrical");
        if (!electrical.contains("forwardVoltage"))
            fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical.forwardVoltage"},
                 "real diode '" + name + "': electrical.forwardVoltage missing");
        electrical.erase("numberOfElements");
    }
    json components = json::array();
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> netEps;
    for (const auto& d : t.diodes) {
        components.push_back(json{{"name", d.atom},
                                  {"data", fidelity.is_real() ? make_diode_atom(electrical)
                                                              : seed_atom(peas, "diode", name)}});
        netEps[d.anode].push_back({d.atom, "anode"});
        netEps[d.cathode].push_back({d.atom, "cathode"});
    }
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> nets;
    for (const auto& p : t.ports) nets.push_back({p, netEps.at(p)});
    return build_leaf(name, t.ports, components, nets);
}

// ── BJT ─────────────────────────────────────────────────────────────────────────────────────────

json bjt_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    const json& bjt = peas.at("semiconductor").at("bjt");
    json atom;
    if (fidelity.is_real()) {
        bjt.get<Bjt>();   // validate structure
        const json* ds = datasheet_info(bjt);
        const std::string P = "manufacturerInfo.datasheetInfo.";
        if (!ds) fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo"},
                      "real bjt '" + name + "': manufacturerInfo.datasheetInfo missing");
        if (ds->contains("dies"))
            fail(SasErrorReason::PerDieElectricalNotLowerable, {P + "electrical"},
                 "bjt '" + name + "' is described per die (dies[]); a single-transistor leaf cannot pick a die");
        std::vector<std::string> missing;
        if (!ds->at("part").contains("subType")) missing.push_back(P + "part.subType");
        if (!ds->contains("electrical") || !ds->at("electrical").contains("dcCurrentGain"))
            missing.push_back(P + "electrical.dcCurrentGain");
        if (!missing.empty())
            fail(SasErrorReason::MissingField, missing,
                 "real bjt '" + name + "' cannot be modelled without " + join(missing));
        PEAS::resolve_dimensional_values(ds->at("electrical").at("dcCurrentGain"));   // throws when empty
        auto& m = atom["semiconductor"]["bjt"]["manufacturerInfo"];
        m["name"] = bjt.at("manufacturerInfo").at("name");
        m["datasheetInfo"]["part"] = ds->at("part");
        m["datasheetInfo"]["electrical"] = ds->at("electrical");
        atom["inputs"]["designRequirements"]["deviceType"] = "bjt";
    } else {
        // Seed: the transistor the design asks for. Polarity and the minimum gain define it; nothing else
        // is assumed.
        const json* dr = nullptr;
        if (peas.contains("inputs") && peas.at("inputs").is_object()
            && peas.at("inputs").contains("designRequirements"))
            dr = &peas.at("inputs").at("designRequirements");
        std::vector<std::string> missing;
        if (!dr || !dr->contains("polarity")) missing.push_back("inputs.designRequirements.polarity");
        if (!dr || !dr->contains("minimumDcCurrentGain"))
            missing.push_back("inputs.designRequirements.minimumDcCurrentGain");
        if (!missing.empty())
            fail(SasErrorReason::MissingField, missing,
                 "seed bjt '" + name + "' cannot be modelled without " + join(missing));
        atom["semiconductor"]["bjt"] = json::object();
        auto& adr = atom["inputs"]["designRequirements"];
        adr["deviceType"] = "bjt";
        adr["polarity"] = dr->at("polarity");
        adr["minimumDcCurrentGain"] = dr->at("minimumDcCurrentGain");
    }
    json components = json::array({json{{"name", "Q"}, {"data", atom}}});
    return build_leaf(name, {"collector", "base", "emitter"}, components,
                      {{"collector", {{"Q", "collector"}}}, {"base", {{"Q", "base"}}}, {"emitter", {{"Q", "emitter"}}}});
}

// ── Optocoupler (transistor output) ────────────────────────────────────────────────────────────

json optocoupler_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    const json& opto = peas.at("semiconductor").at("optocoupler");
    const std::string P = "manufacturerInfo.datasheetInfo.electrical.";
    const std::vector<std::string> needed = {"inputForwardVoltage", "inputForwardVoltageCurrent",
                                             "currentTransferRatio", "saturationVoltage",
                                             "saturationVoltageCollectorCurrent"};
    if (!fidelity.is_real()) {
        std::vector<std::string> f;
        for (const auto& k : needed) f.push_back(P + k);
        fail(SasErrorReason::MissingField, f,
             "optocoupler '" + name + "' has no ideal realization: bind a part whose record states " + join(f));
    }
    opto.get<Optocoupler>();   // validate structure
    const json* ds = datasheet_info(opto);
    if (!ds) fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo"},
                  "real optocoupler '" + name + "': manufacturerInfo.datasheetInfo missing");
    const json& part = ds->at("part");
    if (!part.contains("subType"))
        fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.part.subType"},
             "optocoupler '" + name + "' does not state its output stage (part.subType)");
    const std::string sub = part.at("subType").get<std::string>();
    if (sub != "phototransistor" && sub != "photodarlington")
        fail(SasErrorReason::UnsupportedConfiguration, {"manufacturerInfo.datasheetInfo.part.subType"},
             "optocoupler '" + name + "' output '" + sub + "' has no leaf (phototransistor/photodarlington only)");
    const json& el = ds->at("electrical");
    if (el.contains("numberOfChannels") && el.at("numberOfChannels").get<int>() != 1)
        fail(SasErrorReason::UnsupportedConfiguration, {P + "numberOfChannels"},
             "optocoupler '" + name + "' has " + std::to_string(el.at("numberOfChannels").get<int>()) +
             " channels; the leaf models one");
    std::vector<std::string> missing;
    for (const auto& k : needed) if (!el.contains(k)) missing.push_back(P + k);
    if (!missing.empty())
        fail(SasErrorReason::MissingField, missing,
             "optocoupler '" + name + "' cannot be modelled without " + join(missing));
    const double vf    = PEAS::resolve_dimensional_values(el.at("inputForwardVoltage"));
    const double ifTest = el.at("inputForwardVoltageCurrent").get<double>();
    // optocoupler.json: CTR = I_C / I_F as a FRACTION (100 % = 1.0); used as stored, no unit guessing.
    const double ctr   = PEAS::resolve_dimensional_values(el.at("currentTransferRatio"));
    const double vce   = PEAS::resolve_dimensional_values(el.at("saturationVoltage"));
    const double icSat = el.at("saturationVoltageCollectorCurrent").get<double>();
    if (!(vf > 0) || !(ifTest > 0) || !(ctr > 0) || !(vce > 0) || !(icSat > 0))
        fail(SasErrorReason::MissingField, {P + "inputForwardVoltage", P + "currentTransferRatio", P + "saturationVoltage"},
             "optocoupler '" + name + "' has a non-positive Vf / I_F / CTR / Vce(sat) / Ic(sat)");

    json led;
    led["forwardVoltage"] = vf;
    led["forwardVoltageAt"] = ifTest;

    // Collector current: the CTR-scaled LED current, limited in saturation by the Vce(sat)-at-Ic(sat)
    // conductance. i(sp,sn) is the LED current through the 0 V sense the CIAS emitter synthesizes between
    // the atom's own pins sp and sn (own-pin form: the leaf's atoms are renamed when inlined, so a sibling
    // reference i(<designator>) would not survive the assembly).
    json ctrl;
    ctrl["behavioral"]["nature"] = "controlled";
    ctrl["behavioral"]["output"] = json{
        {"quantity", "current"},
        {"across", json::array({"c", "e"})},
        {"expression", "min(" + num(ctr) + "*i(sp,sn),max(v(c,e),0)*" + num(icSat / vce) + ")"}};
    ctrl["inputs"]["designRequirements"] = json::object();   // PEAS-native behavioral seed

    json components = json::array({json{{"name", "LED"}, {"data", make_diode_atom(led)}},
                                   json{{"name", "CTR"}, {"data", ctrl}}});
    return build_leaf(name, {"anode", "cathode", "collector", "emitter"}, components,
                      {{"anode", {{"LED", "anode"}}},
                       {"led_k", {{"LED", "cathode"}, {"CTR", "sp"}}},
                       {"cathode", {{"CTR", "sn"}}},
                       {"collector", {{"CTR", "c"}}},
                       {"emitter", {{"CTR", "e"}}}});
}

} // namespace

json sas_to_cias(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    if (fidelity.origin == PEAS::Fidelity::Origin::MKF_MODEL)
        fail(SasErrorReason::OriginNotSupported, {}, "MKF_MODEL origin is only valid for MAS (magnetic)");
    if (!peas.contains("semiconductor"))
        fail(SasErrorReason::MissingField, {"semiconductor"}, "not a semiconductor PEAS document");
    const auto& semi = peas.at("semiconductor");
    if (semi.contains("mosfet")) return mosfet_leaf(peas, fidelity, name);
    if (semi.contains("diode"))
        return is_multi_diode(semi.at("diode")) ? multi_diode_leaf(peas, fidelity, name)
                                                : diode_leaf(peas, fidelity, name);
    if (semi.contains("bjt"))         return bjt_leaf(peas, fidelity, name);
    if (semi.contains("optocoupler")) return optocoupler_leaf(peas, fidelity, name);
    fail(SasErrorReason::UnsupportedConfiguration, {},
         "only mosfet/diode/bjt/optocoupler are lowered (igbt = Phase 3; module lowering not implemented)");
}

std::vector<std::string> leaf_ports(const json& peas) {
    if (!peas.contains("semiconductor"))
        fail(SasErrorReason::MissingField, {"semiconductor"}, "not a semiconductor PEAS document");
    const auto& semi = peas.at("semiconductor");
    if (semi.contains("mosfet")) return {"drain", "gate", "source"};
    if (semi.contains("bjt")) return {"collector", "base", "emitter"};
    if (semi.contains("optocoupler")) return {"anode", "cathode", "collector", "emitter"};
    if (semi.contains("diode")) {
        const json& d = semi.at("diode");
        if (is_multi_diode(d)) return multi_diode_topology(d, "diode").ports;
        return {"anode", "cathode"};
    }
    fail(SasErrorReason::UnsupportedConfiguration, {}, "no leaf for this semiconductor");
}

std::string leaf_port_for_pin(const json& peas, const std::string& pin) {
    const std::vector<std::string> ports = leaf_ports(peas);
    for (const auto& p : ports) if (p == pin) return pin;

    const auto& semi = peas.at("semiconductor");
    const json* dev = nullptr;
    std::string kind;
    for (const char* k : {"mosfet", "diode", "bjt", "optocoupler"})
        if (semi.contains(k)) { dev = &semi.at(k); kind = k; break; }
    const std::string F = "manufacturerInfo.datasheetInfo.mechanical.pinout";
    const json* ds = datasheet_info(*dev);
    if (!ds || !ds->contains("mechanical") || !ds->at("mechanical").contains("pinout"))
        fail(SasErrorReason::PinoutRequired, {F},
             kind + " pin '" + pin + "' is not a leaf port (" + join(ports) + ") and the record has no "
             "mechanical.pinout to map a package pin number onto one");
    const json& pinout = ds->at("mechanical").at("pinout");
    std::map<std::string, std::vector<std::string>> byFunction;   // function -> pin designators
    std::string function;
    for (const auto& e : pinout) {
        const std::string pn = e.at("pin").get<std::string>(), fn = e.at("function").get<std::string>();
        byFunction[fn].push_back(pn);
        if (pn == pin) function = fn;
    }
    if (function.empty())
        fail(SasErrorReason::UnknownPin, {F}, kind + " pin '" + pin + "' is neither a leaf port (" + join(ports) +
             ") nor a pin of the record's mechanical.pinout");
    auto inconsistent = [&](const std::string& why) -> std::string {
        fail(SasErrorReason::PinoutInconsistent, {F},
             kind + " pin '" + pin + "' (pinout function '" + function + "'): " + why);
    };

    std::string conn;
    if (kind == "diode" && is_multi_diode(*dev))
        conn = ds->at("part").at("internalConnection").get<std::string>();
    if (conn.empty()) {
        // Single-role leaves: each port is exactly one pinout function (several pins of one function, e.g. a
        // TO-220 drain pin and its tab, are the same node).
        for (const auto& p : ports) if (p == function) return p;
        return inconsistent("no leaf port (" + join(ports) + ") has this function");
    }
    // Ascending designator order (numeric when both are numbers).
    auto ordered = [](std::vector<std::string> v) {
        std::sort(v.begin(), v.end(), [](const std::string& a, const std::string& b) {
            const bool na = !a.empty() && std::all_of(a.begin(), a.end(), ::isdigit);
            const bool nb = !b.empty() && std::all_of(b.begin(), b.end(), ::isdigit);
            if (na && nb) return std::stoll(a) < std::stoll(b);
            return a < b;
        });
        return v;
    };
    auto count = [&](const char* fn) { return byFunction.count(fn) ? byFunction.at(fn).size() : size_t(0); };
    if (conn == "commonCathode" || conn == "commonAnode") {
        const char* shared = conn == "commonCathode" ? "cathode" : "anode";
        const char* split  = conn == "commonCathode" ? "anode" : "cathode";
        if (function == shared) return shared;
        if (function == split) {
            if (count(split) != 2)
                return inconsistent("a " + conn + " dual has two " + split + " pins, the pinout lists " +
                                    std::to_string(count(split)));
            const auto o = ordered(byFunction.at(split));
            return std::string(split) + (o[0] == pin ? "1" : "2");
        }
        return inconsistent("a " + conn + " dual has only anode and cathode pins");
    }
    if (conn == "series") {
        if ((function == "anode" || function == "cathode") && count(function.c_str()) == 1) return function;
        return inconsistent("a series dual's middle pin has no function in the PEAS pin vocabulary, so only a "
                            "single anode pin and a single cathode pin can be mapped; use the leaf port names");
    }
    return inconsistent("a '" + conn + "' package cannot be mapped from pin functions (the vocabulary cannot pair "
                        "an anode with its cathode or name an AC / DC terminal); use the leaf port names (" +
                        join(ports) + ")");
}

} // namespace SAS
