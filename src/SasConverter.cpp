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
const json* datasheet_info(const json& dev);   // defined below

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

// ── DATASHEET curves (ABT #3021 WP0 A part 2) ─────────────────────────────────────────────────────────

const std::string CURVES = "manufacturerInfo.datasheetInfo.curves.";

// The refusal reasons of one curve slot.
struct CurveReasons { SasErrorReason missing, family, invalid; };

// One curve slot of a datasheetInfo: absent -> refused `missing`; a curve family (PEAS curveOrFamily array
// branch) -> refused `family` (no schema field marks which member to use, so the lowering does not pick one);
// a curve with unequal or short xData/yData or non-finite values -> refused `invalid`.
struct XY { std::vector<double> x, y; };
XY read_curve(const json& ds, const char* slot, const CurveReasons& r, const std::string& name) {
    const std::string field = CURVES + slot;
    if (!ds.contains("curves") || !ds.at("curves").is_object() || !ds.at("curves").contains(slot)
        || ds.at("curves").at(slot).is_null())
        fail(r.missing, {field}, "'" + name + "' states no " + field);
    const json& c = ds.at("curves").at(slot);
    if (c.is_array())
        fail(r.family, {field}, "'" + name + "' states " + field + " as a family of " + std::to_string(c.size()) +
             " curves; no schema field marks the member to lower, so none is picked");
    if (!c.is_object() || !c.contains("xData") || !c.contains("yData") || !c.at("xData").is_array()
        || !c.at("yData").is_array())
        fail(r.invalid, {field}, "'" + name + "' " + field + " has no xData/yData arrays");
    XY xy;
    for (const auto& v : c.at("xData")) {
        if (!v.is_number()) fail(r.invalid, {field}, "'" + name + "' " + field + " has a non-numeric xData entry");
        xy.x.push_back(v.get<double>());
    }
    for (const auto& v : c.at("yData")) {
        if (!v.is_number()) fail(r.invalid, {field}, "'" + name + "' " + field + " has a non-numeric yData entry");
        xy.y.push_back(v.get<double>());
    }
    if (xy.x.size() != xy.y.size() || xy.x.size() < 2)
        fail(r.invalid, {field}, "'" + name + "' " + field + " needs at least two (x, y) points of equal length (" +
             std::to_string(xy.x.size()) + " x, " + std::to_string(xy.y.size()) + " y)");
    for (size_t k = 0; k < xy.x.size(); ++k) {
        if (!std::isfinite(xy.x[k]) || !std::isfinite(xy.y[k]))
            fail(r.invalid, {field}, "'" + name + "' " + field + " point " + std::to_string(k) + " is not finite");
        if (k > 0 && !(xy.x[k] > xy.x[k - 1]))
            fail(r.invalid, {field}, "'" + name + "' " + field + " x values are not strictly ascending at point " +
                 std::to_string(k));
    }
    return xy;
}

// Vf + Rd by ordinary least squares of V on I over every point (equal weights). Points must span two currents.
LinearDiodeFit fit_vf_rd(const std::vector<double>& i, const std::vector<double>& v, const std::string& field,
                         const std::string& name) {
    const double n = static_cast<double>(i.size());
    double si = 0, sv = 0, sii = 0, siv = 0;
    for (size_t k = 0; k < i.size(); ++k) { si += i[k]; sv += v[k]; sii += i[k] * i[k]; siv += i[k] * v[k]; }
    const double den = n * sii - si * si;
    const double rd = (n * siv - si * sv) / den;
    const double vf = (sv - rd * si) / n;
    if (!std::isfinite(rd) || !std::isfinite(vf) || !(vf > 0.0) || !(rd > 0.0))
        fail(SasErrorReason::DiodeFitNotPhysical, {field},
             "'" + name + "' " + field + ": the least-squares Vf + Rd line has Vf = " + num(vf) + " V, Rd = " +
             num(rd) + " Ohm (both must be > 0)");
    double ss = 0;
    for (size_t k = 0; k < i.size(); ++k) { const double e = v[k] - (vf + rd * i[k]); ss += e * e; }
    return LinearDiodeFit{vf, rd, *std::min_element(i.begin(), i.end()), *std::max_element(i.begin(), i.end()),
                          std::sqrt(ss / n), i.size()};
}

// The forward curve of a discrete diode (D11): I_F [A] -> V_F [V], currents > 0 and strictly ascending, V_F > 0.
XY diode_forward_curve(const json& ds, const std::string& name) {
    const CurveReasons r{SasErrorReason::DiodeCurveMissing, SasErrorReason::DiodeCurveFamilyNeedsSelection,
                         SasErrorReason::DiodeCurveInvalid};
    XY c = read_curve(ds, "forwardVoltageVsCurrent", r, name);
    for (size_t k = 0; k < c.x.size(); ++k)
        if (!(c.x[k] > 0.0) || !(c.y[k] > 0.0))
            fail(r.invalid, {CURVES + "forwardVoltageVsCurrent"},
                 "'" + name + "' forwardVoltageVsCurrent point " + std::to_string(k) + " has I_F or V_F <= 0");
    return c;
}

json curve_json(const std::vector<double>& x, const std::vector<double>& y, const char* xl, const char* yl,
                const json* conditions) {
    json c{{"xLabel", xl}, {"xData", x}, {"yLabel", yl}, {"yData", y}};
    if (conditions) c["conditions"] = *conditions;
    return c;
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

// The PEAS behavioral piecewiseLinearCharge atom (PEAS peas.json, nature piecewiseLinearCharge; pins 1, 2).
json make_pwl_charge_atom(const std::vector<std::pair<double, double>>& vq) {
    json points = json::array();
    for (const auto& [v, q] : vq) points.push_back(json{{"voltage", v}, {"charge", q}});
    return json{{"behavioral", {{"nature", "piecewiseLinearCharge"}, {"points", points}}},
                {"inputs", {{"designRequirements", json::object()}}}};
}

// DATASHEET Coss and body diode of a MOSFET (see SasConverter.hpp). Fills out.coss / out.bodyDiode and returns
// the two atoms (Coss, Dbody).
std::pair<json, json> mosfet_parasitics(const json& ds, const std::string& name, SasLowering& out) {
    // Coss curve: V_DS [V] -> C_oss [F]
    const CurveReasons cr{SasErrorReason::CossCurveMissing, SasErrorReason::CossCurveFamilyNeedsSelection,
                          SasErrorReason::CossCurveInvalid};
    const std::string cossField = CURVES + "cossVsVds";
    const XY coss = read_curve(ds, "cossVsVds", cr, name);
    if (coss.x.front() < 0.0)
        fail(SasErrorReason::CossCurveInvalid, {cossField},
             "'" + name + "' cossVsVds starts at " + num(coss.x.front()) + " V, below 0 V");
    if (coss.x.front() > 1.0)
        fail(SasErrorReason::CossCurveStartsAbove1V, {cossField},
             "'" + name + "' cossVsVds starts at " + num(coss.x.front()) + " V, above the 1 V limit (D10)");
    for (size_t k = 0; k < coss.y.size(); ++k)
        if (coss.y[k] < 0.0)
            fail(SasErrorReason::CossCurveInvalid, {cossField},
                 "'" + name + "' cossVsVds point " + std::to_string(k) + " has a negative capacitance");

    // Body diode curve: V_SD [V] -> I_SD [A]
    const CurveReasons br{SasErrorReason::BodyDiodeCurveMissing, SasErrorReason::BodyDiodeCurveFamilyNeedsSelection,
                          SasErrorReason::BodyDiodeCurveInvalid};
    const std::string bdField = CURVES + "bodyDiodeVf";
    const XY bd = read_curve(ds, "bodyDiodeVf", br, name);
    for (size_t k = 0; k < bd.y.size(); ++k)
        if (!(bd.y[k] > 0.0) || !(bd.x[k] > 0.0))
            fail(SasErrorReason::BodyDiodeCurveInvalid, {bdField},
                 "'" + name + "' bodyDiodeVf point " + std::to_string(k) + " has V_SD or I_SD <= 0");
    const std::string iratedField = "manufacturerInfo.datasheetInfo.electrical.bodyDiodeContinuousCurrent";
    const json& el = ds.at("electrical");
    if (!el.contains("bodyDiodeContinuousCurrent") || !el.at("bodyDiodeContinuousCurrent").is_number())
        fail(SasErrorReason::MissingField, {iratedField},
             "'" + name + "' states no electrical.bodyDiodeContinuousCurrent, the I_rated of v_min = -(Vf + Rd*I_rated)");
    const double iRated = el.at("bodyDiodeContinuousCurrent").get<double>();
    if (!(iRated > 0.0) || !std::isfinite(iRated))
        fail(SasErrorReason::MissingField, {iratedField},
             "'" + name + "' electrical.bodyDiodeContinuousCurrent is not a positive current");
    const LinearDiodeFit fit = fit_vf_rd(bd.y, bd.x, bdField, name);
    const double vClamp = fit.forwardVoltage + fit.resistance * iRated;

    // Q(v) at the curve's own voltages, trapezoidal; then the D39 breakpoint below.
    std::vector<std::pair<double, double>> vq;
    vq.reserve(coss.x.size() + 1);
    double q = 0.0;
    const double c0 = 0.5 * (coss.y[0] + coss.y[1]);   // the first segment's capacitance
    const double vMin = -vClamp;
    vq.emplace_back(vMin, -c0 * (coss.x[0] - vMin));     // Q(v_1) = 0
    for (size_t k = 0; k < coss.x.size(); ++k) {
        if (k > 0) q += 0.5 * (coss.y[k - 1] + coss.y[k]) * (coss.x[k] - coss.x[k - 1]);
        vq.emplace_back(coss.x[k], q);
    }
    out.coss = CossLowering{coss.x.front() == 0.0 ? CossChargeCoverage::FROM_ZERO
                                                  : CossChargeCoverage::UNKNOWN_BELOW_FIRST_POINT,
                            coss.x.front(), coss.x.back(), CossBelowZeroModel::LINEAR_FIRST_SEGMENT, vMin, c0, iRated};
    out.bodyDiode = fit;

    // The body diode atom: the fitted line at I_rated (the point v_min is built from), and the curve itself.
    json bel;
    bel["forwardVoltage"] = vClamp;
    bel["forwardVoltageAt"] = iRated;
    json dbody = make_diode_atom(bel);
    const json& bdc = ds.at("curves").at("bodyDiodeVf");
    dbody["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["curves"]["forwardVoltageVsCurrent"] =
        curve_json(bd.y, bd.x, "Forward current [A]", "Forward voltage [V]",
                   bdc.contains("conditions") ? &bdc.at("conditions") : nullptr);
    return {make_pwl_charge_atom(vq), dbody};
}

json mosfet_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name, SasLowering& out) {
    json switchAtom;
    std::optional<std::pair<json, json>> parasitics;   // (Coss, Dbody) atoms of a real part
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
        switchAtom = make_mosfet_atom(ron, vth);
        parasitics = mosfet_parasitics(*datasheet_info(peas.at("semiconductor").at("mosfet")), name, out);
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
    if (parasitics) {
        components.push_back(json{{"name", "Coss"}, {"data", parasitics->first}});
        drainEps.push_back(json{{"component", "Coss"}, {"pin", "1"}});
        sourceEps.push_back(json{{"component", "Coss"}, {"pin", "2"}});
        components.push_back(json{{"name", "Dbody"}, {"data", parasitics->second}});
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

// D11: a DATASHEET diode needs its V_F(I_F) curve. Fits Vf + Rd into out.diode and returns the curve as the diode
// atom carries it (datasheetInfo.curves.forwardVoltageVsCurrent, as the record states it).
json diode_curve_for_atom(const json& ds, const std::string& name, SasLowering& out) {
    const XY c = diode_forward_curve(ds, name);
    out.diode = fit_vf_rd(c.x, c.y, CURVES + "forwardVoltageVsCurrent", name);
    return ds.at("curves").at("forwardVoltageVsCurrent");
}

json diode_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name, SasLowering& out) {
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
        atom["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["curves"]["forwardVoltageVsCurrent"] =
            diode_curve_for_atom(*datasheet_info(peas.at("semiconductor").at("diode")), name, out);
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

json multi_diode_leaf(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name, SasLowering& out) {
    const json& diode = peas.at("semiconductor").at("diode");
    const MultiDiodeTopology& t = multi_diode_topology(diode, name);
    // The per-diode electrical block: the record's (it describes ONE diode of the package, per the
    // schema), or none for the ideal leaf. The count is the leaf's structure, not an atom field.
    json electrical;   // real: the per-diode datasheet block; ideal: none (each diode is a seed_atom)
    std::optional<json> curve;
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
        // The package-level curve describes one diode, as the electrical block does.
        curve = diode_curve_for_atom(ds, name, out);
    }
    json diodeAtom = make_diode_atom(electrical);
    if (curve)
        diodeAtom["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["curves"]["forwardVoltageVsCurrent"] = *curve;
    json components = json::array();
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> netEps;
    for (const auto& d : t.diodes) {
        components.push_back(json{{"name", d.atom},
                                  {"data", fidelity.is_real() ? diodeAtom : seed_atom(peas, "diode", name)}});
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

SasLowering sas_lower(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    if (fidelity.origin == PEAS::Fidelity::Origin::MKF_MODEL)
        fail(SasErrorReason::OriginNotSupported, {}, "MKF_MODEL origin is only valid for MAS (magnetic)");
    if (!peas.contains("semiconductor"))
        fail(SasErrorReason::MissingField, {"semiconductor"}, "not a semiconductor PEAS document");
    const auto& semi = peas.at("semiconductor");
    SasLowering out;
    if (semi.contains("mosfet")) out.leaf = mosfet_leaf(peas, fidelity, name, out);
    else if (semi.contains("diode"))
        out.leaf = is_multi_diode(semi.at("diode")) ? multi_diode_leaf(peas, fidelity, name, out)
                                                    : diode_leaf(peas, fidelity, name, out);
    else if (semi.contains("bjt"))         out.leaf = bjt_leaf(peas, fidelity, name);
    else if (semi.contains("optocoupler")) out.leaf = optocoupler_leaf(peas, fidelity, name);
    else
        fail(SasErrorReason::UnsupportedConfiguration, {},
             "only mosfet/diode/bjt/optocoupler are lowered (igbt = Phase 3; module lowering not implemented)");
    return out;
}

json sas_to_cias(const json& peas, const PEAS::Fidelity& fidelity, const std::string& name) {
    return sas_lower(peas, fidelity, name).leaf;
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
