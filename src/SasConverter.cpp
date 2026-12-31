#include "SasConverter.hpp"
#include "SAS.hpp"        // quicktype-generated typed structs (build/SAS.hpp)
#include "Dimension.hpp"  // PEAS::resolve_dimensional_values
#include "DimensionJson.hpp"  // PEAS::resolve_dimensional_values (json overload)

#include <array>
#include <stdexcept>
#include <optional>
#include <variant>
#include <limits>
#include <map>
#include <set>
#include <sstream>

namespace SAS {

using nlohmann::json;

namespace {

// The ideal (REQUIREMENTS) diode is a PEAS requirements seed (seed_atom below), with no electrical block; the CIAS
// emitter realizes it as MKF's ideal diode `.model DIDEAL D(IS=1e-14 RS=1e-6)` (ABT #3046).
// The ideal (REQUIREMENTS) switch has no default values (Alf 2026-12-03): a BOUND MOSFET's atom is its record, so it
// is simulated with its own datasheet R_DS(on) / V_GS(th); a BARE MOSFET's atom is the requirements seed, which states
// inputs.designRequirements.onResistance and gateThresholdVoltage (refused with MissingField otherwise).

json pin_port_net(const std::string& net, const std::string& comp,
                  const std::string& pin, const std::string& port) {
    json endpoints = json::array();
    endpoints.push_back(json{{"component", comp}, {"pin", pin}});
    endpoints.push_back(json{{"port", port}});
    return json{{"name", net}, {"endpoints", endpoints}};
}

const json* datasheet_info(const json& dev);   // defined below
json build_leaf(const std::string& name, const std::vector<std::string>& ports, json components,
               const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>& nets);   // defined below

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

// ── DATASHEET curves (ABT #3021 WP0 A part 2; decisions of 2026-12-08) ─────────────────────────────────────────

const std::string CURVES = "manufacturerInfo.datasheetInfo.curves.";

// The refusal reasons of one curve slot (absent, malformed).
struct CurveReasons { SasErrorReason missing, invalid; };

struct XY { std::vector<double> x, y; };

// One curve object: xData/yData of equal length >= 2, finite, x strictly ascending; else refused `invalid`.
XY parse_curve(const json& c, const std::string& field, SasErrorReason invalid, const std::string& name) {
    if (!c.is_object() || !c.contains("xData") || !c.contains("yData") || !c.at("xData").is_array()
        || !c.at("yData").is_array())
        fail(invalid, {field}, "'" + name + "' " + field + " has no xData/yData arrays");
    XY xy;
    for (const auto& v : c.at("xData")) {
        if (!v.is_number()) fail(invalid, {field}, "'" + name + "' " + field + " has a non-numeric xData entry");
        xy.x.push_back(v.get<double>());
    }
    for (const auto& v : c.at("yData")) {
        if (!v.is_number()) fail(invalid, {field}, "'" + name + "' " + field + " has a non-numeric yData entry");
        xy.y.push_back(v.get<double>());
    }
    if (xy.x.size() != xy.y.size() || xy.x.size() < 2)
        fail(invalid, {field}, "'" + name + "' " + field + " needs at least two (x, y) points of equal length (" +
             std::to_string(xy.x.size()) + " x, " + std::to_string(xy.y.size()) + " y)");
    for (size_t k = 0; k < xy.x.size(); ++k) {
        if (!std::isfinite(xy.x[k]) || !std::isfinite(xy.y[k]))
            fail(invalid, {field}, "'" + name + "' " + field + " point " + std::to_string(k) + " is not finite");
        if (k > 0 && !(xy.x[k] > xy.x[k - 1]))
            fail(invalid, {field}, "'" + name + "' " + field + " x values are not strictly ascending at point " +
                 std::to_string(k));
    }
    return xy;
}

// y(x) on the curve's own linear interpolation; x must lie in [x.front(), x.back()].
double interp(const XY& c, double x) {
    auto it = std::upper_bound(c.x.begin(), c.x.end(), x);
    if (it == c.x.begin()) return c.y.front();
    if (it == c.x.end()) return c.y.back();
    const size_t k = static_cast<size_t>(it - c.x.begin());
    const double w = (x - c.x[k - 1]) / (c.x[k] - c.x[k - 1]);
    return c.y[k - 1] + w * (c.y[k] - c.y[k - 1]);
}

// The temperature a curve states [degC]: conditions.junctionTemperature or conditions.temperature (equal if both).
// nullopt when it states neither; `ambiguous` set when it states two different ones.
std::optional<double> stated_temperature(const json& c, bool& ambiguous) {
    ambiguous = false;
    if (!c.is_object() || !c.contains("conditions") || !c.at("conditions").is_object()) return std::nullopt;
    const json& k = c.at("conditions");
    std::optional<double> tj, t;
    if (k.contains("junctionTemperature") && k.at("junctionTemperature").is_number())
        tj = k.at("junctionTemperature").get<double>();
    if (k.contains("temperature") && k.at("temperature").is_number()) t = k.at("temperature").get<double>();
    if (tj && t && *tj != *t) { ambiguous = true; return std::nullopt; }
    return tj ? tj : t;
}

struct SelectedCurve { XY xy; CurveSelection selection; };

// One curve slot of a datasheetInfo at the request's junction temperature (decision 2026-12-08, "Curve families").
SelectedCurve select_curve(const json& ds, const char* slot, const CurveReasons& r, const std::string& name,
                           double tj) {
    const std::string field = CURVES + slot;
    if (!ds.contains("curves") || !ds.at("curves").is_object() || !ds.at("curves").contains(slot)
        || ds.at("curves").at(slot).is_null())
        fail(r.missing, {field}, "'" + name + "' states no " + field);
    const json& c = ds.at("curves").at(slot);
    if (!c.is_array()) {
        bool amb = false;
        const auto t = stated_temperature(c, amb);
        return {parse_curve(c, field, r.invalid, name), CurveSelection{CurveSource::SINGLE_CURVE, t, {}, {}}};
    }
    std::vector<std::pair<double, XY>> members;
    for (size_t k = 0; k < c.size(); ++k) {
        bool amb = false;
        const auto t = stated_temperature(c.at(k), amb);
        if (!t)
            fail(SasErrorReason::CurveFamilyTemperatureNotStated, {field},
                 "'" + name + "' " + field + " member " + std::to_string(k) +
                 (amb ? " states two different temperatures" : " states no temperature") +
                 " (conditions.junctionTemperature / conditions.temperature)");
        members.emplace_back(*t, parse_curve(c.at(k), field, r.invalid, name));
    }
    std::sort(members.begin(), members.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t k = 1; k < members.size(); ++k)
        if (members[k].first == members[k - 1].first)
            fail(SasErrorReason::CurveFamilyMembersAmbiguous, {field},
                 "'" + name + "' " + field + " has two members at " + num(members[k].first) + " degC");
    if (!std::isfinite(tj) || tj < members.front().first || tj > members.back().first)
        fail(SasErrorReason::CurveFamilyTemperatureOutsideRange, {field},
             "'" + name + "' " + field + " is measured at " + num(members.front().first) + " .. " +
             num(members.back().first) + " degC; the junction temperature " + num(tj) + " degC is outside");
    for (const auto& [t, xy] : members)
        if (t == tj) return {xy, CurveSelection{CurveSource::FAMILY_MEMBER, t, {}, {}}};
    size_t u = 1;
    while (members[u].first < tj) ++u;
    const auto& [ta, a] = members[u - 1];
    const auto& [tb, b] = members[u];
    const double lo = std::max(a.x.front(), b.x.front()), hi = std::min(a.x.back(), b.x.back());
    std::vector<double> grid;
    for (const XY* m : {&a, &b})
        for (double x : m->x) if (x >= lo && x <= hi) grid.push_back(x);
    std::sort(grid.begin(), grid.end());
    grid.erase(std::unique(grid.begin(), grid.end()), grid.end());
    if (grid.size() < 2)
        fail(SasErrorReason::CurveFamilyMembersDoNotOverlap, {field},
             "'" + name + "' " + field + " members at " + num(ta) + " and " + num(tb) +
             " degC share no x range to interpolate on");
    const double w = (tj - ta) / (tb - ta);
    XY out;
    out.x = grid;
    for (double x : grid) out.y.push_back((1.0 - w) * interp(a, x) + w * interp(b, x));
    return {out, CurveSelection{CurveSource::FAMILY_INTERPOLATED, tj, ta, tb}};
}

// Vf + Rd (decision 2026-12-08): least squares of V on I over the curve (x = I, y = V) resampled at
// FIT_RESAMPLE_POINTS currents uniformly spaced on [FIT_RANGE_LOW_FRACTION * iRated, iRated].
LinearDiodeFit fit_vf_rd(const SelectedCurve& sc, double iRated, FitCurrentSource src, const std::string& field,
                         const std::string& name) {
    const XY& c = sc.xy;
    const double lo = FIT_RANGE_LOW_FRACTION * iRated, hi = iRated;
    if (c.x.front() > lo || c.x.back() < hi)
        fail(SasErrorReason::FitRangeNotCovered, {field},
             "'" + name + "' " + field + " covers " + num(c.x.front()) + " .. " + num(c.x.back()) +
             " A; the Vf + Rd fit needs " + num(lo) + " .. " + num(hi) + " A");
    const size_t n = FIT_RESAMPLE_POINTS;
    std::vector<double> i(n), v(n);
    for (size_t k = 0; k < n; ++k) {
        i[k] = lo + (hi - lo) * static_cast<double>(k) / static_cast<double>(n - 1);
        v[k] = interp(c, i[k]);
    }
    const double nd = static_cast<double>(n);
    double si = 0, sv = 0, sii = 0, siv = 0;
    for (size_t k = 0; k < n; ++k) { si += i[k]; sv += v[k]; sii += i[k] * i[k]; siv += i[k] * v[k]; }
    const double den = nd * sii - si * si;
    const double rd = (nd * siv - si * sv) / den;
    const double vf = (sv - rd * si) / nd;
    if (!std::isfinite(rd) || !std::isfinite(vf) || !(vf > 0.0) || !(rd > 0.0))
        fail(SasErrorReason::DiodeFitNotPhysical, {field},
             "'" + name + "' " + field + ": the least-squares Vf + Rd line has Vf = " + num(vf) + " V, Rd = " +
             num(rd) + " Ohm (both must be > 0)");
    double ss = 0;
    for (size_t k = 0; k < n; ++k) { const double e = v[k] - (vf + rd * i[k]); ss += e * e; }
    return LinearDiodeFit{vf, rd, lo, hi, iRated, src, std::sqrt(ss / nd), n, c.x.size(), sc.selection};
}

// The SPICE diode card (decision 10, 2026-12-08 evening; see DiodeCardFit in SasConverter.hpp): IS, N, RS of
// V = N Vt ln(1 + I/IS) + RS I by least squares on V over the Vf + Rd fit's samples, N bounded to
// [DIODE_CARD_N_MIN, DIODE_CARD_N_MAX] at the curve's junction temperature, RS >= 0. With I/IS >> 1 the law is
// V = a ln I + b + RS I (a = N Vt, b = -a ln IS), linear in (a, b, RS): a convex quadratic in a box, whose optimum is
// the best feasible one of the unconstrained optima on each face of the box (interior, a at either bound, RS = 0,
// both). The error bound is then checked on the exact law (with the 1 +).
DiodeCardFit fit_diode_card(const SelectedCurve& sc, double iRated, FitCurrentSource src, double requestTj,
                            const std::string& field, const std::string& name) {
    const XY& c = sc.xy;
    const double lo = FIT_RANGE_LOW_FRACTION * iRated, hi = iRated;   // fit_vf_rd refused an uncovered range
    const size_t n = FIT_RESAMPLE_POINTS;
    std::vector<double> i(n), v(n), li(n);
    for (size_t k = 0; k < n; ++k) {
        i[k] = lo + (hi - lo) * static_cast<double>(k) / static_cast<double>(n - 1);
        v[k] = interp(c, i[k]);
        li[k] = std::log(i[k]);
    }
    const bool stated = sc.selection.temperature.has_value();
    const double tC = stated ? *sc.selection.temperature : requestTj;
    const double vt = BOLTZMANN_OVER_Q * (tC + 273.15);
    if (!(vt > 0.0) || !std::isfinite(vt))
        fail(SasErrorReason::DiodeCardFitNotPhysical, {field},
             "'" + name + "' " + field + ": the junction temperature " + num(tC) + " degC gives no thermal voltage");

    // Least squares of r = v - a*ln(i)*[a fixed] over the free columns among {ln i, 1, i}.
    struct Cand { double a, b, rs; };
    auto solve = [&](std::optional<double> aFixed, bool rsZero) -> std::optional<Cand> {
        std::vector<std::vector<double>> cols;
        if (!aFixed) cols.push_back(li);
        cols.push_back(std::vector<double>(n, 1.0));
        if (!rsZero) cols.push_back(i);
        const size_t m = cols.size();
        std::vector<double> rhs(n);
        for (size_t k = 0; k < n; ++k) rhs[k] = v[k] - (aFixed ? *aFixed * li[k] : 0.0);
        // Least squares by a QR factorisation (modified Gram-Schmidt): ln I and I are nearly collinear over one
        // decade, so the normal equations (condition number squared) would lose the digits IS = exp(-b/a) needs.
        std::vector<std::vector<double>> R(m, std::vector<double>(m, 0.0));
        for (size_t p = 0; p < m; ++p) {
            for (size_t q = 0; q < p; ++q) {
                double d = 0.0;
                for (size_t k = 0; k < n; ++k) d += cols[q][k] * cols[p][k];
                R[q][p] = d;
                for (size_t k = 0; k < n; ++k) cols[p][k] -= d * cols[q][k];
            }
            double nn = 0.0;
            for (size_t k = 0; k < n; ++k) nn += cols[p][k] * cols[p][k];
            nn = std::sqrt(nn);
            if (!(nn > 0.0)) return std::nullopt;
            R[p][p] = nn;
            for (size_t k = 0; k < n; ++k) cols[p][k] /= nn;
        }
        std::vector<double> x(m);
        for (size_t p = 0; p < m; ++p) {   // Q^T rhs, orthogonalised the same way
            double d = 0.0;
            for (size_t k = 0; k < n; ++k) d += cols[p][k] * rhs[k];
            for (size_t k = 0; k < n; ++k) rhs[k] -= d * cols[p][k];
            x[p] = d;
        }
        for (size_t p = m; p-- > 0;) {     // back substitution R x = Q^T rhs
            for (size_t q = p + 1; q < m; ++q) x[p] -= R[p][q] * x[q];
            x[p] /= R[p][p];
        }
        size_t at = 0;
        Cand cd{};
        cd.a = aFixed ? *aFixed : x[at++];
        cd.b = x[at++];
        cd.rs = rsZero ? 0.0 : x[at++];
        if (!std::isfinite(cd.a) || !std::isfinite(cd.b) || !std::isfinite(cd.rs)) return std::nullopt;
        return cd;
    };
    const double aMin = DIODE_CARD_N_MIN * vt, aMax = DIODE_CARD_N_MAX * vt;
    std::optional<Cand> best;
    double bestSs = 0.0;
    for (const std::optional<double>& af : {std::optional<double>(), std::optional<double>(aMin),
                                             std::optional<double>(aMax)})
        for (bool rz : {false, true}) {
            const auto cd = solve(af, rz);
            if (!cd) continue;
            // Feasible: N inside its bounds (a face's a is the bound itself), RS >= 0.
            if (cd->a < aMin || cd->a > aMax || cd->rs < 0.0) continue;
            double ss = 0.0;
            for (size_t k = 0; k < n; ++k) { const double e = v[k] - (cd->a * li[k] + cd->b + cd->rs * i[k]); ss += e * e; }
            if (!best || ss < bestSs) { best = cd; bestSs = ss; }
        }
    if (!best)
        fail(SasErrorReason::DiodeCardFitNotPhysical, {field},
             "'" + name + "' " + field + ": no card with N in [" + num(DIODE_CARD_N_MIN) + ", " +
             num(DIODE_CARD_N_MAX) + "] and RS >= 0 solves the least-squares fit");
    const double a = best->a;
    const double is = std::exp(-best->b / a);
    if (!(is > 0.0) || !std::isfinite(is))
        fail(SasErrorReason::DiodeCardFitNotPhysical, {field},
             "'" + name + "' " + field + ": the fitted IS = exp(" + num(-best->b / a) + ") A is not a positive "
             "finite number");
    double ss = 0.0, maxAbs = 0.0, maxRel = 0.0;
    for (size_t k = 0; k < n; ++k) {
        const double e = a * std::log1p(i[k] / is) + best->rs * i[k] - v[k];
        ss += e * e;
        maxAbs = std::max(maxAbs, std::fabs(e));
        maxRel = std::max(maxRel, std::fabs(e) / v[k]);
    }
    if (!(maxRel <= DIODE_CARD_MAX_RELATIVE_ERROR))
        fail(SasErrorReason::DiodeCardFitNotPhysical, {field},
             "'" + name + "' " + field + ": the best card (IS " + num(is) + " A, N " + num(a / vt) + ", RS " +
             num(best->rs) + " Ohm) misses the curve by " + num(100.0 * maxRel) + " % over " + num(lo) + " .. " +
             num(hi) + " A; the bound is " + num(100.0 * DIODE_CARD_MAX_RELATIVE_ERROR) + " %");
    const double nJ = a / vt;
    DiodeCardEmissionBound eb = DiodeCardEmissionBound::INSIDE;
    if (a == aMin) eb = DiodeCardEmissionBound::AT_LOWER_BOUND;
    else if (a == aMax) eb = DiodeCardEmissionBound::AT_UPPER_BOUND;
    return DiodeCardFit{is, nJ, a / IDEAL_DIODE_VT, best->rs, eb, best->rs == 0.0, tC,
                        stated ? DiodeCardTemperatureSource::CURVE : DiodeCardTemperatureSource::REQUEST,
                        lo, hi, src, std::sqrt(ss / static_cast<double>(n)), maxAbs, maxRel, n, sc.selection};
}

// The card as the atom states it: datasheetInfo.modelParams {is, n, rs} (SAS diode.json modelParams).
json card_model_params(const DiodeCardFit& f) {
    return json{{"is", f.saturationCurrent}, {"n", f.cardEmissionCoefficient}, {"rs", f.seriesResistance}};
}

// The forward curve of a discrete diode (D11): I_F [A] -> V_F [V], currents > 0 and strictly ascending, V_F > 0.
SelectedCurve diode_forward_curve(const json& ds, const std::string& name, double tj) {
    const CurveReasons r{SasErrorReason::DiodeCurveMissing, SasErrorReason::DiodeCurveInvalid};
    SelectedCurve c = select_curve(ds, "forwardVoltageVsCurrent", r, name, tj);
    for (size_t k = 0; k < c.xy.x.size(); ++k)
        if (!(c.xy.x[k] > 0.0) || !(c.xy.y[k] > 0.0))
            fail(r.invalid, {CURVES + "forwardVoltageVsCurrent"},
                 "'" + name + "' forwardVoltageVsCurrent point " + std::to_string(k) + " has I_F or V_F <= 0");
    return c;
}

json curve_json(const SelectedCurve& c, const char* xl, const char* yl) {
    json j{{"xLabel", xl}, {"xData", c.xy.x}, {"yLabel", yl}, {"yData", c.xy.y}};
    if (c.selection.temperature) j["conditions"]["temperature"] = *c.selection.temperature;
    return j;
}

// A positive, finite number at electrical.<key>, else refused MissingField naming it.
double rated_current(const json& el, const char* key, const std::string& name, const std::string& why) {
    const std::string f = std::string("manufacturerInfo.datasheetInfo.electrical.") + key;
    if (!el.contains(key) || !el.at(key).is_number())
        fail(SasErrorReason::MissingField, {f}, "'" + name + "' states no electrical." + key + ", " + why);
    const double i = el.at(key).get<double>();
    if (!(i > 0.0) || !std::isfinite(i))
        fail(SasErrorReason::MissingField, {f}, "'" + name + "' electrical." + key + " is not a positive current");
    return i;
}

// The sign a MOSFET's signed current rating must carry (Alf 2026-12-27, the TAS ingest gate's _channel_sign_wanted):
// ratings keep the sign the datasheet prints, negative on a pChannel part, positive on an nChannel one, either when
// part.subType states neither.
enum class RatingSign { POSITIVE, NEGATIVE, EITHER };

RatingSign mosfet_rating_sign(const json& ds) {
    if (!ds.contains("part") || !ds.at("part").is_object() || !ds.at("part").contains("subType")) return RatingSign::EITHER;
    const json& sub = ds.at("part").at("subType");
    if (sub == "pChannel") return RatingSign::NEGATIVE;
    if (sub == "nChannel") return RatingSign::POSITIVE;
    return RatingSign::EITHER;
}

// Whether v is a nonzero finite current whose sign agrees with `sign`.
bool signed_current_ok(double v, RatingSign sign) {
    if (!std::isfinite(v) || v == 0.0) return false;
    if (sign == RatingSign::POSITIVE) return v > 0.0;
    if (sign == RatingSign::NEGATIVE) return v < 0.0;
    return true;
}

const char* rating_sign_words(RatingSign sign) {
    if (sign == RatingSign::POSITIVE) return "a positive current (an nChannel part)";
    if (sign == RatingSign::NEGATIVE) return "a negative current (a pChannel part keeps the printed sign)";
    return "a nonzero current";
}

// The kind of limit a continuousCurrentRating point states (currentRatingPoint.limitedBy, SAS schemas/utils.json).
// The values index the per-kind slots of rated_current_case_25c.
enum class RatingLimit : size_t { UNLABELLED = 0, SILICON = 1, PACKAGE = 2 };
constexpr size_t RATING_LIMIT_KINDS = 3;

const char* rating_limit_words(RatingLimit limit) {
    if (limit == RatingLimit::SILICON) return "silicon-limited";
    if (limit == RatingLimit::PACKAGE) return "package-limited";
    return "unlabelled";
}

// The magnitude of the continuous rating at T_C = 25 C of a SAS continuousCurrentRating field (schemas/utils.json:
// MOSFET continuousDrainCurrent and bodyDiodeContinuousCurrent, IGBT continuousCollectorCurrent). A bare number is
// that rating. A list of {value, temperature?, reference?, limitedBy?} points yields THE LOWEST APPLICABLE FIGURE
// (Alf 2026-12-31, "The lowest applicable figure (Recommended)"): the smallest magnitude among
//   - its CASE points at 25 C (reference absent or 'case'), whatever their kind of limit (unlabelled, silicon,
//     package), and
//   - its PACKAGE-limited point printed without a temperature (onsemi FDB8870: 160 A at T_C = 25 C and "Package
//     current limitation is 80A" give 80 A; AOS AOT1404L: 220 A at 25 C and a 120 A package limit give 120 A).
// A point without temperature is never read as a 25 C point by itself: a list without a case point at 25 C is refused
// InvalidValue, never derated or substituted, whatever else it holds. These points take no part in the rating and do
// not make the reader fail: a heatsink (T_H) or junction (T_J) point, a case point at another temperature, and an
// unlabelled or silicon-limited point without temperature.
// Refused InvalidValue: a point that is not an object with a numeric value; a temperature that is present but not a
// number; a reference that is not case / heatsink / junction, or that stands on a point without temperature; a
// limitedBy that is not silicon / package; and two points of one kind (unlabelled, silicon, package) at T_C = 25 C,
// or two of one kind without temperature (the schema's at-most-one-of-each-kind rules; equal values included).
// The rating keeps the printed sign (`sign`): a zero, or a sign that contradicts the stated channel, on a figure that
// takes part in the rating is refused (a bare number MissingField, as rated_current refuses it; a point InvalidValue).
// The magnitude is returned: the caller works in source-to-drain current.
double rated_current_case_25c(const json& el, const char* key, const std::string& name, const std::string& why,
                              RatingSign sign) {
    const std::string f = std::string("manufacturerInfo.datasheetInfo.electrical.") + key;
    const std::string who = "'" + name + "' electrical." + key;
    if (!el.contains(key) || !el.at(key).is_array()) {
        if (!el.contains(key) || !el.at(key).is_number())
            fail(SasErrorReason::MissingField, {f}, "'" + name + "' states no electrical." + key + ", " + why);
        const double i = el.at(key).get<double>();
        if (!signed_current_ok(i, sign))
            fail(SasErrorReason::MissingField, {f}, who + " = " + num(i) + " is not " + rating_sign_words(sign));
        return std::fabs(i);
    }
    // One slot per kind of limit: the case point at 25 C, and the point without temperature.
    std::array<std::optional<double>, RATING_LIMIT_KINDS> at25, noTemperature;
    for (const json& p : el.at(key)) {
        if (!p.is_object() || !p.contains("value") || !p.at("value").is_number())
            fail(SasErrorReason::InvalidValue, {f}, who + " has a point that is not an object with a numeric value");
        const bool hasTemperature = p.contains("temperature");
        if (hasTemperature && !p.at("temperature").is_number())
            fail(SasErrorReason::InvalidValue, {f}, who + " has a point whose temperature is not a number (a figure "
                 "printed without a temperature omits the key)");
        RatingLimit limit = RatingLimit::UNLABELLED;
        if (p.contains("limitedBy")) {
            const json& l = p.at("limitedBy");
            if (l == "silicon") limit = RatingLimit::SILICON;
            else if (l == "package") limit = RatingLimit::PACKAGE;
            else fail(SasErrorReason::InvalidValue, {f}, who + " has a point whose limitedBy is not silicon or package");
        }
        bool isCase = true;
        if (p.contains("reference")) {
            const json& r = p.at("reference");
            if (r == "case") isCase = true;
            else if (r == "heatsink" || r == "junction") isCase = false;
            else fail(SasErrorReason::InvalidValue, {f}, who + " has a point whose reference is not case, heatsink or junction");
            if (!hasTemperature)
                fail(SasErrorReason::InvalidValue, {f}, who + " has a point with a reference and no temperature");
        }
        const size_t kind = static_cast<size_t>(limit);
        if (!hasTemperature) {
            if (noTemperature[kind])
                fail(SasErrorReason::InvalidValue, {f}, who + " states two " + rating_limit_words(limit) +
                     " figures without temperature");
            noTemperature[kind] = p.at("value").get<double>();
            continue;
        }
        if (!isCase || p.at("temperature").get<double>() != 25.0) continue;
        if (at25[kind])
            fail(SasErrorReason::InvalidValue, {f}, who + " states two " + rating_limit_words(limit) +
                 " ratings at Tc = 25 C");
        at25[kind] = p.at("value").get<double>();
    }
    bool hasCase25 = false;
    for (const auto& v : at25) hasCase25 = hasCase25 || v.has_value();
    if (!hasCase25)
        fail(SasErrorReason::InvalidValue, {f}, who + " states no case-referred rating at Tc = 25 C (a heatsink or "
             "junction point, or a point without temperature, is not one), " + why);
    // The lowest applicable figure, by magnitude: every case point at 25 C and the package limit without temperature.
    std::optional<double> lowest;
    auto take = [&](const std::optional<double>& v, const std::string& what) {
        if (!v) return;
        if (!signed_current_ok(*v, sign))
            fail(SasErrorReason::InvalidValue, {f}, who + " " + what + " (" + num(*v) + ") is not " +
                 rating_sign_words(sign));
        if (!lowest || std::fabs(*v) < *lowest) lowest = std::fabs(*v);
    };
    for (const auto& v : at25) take(v, "at Tc = 25 C");
    take(noTemperature[static_cast<size_t>(RatingLimit::PACKAGE)], "package limit without temperature");
    return *lowest;
}

// The PEAS behavioral piecewiseLinearDiode atom (S10, peas.json; pins anode, cathode).
json make_pwl_diode_atom(const LinearDiodeFit& fit, const DiodeOffState& off) {
    json o;
    if (off.kind == DiodeOffStateKind::OPEN) o = json{{"kind", "open"}};
    else o = json{{"kind", "parallelConductance"}, {"conductance", *off.conductance}};
    return json{{"behavioral", {{"nature", "piecewiseLinearDiode"}, {"thresholdVoltage", fit.forwardVoltage},
                                {"slopeResistance", fit.resistance}, {"offState", o}}},
                {"inputs", {{"designRequirements", json::object()}}}};
}

// A real device atom: the record itself (its spiceModel removed: a DATASHEET lowering models the datasheet) plus
// inputs.designRequirements.deviceType, so the atom is a valid PEAS document (decision (g) 2026-12-08). A real part
// is described by its datasheet alone: the document's own design requirements are not carried.
json record_atom(const json& peas, const char* kind) {
    json body = peas.at("semiconductor").at(kind);
    body.erase("spiceModel");
    json atom;
    atom["semiconductor"][kind] = std::move(body);
    atom["inputs"]["designRequirements"]["deviceType"] = kind;
    return atom;
}

// A diode atom for a diode the record describes inside another device (a MOSFET's body diode, an optocoupler's LED):
// the device's manufacturer, part number and technology, and the rectifier fields the SAS diode schema requires, all
// stated by the caller from the record (or fitted from its curve), plus inputs.designRequirements.deviceType.
json embedded_diode_atom(const json& device, json electrical, const std::optional<json>& curve) {
    const json& mi = device.at("manufacturerInfo");
    const json& part = mi.at("datasheetInfo").at("part");
    json atom;
    auto& m = atom["semiconductor"]["diode"]["manufacturerInfo"];
    m["name"] = mi.at("name");
    m["datasheetInfo"]["part"]["partNumber"] = part.at("partNumber");
    if (part.contains("technology")) m["datasheetInfo"]["part"]["technology"] = part.at("technology");
    m["datasheetInfo"]["electrical"] = std::move(electrical);
    if (curve) m["datasheetInfo"]["curves"]["forwardVoltageVsCurrent"] = *curve;
    atom["inputs"]["designRequirements"]["deviceType"] = "diode";
    return atom;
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

// The PEAS behavioral piecewiseLinearCharge atom (PEAS peas.json, nature piecewiseLinearCharge; pins 1, 2).
json make_pwl_charge_atom(const std::vector<std::pair<double, double>>& vq) {
    json points = json::array();
    for (const auto& [v, q] : vq) points.push_back(json{{"voltage", v}, {"charge", q}});
    return json{{"behavioral", {{"nature", "piecewiseLinearCharge"}, {"points", points}}},
                {"inputs", {{"designRequirements", json::object()}}}};
}

// The PEAS behavioral piecewiseLinearCapacitance atom (PEAS peas.json, nature piecewiseLinearCapacitance; pins 1, 2).
json make_pwl_capacitance_atom(const std::vector<std::pair<double, double>>& vc) {
    json points = json::array();
    for (const auto& [v, c] : vc) points.push_back(json{{"voltage", v}, {"capacitance", c}});
    return json{{"behavioral", {{"nature", "piecewiseLinearCapacitance"}, {"points", points}}},
                {"inputs", {{"designRequirements", json::object()}}}};
}

// DATASHEET Coss and body diode of a MOSFET (see SasConverter.hpp). Fills out.coss / out.bodyDiode and returns the
// two atoms (Coss, Dbody).
// gateDrain (the MOSFET_PRINTED_VALUES stand-in): the gate-drain capacitance as its atom gives it (points with held
// ends), subtracted from the Coss curve point by point on the union of both curves' voltages inside the Coss curve;
// the smallest result is written to *minDrainSource. Absent, the Coss curve is used as it is.
std::pair<json, json> mosfet_parasitics(const json& peas, const std::string& name, const SasLoweringRequest& rq,
                                        SasLowering& out, const XY* gateDrain = nullptr,
                                        double* minDrainSource = nullptr) {
    const json& dev = peas.at("semiconductor").at("mosfet");
    const json& ds = *datasheet_info(dev);
    const double tj = rq.junctionTemperature().value();   // sas_lower refused a DATASHEET request without it
    // Coss curve: V_DS [V] -> C_oss [F]
    const CurveReasons cr{SasErrorReason::CossCurveMissing, SasErrorReason::CossCurveInvalid};
    const std::string cossField = CURVES + "cossVsVds";
    const SelectedCurve cossSel = select_curve(ds, "cossVsVds", cr, name, tj);
    XY coss = cossSel.xy;
    // The part has a Coss curve: the request must say which model it is lowered to (decision 1, 2026-12-08 evening).
    if (!rq.cossModel())
        fail(SasErrorReason::CossModelNotStated, {"cossModel"},
             "DATASHEET lowering of MOSFET '" + name + "' (it has a cossVsVds curve) needs the request's Coss model; "
             "the request states none");
    const CossModel cossModel = *rq.cossModel();
    if (coss.x.front() > 1.0)
        fail(SasErrorReason::CossCurveStartsAbove1V, {cossField},
             "'" + name + "' cossVsVds starts at " + num(coss.x.front()) + " V, above the 1 V limit (D10)");
    for (size_t k = 0; k < coss.y.size(); ++k)
        if (coss.y[k] < 0.0)
            fail(SasErrorReason::CossCurveInvalid, {cossField},
                 "'" + name + "' cossVsVds point " + std::to_string(k) + " has a negative capacitance");
    if (cossModel == CossModel::PIECEWISE_LINEAR_CAPACITANCE)
        for (size_t k = 0; k < coss.y.size(); ++k)
            if (!(coss.y[k] > 0.0))
                fail(SasErrorReason::CossCapacitanceNotPositive, {cossField},
                     "'" + name + "' cossVsVds point " + std::to_string(k) + " has a zero capacitance; the "
                     "piecewiseLinearCapacitance atom needs C > 0 at every point");

    if (gateDrain) {
        // C_ds = C_oss - C_gd on the union of the voltages of both curves inside [first, last] Coss voltage.
        std::vector<double> grid = coss.x;
        for (double v : gateDrain->x)
            if (v > coss.x.front() && v < coss.x.back()) grid.push_back(v);
        std::sort(grid.begin(), grid.end());
        grid.erase(std::unique(grid.begin(), grid.end()), grid.end());
        XY cds;
        double cMin = std::numeric_limits<double>::max();
        for (size_t k = 0; k < grid.size(); ++k) {
            const double c = interp(cossSel.xy, grid[k]) - interp(*gateDrain, grid[k]);
            if (!(c > 0.0))
                fail(SasErrorReason::InvalidValue, {cossField, CURVES + "crssVsVds"},
                     "'" + name + "' C_oss - C_gd is " + num(c) + " F at " + num(grid[k]) + " V: the gate-drain "
                     "capacitance is not below the output capacitance there");
            cMin = std::min(cMin, c);
            cds.x.push_back(grid[k]);
            cds.y.push_back(c);
        }
        coss = std::move(cds);
        if (minDrainSource) *minDrainSource = cMin;
    }

    // Body diode curve: x = I_SD [A], y = V_SD [V] (SAS docs/schema.md, bodyDiodeVf)
    const CurveReasons br{SasErrorReason::BodyDiodeCurveMissing, SasErrorReason::BodyDiodeCurveInvalid};
    const std::string bdField = CURVES + "bodyDiodeVf";
    const SelectedCurve bd = select_curve(ds, "bodyDiodeVf", br, name, tj);
    for (size_t k = 0; k < bd.xy.y.size(); ++k)
        if (!(bd.xy.y[k] > 0.0) || !(bd.xy.x[k] > 0.0))
            fail(SasErrorReason::BodyDiodeCurveInvalid, {bdField},
                 "'" + name + "' bodyDiodeVf point " + std::to_string(k) + " has I_SD or V_SD <= 0");
    const json& el = ds.at("electrical");
    // I_S, the current of the fit range and of v_min = -(Vf + Rd*I_S): the stated rating, or, for a record that states
    // none, the last current the maker drew (Alf 2026-12-14, ruling 146). The source is reported, never hidden.
    const bool stated = el.contains("bodyDiodeContinuousCurrent");
    const FitCurrentSource iSource = stated ? FitCurrentSource::BODY_DIODE_CONTINUOUS_CURRENT
                                            : FitCurrentSource::BODY_DIODE_CURVE_LAST_POINT;
    const double iRated = stated ? rated_current_case_25c(el, "bodyDiodeContinuousCurrent", name,
                                                          "the I_S of the fit range and of v_min = -(Vf + Rd*I_S)",
                                                          mosfet_rating_sign(ds))
                                 : bd.xy.x.back();
    const LinearDiodeFit fit = fit_vf_rd(bd, iRated, iSource, bdField, name);
    const double vClamp = fit.forwardVoltage + fit.resistance * iRated;
    const double vMin = -vClamp;

    const CossChargeCoverage coverage = coss.x.front() <= 0.0 ? CossChargeCoverage::FROM_ZERO
                                                               : CossChargeCoverage::UNKNOWN_BELOW_FIRST_POINT;
    json cossAtom;
    if (cossModel == CossModel::PIECEWISE_LINEAR_CAPACITANCE) {
        // The measured points as they are; below the curve, the first measured C carried on to v_min (decision 2,
        // 2026-12-08 evening), unless the curve already reaches v_min.
        std::vector<std::pair<double, double>> vc;
        vc.reserve(coss.x.size() + 1);
        CossBelowZeroModel model;
        std::optional<double> cFirst;
        if (coss.x.front() <= vMin) {
            model = CossBelowZeroModel::MEASURED;
        } else {
            cFirst = coss.y.front();
            vc.emplace_back(vMin, *cFirst);
            model = coss.x.front() < 0.0 ? CossBelowZeroModel::MEASURED_THEN_FIRST_POINT_CAPACITANCE
                                         : CossBelowZeroModel::FIRST_POINT_CAPACITANCE;
        }
        for (size_t k = 0; k < coss.x.size(); ++k) vc.emplace_back(coss.x[k], coss.y[k]);
        out.coss = CossLowering{cossModel, coverage, coss.x.front(), coss.x.back(), model, vMin, cFirst, iRated,
                                cossSel.selection};
        cossAtom = make_pwl_capacitance_atom(vc);
    } else {
        // Q(v) at the curve's own voltages, trapezoidal, Q = 0 at the first point.
        std::vector<std::pair<double, double>> curveQ;
        curveQ.reserve(coss.x.size());
        double q = 0.0;
        for (size_t k = 0; k < coss.x.size(); ++k) {
            if (k > 0) q += 0.5 * (coss.y[k - 1] + coss.y[k]) * (coss.x[k] - coss.x[k - 1]);
            curveQ.emplace_back(coss.x[k], q);
        }
        // A curve that goes below 0 V (decision (d)): Q = 0 at 0 V on the atom's own linear interpolation of Q.
        if (coss.x.front() < 0.0) {
            XY qv;
            for (const auto& [v, qq] : curveQ) { qv.x.push_back(v); qv.y.push_back(qq); }
            const double q0 = coss.x.back() < 0.0 ? qv.y.back() : interp(qv, 0.0);
            for (auto& p : curveQ) p.second -= q0;
        }
        std::vector<std::pair<double, double>> vq;
        vq.reserve(coss.x.size() + 1);
        CossBelowZeroModel model;
        std::optional<double> c0;
        if (coss.x.front() <= vMin) {
            model = CossBelowZeroModel::MEASURED;
        } else {
            c0 = 0.5 * (coss.y[0] + coss.y[1]);   // the first segment's capacitance
            vq.emplace_back(vMin, curveQ.front().second - *c0 * (coss.x[0] - vMin));
            model = coss.x.front() < 0.0 ? CossBelowZeroModel::MEASURED_THEN_LINEAR_FIRST_SEGMENT
                                         : CossBelowZeroModel::LINEAR_FIRST_SEGMENT;
        }
        vq.insert(vq.end(), curveQ.begin(), curveQ.end());
        out.coss = CossLowering{cossModel, coverage, coss.x.front(), coss.x.back(), model, vMin, c0, iRated,
                                cossSel.selection};
        cossAtom = make_pwl_charge_atom(vq);
    }
    out.bodyDiode = fit;

    json dbody;
    if (rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR) {
        dbody = make_pwl_diode_atom(fit, rq.offState());
    } else {
        // The fitted line at I_S (the point v_min is built from), the part's own ratings, and the curve used.
        // The card's BV is the part's own V_DSS (decision (4) 2026-12-08); SAS requires drainSourceVoltage of every
        // MOSFET record (the typed parse in mosfet_leaf refuses a record without it).
        json bel;
        bel["reverseVoltage"] = el.at("drainSourceVoltage");
        bel["forwardCurrent"] = iRated;
        bel["forwardVoltage"] = json{{"nominal", vClamp}};   // a PEAS dimensionWithTolerance (ruling 231)
        bel["forwardVoltageAt"] = iRated;
        dbody = embedded_diode_atom(dev, bel, curve_json(bd, "Forward current [A]", "Forward voltage [V]"));
        // The card itself (decision 10, 2026-12-08 evening): IS, N, RS fitted to the curve over [0.1 I_S, I_S].
        out.bodyDiodeCard = fit_diode_card(bd, iRated, iSource, tj, bdField, name);
        dbody["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["modelParams"] =
            card_model_params(*out.bodyDiodeCard);
    }
    return {cossAtom, dbody};
}

// The channel of a MOSFET (Alf 2026-12-03, every fidelity): it sets the polarity of the switch's gate-to-source
// control in the CIAS emitter, so it is physics of the device, not a fidelity choice. A BOUND part (it carries
// manufacturerInfo) states it in manufacturerInfo.datasheetInfo.part.subType; a BARE MOSFET (no part) in
// inputs.designRequirements.channel. Neither stated -> MissingField naming the field; a channel that is not one
// switch (powerBlock) -> UnsupportedConfiguration. No default.
void require_mosfet_channel(const json& peas, const std::string& name) {
    const json& dev = peas.at("semiconductor").at("mosfet");
    const bool bound = dev.is_object() && dev.contains("manufacturerInfo");
    const std::string field = bound ? "manufacturerInfo.datasheetInfo.part.subType" : "inputs.designRequirements.channel";
    const json* ch = nullptr;
    if (bound) {
        const json& mi = dev.at("manufacturerInfo");
        if (mi.is_object() && mi.contains("datasheetInfo") && mi.at("datasheetInfo").is_object()
            && mi.at("datasheetInfo").contains("part") && mi.at("datasheetInfo").at("part").is_object()
            && mi.at("datasheetInfo").at("part").contains("subType"))
            ch = &mi.at("datasheetInfo").at("part").at("subType");
    } else if (peas.contains("inputs") && peas.at("inputs").is_object()
               && peas.at("inputs").contains("designRequirements")
               && peas.at("inputs").at("designRequirements").is_object()
               && peas.at("inputs").at("designRequirements").contains("channel")) {
        ch = &peas.at("inputs").at("designRequirements").at("channel");
    }
    if (!ch) fail(SasErrorReason::MissingField, {field},
                  "mosfet '" + name + "' states no channel (" + field + "): its gate control polarity is unknown");
    if (!ch->is_string() || (ch->get<std::string>() != "nChannel" && ch->get<std::string>() != "pChannel"))
        fail(SasErrorReason::UnsupportedConfiguration, {field},
             "mosfet '" + name + "' channel " + ch->dump() + " is not one switch (nChannel/pChannel)");
}

// ── The MOSFET_PRINTED_VALUES stand-in (PrintedMosfetModel in SasConverter.hpp says what the model assumes) ──

// electrical.<key> of a MOSFET record as a positive finite number (a dimensionWithTolerance resolved to its nominal):
// absent -> MissingField naming it, present but not such a number -> InvalidValue naming it.
double printed_mosfet_value(const json& el, const char* key, const std::string& name) {
    const std::string f = std::string("manufacturerInfo.datasheetInfo.electrical.") + key;
    if (!el.contains(key))
        fail(SasErrorReason::MissingField, {f}, "mosfet '" + name + "' states no electrical." + key +
             ", which the MOSFET_PRINTED_VALUES stand-in is built from");
    double v = 0.0;
    try {
        v = el.at(key).is_object() ? PEAS::resolve_dimensional_values(el.at(key)) : el.at(key).get<double>();
    } catch (const std::exception&) {
        fail(SasErrorReason::InvalidValue, {f}, "mosfet '" + name + "' electrical." + key + " has no numeric value: " +
             el.at(key).dump());
    }
    if (!std::isfinite(v) || !(v > 0.0))
        fail(SasErrorReason::InvalidValue, {f}, "mosfet '" + name + "' electrical." + key +
             " must be a positive finite number, got " + num(v));
    return v;
}

// The printed values, the channel and gate of the card, and the gate-drain capacitance (points as its atom emits
// them, with the gate-above-drain hold). Fills everything of PrintedMosfetModel but minimumDrainSourceCapacitance.
PrintedMosfetModel printed_mosfet_model(const json& peas, const std::string& name, const SasLoweringRequest& rq) {
    const json& dev = peas.at("semiconductor").at("mosfet");
    const json& ds = *datasheet_info(dev);
    const json& el = ds.at("electrical");
    const std::string E = "manufacturerInfo.datasheetInfo.electrical.";
    if (rq.diodeModel() != DiodeModel::SPICE_DIODE_CARD)
        fail(SasErrorReason::PiecewiseLinearDiodeNotAvailable, {"diodeModel"},
             "mosfet '" + name + "': the MOSFET_PRINTED_VALUES stand-in carries its body diode inside the VDMOS card "
             "(the SPICE diode card); a PIECEWISE_LINEAR request cannot be met");
    const json& part = ds.contains("part") ? ds.at("part") : json::object();
    if (!part.contains("subType") || part.at("subType") != "nChannel")
        fail(SasErrorReason::UnsupportedConfiguration, {"manufacturerInfo.datasheetInfo.part.subType"},
             "mosfet '" + name + "': the MOSFET_PRINTED_VALUES stand-in is built for an n-channel MOSFET only");
    PrintedMosfetModel m{};
    m.thresholdVoltage = printed_mosfet_value(el, "gateThresholdVoltage", name);
    m.onResistance = printed_mosfet_value(el, "onResistance", name);
    m.onResistanceVgs = printed_mosfet_value(el, "onResistanceVgs", name);
    m.inputCapacitance = printed_mosfet_value(el, "inputCapacitance", name);
    m.reverseTransferCapacitance = printed_mosfet_value(el, "reverseTransferCapacitance", name);
    m.capacitanceMeasurementVds = printed_mosfet_value(el, "capacitanceMeasurementVds", name);
    m.gateResistance = printed_mosfet_value(el, "internalGateResistance", name);
    const double vgsMax = printed_mosfet_value(el, "gateSourceVoltageMax", name);
    m.subthresholdSlope = VDMOS_SUBTHRESHOLD_SLOPE;
    if (!(m.onResistanceVgs > m.thresholdVoltage))
        fail(SasErrorReason::InvalidValue, {E + "onResistanceVgs", E + "gateThresholdVoltage"},
             "mosfet '" + name + "': R_DS(on) is printed at V_GS " + num(m.onResistanceVgs) + " V, not above V_GS(th) " +
             num(m.thresholdVoltage) + " V");
    if (!(m.inputCapacitance > m.reverseTransferCapacitance))
        fail(SasErrorReason::InvalidValue, {E + "inputCapacitance", E + "reverseTransferCapacitance"},
             "mosfet '" + name + "': C_iss " + num(m.inputCapacitance) + " F is not above C_rss " +
             num(m.reverseTransferCapacitance) + " F, so C_gs = C_iss - C_rss is not positive");
    const double s = m.subthresholdSlope;
    const double x = (m.onResistanceVgs - m.thresholdVoltage) / s;
    const double overdrive = x > 30.0 ? s * (x + std::log1p(std::exp(-x))) : s * std::log1p(std::exp(x));
    m.transconductance = 1.0 / (m.onResistance * overdrive);
    m.gateSourceCapacitance = m.inputCapacitance - m.reverseTransferCapacitance;
    if (!std::isfinite(m.transconductance) || !(m.transconductance > 0.0))
        fail(SasErrorReason::InvalidValue, {E + "onResistance"}, "mosfet '" + name + "': no finite KP");

    // The gate-drain capacitance from curves.crssVsVds (V_DS [V] -> C_rss [F], at V_GS = 0 so V_DG = V_DS).
    const CurveReasons rr{SasErrorReason::MissingField, SasErrorReason::InvalidValue};
    const std::string crssField = CURVES + "crssVsVds";
    const SelectedCurve crss = select_curve(ds, "crssVsVds", rr, name, rq.junctionTemperature().value());
    for (size_t k = 0; k < crss.xy.y.size(); ++k)
        if (!(crss.xy.y[k] > 0.0))
            fail(SasErrorReason::InvalidValue, {crssField},
                 "'" + name + "' crssVsVds point " + std::to_string(k) + " has a capacitance <= 0");
    if (crss.xy.x.front() < 0.0 || crss.xy.x.front() > 1.0)
        fail(SasErrorReason::InvalidValue, {crssField},
             "'" + name + "' crssVsVds starts at " + num(crss.xy.x.front()) + " V, outside [0, 1] V: its value at "
             "0 V (held with the gate above the drain) is not on the graph");
    m.gateDrainCurve = crss.selection;
    m.gateDrainCapacitance.emplace_back(-vgsMax, crss.xy.y.front());
    for (size_t k = 0; k < crss.xy.x.size(); ++k) m.gateDrainCapacitance.emplace_back(crss.xy.x[k], crss.xy.y[k]);
    return m;
}

// The VDMOS card of the stand-in (parameters named as ngspice's vdmos.c names them).
json printed_mosfet_card(const PrintedMosfetModel& m, const DiodeCardFit& body, double vdss) {
    return json{{"vto", m.thresholdVoltage}, {"kp", m.transconductance}, {"ksubthres", m.subthresholdSlope},
                {"lambda", 0.0}, {"theta", 0.0}, {"mtriode", 1.0}, {"mu", 0.0}, {"tcvth", 0.0},
                {"rd", 0.0}, {"rs", 0.0}, {"rg", m.gateResistance},
                {"cgs", m.gateSourceCapacitance}, {"cgdmin", 0.0}, {"cgdmax", 0.0},
                {"is", body.saturationCurrent}, {"n", body.cardEmissionCoefficient}, {"rb", body.seriesResistance},
                {"bv", vdss}, {"ibv", VDMOS_BODY_DIODE_IBV}, {"cjo", 0.0}, {"tt", 0.0}};
}

// The gate-drain atom (pins 1 = drain, 2 = gate), in the request's Coss model.
json printed_gate_drain_atom(const PrintedMosfetModel& m, CossModel model) {
    if (model == CossModel::PIECEWISE_LINEAR_CAPACITANCE) return make_pwl_capacitance_atom(m.gateDrainCapacitance);
    std::vector<std::pair<double, double>> vq;   // Q(v), trapezoidal (exact for C linear between points), Q = 0 first
    double q = 0.0;
    for (size_t k = 0; k < m.gateDrainCapacitance.size(); ++k) {
        if (k > 0)
            q += 0.5 * (m.gateDrainCapacitance[k - 1].second + m.gateDrainCapacitance[k].second)
                 * (m.gateDrainCapacitance[k].first - m.gateDrainCapacitance[k - 1].first);
        vq.emplace_back(m.gateDrainCapacitance[k].first, q);
    }
    return make_pwl_charge_atom(vq);
}

// Ruling 216 (2026-12-22): a MOSFET whose datasheetInfo.part.gateInterface is 'integratedDriver' has its gate driver
// inside the package and no gate pin; the drain/gate/source leaf (a gate-driven switch, V_GS(th) against the gate
// net) cannot represent it. Refused with IntegratedDriverNoGate before any gate field is read. A value other than
// the two the schema defines is refused with InvalidValue; an absent value is an external gate (the schema's rule).
void refuse_integrated_driver(const json& dev, const std::string& name) {
    if (!dev.is_object() || !dev.contains("manufacturerInfo")) return;   // a seed: no part, no gateInterface
    const json& mi = dev.at("manufacturerInfo");
    if (!mi.is_object() || !mi.contains("datasheetInfo") || !mi.at("datasheetInfo").is_object()) return;
    const json& ds = mi.at("datasheetInfo");
    if (!ds.contains("part") || !ds.at("part").is_object() || !ds.at("part").contains("gateInterface")) return;
    const std::string f = "manufacturerInfo.datasheetInfo.part.gateInterface";
    const json& gi = ds.at("part").at("gateInterface");
    if (gi == "integratedDriver")
        fail(SasErrorReason::IntegratedDriverNoGate, {f},
             "mosfet '" + name + "' has an integrated gate driver (part.gateInterface 'integratedDriver'): it has no "
             "gate pin, so no gate-driven switch can be stamped; simulate it through the CTAS power stage");
    if (gi != "externalGate")
        fail(SasErrorReason::InvalidValue, {f}, "mosfet '" + name + "' part.gateInterface " + gi.dump() +
             " is neither 'externalGate' nor 'integratedDriver'");
}

json mosfet_leaf(const json& peas, const PEAS::Fidelity& fidelity, const SasLoweringRequest& rq,
                 const std::string& name, SasLowering& out) {
    refuse_integrated_driver(peas.at("semiconductor").at("mosfet"), name);
    json switchAtom;
    std::optional<std::pair<json, json>> parasitics;   // (Coss, Dbody) atoms of a real part
    std::optional<json> gateDrainAtom;                  // MOSFET_PRINTED_VALUES: the Cgd atom (the Dbody atom goes)
    const json& dev = peas.at("semiconductor").at("mosfet");
    const bool bound = dev.is_object() && dev.contains("manufacturerInfo");
    if (fidelity.is_real()) {
        auto mosfet = peas.at("semiconductor").at("mosfet").get<Mosfet>();
        // manufacturerInfo is optional in the schema (seed parts have none); a REAL part must carry it.
        const auto& mfg = mosfet.get_manufacturer_info();
        if (!mfg) fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo"},
                       "real mosfet '" + name + "': manufacturerInfo.datasheetInfo missing");
        // SAS-RFC 0002: a multi-die package carries per-die electricals (dies[]) and NO package-level ones; a
        // single-switch leaf cannot pick a die on the caller's behalf.
        if (!mfg->get_datasheet_info().get_electrical())
            fail(SasErrorReason::PerDieElectricalNotLowerable, {"manufacturerInfo.datasheetInfo.electrical"},
                 "real mosfet '" + name + "': datasheetInfo has no package-level electrical "
                 "(a multi-die package carries per-die electricals in dies[]); a single-switch "
                 "leaf needs one switch's values");
        // The switch atom is the record (valid PEAS): CIAS reads its electrical.onResistance and
        // gateThresholdVoltage.
        switchAtom = record_atom(peas, "mosfet");
        if (rq.standIn() == SemiconductorStandIn::MOSFET_PRINTED_VALUES) {
            PrintedMosfetModel m = printed_mosfet_model(peas, name, rq);
            XY cgd;
            for (const auto& [v, c] : m.gateDrainCapacitance) { cgd.x.push_back(v); cgd.y.push_back(c); }
            parasitics = mosfet_parasitics(peas, name, rq, out, &cgd, &m.minimumDrainSourceCapacitance);
            // the Coss model is stated (mosfet_parasitics refused a request without it), the body-diode card fitted
            gateDrainAtom = printed_gate_drain_atom(m, *rq.cossModel());
            switchAtom["semiconductor"]["mosfet"]["spiceModel"] = json{
                {"modelType", "VDMOS"},
                {"parameters", printed_mosfet_card(m, *out.bodyDiodeCard, dev.at("manufacturerInfo").at("datasheetInfo")
                                                                     .at("electrical").at("drainSourceVoltage")
                                                                     .get<double>())}};
            out.printedMosfet = std::move(m);
        } else {
            parasitics = mosfet_parasitics(peas, name, rq, out);
        }
    } else if (bound) {
        // A BOUND part is simulated with its own datasheet R_DS(on) / V_GS(th) at every fidelity (Alf 2026-12-03).
        // REQUIREMENTS keeps the switch ideal otherwise (no Coss, no body diode). The atom is the record (valid
        // PEAS), so CIAS reads its own electrical.onResistance and gateThresholdVoltage.
        const json& mi = dev.at("manufacturerInfo");
        if (!mi.is_object() || !mi.contains("datasheetInfo") || !mi.at("datasheetInfo").is_object()
            || !mi.at("datasheetInfo").contains("electrical"))
            fail(SasErrorReason::PerDieElectricalNotLowerable, {"manufacturerInfo.datasheetInfo.electrical"},
                 "bound mosfet '" + name + "': datasheetInfo has no package-level electrical (a multi-die package "
                 "carries per-die electricals in dies[]); a single-switch leaf needs one switch's values at every "
                 "fidelity");
        switchAtom = record_atom(peas, "mosfet");
    } else {
        // A BARE MOSFET (no part) is the requirements seed (ABT #3046). It states the R_DS(on) / V_GS(th) it is
        // simulated with in inputs.designRequirements (SAS design values, Alf 2026-12-03); there is no ideal-switch
        // default, so a seed stating either not is refused with the field it lacks. seed_atom first refuses an inputs
        // without a usable designRequirements (that field named).
        switchAtom = seed_atom(peas, "mosfet", name);
        for (const char* key : {"onResistance", "gateThresholdVoltage"}) {
            if (!peas.contains("inputs") || !peas.at("inputs").is_object()
                || !peas.at("inputs").contains("designRequirements")
                || !peas.at("inputs").at("designRequirements").is_object()
                || !peas.at("inputs").at("designRequirements").contains(key)
                || !peas.at("inputs").at("designRequirements").at(key).is_number())
                fail(SasErrorReason::MissingField, {std::string("inputs.designRequirements.") + key},
                     "bare mosfet '" + name + "' states no inputs.designRequirements." + key +
                     "; the ideal switch has no default");
        }
    }
    require_mosfet_channel(peas, name);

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
        if (gateDrainAtom) {   // the VDMOS card carries the body diode; the gate-drain capacitor drain -> gate
            components.push_back(json{{"name", "Cgd"}, {"data", *gateDrainAtom}});
            drainEps.push_back(json{{"component", "Cgd"}, {"pin", "1"}});
        } else {
            components.push_back(json{{"name", "Dbody"}, {"data", parasitics->second}});
            drainEps.push_back(json{{"component", "Dbody"}, {"pin", "cathode"}});   // body diode S->D
            sourceEps.push_back(json{{"component", "Dbody"}, {"pin", "anode"}});
        }
    }
    json gateEps = json::array({json{{"component", "Q"}, {"pin", "gate"}}, json{{"port", "gate"}}});
    if (gateDrainAtom) gateEps.push_back(json{{"component", "Cgd"}, {"pin", "2"}});
    json connections = json::array({
        json{{"name", "drain"},  {"endpoints", drainEps}},
        json{{"name", "gate"},   {"endpoints", gateEps}},
        json{{"name", "source"}, {"endpoints", sourceEps}}});

    json leaf;
    leaf["name"] = name;
    leaf["ports"] = ports;
    leaf["components"] = components;
    leaf["connections"] = connections;
    return leaf;
}

// D11: a DATASHEET diode needs its V_F(I_F) curve. Fits Vf + Rd over [0.1 I, I] into out.diode, I =
// electrical.forwardCurrent, or for a bridge that does not state it electrical.rectifiedOutputCurrent.
const LinearDiodeFit& diode_fit(const json& ds, const std::string& name, const SasLoweringRequest& rq,
                                SasLowering& out) {
    const SelectedCurve c = diode_forward_curve(ds, name, rq.junctionTemperature().value());   // see sas_lower
    const json& el = ds.at("electrical");
    const bool bridge = ds.contains("part") && ds.at("part").contains("internalConnection")
                        && ds.at("part").at("internalConnection") == "bridge";
    double i;
    FitCurrentSource src;
    if (bridge && !el.contains("forwardCurrent")) {
        i = rated_current(el, "rectifiedOutputCurrent", name, "the current of the Vf + Rd fit range");
        src = FitCurrentSource::RECTIFIED_OUTPUT_CURRENT;
    } else {
        i = rated_current(el, "forwardCurrent", name, "the current of the Vf + Rd fit range");
        src = FitCurrentSource::FORWARD_CURRENT;
    }
    out.diode = fit_vf_rd(c, i, src, CURVES + "forwardVoltageVsCurrent", name);
    if (rq.diodeModel() == DiodeModel::SPICE_DIODE_CARD)
        out.diodeCard = fit_diode_card(c, i, src, rq.junctionTemperature().value(), CURVES + "forwardVoltageVsCurrent",
                                       name);
    return *out.diode;
}

// SPICE_DIODE_CARD atom of a real diode: the record itself with its modelParams replaced by the fitted card
// {is, n, rs} (the stored modelParams are not the card: a DATASHEET lowering models the datasheet curve).
json diode_card_atom(const json& peas, const DiodeCardFit& card) {
    json atom = record_atom(peas, "diode");
    atom["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["modelParams"] = card_model_params(card);
    return atom;
}

// The DIODE_FORWARD_POINT stand-in (DiodePointCard in SasConverter.hpp says what the law assumes).
DiodePointCard diode_point_card(const json& ds, const std::string& name, const SasLoweringRequest& rq) {
    const std::string P = "manufacturerInfo.datasheetInfo.electrical.";
    if (rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR)
        fail(SasErrorReason::PiecewiseLinearDiodeNotAvailable, {},
             "diode '" + name + "': one forward point gives no slope for a piecewise-linear diode (request SPICE_DIODE_CARD)");
    if (ds.contains("curves") && ds.at("curves").is_object() && ds.at("curves").contains("forwardVoltageVsCurrent"))
        fail(SasErrorReason::InvalidRequest, {"standIn"},
             "diode '" + name + "' has a forward curve: it is lowered from the curve, not from a stand-in");
    const json& el = ds.at("electrical");
    // V_F is a PEAS dimensionWithTolerance (ruling 231), resolved NOMINAL (nominal -> mid of min/max -> max -> min);
    // its test current I_F is a plain number.
    auto value = [&](const char* key, bool dimension) {
        if (!el.contains(key))
            fail(SasErrorReason::MissingField, {P + key}, "diode '" + name + "' states no electrical." + key +
                 "; the one-point card needs the printed V_F and the I_F it is printed at");
        const json& x = el.at(key);
        bool numeric = x.is_number();
        double v = numeric ? x.get<double>() : 0.0;
        if (dimension && !numeric) {
            try { v = PEAS::resolve_dimensional_values(x, PEAS::DimensionalValues::NOMINAL); numeric = true; }
            catch (const std::exception&) { numeric = false; }   // no numeric bound: refused below, naming the field
        }
        if (!numeric || !std::isfinite(v) || !(v > 0.0))
            fail(SasErrorReason::InvalidValue, {P + key}, "diode '" + name + "' electrical." + key +
                 " is not a positive number: " + x.dump());
        return v;
    };
    DiodePointCard c{value("forwardVoltage", true), value("forwardVoltageAt", false), 0.0, IDEAL_DIODE_N,
                     IDEAL_DIODE_RS};
    const double vj = c.forwardVoltage - c.seriesResistance * c.forwardCurrent;
    c.saturationCurrent = c.forwardCurrent / std::expm1(vj / (c.emissionCoefficient * IDEAL_DIODE_VT));
    if (!(c.saturationCurrent >= std::numeric_limits<double>::min()) || !std::isfinite(c.saturationCurrent))
        fail(SasErrorReason::InvalidValue, {P + "forwardVoltage"},
             "diode '" + name + "': no single junction passes through " + num(c.forwardVoltage) + " V at " +
             num(c.forwardCurrent) + " A (IS " + num(c.saturationCurrent) + " A)");
    return c;
}

// Its atom: the record itself, its modelParams replaced by the card (the stored ones are not the printed point).
json diode_point_atom(const json& peas, const DiodePointCard& c) {
    json atom = record_atom(peas, "diode");
    atom["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["modelParams"] =
        json{{"is", c.saturationCurrent}, {"n", c.emissionCoefficient}, {"rs", c.seriesResistance}};
    return atom;
}

// The ideal diode has no forward curve: a PIECEWISE_LINEAR request cannot be met (S10 open point 2).
void refuse_ideal_pwl(const SasLoweringRequest& rq, const std::string& name) {
    if (rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR)
        fail(SasErrorReason::PiecewiseLinearDiodeNotAvailable, {},
             "ideal diode '" + name + "' has no forward curve and no current range to fit a piecewise-linear "
             "diode to; the ideal diode is the DIDEAL card (request SPICE_DIODE_CARD)");
}

// ── DATASHEET TVS diode: the SPICE breakdown-diode model (ruling 25, Alf 2026-12-10; ABT #3049) ─────────────────

bool is_tvs(const json& ds) {
    return ds.contains("part") && ds.at("part").is_object() && ds.at("part").contains("subType")
           && ds.at("part").at("subType") == "tvs";
}

// A parasitic resistor atom (the CIAS emitter reads inputs.designRequirements.resistance to emit an R card; pins 1, 2).
// Mirrors CAS/src/CasConverter.cpp make_resistor_atom.
json make_resistor_atom(double r) {
    json atom;
    atom["resistor"] = json::object();
    atom["inputs"]["designRequirements"]["resistance"]["nominal"] = r;
    return atom;
}

// electrical.<key> as a positive finite number: absent -> nullopt; present but not one -> InvalidValue naming it.
std::optional<double> positive_value(const json& el, const char* key, const std::string& name, bool dimension) {
    const std::string f = std::string("manufacturerInfo.datasheetInfo.electrical.") + key;
    if (!el.contains(key)) return std::nullopt;
    double v;
    try {
        if (dimension) v = PEAS::resolve_dimensional_values(el.at(key));
        else if (el.at(key).is_number()) v = el.at(key).get<double>();
        else throw std::runtime_error("not a number");
    } catch (const std::exception&) {
        fail(SasErrorReason::InvalidValue, {f}, "TVS '" + name + "' electrical." + key + " has no numeric value: " +
             el.at(key).dump());
    }
    if (!std::isfinite(v) || !(v > 0.0))
        fail(SasErrorReason::InvalidValue, {f}, "TVS '" + name + "' electrical." + key + " must be a positive finite "
             "number, got " + num(v));
    return v;
}

// Ruling 25: BV = V_BR at IBV = I_T, CJO = C_J where printed (CIAS, from electrical), R = V_RWM / I_R where printed.
json tvs_leaf(const json& peas, const json& ds, const SasLoweringRequest& rq, const std::string& name,
              SasLowering& out) {
    const std::string P = "manufacturerInfo.datasheetInfo.electrical.";
    if (rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR)
        fail(SasErrorReason::PiecewiseLinearDiodeNotAvailable, {},
             "TVS '" + name + "': the piecewise-linear diode atom has no breakdown; a TVS is the SPICE breakdown-diode "
             "card (request SPICE_DIODE_CARD)");
    const json& el = ds.at("electrical");
    std::vector<std::string> missing;
    for (const char* k : {"breakdownVoltage", "zenerTestCurrent", "standoffVoltage", "polarity"})
        if (!el.contains(k)) missing.push_back(P + k);
    if (!missing.empty())
        fail(SasErrorReason::MissingField, missing,
             "TVS '" + name + "' cannot be lowered to the breakdown-diode model without " + join(missing) +
             " (V_BR at its test current I_T, the stand-off voltage, and whether it clamps one polarity)");
    if (!el.at("polarity").is_string())
        fail(SasErrorReason::InvalidValue, {P + "polarity"}, "TVS '" + name + "' electrical.polarity is not a string");
    const std::string pol = el.at("polarity").get<std::string>();
    if (pol != "unidirectional")
        fail(SasErrorReason::UnsupportedConfiguration, {P + "polarity"},
             "TVS '" + name + "' is " + pol + "; the breakdown-diode model is one unidirectional diode");

    TvsLowering t{};
    t.breakdownVoltage = *positive_value(el, "breakdownVoltage", name, true);
    t.breakdownCurrent = *positive_value(el, "zenerTestCurrent", name, false);
    t.standoffVoltage  = *positive_value(el, "standoffVoltage", name, false);
    if (!(t.standoffVoltage < t.breakdownVoltage))
        fail(SasErrorReason::InvalidValue, {P + "standoffVoltage", P + "breakdownVoltage"},
             "TVS '" + name + "' stand-off voltage " + num(t.standoffVoltage) + " V is not below its breakdown voltage " +
             num(t.breakdownVoltage) + " V");
    t.junctionCapacitance   = positive_value(el, "junctionCapacitance", name, true);     // a dimensionWithTolerance
    t.reverseLeakageCurrent = positive_value(el, "reverseLeakageCurrent", name, true);   // dwt (ruling 231)
    if (t.reverseLeakageCurrent) t.leakageResistance = t.standoffVoltage / *t.reverseLeakageCurrent;
    if (el.contains("forwardVoltage")) {
        if (!el.contains("forwardVoltageAt"))
            fail(SasErrorReason::MissingField, {P + "forwardVoltageAt"},
                 "TVS '" + name + "' states a forwardVoltage without the forwardVoltageAt current it was measured at");
        t.forward = TvsForwardModel::RECORD_FORWARD_POINT;
    } else {
        t.forward = TvsForwardModel::IDEAL_DIODE;
    }

    // The record itself, its modelParams replaced by the breakdown card (the stored ones are not this model).
    json atom = record_atom(peas, "diode");
    atom["semiconductor"]["diode"]["manufacturerInfo"]["datasheetInfo"]["modelParams"] =
        json{{"bv", t.breakdownVoltage}, {"ibv", t.breakdownCurrent}};
    json components = json::array({json{{"name", "D"}, {"data", atom}}});
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> nets = {
        {"anode", {{"D", "anode"}}}, {"cathode", {{"D", "cathode"}}}};
    if (t.leakageResistance) {
        components.push_back(json{{"name", "Rleak"}, {"data", make_resistor_atom(*t.leakageResistance)}});
        nets[0].second.push_back({"Rleak", "1"});
        nets[1].second.push_back({"Rleak", "2"});
    }
    out.tvs = t;
    return build_leaf(name, {"anode", "cathode"}, components, nets);
}

json diode_leaf(const json& peas, const PEAS::Fidelity& fidelity, const SasLoweringRequest& rq,
                const std::string& name, SasLowering& out) {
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
        const json& ds = *datasheet_info(peas.at("semiconductor").at("diode"));
        if (is_tvs(ds)) {
            if (rq.standIn())
                fail(SasErrorReason::InvalidRequest, {"standIn"}, "TVS '" + name + "' has its own model, not a stand-in");
            return tvs_leaf(peas, ds, rq, name, out);
        }
        if (!elecOpt->get_forward_voltage())
            fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical.forwardVoltage"},
                 "real diode '" + name + "': electrical.forwardVoltage missing");
        if (rq.standIn()) {   // DIODE_FORWARD_POINT: sas_lower refused any other
            out.diodePointCard = diode_point_card(ds, name, rq);
            atom = diode_point_atom(peas, *out.diodePointCard);
        } else {
            const LinearDiodeFit& fit = diode_fit(ds, name, rq, out);
            atom = rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR ? make_pwl_diode_atom(fit, rq.offState())
                                                                   : diode_card_atom(peas, *out.diodeCard);
        }
    } else {
        // The requirements seed. A diode that is not selected yet may state the junction capacitance it is
        // designed with (inputs.designRequirements.junctionCapacitance at junctionCapacitanceVr); the seed
        // carries the document's inputs, so the CIAS emitter puts that capacitance on the ideal .model card.
        refuse_ideal_pwl(rq, name);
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

json multi_diode_leaf(const json& peas, const PEAS::Fidelity& fidelity, const SasLoweringRequest& rq,
                      const std::string& name, SasLowering& out) {
    const json& diode = peas.at("semiconductor").at("diode");
    const MultiDiodeTopology& t = multi_diode_topology(diode, name);
    // Each diode's atom. Real: the record's electrical block and curve describe ONE diode of the package (per the
    // schema), so every diode gets the same atom: the piecewise-linear diode fitted to that curve, or the record
    // itself with the card fitted to that curve (modelParams {is, n, rs}). Ideal: the requirements seed. The count is the
    // leaf's structure, not an atom field.
    json diodeAtom;
    if (fidelity.is_real()) {
        diode.get<Diode>();   // validate structure
        const json& ds = *datasheet_info(diode);
        if (!ds.contains("electrical"))
            fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical"},
                 "real diode '" + name + "' has no electrical block");
        if (!ds.at("electrical").contains("forwardVoltage"))
            fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical.forwardVoltage"},
                 "real diode '" + name + "': electrical.forwardVoltage missing");
        if (rq.standIn()) {   // DIODE_FORWARD_POINT: sas_lower refused any other
            out.diodePointCard = diode_point_card(ds, name, rq);
            diodeAtom = diode_point_atom(peas, *out.diodePointCard);
        } else {
            const LinearDiodeFit& fit = diode_fit(ds, name, rq, out);
            diodeAtom = rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR ? make_pwl_diode_atom(fit, rq.offState())
                                                                        : diode_card_atom(peas, *out.diodeCard);
        }
    } else {
        refuse_ideal_pwl(rq, name);
        diodeAtom = seed_atom(peas, "diode", name);
    }
    json components = json::array();
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> netEps;
    for (const auto& d : t.diodes) {
        components.push_back(json{{"name", d.atom}, {"data", diodeAtom}});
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

json optocoupler_leaf(const json& peas, const PEAS::Fidelity& fidelity, const SasLoweringRequest& rq,
                      const std::string& name) {
    const json& opto = peas.at("semiconductor").at("optocoupler");
    const std::string P = "manufacturerInfo.datasheetInfo.electrical.";
    // The LED atom is a SAS diode (rectifier fields: reverse voltage, forward current, Vf) of the record's own
    // input ratings; the collector stage needs CTR and the saturation point.
    const std::vector<std::string> needed = {"inputForwardVoltage", "inputForwardVoltageCurrent",
                                             "inputReverseVoltageMax", "inputForwardCurrentMax",
                                             "currentTransferRatio", "saturationVoltage",
                                             "saturationVoltageCollectorCurrent"};
    if (!fidelity.is_real()) {
        std::vector<std::string> f;
        for (const auto& k : needed) f.push_back(P + k);
        fail(SasErrorReason::MissingField, f,
             "optocoupler '" + name + "' has no ideal realization: bind a part whose record states " + join(f));
    }
    opto.get<Optocoupler>();   // validate structure
    if (rq.diodeModel() == DiodeModel::PIECEWISE_LINEAR)
        fail(SasErrorReason::PiecewiseLinearDiodeNotAvailable, {},
             "optocoupler '" + name + "': the SAS optocoupler schema has no LED forward curve to fit a "
             "piecewise-linear diode to (request SPICE_DIODE_CARD)");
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
    led["reverseVoltage"] = el.at("inputReverseVoltageMax");
    led["forwardCurrent"] = el.at("inputForwardCurrentMax");
    led["forwardVoltage"] = json{{"nominal", vf}};   // a PEAS dimensionWithTolerance (ruling 231)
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

    json components = json::array({json{{"name", "LED"}, {"data", embedded_diode_atom(opto, led, std::nullopt)}},
                                   json{{"name", "CTR"}, {"data", ctrl}}});
    return build_leaf(name, {"anode", "cathode", "collector", "emitter"}, components,
                      {{"anode", {{"LED", "anode"}}},
                       {"led_k", {{"LED", "cathode"}, {"CTR", "sp"}}},
                       {"cathode", {{"CTR", "sn"}}},
                       {"collector", {{"CTR", "c"}}},
                       {"emitter", {{"CTR", "e"}}}});
}

} // namespace

SasLoweringRequest SasLoweringRequest::piecewise_linear_diode(DiodeOffState offState,
                                                              std::optional<double> junctionTemperature,
                                                              std::optional<CossModel> cossModel) {
    if (junctionTemperature && !std::isfinite(*junctionTemperature))
        fail(SasErrorReason::InvalidRequest, {"junctionTemperature"}, "the junction temperature must be finite");
    if (offState.kind == DiodeOffStateKind::PARALLEL_CONDUCTANCE) {
        if (!offState.conductance || !std::isfinite(*offState.conductance) || !(*offState.conductance > 0.0))
            fail(SasErrorReason::InvalidRequest, {"offState.conductance"},
                 "a parallelConductance off state needs a finite conductance > 0");
    } else if (offState.conductance) {
        fail(SasErrorReason::InvalidRequest, {"offState.conductance"}, "an open off state states no conductance");
    }
    return SasLoweringRequest(DiodeModel::PIECEWISE_LINEAR, offState, junctionTemperature, cossModel);
}

SasLoweringRequest SasLoweringRequest::spice_diode_card(std::optional<double> junctionTemperature,
                                                        std::optional<CossModel> cossModel) {
    if (junctionTemperature && !std::isfinite(*junctionTemperature))
        fail(SasErrorReason::InvalidRequest, {"junctionTemperature"}, "the junction temperature must be finite");
    return SasLoweringRequest(DiodeModel::SPICE_DIODE_CARD, std::nullopt, junctionTemperature, cossModel);
}

SasLoweringRequest SasLoweringRequest::with_stand_in(SemiconductorStandIn standIn) const {
    SasLoweringRequest r = *this;
    r.standIn_ = standIn;
    return r;
}

const DiodeOffState& SasLoweringRequest::offState() const {
    if (!offState_)
        fail(SasErrorReason::InvalidRequest, {"offState"}, "a SPICE_DIODE_CARD request has no diode off state");
    return *offState_;
}

double continuous_current_rating_case_25c(const json& datasheetInfo, ContinuousCurrentRatingField field,
                                          const std::string& name) {
    const char* key = nullptr;
    RatingSign sign = RatingSign::EITHER;
    switch (field) {
        case ContinuousCurrentRatingField::MOSFET_CONTINUOUS_DRAIN_CURRENT:
            key = "continuousDrainCurrent";
            sign = mosfet_rating_sign(datasheetInfo);
            break;
        case ContinuousCurrentRatingField::MOSFET_BODY_DIODE_CONTINUOUS_CURRENT:
            key = "bodyDiodeContinuousCurrent";
            sign = mosfet_rating_sign(datasheetInfo);
            break;
        case ContinuousCurrentRatingField::IGBT_CONTINUOUS_COLLECTOR_CURRENT:
            key = "continuousCollectorCurrent";
            sign = RatingSign::POSITIVE;   // an IGBT prints a positive collector current
            break;
    }
    if (!key) throw std::logic_error("SAS: continuous_current_rating_case_25c: field is not a ContinuousCurrentRatingField");
    if (!datasheetInfo.is_object() || !datasheetInfo.contains("electrical") || !datasheetInfo.at("electrical").is_object())
        fail(SasErrorReason::MissingField, {"manufacturerInfo.datasheetInfo.electrical"},
             "'" + name + "' has no datasheetInfo.electrical to read " + key + " from");
    return rated_current_case_25c(datasheetInfo.at("electrical"), key, name,
                                  "the continuous rating at Tc = 25 C was asked for", sign);
}

SasLoweringRequest request_from_json(const json& r) {
    if (!r.is_object()) fail(SasErrorReason::InvalidRequest, {}, "the lowering request is not an object");
    // standIn is optional; present, it is one of the names.
    if (r.contains("standIn")) {
        SemiconductorStandIn si;
        if (r.at("standIn") == "DIODE_FORWARD_POINT") si = SemiconductorStandIn::DIODE_FORWARD_POINT;
        else if (r.at("standIn") == "MOSFET_PRINTED_VALUES") si = SemiconductorStandIn::MOSFET_PRINTED_VALUES;
        else fail(SasErrorReason::InvalidRequest, {"standIn"},
                  "the request's standIn is not DIODE_FORWARD_POINT or MOSFET_PRINTED_VALUES");
        json rest = r;
        rest.erase("standIn");
        return request_from_json(rest).with_stand_in(si);
    }
    // junctionTemperature is optional (a DATASHEET lowering refuses its absence, sas_lower); present, it is a number.
    std::optional<double> tj;
    if (r.contains("junctionTemperature")) {
        if (!r.at("junctionTemperature").is_number())
            fail(SasErrorReason::InvalidRequest, {"junctionTemperature"}, "the request's junctionTemperature is not a number");
        tj = r.at("junctionTemperature").get<double>();
    }
    // cossModel is optional (a DATASHEET MOSFET with a Coss curve refuses its absence); present, it is one of the names.
    std::optional<CossModel> coss;
    if (r.contains("cossModel")) {
        const json& c = r.at("cossModel");
        if (c.is_string() && c.get<std::string>() == "PIECEWISE_LINEAR_CHARGE") coss = CossModel::PIECEWISE_LINEAR_CHARGE;
        else if (c.is_string() && c.get<std::string>() == "PIECEWISE_LINEAR_CAPACITANCE")
            coss = CossModel::PIECEWISE_LINEAR_CAPACITANCE;
        else
            fail(SasErrorReason::InvalidRequest, {"cossModel"},
                 "the request's cossModel is not PIECEWISE_LINEAR_CHARGE or PIECEWISE_LINEAR_CAPACITANCE");
    }
    if (!r.contains("diodeModel") || !r.at("diodeModel").is_string())
        fail(SasErrorReason::InvalidRequest, {"diodeModel"}, "the request states no diodeModel");
    const std::string m = r.at("diodeModel").get<std::string>();
    if (m == "SPICE_DIODE_CARD") {
        if (r.contains("offState"))
            fail(SasErrorReason::InvalidRequest, {"offState"}, "a SPICE_DIODE_CARD request states no offState");
        return SasLoweringRequest::spice_diode_card(tj, coss);
    }
    if (m != "PIECEWISE_LINEAR")
        fail(SasErrorReason::InvalidRequest, {"diodeModel"}, "unknown diodeModel '" + m + "'");
    if (!r.contains("offState") || !r.at("offState").is_object() || !r.at("offState").contains("kind")
        || !r.at("offState").at("kind").is_string())
        fail(SasErrorReason::InvalidRequest, {"offState"}, "a PIECEWISE_LINEAR request states no offState.kind");
    const json& o = r.at("offState");
    const std::string k = o.at("kind").get<std::string>();
    if (k == "open") {
        if (o.size() != 1) fail(SasErrorReason::InvalidRequest, {"offState"}, "an open off state has only 'kind'");
        return SasLoweringRequest::piecewise_linear_diode(DiodeOffState::open(), tj, coss);
    }
    if (k == "parallelConductance") {
        if (!o.contains("conductance") || !o.at("conductance").is_number() || o.size() != 2)
            fail(SasErrorReason::InvalidRequest, {"offState.conductance"},
                 "a parallelConductance off state states 'kind' and a numeric 'conductance'");
        return SasLoweringRequest::piecewise_linear_diode(
            DiodeOffState::parallel_conductance(o.at("conductance").get<double>()), tj, coss);
    }
    fail(SasErrorReason::InvalidRequest, {"offState.kind"}, "unknown offState kind '" + k + "'");
}

SasLowering sas_lower(const json& peas, const PEAS::Fidelity& fidelity, const SasLoweringRequest& rq,
                      const std::string& name) {
    if (fidelity.origin == PEAS::Fidelity::Origin::MKF_MODEL)
        fail(SasErrorReason::OriginNotSupported, {}, "MKF_MODEL origin is only valid for MAS (magnetic)");
    if (!peas.contains("semiconductor"))
        fail(SasErrorReason::MissingField, {"semiconductor"}, "not a semiconductor PEAS document");
    // The analysis junction temperature: required by every DATASHEET lowering (Alf 2026-12-08), never read by a
    // REQUIREMENTS one.
    if (fidelity.origin == PEAS::Fidelity::Origin::DATASHEET && !rq.junctionTemperature())
        fail(SasErrorReason::JunctionTemperatureNotStated, {"junctionTemperature"},
             "DATASHEET lowering of '" + name + "' needs the analysis junction temperature; the request states none");
    const auto& semi = peas.at("semiconductor");
    if (rq.standIn()) {
        bool applies = false;
        switch (*rq.standIn()) {
            case SemiconductorStandIn::DIODE_FORWARD_POINT: applies = semi.contains("diode"); break;
            case SemiconductorStandIn::MOSFET_PRINTED_VALUES: applies = semi.contains("mosfet"); break;
        }
        if (!applies || fidelity.origin != PEAS::Fidelity::Origin::DATASHEET)
            fail(SasErrorReason::InvalidRequest, {"standIn"},
                 "the stand-in asked for '" + name + "' does not apply to it (kind of part, or not a DATASHEET lowering)");
    }
    SasLowering out;
    if (semi.contains("mosfet")) out.leaf = mosfet_leaf(peas, fidelity, rq, name, out);
    else if (semi.contains("diode"))
        out.leaf = is_multi_diode(semi.at("diode")) ? multi_diode_leaf(peas, fidelity, rq, name, out)
                                                    : diode_leaf(peas, fidelity, rq, name, out);
    else if (semi.contains("bjt"))         out.leaf = bjt_leaf(peas, fidelity, name);
    else if (semi.contains("optocoupler")) out.leaf = optocoupler_leaf(peas, fidelity, rq, name);
    else
        fail(SasErrorReason::UnsupportedConfiguration, {},
             "only mosfet/diode/bjt/optocoupler are lowered (igbt = Phase 3; module lowering not implemented)");
    return out;
}

json sas_to_cias(const json& peas, const PEAS::Fidelity& fidelity, const SasLoweringRequest& rq,
                 const std::string& name) {
    return sas_lower(peas, fidelity, rq, name).leaf;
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
