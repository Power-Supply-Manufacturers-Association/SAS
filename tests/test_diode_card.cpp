// The SPICE diode card SAS fits to a part's forward curve (decision 10, Alf 2026-12-08 evening; serves decision 5a).
// Expected IS / N / RS / errors recomputed independently with scipy.optimize.lsq_linear (bounded-variable least
// squares, a different algorithm from SAS's face enumeration):
// /home/alf/PSMA/.wt-diodefit/scripts/diodecard_expected.py over the TAS records in diodecard_fixtures.inc.
#include "SasConverter.hpp"
#include "Fidelity.hpp"
#include "CiasConverter.hpp"
#include "CiasCircuitConverter.hpp"
#include <nlohmann/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cmath>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using nlohmann::json;
using PEAS::Fidelity;

#include "wp0a2_fixtures.inc"      // kMUR460 (Vishay, TAS verbatim)
#include "diodecard_fixtures.inc"  // C4D10120A, 1N5404, V10PM10-M3/H, C3M0021120K, IPW60R024CFD7 (TAS verbatim)
#include "standin_fixtures.inc"    // CSD16415Q5 (no rated body-diode current), B520C (no forward curve)
#include "tvs_fixtures.inc"        // SMAJ75A (Diodes Inc., Bourns), 5.0SMDJ75A, SMBJ58A, SMDJ75CA-HR (TAS verbatim)

namespace {

bool rel_near(double a, double b, double tol) { return std::fabs(a - b) <= tol * std::fabs(b); }

template <class F>
std::optional<SAS::SasErrorReason> refusal(F&& f) {
    try { f(); } catch (const SAS::SasConversionError& e) { return e.reason(); } catch (const std::exception&) {}
    return std::nullopt;
}

const json& find_component(const json& leaf, const std::string& name) {
    for (const auto& c : leaf.at("components")) if (c.at("name") == name) return c.at("data");
    throw std::runtime_error("no component " + name);
}

json& datasheet(json& doc, const char* kind) {
    return doc["semiconductor"][kind]["manufacturerInfo"]["datasheetInfo"];
}

std::string emitted(const json& leaf) {
    json brick = leaf;
    if (!brick.contains("name")) brick["name"] = "leaf";
    return CIAS::CiasCircuitConverter().to_subckt(CIAS::CiasCircuit::from_json(brick));
}

// The curve's V at the fit samples, and the card's V there, both computed here (not by SAS).
struct Errors { double maxRel, maxAbs, rms; };
Errors card_vs_curve(const json& curve, double iRated, double is, double nCard, double rs) {
    const auto x = curve.at("xData").get<std::vector<double>>();
    const auto y = curve.at("yData").get<std::vector<double>>();
    const double lo = 0.1 * iRated, hi = iRated;
    Errors e{0, 0, 0};
    for (int k = 0; k <= 100; ++k) {
        const double i = lo + (hi - lo) * k / 100.0;
        size_t u = 1;
        while (u + 1 < x.size() && x[u] < i) ++u;
        const double v = y[u - 1] + (i - x[u - 1]) / (x[u] - x[u - 1]) * (y[u] - y[u - 1]);
        const double vc = nCard * SAS::IDEAL_DIODE_VT * std::log1p(i / is) + rs * i;
        e.maxRel = std::max(e.maxRel, std::fabs(vc - v) / v);
        e.maxAbs = std::max(e.maxAbs, std::fabs(vc - v));
        e.rms += (vc - v) * (vc - v);
    }
    e.rms = std::sqrt(e.rms / 101.0);
    return e;
}

struct Expected {
    const char* label;
    double is, n, nCard, rs, maxRel;
    SAS::DiodeCardEmissionBound bound;
};

void check_card(const SAS::DiodeCardFit& f, const json& modelParams, const json& curve, double iRated,
                const Expected& x) {
    INFO(x.label);
    CHECK(rel_near(f.saturationCurrent, x.is, 1e-6));
    CHECK(rel_near(f.emissionCoefficient, x.n, 1e-7));
    CHECK(rel_near(f.cardEmissionCoefficient, x.nCard, 1e-7));
    CHECK(rel_near(f.seriesResistance, x.rs, 1e-6));
    CHECK(f.emissionBound == x.bound);
    CHECK_FALSE(f.seriesResistanceAtZero);
    CHECK(f.emissionCoefficient >= SAS::DIODE_CARD_N_MIN);
    CHECK(f.emissionCoefficient <= SAS::DIODE_CARD_N_MAX);
    CHECK(f.points == 101);
    CHECK(rel_near(f.currentMin, 0.1 * iRated, 1e-12));
    CHECK(f.currentMax == iRated);
    // The atom states exactly the card, and the card reproduces the curve within the stated bound.
    CHECK(modelParams == json{{"is", f.saturationCurrent}, {"n", f.cardEmissionCoefficient}, {"rs", f.seriesResistance}});
    const Errors e = card_vs_curve(curve, iRated, f.saturationCurrent, f.cardEmissionCoefficient, f.seriesResistance);
    CHECK(e.maxRel <= SAS::DIODE_CARD_MAX_RELATIVE_ERROR);
    CHECK(rel_near(e.maxRel, x.maxRel, 1e-5));
    CHECK(rel_near(f.maxRelativeError, e.maxRel, 1e-9));
    CHECK(rel_near(f.maxAbsoluteError, e.maxAbs, 1e-9));
    CHECK(rel_near(f.rmsError, e.rms, 1e-9));
}

const SAS::SasLoweringRequest kCard25 = SAS::SasLoweringRequest::spice_diode_card(25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
const Fidelity kReal(Fidelity::Origin::DATASHEET);

} // namespace

TEST_CASE("SAS diode card: discrete diodes fitted to their curve over [0.1 I_F, I_F]", "[sas][diodecard]") {
    using B = SAS::DiodeCardEmissionBound;
    struct Part { const char* doc; Expected x; };
    const std::vector<Part> parts = {
        // Si fast-recovery (ultrafast), 4 A: the unbounded optimum is N = 5.4 (IS 1.3 mA); bounded N = 2.
        {kMUR460,   {"MUR460",    4.236466063e-08, 2.0, 1.98766665, 0.05987938003, 0.05865904801, B::AT_UPPER_BOUND}},
        // SiC Schottky, 10 A: the unbounded optimum is N = 7.95 (IS 7.9 mA); bounded N = 2.
        {kC4D10120A, {"C4D10120A", 1.530085299e-09, 2.0, 1.98766665, 0.03711227743, 0.08012525725, B::AT_UPPER_BOUND}},
        // Si rectifier, 3 A, and Si Schottky, 10 A: inside the range.
        {k1N5404,   {"1N5404",    4.681728333e-10, 1.339885041, 1.331622405, 0.02870266785, 0.006560210134, B::INSIDE}},
        {kV10PM10,  {"V10PM10-M3/H", 2.124171322e-07, 1.077359174, 1.07071545, 0.01863293122, 0.002867807564, B::INSIDE}},
    };
    for (const auto& p : parts) {
        const json doc = json::parse(p.doc);
        const SAS::SasLowering low = SAS::sas_lower(doc, kReal, kCard25, "D1");
        INFO(p.x.label);
        REQUIRE(low.diodeCard.has_value());
        CHECK(low.diodeCard->curveTemperature == 25.0);
        const json& ds = doc.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo");
        const json& atom = find_component(low.leaf, "D");
        const json& ads = atom.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo");
        check_card(*low.diodeCard, ads.at("modelParams"), ds.at("curves").at("forwardVoltageVsCurrent"),
                   ds.at("electrical").at("forwardCurrent").get<double>(), p.x);
        // The card CIAS emits is the fitted one (not the single-point IS, N = 1, RS = 1e-6 card).
        const std::string sub = emitted(low.leaf);
        INFO(sub);
        CHECK(sub.find(" N=1 RS=1e-6") == std::string::npos);
        CHECK(sub.find(" RS=" + [&] { std::ostringstream o; o.precision(10); o << low.diodeCard->seriesResistance;
                                       return o.str(); }()) != std::string::npos);
    }
    // C4D10120A states no curve temperature: the card is bounded at the request's Tj.
    CHECK(SAS::sas_lower(json::parse(kC4D10120A), kReal, kCard25, "D1").diodeCard->curveTemperatureSource
          == SAS::DiodeCardTemperatureSource::REQUEST);
    CHECK(SAS::sas_lower(json::parse(k1N5404), kReal, kCard25, "D1").diodeCard->curveTemperatureSource
          == SAS::DiodeCardTemperatureSource::CURVE);
    // The record's stored modelParams (C4D10120A: is 1e-16, n 1.02, rs 0.08, cj0, vj, m, bv) are not carried.
    const SAS::SasLowering c4d = SAS::sas_lower(json::parse(kC4D10120A), kReal, kCard25, "D1");
    CHECK(find_component(c4d.leaf, "D").at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo")
              .at("modelParams").size() == 3);
    // A PIECEWISE_LINEAR request fits no card.
    const auto pwl = SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE);
    CHECK_FALSE(SAS::sas_lower(json::parse(kMUR460), kReal, pwl, "D1").diodeCard.has_value());
}

TEST_CASE("SAS diode card: MOSFET body diodes (C3M0021120K, IPW60R024CFD7) over [0.1 I_S, I_S]", "[sas][diodecard]") {
    using B = SAS::DiodeCardEmissionBound;
    struct Case { const char* doc; double tj; size_t member; Expected x; };
    const std::vector<Case> cases = {
        // SiC body diode at V_GS = -4 V, I_S = 90 A. The single-point card was IS = 1.18e-100, N = 1 (60 % off).
        {kC3M0021120K, 25.0, 0,  {"C3M0021120K 25C", 8.612397364e-32, 2.0, 1.98766665, 0.0238412259, 0.06721149865,
                                  B::AT_UPPER_BOUND}},
        {kC3M0021120K, 175.0, 1, {"C3M0021120K 175C", 2.117267256e-18, 2.0, 2.987666642, 0.02123948543, 0.06490534902,
                                  B::AT_UPPER_BOUND}},
        // Si superjunction body diode, I_S = 77 A.
        {kIPW60R024CFD7, 25.0, 0,  {"IPW60R024CFD7 25C", 2.636417963e-11, 1.186831284, 1.179512481, 0.004172517911,
                                    0.0008636347464, B::INSIDE}},
        {kIPW60R024CFD7, 125.0, 1, {"IPW60R024CFD7 125C", 4.321762929e-07, 1.17622675, 1.561048922, 0.004192700163,
                                    0.001216112494, B::INSIDE}},
    };
    for (const auto& c : cases) {
        const json doc = json::parse(c.doc);
        const SAS::SasLowering low = SAS::sas_lower(doc, kReal, SAS::SasLoweringRequest::spice_diode_card(c.tj, SAS::CossModel::PIECEWISE_LINEAR_CHARGE), "Q1");
        INFO(c.x.label);
        REQUIRE(low.bodyDiodeCard.has_value());
        CHECK(low.bodyDiodeCard->curve.source == SAS::CurveSource::FAMILY_MEMBER);
        CHECK(low.bodyDiodeCard->curveTemperature == c.tj);
        CHECK(low.bodyDiodeCard->ratedCurrentSource == SAS::FitCurrentSource::BODY_DIODE_CONTINUOUS_CURRENT);
        const json& ds = doc.at("semiconductor").at("mosfet").at("manufacturerInfo").at("datasheetInfo");
        const json& dbody = find_component(low.leaf, "Dbody");
        check_card(*low.bodyDiodeCard,
                   dbody.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo").at("modelParams"),
                   ds.at("curves").at("bodyDiodeVf").at(c.member),
                   ds.at("electrical").at("bodyDiodeContinuousCurrent").get<double>(), c.x);
        // IS stays physical: never the 1e-100 of the single-point card.
        CHECK(low.bodyDiodeCard->saturationCurrent > 1e-40);
        CHECK(emitted(low.leaf).find(" N=1 RS=1e-6") == std::string::npos);
    }
}

TEST_CASE("SAS diode card: a MOSFET without a rated body-diode current is fitted up to its curve's last drawn point",
          "[sas][diodecard][lastpoint]") {
    // Ruling 146 (Alf 2026-12-14). Expected values: scipy.optimize.lsq_linear and numpy.polyfit over the record's curve.
    using F = SAS::FitCurrentSource;
    const json doc = json::parse(kCSD16415Q5);
    const json& curve = doc.at("semiconductor").at("mosfet").at("manufacturerInfo").at("datasheetInfo").at("curves")
                            .at("bodyDiodeVf");
    const double last = curve.at("xData").back().get<double>();
    REQUIRE(last == 95.288);
    const SAS::SasLowering low = SAS::sas_lower(doc, kReal, kCard25, "Q1");
    REQUIRE(low.bodyDiode.has_value());
    REQUIRE(low.bodyDiodeCard.has_value());
    REQUIRE(low.coss.has_value());
    CHECK(low.bodyDiode->ratedCurrentSource == F::BODY_DIODE_CURVE_LAST_POINT);
    CHECK(low.bodyDiodeCard->ratedCurrentSource == F::BODY_DIODE_CURVE_LAST_POINT);
    CHECK(low.bodyDiode->ratedCurrent == last);
    CHECK(low.coss->ratedBodyDiodeCurrent == last);
    CHECK(rel_near(low.bodyDiode->forwardVoltage, 0.7577488996, 1e-8));
    CHECK(rel_near(low.bodyDiode->resistance, 0.001307278328, 1e-8));
    CHECK(rel_near(low.coss->belowZeroVoltage, -(0.7577488996 + 0.001307278328 * last), 1e-8));
    const json& params = find_component(low.leaf, "Dbody").at("semiconductor").at("diode").at("manufacturerInfo")
                             .at("datasheetInfo").at("modelParams");
    check_card(*low.bodyDiodeCard, params, curve, last,
               {"CSD16415Q5", 3.712060353e-09, 1.339634789, 1.331373697, 0.0005161082455, 0.003154539703,
                SAS::DiodeCardEmissionBound::INSIDE});
    // Below the fit range (9.5 A and up) the card still follows the drawn curve: within 20 mV from 1 A, where the
    // converters that use this part run (the curve there is 0.69 .. 0.75 V).
    const auto x = curve.at("xData").get<std::vector<double>>();
    const auto y = curve.at("yData").get<std::vector<double>>();
    size_t checked = 0;
    for (size_t k = 0; k < x.size(); ++k) {
        if (x[k] < 0.9) continue;
        INFO(x[k]);
        const double v = low.bodyDiodeCard->cardEmissionCoefficient * SAS::IDEAL_DIODE_VT
                             * std::log1p(x[k] / low.bodyDiodeCard->saturationCurrent)
                         + low.bodyDiodeCard->seriesResistance * x[k];
        CHECK(std::fabs(v - y[k]) < 0.020);
        ++checked;
    }
    CHECK(checked >= 5);

    // A stated rating is used as before.
    json rated = doc;
    datasheet(rated, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = 40.0;
    const SAS::SasLowering r = SAS::sas_lower(rated, kReal, kCard25, "Q1");
    CHECK(r.bodyDiode->ratedCurrentSource == F::BODY_DIODE_CONTINUOUS_CURRENT);
    CHECK(r.bodyDiodeCard->currentMax == 40.0);
    // One that is there but is no positive current is still refused: it is bad data, not an absent rating.
    for (const json& bad : {json(0.0), json(-3.0), json(nullptr)}) {
        INFO(bad.dump());
        datasheet(rated, "mosfet")["electrical"]["bodyDiodeContinuousCurrent"] = bad;
        CHECK(refusal([&] { SAS::sas_lower(rated, kReal, kCard25, "Q1"); }) == SAS::SasErrorReason::MissingField);
    }
    // A curve that starts above a tenth of its last current cannot carry the fit.
    json high = doc;
    datasheet(high, "mosfet")["curves"]["bodyDiodeVf"] =
        json{{"xLabel", "I"}, {"xData", {20.0, 60.0, 95.0}}, {"yLabel", "V"}, {"yData", {0.79, 0.84, 0.88}}};
    CHECK(refusal([&] { SAS::sas_lower(high, kReal, kCard25, "Q1"); }) == SAS::SasErrorReason::FitRangeNotCovered);
}

TEST_CASE("SAS diode stand-in: a diode without a curve runs through its own printed V_F at I_F", "[sas][diodecard][standin]") {
    // Ruling 141 (Alf 2026-12-14). B520C: V_F = 0.55 V at 5 A; IS = 5 / (exp((0.55 - 5e-6) / 0.025852) - 1) by hand.
    using R = SAS::SasErrorReason;
    using S = SAS::SemiconductorStandIn;
    const json doc = json::parse(kB520C);
    const SAS::SasLoweringRequest point = kCard25.with_stand_in(S::DIODE_FORWARD_POINT);
    // Not asked for: refused as before.
    CHECK(refusal([&] { SAS::sas_lower(doc, kReal, kCard25, "D1"); }) == R::DiodeCurveMissing);

    const SAS::SasLowering low = SAS::sas_lower(doc, kReal, point, "D1");
    REQUIRE(low.diodePointCard.has_value());
    CHECK_FALSE(low.diodeCard.has_value());
    CHECK_FALSE(low.diode.has_value());
    const SAS::DiodePointCard& c = *low.diodePointCard;
    CHECK(c.forwardVoltage == 0.55);
    CHECK(c.forwardCurrent == 5.0);
    CHECK(rel_near(c.saturationCurrent, 5.0 / (std::exp(0.549995 / 0.025852) - 1.0), 1e-9));
    auto drop = [&](double i) {
        return c.emissionCoefficient * SAS::IDEAL_DIODE_VT * std::log1p(i / c.saturationCurrent) + c.seriesResistance * i;
    };
    CHECK(rel_near(drop(5.0), 0.55, 1e-12));
    CHECK(std::fabs(drop(0.5) - (0.55 - 0.025852 * std::log(10.0))) < 1e-4);   // 60 mV per decade, nothing more
    // The emitted card is this one, not the record's stored modelParams (is 2e-05, n 1.02, rs 0.005).
    const json& mp = find_component(low.leaf, "D").at("semiconductor").at("diode").at("manufacturerInfo")
                         .at("datasheetInfo").at("modelParams");
    CHECK(mp == json{{"is", c.saturationCurrent}, {"n", 1.0}, {"rs", SAS::IDEAL_DIODE_RS}});
    CHECK(emitted(low.leaf).find(" N=1 RS=1e-06 CJO=") != std::string::npos);
    CHECK(emitted(low.leaf).find("BV=20") != std::string::npos);

    // Without the whole point the part is refused; the missing half is named.
    for (const char* key : {"forwardVoltage", "forwardVoltageAt"}) {
        INFO(key);
        json part = doc;
        datasheet(part, "diode")["electrical"].erase(key);
        if (std::string(key) == "forwardVoltageAt")
            CHECK(refusal([&] { SAS::sas_lower(part, kReal, point, "D1"); }) == R::MissingField);
        else
            CHECK_THROWS(SAS::sas_lower(part, kReal, point, "D1"));
        datasheet(part, "diode")["electrical"][key] = 0.0;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, point, "D1"); }) == R::InvalidValue);
    }
    // Never ignored where it does not apply.
    CHECK(refusal([&] { SAS::sas_lower(json::parse(kMUR460), kReal, point, "D1"); }) == R::InvalidRequest);       // has the curve
    CHECK(refusal([&] { SAS::sas_lower(json::parse(kCSD16415Q5), kReal, point, "Q1"); }) == R::InvalidRequest);   // a MOSFET
    CHECK(refusal([&] { SAS::sas_lower(doc, Fidelity(Fidelity::Origin::REQUIREMENTS), point, "D1"); }) == R::InvalidRequest);
    CHECK(refusal([&] {
        SAS::sas_lower(doc, kReal, SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, std::nullopt)
                                       .with_stand_in(S::DIODE_FORWARD_POINT), "D1");
    }) == R::PiecewiseLinearDiodeNotAvailable);
    // The JSON request.
    const json rq{{"diodeModel", "SPICE_DIODE_CARD"}, {"junctionTemperature", 25.0}, {"standIn", "DIODE_FORWARD_POINT"}};
    CHECK(SAS::sas_to_cias(doc, kReal, SAS::request_from_json(rq), "D1") == low.leaf);
    json bad = rq;
    bad["standIn"] = "GENERIC";
    CHECK(refusal([&] { SAS::request_from_json(bad); }) == R::InvalidRequest);
}

TEST_CASE("SAS diode stand-in: V_F as a dimensionWithTolerance builds the same card as the bare value",
          "[sas][diodecard][standin][vfdwt]") {
    // Ruling 231 (Alf 2026-12-26): electrical.forwardVoltage is a PEAS dimensionWithTolerance, resolved NOMINAL.
    // TEST INPUT (B520C's own I_F = 5 A, V_F set to 1.5 V): {nominal 1.5, maximum 1.8} and the bare 1.5 the record
    // carried before the migration give the same one-point card, and so do {minimum 1.2, maximum 1.8} (the mid).
    using R = SAS::SasErrorReason;
    const SAS::SasLoweringRequest point = kCard25.with_stand_in(SAS::SemiconductorStandIn::DIODE_FORWARD_POINT);
    auto lower_with = [&](const json& vf) {
        json d = json::parse(kB520C);
        datasheet(d, "diode")["electrical"]["forwardVoltage"] = vf;
        return SAS::sas_lower(d, kReal, point, "D1");
    };
    const SAS::SasLowering bare = lower_with(1.5);
    REQUIRE(bare.diodePointCard.has_value());
    CHECK(bare.diodePointCard->forwardVoltage == 1.5);
    CHECK(bare.diodePointCard->forwardCurrent == 5.0);
    for (const json& vf : {json{{"nominal", 1.5}, {"maximum", 1.8}}, json{{"minimum", 1.2}, {"maximum", 1.8}}}) {
        INFO(vf.dump());
        const SAS::SasLowering dwt = lower_with(vf);
        REQUIRE(dwt.diodePointCard.has_value());
        CHECK(dwt.diodePointCard->forwardVoltage == bare.diodePointCard->forwardVoltage);
        CHECK(dwt.diodePointCard->forwardCurrent == bare.diodePointCard->forwardCurrent);
        CHECK(dwt.diodePointCard->saturationCurrent == bare.diodePointCard->saturationCurrent);
        CHECK(dwt.diodePointCard->emissionCoefficient == bare.diodePointCard->emissionCoefficient);
        CHECK(dwt.diodePointCard->seriesResistance == bare.diodePointCard->seriesResistance);
        CHECK(find_component(dwt.leaf, "D").at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo")
                  .at("modelParams") == find_component(bare.leaf, "D").at("semiconductor").at("diode")
                                            .at("manufacturerInfo").at("datasheetInfo").at("modelParams"));
    }
    // A maximum alone is the value the resolver gives (1.8 V), not the bare 1.5 V card.
    CHECK(lower_with(json{{"maximum", 1.8}}).diodePointCard->forwardVoltage == 1.8);
    // An object with no bound is refused with a typed reason naming the field.
    CHECK(refusal([&] { lower_with(json::object()); }) == R::InvalidValue);
}

TEST_CASE("SAS TVS: I_R as a dimensionWithTolerance gives the same leakage resistor as the bare value",
          "[sas][tvs][irdwt]") {
    // Ruling 231: electrical.reverseLeakageCurrent is a PEAS dimensionWithTolerance, resolved NOMINAL. 5.0SMDJ75A
    // carries I_R {nominal 5e-6}; TEST INPUT: the bare 5e-6 it carried before the migration and {nominal 5e-6,
    // maximum 1e-5} give R = V_RWM / I_R = 75 / 5e-6 = 1.5e7 ohm.
    auto lower_with = [&](const json& ir) {
        json d = json::parse(k5_0SMDJ75A);
        datasheet(d, "diode")["electrical"]["reverseLeakageCurrent"] = ir;
        return SAS::sas_lower(d, kReal, kCard25, "TVS1");
    };
    const SAS::SasLowering bare = lower_with(5e-6);
    const SAS::SasLowering dwt = lower_with(json{{"nominal", 5e-6}, {"maximum", 1e-5}});
    REQUIRE(bare.tvs.has_value());
    REQUIRE(dwt.tvs.has_value());
    CHECK(dwt.tvs->reverseLeakageCurrent == bare.tvs->reverseLeakageCurrent);
    CHECK(dwt.tvs->leakageResistance == bare.tvs->leakageResistance);
    CHECK(rel_near(*dwt.tvs->leakageResistance, 1.5e7, 1e-12));
    CHECK(find_component(dwt.leaf, "Rleak") == find_component(bare.leaf, "Rleak"));   // the record atom differs only by the stored I_R
}

TEST_CASE("SAS diode card: the single-point card the fit replaces misses the curves (root cause)", "[sas][diodecard]") {
    // The card CIAS built before from one point, IS = I0 exp(-Vf/Vt), N = 1, RS = 1e-6, against the same curves and
    // the same bound: every one is refused by DIODE_CARD_MAX_RELATIVE_ERROR. Values from diodecard_expected.py.
    struct Old { const char* label; const char* doc; const char* kind; double is; double maxRel; };
    // C3M0021120K: Vf + Rd * I_S of its body-diode line at I_S = 90 A (the old Dbody atom's forwardVoltage).
    const double vfC3M = SAS::sas_lower(json::parse(kC3M0021120K), kReal, kCard25, "Q1").bodyDiode->forwardVoltage
                         + SAS::sas_lower(json::parse(kC3M0021120K), kReal, kCard25, "Q1").bodyDiode->resistance * 90.0;
    const double isC3M = 90.0 * std::exp(-vfC3M / SAS::IDEAL_DIODE_VT);
    CHECK(rel_near(isC3M, 1.18e-100, 0.01));
    const json c3m = json::parse(kC3M0021120K);
    CHECK(card_vs_curve(c3m.at("semiconductor").at("mosfet").at("manufacturerInfo").at("datasheetInfo").at("curves")
                            .at("bodyDiodeVf").at(0), 90.0, isC3M, 1.0, 1e-6).maxRel > 0.5);
    const json c4d = json::parse(kC4D10120A);
    const double isC4D = 10.0 * std::exp(-1.5 / SAS::IDEAL_DIODE_VT);
    const Errors e = card_vs_curve(c4d.at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo")
                                       .at("curves").at("forwardVoltageVsCurrent"), 10.0, isC4D, 1.0, 1e-6);
    CHECK(rel_near(e.maxRel, 0.4404745702, 1e-6));
    CHECK(e.maxRel > SAS::DIODE_CARD_MAX_RELATIVE_ERROR);
}

TEST_CASE("SAS diode card: bounds and refusals", "[sas][diodecard][typed]") {
    using R = SAS::SasErrorReason;
    auto mur = [](std::vector<double> x, std::vector<double> y) {
        json d = json::parse(kMUR460);
        datasheet(d, "diode")["curves"]["forwardVoltageVsCurrent"]["xData"] = x;
        datasheet(d, "diode")["curves"]["forwardVoltageVsCurrent"]["yData"] = y;
        return d;
    };
    // TEST INPUT: a convex V(I) (1.0 V at 0.4 A rising to 3.0 V at 4 A, steeper at the top). A Shockley junction plus
    // a series resistance is concave-plus-linear; the best card misses it by 35.4 % (scipy), beyond the 10 % bound.
    const json convex = mur({0.4, 1.0, 2.0, 3.0, 4.0}, {1.0, 1.05, 1.3, 1.9, 3.0});
    CHECK(refusal([&] { SAS::sas_lower(convex, kReal, kCard25, "D1"); }) == R::DiodeCardFitNotPhysical);
    try { SAS::sas_lower(convex, kReal, kCard25, "D1"); }
    catch (const SAS::SasConversionError& e) {
        CHECK(e.fields() == std::vector<std::string>{"manufacturerInfo.datasheetInfo.curves.forwardVoltageVsCurrent"});
    }
    // The same curve lowers PIECEWISE_LINEAR (the card is fitted only for SPICE_DIODE_CARD).
    CHECK_NOTHROW(SAS::sas_lower(convex, kReal,
                                 SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE), "D1"));

    // TEST INPUT: V = 1.5 Vt(25 C) ln(I / 1e-9 A) - 0.005 Ohm * I, a junction with a NEGATIVE series resistance.
    // The unbounded optimum has RS = -0.0055 Ohm; the bounded one sits on RS = 0 (N = 1.196, scipy) and is reported.
    std::vector<double> x, y;
    const double vt25 = SAS::BOLTZMANN_OVER_Q * 298.15;
    for (double i : {0.4, 0.8, 1.2, 1.6, 2.0, 2.4, 2.8, 3.2, 3.6, 4.0}) {
        x.push_back(i);
        y.push_back(1.5 * vt25 * std::log(i / 1e-9) - 0.005 * i);
    }
    const SAS::SasLowering neg = SAS::sas_lower(mur(x, y), kReal, kCard25, "D1");
    REQUIRE(neg.diodeCard.has_value());
    CHECK(neg.diodeCard->seriesResistanceAtZero);
    CHECK(neg.diodeCard->seriesResistance == 0.0);
    CHECK(neg.diodeCard->emissionBound == SAS::DiodeCardEmissionBound::INSIDE);
    CHECK(rel_near(neg.diodeCard->emissionCoefficient, 1.1963546819167845, 1e-6));
    CHECK(neg.diodeCard->maxRelativeError < SAS::DIODE_CARD_MAX_RELATIVE_ERROR);

    // TEST INPUT: an exact N = 1.5 Shockley + 0.05 Ohm curve is recovered (inside every bound). It is stated on the
    // fit's own 101 samples over [0.4 A, 4 A], so the linear interpolation between curve points adds no error (on the
    // 10 points above, interpolation alone moves the optimum to N = 1.558, IS = 2.2e-9, scipy).
    std::vector<double> xe, ye;
    for (int k = 0; k <= 100; ++k) {
        const double i = 0.4 + (4.0 - 0.4) * k / 100.0;
        xe.push_back(i);
        ye.push_back(1.5 * vt25 * std::log1p(i / 1e-9) + 0.05 * i);
    }
    const SAS::SasLowering ex = SAS::sas_lower(mur(xe, ye), kReal, kCard25, "D1");
    REQUIRE(ex.diodeCard.has_value());
    CHECK(rel_near(ex.diodeCard->emissionCoefficient, 1.5, 1e-6));
    CHECK(rel_near(ex.diodeCard->saturationCurrent, 1e-9, 1e-4));
    CHECK(rel_near(ex.diodeCard->seriesResistance, 0.05, 1e-5));
    CHECK(ex.diodeCard->emissionBound == SAS::DiodeCardEmissionBound::INSIDE);

    // TEST INPUT: a flatter-than-ideal curve, V = 0.5 Vt ln(I / 1e-12 A): the bounded optimum sits on N = 1.
    std::vector<double> yl;
    for (double i : x) yl.push_back(0.5 * vt25 * std::log(i / 1e-12) + 0.01 * i);
    const SAS::SasLowering lowN = SAS::sas_lower(mur(x, yl), kReal, kCard25, "D1");
    REQUIRE(lowN.diodeCard.has_value());
    CHECK(lowN.diodeCard->emissionBound == SAS::DiodeCardEmissionBound::AT_LOWER_BOUND);
    CHECK(lowN.diodeCard->emissionCoefficient == SAS::DIODE_CARD_N_MIN);
}

// ═══ Ruling 25 (Alf 2026-12-10; ABT #3049): a DATASHEET TVS is the SPICE breakdown-diode model ═══
// BV = V_BR at IBV = I_T, CJO = C_J where printed, a leakage R = V_RWM / I_R where printed (Bourns SMCJ SPICE models).
// Expected values are the records' own numbers: V_BR printed as min/max resolves to their mean (PEAS resolver).

namespace {
const json& tvs_atom_params(const json& leaf) {
    return find_component(leaf, "D").at("semiconductor").at("diode").at("manufacturerInfo").at("datasheetInfo")
        .at("modelParams");
}
std::string card_line(const std::string& net) {
    const auto a = net.find(".model D_");
    REQUIRE(a != std::string::npos);
    return net.substr(a, net.find('\n', a) - a);
}
std::vector<std::string> fields_of(const std::function<void()>& f) {
    try { f(); } catch (const SAS::SasConversionError& e) { return e.fields(); }
    return {};
}
const std::string E = "manufacturerInfo.datasheetInfo.electrical.";
}

TEST_CASE("SAS TVS: real unidirectional records lower to BV = V_BR at IBV = I_T and R = V_RWM / I_R",
          "[sas][tvs]") {
    // Littelfuse 5.0SMDJ75A: V_BR 83.3 .. 92.1 V at I_T 1 mA, V_RWM 75 V, I_R 5 uA, no V_F, no C_J.
    const SAS::SasLowering l = SAS::sas_lower(json::parse(k5_0SMDJ75A), kReal, kCard25, "TVS1");
    REQUIRE(l.tvs.has_value());
    CHECK(rel_near(l.tvs->breakdownVoltage, 87.7, 1e-12));
    CHECK(l.tvs->breakdownCurrent == 0.001);
    CHECK(l.tvs->standoffVoltage == 75.0);
    CHECK(l.tvs->reverseLeakageCurrent == std::optional<double>(5e-6));
    REQUIRE(l.tvs->leakageResistance.has_value());
    CHECK(rel_near(*l.tvs->leakageResistance, 1.5e7, 1e-12));
    CHECK_FALSE(l.tvs->junctionCapacitance.has_value());
    CHECK(l.tvs->forward == SAS::TvsForwardModel::IDEAL_DIODE);
    CHECK_FALSE(l.diode.has_value());
    CHECK_FALSE(l.diodeCard.has_value());
    // The atom is the record with modelParams {bv, ibv}; the leakage is its own resistor atom across the same ports.
    CHECK(tvs_atom_params(l.leaf) == json{{"bv", l.tvs->breakdownVoltage}, {"ibv", 0.001}});
    CHECK(find_component(l.leaf, "D").at("semiconductor").at("diode").at("manufacturerInfo").at("reference")
          == "5.0SMDJ75A");
    CHECK(rel_near(find_component(l.leaf, "Rleak").at("inputs").at("designRequirements").at("resistance")
                   .at("nominal").get<double>(), 1.5e7, 1e-12));

    // Diodes Inc. SMBJ58A: V_BR 64.4 .. 74.6 V at 1 mA, V_RWM 58 V, I_R 5 uA, V_F 3.5 V at 35 A.
    const SAS::SasLowering b = SAS::sas_lower(json::parse(kSMBJ58A), kReal, kCard25, "TVS1");
    REQUIRE(b.tvs.has_value());
    CHECK(rel_near(b.tvs->breakdownVoltage, 69.5, 1e-12));
    CHECK(b.tvs->breakdownCurrent == 0.001);
    CHECK(rel_near(*b.tvs->leakageResistance, 58.0 / 5e-6, 1e-12));
    CHECK(b.tvs->forward == SAS::TvsForwardModel::RECORD_FORWARD_POINT);
}

TEST_CASE("SAS TVS: the emitted card and leaf, checked without a simulator", "[sas][tvs][valid]") {
    const json leaf = SAS::sas_to_cias(json::parse(k5_0SMDJ75A), kReal, kCard25, "TVS1");
    CHECK(CIAS::validate_cias_structure(CIAS::CiasCircuit::from_json(leaf)).empty());
    const std::string net = emitted(leaf);
    INFO(net);
    // One breakdown diode anode -> cathode, one leakage resistor across the same two nodes.
    CHECK(card_line(net) == ".model D_D D(IS=1e-14 N=1 RS=1e-6 BV=87.7 IBV=0.001)");
    std::istringstream in(net);
    std::string line, dNodes, rNodes;
    int dCount = 0, rCount = 0;
    while (std::getline(in, line)) {
        std::istringstream w(line);
        std::string tok, a, c;
        w >> tok >> a >> c;
        if (tok == "DD") { ++dCount; dNodes = a + " " + c; }
        if (tok == "RRleak") {
            ++rCount; rNodes = a + " " + c;
            std::string v; w >> v;
            CHECK(rel_near(std::stod(v), 1.5e7, 1e-9));
        }
    }
    CHECK(dCount == 1);
    CHECK(rCount == 1);
    CHECK(dNodes == "anode cathode");
    CHECK(rNodes == dNodes);
    CHECK(net.find("CJO=") == std::string::npos);   // the record prints no C_J

    // SMBJ58A states V_F at I_F: the single-point forward card, still with BV/IBV.
    const std::string netB = emitted(SAS::sas_to_cias(json::parse(kSMBJ58A), kReal, kCard25, "TVS1"));
    CHECK_THAT(card_line(netB), Catch::Matchers::EndsWith(" N=1 RS=1e-6 BV=69.5 IBV=0.001)"));

    // TEST INPUT (no I_T record in TAS prints C_J): 5.0SMDJ75A with C_J = 1 nF at 0 V, to check CJO = C_J.
    json withCj = json::parse(k5_0SMDJ75A);
    datasheet(withCj, "diode")["electrical"]["junctionCapacitance"] = 1e-9;
    datasheet(withCj, "diode")["electrical"]["junctionCapacitanceVr"] = 0.0;
    const SAS::SasLowering c = SAS::sas_lower(withCj, kReal, kCard25, "TVS1");
    CHECK(c.tvs->junctionCapacitance == std::optional<double>(1e-9));
    CHECK_THAT(card_line(emitted(c.leaf)), Catch::Matchers::ContainsSubstring(" CJO=1e-09 VJ=1 M=0.5 BV=87.7 IBV=0.001)"));

    // TEST INPUT: without I_R there is no leakage resistor.
    json noIr = json::parse(k5_0SMDJ75A);
    datasheet(noIr, "diode")["electrical"].erase("reverseLeakageCurrent");
    const SAS::SasLowering n = SAS::sas_lower(noIr, kReal, kCard25, "TVS1");
    CHECK_FALSE(n.tvs->leakageResistance.has_value());
    CHECK(n.leaf.at("components").size() == 1);
}

TEST_CASE("SAS TVS: junctionCapacitance is a dimensionWithTolerance, resolved like every other one", "[sas][tvs][cj]") {
    // TEST INPUT (no I_T record in TAS prints C_J): 5.0SMDJ75A with C_J in the shapes SAS allows.
    // A TYP-only value resolves to it; a MAX-only value to it; min/typ/max to the typical (PEAS resolver, NOMINAL).
    for (const auto& [cj, want] : std::vector<std::pair<json, double>>{
             {json{{"nominal", 1e-9}}, 1e-9},
             {json{{"maximum", 1.5e-9}}, 1.5e-9},
             {json{{"minimum", 0.5e-9}, {"nominal", 1e-9}, {"maximum", 1.5e-9}}, 1e-9}}) {
        json rec = json::parse(k5_0SMDJ75A);
        datasheet(rec, "diode")["electrical"]["junctionCapacitance"] = cj;
        datasheet(rec, "diode")["electrical"]["junctionCapacitanceVr"] = 0.0;
        const SAS::SasLowering l = SAS::sas_lower(rec, kReal, kCard25, "TVS1");
        INFO(cj.dump());
        CHECK(l.tvs->junctionCapacitance == std::optional<double>(want));
        // The emitted card carries CJO = the resolved C_J at 0 V (needs the CIAS emitter to read the dimension too).
        CHECK_THAT(card_line(emitted(l.leaf)), Catch::Matchers::ContainsSubstring(" CJO=" + std::string(want == 1e-9 ? "1e-09" : "1.5e-09")));
    }
    // An object with no bound is refused, typed, naming the field.
    json bad = json::parse(k5_0SMDJ75A);
    datasheet(bad, "diode")["electrical"]["junctionCapacitance"] = json::object();
    CHECK_THROWS_AS(SAS::sas_lower(bad, kReal, kCard25, "TVS1"), SAS::SasConversionError);
}

TEST_CASE("SAS TVS: what the model needs and is not stated is refused with a typed reason", "[sas][tvs][typed]") {
    using R = SAS::SasErrorReason;
    // Diodes Inc. SMAJ75A (real): V_BR, I_T, V_RWM, I_R printed, but not whether it is uni- or bidirectional.
    const json diodes = json::parse(kSMAJ75A_Diodes);
    CHECK(refusal([&] { SAS::sas_lower(diodes, kReal, kCard25, "TVS1"); }) == R::MissingField);
    CHECK(fields_of([&] { SAS::sas_lower(diodes, kReal, kCard25, "TVS1"); })
          == std::vector<std::string>{E + "polarity"});
    // Bourns SMAJ75A (real): no I_T and no polarity.
    CHECK(fields_of([&] { SAS::sas_lower(json::parse(kSMAJ75A_Bourns), kReal, kCard25, "TVS1"); })
          == std::vector<std::string>{E + "zenerTestCurrent", E + "polarity"});
    // Littelfuse SMDJ75CA-HR (real): bidirectional is not one breakdown diode.
    CHECK(refusal([&] { SAS::sas_lower(json::parse(kSMDJ75CA_HR), kReal, kCard25, "TVS1"); })
          == R::UnsupportedConfiguration);

    // TEST INPUT: 5.0SMDJ75A without V_BR.
    json noBv = json::parse(k5_0SMDJ75A);
    datasheet(noBv, "diode")["electrical"].erase("breakdownVoltage");
    CHECK(refusal([&] { SAS::sas_lower(noBv, kReal, kCard25, "TVS1"); }) == R::MissingField);
    CHECK(fields_of([&] { SAS::sas_lower(noBv, kReal, kCard25, "TVS1"); })
          == std::vector<std::string>{E + "breakdownVoltage"});
    // TEST INPUT: V_BR stated with no value; I_T zero; V_RWM at or above V_BR.
    json emptyBv = json::parse(k5_0SMDJ75A);
    datasheet(emptyBv, "diode")["electrical"]["breakdownVoltage"] = json::object();
    CHECK(refusal([&] { SAS::sas_lower(emptyBv, kReal, kCard25, "TVS1"); }) == R::InvalidValue);
    json zeroIt = json::parse(k5_0SMDJ75A);
    datasheet(zeroIt, "diode")["electrical"]["zenerTestCurrent"] = 0.0;
    CHECK(refusal([&] { SAS::sas_lower(zeroIt, kReal, kCard25, "TVS1"); }) == R::InvalidValue);
    json highVrwm = json::parse(k5_0SMDJ75A);
    datasheet(highVrwm, "diode")["electrical"]["standoffVoltage"] = 90.0;
    CHECK(refusal([&] { SAS::sas_lower(highVrwm, kReal, kCard25, "TVS1"); }) == R::InvalidValue);
    // The piecewise-linear atom has no breakdown.
    CHECK(refusal([&] {
              SAS::sas_lower(json::parse(k5_0SMDJ75A), kReal,
                             SAS::SasLoweringRequest::piecewise_linear_diode(SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CHARGE), "TVS1");
          }) == R::PiecewiseLinearDiodeNotAvailable);
}

// ── The MOSFET_PRINTED_VALUES stand-in (rulings 142, 169, 171; Alf 2026-12-14 and 2026-12-19) ─────────────────────
namespace {
// CSD16415Q5 (TAS verbatim, standin_fixtures.inc) plus what the stand-in reads that the fixture predates, as test
// input: C_iss 3150 pF, C_rss 175 pF (SLPS259A p.3, at 12.5 V, already in the record), R_G 1.2 / 2.4 Ohm (SLPS259A
// p.3), and the C_rss curve digitised from SLPS259A p.5 Fig. 5 (two independent readers, max 0.7 % apart;
// /home/alf/PSMA/refdesigns_work/dg169/crss_curves.json).
json printed_csd16415q5() {
    json doc = json::parse(kCSD16415Q5);
    json& ds = datasheet(doc, "mosfet");
    ds["electrical"]["inputCapacitance"] = 3.15e-9;
    ds["electrical"]["reverseTransferCapacitance"] = 1.75e-10;
    ds["electrical"]["internalGateResistance"] = json{{"nominal", 1.2}, {"maximum", 2.4}};
    ds["curves"]["crssVsVds"] = json{
        {"xLabel", "Drain-source voltage [V]"}, {"yLabel", "Reverse transfer capacitance [F]"},
        {"xData", {0.063389, 0.40352, 0.69898, 0.9001, 1.5011, 2.1989, 3.5001, 4.7988, 5.9981, 8.002, 9.9982, 12.0,
                   13.999, 16.0, 17.999, 20.001, 24.932}},
        {"yData", {6.554e-10, 5.527e-10, 4.977e-10, 4.706e-10, 4.123e-10, 3.651e-10, 3.075e-10, 2.675e-10, 2.403e-10,
                   2.068e-10, 1.831e-10, 1.661e-10, 1.535e-10, 1.444e-10, 1.381e-10, 1.34e-10, 1.299e-10}},
        {"conditions", {{"gateSourceVoltage", 0.0}, {"frequency", 1e6}}}};
    return doc;
}
}  // namespace

TEST_CASE("SAS MOSFET_PRINTED_VALUES: a VDMOS card from printed values plus a gate-drain capacitor from the Crss curve",
          "[sas][printedmosfet]") {
    using R = SAS::SasErrorReason;
    using S = SAS::SemiconductorStandIn;
    const SAS::SasLoweringRequest cap =
        SAS::SasLoweringRequest::spice_diode_card(25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE)
            .with_stand_in(S::MOSFET_PRINTED_VALUES);
    const json doc = printed_csd16415q5();
    const SAS::SasLowering low = SAS::sas_lower(doc, kReal, cap, "Q2");
    REQUIRE(low.printedMosfet.has_value());
    const SAS::PrintedMosfetModel& m = *low.printedMosfet;
    // Expected values computed independently (python: 1/(Ron*s*log1p(exp((Vgs-VTO)/s))), numpy.interp on both curves).
    CHECK(m.thresholdVoltage == 1.5);
    CHECK(rel_near(m.transconductance, 118.835412953, 1e-9));
    CHECK(rel_near(m.gateSourceCapacitance, 2.975e-9, 1e-12));
    CHECK(m.gateResistance == 1.2);
    CHECK(m.subthresholdSlope == 0.1);
    REQUIRE(m.gateDrainCapacitance.size() == 18);
    CHECK(m.gateDrainCapacitance.front() == std::make_pair(-16.0, 6.554e-10));   // gate above drain: the 0 V value held
    CHECK(m.gateDrainCapacitance[1] == std::make_pair(0.063389, 6.554e-10));
    CHECK(m.gateDrainCapacitance.back() == std::make_pair(24.932, 1.299e-10));
    CHECK(rel_near(m.minimumDrainSourceCapacitance, 1.7971e-9, 1e-9));

    // The switch atom carries the VDMOS card: no gate-drain capacitance of its own, the body diode inside.
    const json& q = find_component(low.leaf, "Q").at("semiconductor").at("mosfet");
    REQUIRE(q.contains("spiceModel"));
    CHECK(q.at("spiceModel").at("modelType") == "VDMOS");
    const json& p = q.at("spiceModel").at("parameters");
    CHECK(p.at("cgdmin") == 0.0);
    CHECK(p.at("cgdmax") == 0.0);
    CHECK(p.at("rg") == 1.2);
    CHECK(p.at("vto") == 1.5);
    CHECK(p.at("bv") == 25.0);
    CHECK(p.at("is") == low.bodyDiodeCard->saturationCurrent);
    CHECK(p.at("rb") == low.bodyDiodeCard->seriesResistance);
    CHECK(p.at("cjo") == 0.0);
    // The gate-drain atom: drain (pin 1) to gate (pin 2), the points above.
    const json& cgd = find_component(low.leaf, "Cgd").at("behavioral");
    CHECK(cgd.at("nature") == "piecewiseLinearCapacitance");
    REQUIRE(cgd.at("points").size() == 18);
    CHECK(cgd.at("points")[0].at("voltage") == -16.0);
    CHECK(cgd.at("points")[0].at("capacitance") == 6.554e-10);
    bool drainPin = false, gatePin = false;
    for (const auto& n : low.leaf.at("connections"))
        for (const auto& e : n.at("endpoints"))
            if (e.contains("component") && e.at("component") == "Cgd") {
                if (n.at("name") == "drain" && e.at("pin") == "1") drainPin = true;
                if (n.at("name") == "gate" && e.at("pin") == "2") gatePin = true;
            }
    CHECK(drainPin);
    CHECK(gatePin);
    // The Coss atom is C_oss - C_gd on the union of both curves' voltages (14 + 6 Crss-only points inside the Coss
    // range), after the v_min point.
    const json& coss = find_component(low.leaf, "Coss").at("behavioral").at("points");
    REQUIRE(coss.size() == 21);
    CHECK(coss[0].at("voltage") == low.coss->belowZeroVoltage);
    CHECK(rel_near(coss[0].at("capacitance").get<double>(), 7.1416e-9, 1e-9));
    CHECK(rel_near(coss[1].at("capacitance").get<double>(), 7.1416e-9, 1e-9));        // 0.063389 V
    bool sawCrssOnly = false;
    for (const auto& pt : coss)
        if (pt.at("voltage") == 0.69898) {   // a Crss-only voltage: the Coss curve interpolated there
            sawCrssOnly = true;
            CHECK(rel_near(pt.at("capacitance").get<double>(), 5.88964850377e-09, 1e-9));
        }
    CHECK(sawCrssOnly);
    CHECK(rel_near(coss.back().at("capacitance").get<double>(), 1.7971e-9, 1e-9));   // 24.932 V
    // No separate body diode; the emitted subckt has the M element and its VDMOS card.
    CHECK_THROWS(find_component(low.leaf, "Dbody"));
    const std::string sub = emitted(low.leaf);
    CHECK_THAT(sub, Catch::Matchers::ContainsSubstring(" VDMOS("));
    CHECK_THAT(sub, Catch::Matchers::ContainsSubstring("cgdmax=0 "));
    CHECK_THAT(sub, Catch::Matchers::ContainsSubstring("* piecewiseLinearCapacitance Cgd"));
    // The charge model: the same gate-drain capacitance as a non-decreasing charge table.
    const SAS::SasLowering lq = SAS::sas_lower(doc, kReal, kCard25.with_stand_in(S::MOSFET_PRINTED_VALUES), "Q2");
    const json& qpts = find_component(lq.leaf, "Cgd").at("behavioral").at("points");
    CHECK(find_component(lq.leaf, "Cgd").at("behavioral").at("nature") == "piecewiseLinearCharge");
    REQUIRE(qpts.size() == 18);
    CHECK(qpts[0].at("charge") == 0.0);
    CHECK(rel_near(qpts[1].at("charge").get<double>(), 6.554e-10 * (0.063389 + 16.0), 1e-12));
    // Without the stand-in the leaf is unchanged: Dbody, no Cgd, no card.
    const SAS::SasLowering plain = SAS::sas_lower(doc, kReal, SAS::SasLoweringRequest::spice_diode_card(
                                                      25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE), "Q2");
    CHECK_FALSE(plain.printedMosfet.has_value());
    CHECK_NOTHROW(find_component(plain.leaf, "Dbody"));
    CHECK_THROWS(find_component(plain.leaf, "Cgd"));
    CHECK_FALSE(find_component(plain.leaf, "Q").at("semiconductor").at("mosfet").contains("spiceModel"));
    // The JSON request.
    const json rq{{"diodeModel", "SPICE_DIODE_CARD"}, {"junctionTemperature", 25.0},
                  {"cossModel", "PIECEWISE_LINEAR_CAPACITANCE"}, {"standIn", "MOSFET_PRINTED_VALUES"}};
    CHECK(SAS::sas_to_cias(doc, kReal, SAS::request_from_json(rq), "Q2") == low.leaf);
}

TEST_CASE("SAS MOSFET_PRINTED_VALUES: refusals", "[sas][printedmosfet]") {
    using R = SAS::SasErrorReason;
    using S = SAS::SemiconductorStandIn;
    const SAS::SasLoweringRequest cap =
        SAS::SasLoweringRequest::spice_diode_card(25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE)
            .with_stand_in(S::MOSFET_PRINTED_VALUES);
    const json doc = printed_csd16415q5();
    // Every printed value it is built from: zero -> InvalidValue; absent -> MissingField naming it (except
    // gateThresholdVoltage and onResistance, which the SAS schema requires of every MOSFET record).
    for (const char* key : {"gateThresholdVoltage", "onResistance"}) {
        json part = doc;
        datasheet(part, "mosfet")["electrical"][key] = 0.0;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    for (const char* key : {"onResistanceVgs", "inputCapacitance", "reverseTransferCapacitance",
                            "capacitanceMeasurementVds", "internalGateResistance", "gateSourceVoltageMax"}) {
        json part = doc;
        datasheet(part, "mosfet")["electrical"].erase(key);
        try {
            SAS::sas_lower(part, kReal, cap, "Q2");
            FAIL("accepted without " << key);
        } catch (const SAS::SasConversionError& e) {
            CHECK(e.reason() == R::MissingField);
            CHECK(e.fields() == std::vector<std::string>{std::string("manufacturerInfo.datasheetInfo.electrical.") + key});
        }
        datasheet(part, "mosfet")["electrical"][key] = 0.0;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    {   // no Crss curve
        json part = doc;
        datasheet(part, "mosfet")["curves"].erase("crssVsVds");
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::MissingField);
    }
    {   // a Crss point of 0 F
        json part = doc;
        datasheet(part, "mosfet")["curves"]["crssVsVds"]["yData"][3] = 0.0;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    {   // a Crss curve that starts above 1 V: its 0 V value is not on the graph
        json part = doc;
        datasheet(part, "mosfet")["curves"]["crssVsVds"]["xData"][0] = 1.2;
        datasheet(part, "mosfet")["curves"]["crssVsVds"]["xData"][1] = 1.3;
        datasheet(part, "mosfet")["curves"]["crssVsVds"]["xData"][2] = 1.4;
        datasheet(part, "mosfet")["curves"]["crssVsVds"]["xData"][3] = 1.45;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    {   // C_gd not below C_oss somewhere: C_ds would not be positive
        json part = doc;
        datasheet(part, "mosfet")["curves"]["crssVsVds"]["yData"][16] = 2.0e-9;   // 24.932 V, C_oss 1.927 nF there
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    {   // C_iss not above C_rss
        json part = doc;
        datasheet(part, "mosfet")["electrical"]["inputCapacitance"] = 1.75e-10;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    {   // R_DS(on) printed at a V_GS not above the threshold
        json part = doc;
        datasheet(part, "mosfet")["electrical"]["onResistanceVgs"] = 1.5;
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
    {   // p-channel
        json part = doc;
        datasheet(part, "mosfet")["part"]["subType"] = "pChannel";
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::UnsupportedConfiguration);
    }
    // PIECEWISE_LINEAR body diode: the VDMOS card carries a SPICE diode.
    CHECK(refusal([&] {
        SAS::sas_lower(doc, kReal, SAS::SasLoweringRequest::piecewise_linear_diode(
                                       SAS::DiodeOffState::open(), 25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE)
                                       .with_stand_in(S::MOSFET_PRINTED_VALUES), "Q2");
    }) == R::PiecewiseLinearDiodeNotAvailable);
    // Never ignored where it does not apply: a diode, a REQUIREMENTS lowering.
    CHECK(refusal([&] { SAS::sas_lower(json::parse(kMUR460), kReal, cap, "D1"); }) == R::InvalidRequest);
    CHECK(refusal([&] { SAS::sas_lower(doc, Fidelity(Fidelity::Origin::REQUIREMENTS), cap, "Q2"); }) == R::InvalidRequest);
}

// SAS onResistance as a PEAS dimensionWithTolerance (DRAFT): the stand-in reads it through the PEAS resolver with the
// NOMINAL preference, so a typical simulation uses the printed typical, and a MAX-column-only value is used as
// printed. CSD16415Q5 prints R_DS(on) 0.99 typ / 1.15 max mOhm at V_GS 10 V (SLPS259A p.3, the record's citation).
TEST_CASE("SAS MOSFET_PRINTED_VALUES: R_DS(on) as a dimensionWithTolerance", "[sas][printedmosfet][rdson]") {
    using R = SAS::SasErrorReason;
    using S = SAS::SemiconductorStandIn;
    const SAS::SasLoweringRequest cap =
        SAS::SasLoweringRequest::spice_diode_card(25.0, SAS::CossModel::PIECEWISE_LINEAR_CAPACITANCE)
            .with_stand_in(S::MOSFET_PRINTED_VALUES);
    const json doc = printed_csd16415q5();
    json copy = doc;
    REQUIRE(datasheet(copy, "mosfet")["electrical"]["onResistance"] == json{{"nominal", 0.00099}, {"maximum", 0.00115}});
    const SAS::SasLowering typ = SAS::sas_lower(doc, kReal, cap, "Q2");
    REQUIRE(typ.printedMosfet.has_value());
    CHECK(typ.printedMosfet->onResistance == 0.00099);
    CHECK(rel_near(typ.printedMosfet->transconductance, 118.835412953, 1e-9));

    json maxOnly = doc;
    datasheet(maxOnly, "mosfet")["electrical"]["onResistance"] = json{{"maximum", 0.00115}};
    const SAS::SasLowering mx = SAS::sas_lower(maxOnly, kReal, cap, "Q2");
    REQUIRE(mx.printedMosfet.has_value());
    CHECK(mx.printedMosfet->onResistance == 0.00115);
    CHECK(rel_near(mx.printedMosfet->transconductance, 118.835412953 * 0.00099 / 0.00115, 1e-9));

    for (const json& bad : {json::object(), json{{"nominal", 0.0}}, json{{"maximum", -0.001}}}) {
        json part = doc;
        datasheet(part, "mosfet")["electrical"]["onResistance"] = bad;
        INFO("onResistance " << bad.dump());
        CHECK(refusal([&] { SAS::sas_lower(part, kReal, cap, "Q2"); }) == R::InvalidValue);
    }
}
