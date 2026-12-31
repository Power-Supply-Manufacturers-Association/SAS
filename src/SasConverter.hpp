#pragma once

// SasConverter — "generate a CIAS element (leaf) from a SAS part".
//
// A PEAS semiconductor document is double-nested: {"semiconductor": {inputs, mosfet|diode|..,
// outputs}, "inputs": {...}}. sas_to_cias dispatches on the device discriminator:
//   mosfet -> a switch leaf (ports drain/gate/source). The atom carries onResistance +
//             gateThresholdVoltage; the CIAS emitter (P2) builds the `S` element + `.model SW`.
//   diode  -> a diode leaf (ports anode/cathode). The atom carries forwardVoltage; the emitter
//             builds the `D` element + `.model D`.
// Origins: REQUIREMENTS = ideal: a diode is the requirements seed; a MOSFET is an ideal switch (no Coss, no body diode)
// with a BOUND part's own R_DS(on) / V_GS(th) (the atom is the record) or, for a BARE MOSFET, the requirements seed,
// which must state inputs.designRequirements.onResistance and gateThresholdVoltage (no default; MissingField otherwise).
// DATASHEET = from the record (the switch atom IS the record, so CIAS reads its electrical.onResistance /
// gateThresholdVoltage; Fidelity.allowStoredModelParams has no effect on a MOSFET); MKF_MODEL throws. Every MOSFET
// states its channel (part.subType, or designRequirements.channel for a bare one) at every fidelity. igbt is
// deferred (Phase 3).
//
// ABT #2705 leaves:
//   diode, multi-diode package (part.internalConnection; the electrical block describes ONE diode) ->
//             bridge (4 diodes; ports ac1/ac2/dcPlus/dcMinus), commonCathode (anode1/anode2/cathode),
//             commonAnode (anode/cathode1/cathode2), series (anode/common/cathode), independent dual
//             (anode1/cathode1/anode2/cathode2). One diode atom per diode, each from the per-diode block.
//   bjt    -> a transistor leaf (ports collector/base/emitter). Real: the atom carries the datasheet part
//             (subType = polarity) + electrical (dcCurrentGain required); the CIAS emitter builds the Q
//             card + .model NPN|PNP. Seed: inputs.designRequirements.polarity + minimumDcCurrentGain.
//   optocoupler (phototransistor/photodarlington output, one channel) -> LED diode atom (Vf at its test
//             current) + a controlled collector current I = min(CTR*i(LED), max(v(c,e),0)*Ic_sat/Vce_sat),
//             the LED current read through a 0 V sense in series with the LED (ports anode/cathode/
//             collector/emitter). CTR is a FRACTION, as optocoupler.json defines it.
// Missing or malformed data throws SasConversionError with a reason enum (never a default).
//
// DATASHEET parasitics (ABT #3021 WP0 A part 2; topology-search proposal §6.5-§6.6, decisions D9, D10, D11, D39;
// Alf 2026-12-07; extended with Alf's decisions of 2026-12-08, proposal §19 and S10 §18.12):
//   Every lowering states a SasLoweringRequest (below): the diode model (PIECEWISE_LINEAR or SPICE_DIODE_CARD,
//   no default), the analysis junction temperature (no default; optional, but a DATASHEET lowering without it is
//   refused with JunctionTemperatureNotStated) and the Coss model (PIECEWISE_LINEAR_CHARGE or
//   PIECEWISE_LINEAR_CAPACITANCE, no default; optional, but a DATASHEET MOSFET with a Coss curve refuses its absence
//   with CossModelNotStated; Alf 2026-12-08 evening, decision 1).
//   Curves       : a curve slot holding one curve is used as it is (its stated temperature is reported). A curve
//                  FAMILY (PEAS curveFamily) is lowered at the request's junction temperature: the member at that
//                  temperature, or the linear interpolation (in temperature, at every x of either neighbour inside
//                  their common x range) between the two neighbouring members. Refused when a member does not state
//                  its temperature (conditions.junctionTemperature or conditions.temperature, degC), when two
//                  members state the same one, or when the temperature is outside the members' range.
//   MOSFET Coss  : from curves.cossVsVds (V_DS [V] -> C_oss [F]), lowered to the atom "Coss" (pin 1 = drain,
//                  pin 2 = source) of the model the request names.
//                  PIECEWISE_LINEAR_CAPACITANCE: the PEAS behavioral piecewiseLinearCapacitance atom, the measured
//                  (V_DS, C_oss) points as they are (C linear between them, so the atom passes through every measured
//                  point; every C must be > 0, else CossCapacitanceNotPositive). Below the curve, down to the same
//                  v_min as D39, the FIRST MEASURED C is carried on (decision 2, 2026-12-08 evening: one point
//                  (v_min, C_first), so C is constant from v_min to the first point); a curve that reaches v_min or
//                  below is used as it is (MEASURED). The charge differences between the measured points equal the
//                  trapezoid table of PIECEWISE_LINEAR_CHARGE below.
//                  PIECEWISE_LINEAR_CHARGE: the PEAS behavioral piecewiseLinearCharge atom. C(v) is integrated to Q(v)
//                  at the curve's own voltages by the trapezoidal rule, so each segment's capacitance is the mean of
//                  its end-point capacitances. Q = 0 at the curve's first point when the curve starts at or above
//                  0 V, else Q = 0 at 0 V (on the atom's own linear interpolation). The single-point
//                  outputCapacitance is never used. D10: a first point in (0, 1] V is accepted (the charge below it
//                  is unknown: CossLowering.coverage, modelled with the first segment's C), above 1 V refused.
//                  D39: below the curve, down to v_min = -(Vf + Rd * I_S) of the part's own body diode (I_S =
//                  electrical.bodyDiodeContinuousCurrent), Q(v) is the measured curve where the curve goes below
//                  0 V, and the first segment's capacitance carried down only beyond the curve's first point
//                  (CossBelowZeroModel).
//   Body diode   : from curves.bodyDiodeVf (x = I_SD [A], y = V_SD [V], SAS docs/schema.md); Vf + Rd fitted by least
//                  squares over [0.1 I_S, I_S] on the curve resampled uniformly in current (LinearDiodeFit), refused
//                  if the curve does not cover that range. A record without bodyDiodeContinuousCurrent is accepted
//                  (Alf 2026-12-14, ruling 146): I_S is then the last drawn current of the curve, everywhere above, and
//                  LinearDiodeFit / DiodeCardFit.ratedCurrentSource = BODY_DIODE_CURVE_LAST_POINT says so. A stated I_S
//                  keeps the printed sign (Alf 2026-12-27): negative on a pChannel part, positive on an nChannel one,
//                  either when part.subType states neither; its magnitude is I_S everywhere above. A zero, or a sign
//                  that contradicts the stated channel, is refused (a bare number MissingField, a point InvalidValue).
//                  A stated I_S that is a point list (SAS continuousCurrentRating) is read by
//                  continuous_current_rating_case_25c below: the lowest applicable figure at T_C = 25 C (Alf
//                  2026-12-31), the smallest magnitude among its case points at 25 C and a package-limited point
//                  printed without a temperature; a list without a case point at 25 C is refused InvalidValue.
//                  PIECEWISE_LINEAR: the "Dbody" atom is the PEAS behavioral
//                  piecewiseLinearDiode {Vf, Rd, offState from the request}. SPICE_DIODE_CARD: a diode atom stating
//                  forwardVoltage = Vf + Rd * I_S at forwardVoltageAt = I_S, reverseVoltage = drainSourceVoltage,
//                  forwardCurrent = I_S (all the part's own or fitted from its curve), carrying the curve, and
//                  stating the fitted card (DiodeCardFit, below) as datasheetInfo.modelParams {is, n, rs}.
//   Diode        : curves.forwardVoltageVsCurrent (I_F [A] -> V_F [V]) required; Vf + Rd fitted the same way over
//                  [0.1 I, I], I = electrical.forwardCurrent (a bridge without it: electrical.rectifiedOutputCurrent,
//                  the current each conducting diode carries). PIECEWISE_LINEAR: one piecewiseLinearDiode atom per
//                  diode; SPICE_DIODE_CARD: the record itself per diode, its modelParams replaced by the fitted card
//                  {is, n, rs} (DiodeCardFit; the record's stored modelParams are not carried).
//   Diode card   : SPICE_DIODE_CARD fits IS, N, RS to the curve over the same [0.1 I, I] (DiodeCardFit). The card is
//                  built here, once; the CIAS emitter renders modelParams {is, n, rs} and adds the junction
//                  capacitance, TT and BV it reads from electrical, as before.
//   TVS diode    : (ruling 25, Alf 2026-12-10; ABT #3049) a DATASHEET TVS (part.subType 'tvs') is the industry
//                  SPICE breakdown-diode model, as in the Bourns SMCJ SPICE models: the record's diode atom states
//                  datasheetInfo.modelParams {bv, ibv} with BV = V_BR (electrical.breakdownVoltage, resolved by
//                  PEAS::resolve_dimensional_values) at its test current IBV = I_T (electrical.zenerTestCurrent, the
//                  schema's test current of breakdownVoltage); the CIAS emitter adds CJO from electrical.
//                  junctionCapacitance where printed, as for every diode card; and where I_R is printed, a parallel
//                  leakage resistor atom "Rleak" of R = V_RWM / I_R (electrical.standoffVoltage over
//                  electrical.reverseLeakageCurrent, I_R being the leakage at the stand-off voltage). The forward law
//                  is the CIAS card's: the record's V_F at I_F when it states them, else the ideal diode (TvsLowering
//                  reports which). Only a unidirectional TVS is one breakdown diode: electrical.polarity must say so
//                  (a bidirectional one is UnsupportedConfiguration, an unstated one MissingField). A missing V_BR or
//                  I_T is MissingField; a value present but not physical is InvalidValue. No default stands in.
//   Every atom is a valid PEAS document: real atoms carry the record (without spiceModel) or the values above,
//   plus inputs.designRequirements.deviceType.

#include <nlohmann/json.hpp>
#include <string>
#include <cmath>
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
#include "Fidelity.hpp"

namespace SAS {

// ── DIDEAL (MKF) ideal rectifier — the ideal diode's forward characteristic for design-time compensation.
// sas_to_cias lowers an ideal diode to its requirements seed (no electrical block), which the CIAS emitter
// realizes as MKF's DIDEAL card `D(IS=1e-14 N=1 RS=1e-6)`. These are that card's parameters (one source of truth:
// sas_tests checks the emitted card states exactly these), and ideal_diode_drop() is that card's DC forward
// characteristic, I = IS * (exp(V_j / (N * Vt)) - 1), V = V_j + RS * I. Any consumer that must COMPENSATE for the
// ideal drop at design time (a converter sizing its turns ratio, etc.) uses ideal_diode_drop(I) below. ──
constexpr double IDEAL_DIODE_IS = 1e-14;      // saturation current [A] (the emitted IS)
constexpr double IDEAL_DIODE_N  = 1.0;        // emission coefficient (the emitted N)
constexpr double IDEAL_DIODE_RS = 1e-6;       // series resistance [Ohm] (the emitted RS)
constexpr double IDEAL_DIODE_VT = 0.025852;   // thermal voltage kT/q [V] (the CIAS emitter's Vt, ngspice 27 degC)

// Forward drop of the DIDEAL card at a forward current I >= 0 [A]: N * Vt * ln(1 + I / IS) + RS * I.
// Throws std::invalid_argument for a negative or non-finite current (the card has no forward drop there).
inline double ideal_diode_drop(double current) {
    if (!std::isfinite(current) || current < 0.0)
        throw std::invalid_argument("SAS::ideal_diode_drop: the forward current must be finite and >= 0");
    return IDEAL_DIODE_N * IDEAL_DIODE_VT * std::log1p(current / IDEAL_DIODE_IS) + IDEAL_DIODE_RS * current;
}

// Why a SAS lowering refused a part. Callers decide on this enum, never on the message text.
enum class SasErrorReason {
    MissingField,                  // a field the model needs is absent; fields() lists them
    PerDieElectricalNotLowerable,  // the part is described per die (dies[]), no package-level electrical
    UnsupportedConfiguration,      // a device / configuration this lowering does not model
    PinoutRequired,                // a package pin number was given, but the record has no mechanical.pinout
    PinoutInconsistent,            // the pinout cannot be mapped onto the leaf ports unambiguously
    UnknownPin,                    // the pin is neither a leaf port nor a pin of the record's pinout
    OriginNotSupported,            // the fidelity origin does not apply to semiconductors (MKF_MODEL is MAS-only)
    // DATASHEET MOSFET output capacitance (ABT #3021, proposal §6.6, D9/D10/D39)
    CossCurveMissing,                    // no curves.cossVsVds: the single-point outputCapacitance is not a Coss model
    CossCurveStartsAbove1V,              // the curve's first point at or above 0 V is above 1 V (D10)
    CossCurveInvalid,                    // fewer than 2 points, unequal lengths, voltages not strictly ascending,
                                         // or a negative / non-finite capacitance
    // DATASHEET body diode of a MOSFET (D39 needs it)
    BodyDiodeCurveMissing,               // no curves.bodyDiodeVf (a scalar bodyDiodeForwardVoltage cannot give Rd)
    BodyDiodeCurveInvalid,               // fewer than 2 points, unequal lengths, currents not strictly ascending,
                                         // or a non-positive / non-finite current or voltage
    // DATASHEET discrete diode (D11)
    DiodeCurveMissing,                   // no curves.forwardVoltageVsCurrent: one Vf point cannot give Rd
    DiodeCurveInvalid,                   // fewer than 2 points, unequal lengths, currents not strictly ascending
                                         // from > 0 A, or a non-positive / non-finite voltage
    DiodeFitNotPhysical,                 // the Vf + Rd least-squares line has Vf <= 0 or Rd <= 0 (fields() names
                                         // the curve it was fitted to)
    DiodeCardFitNotPhysical,             // SPICE_DIODE_CARD: no Shockley + series-R card with N in
                                         // [DIODE_CARD_N_MIN, DIODE_CARD_N_MAX] and RS >= 0 reproduces the curve
                                         // within DIODE_CARD_MAX_RELATIVE_ERROR over the fit range, or its IS is not
                                         // a positive finite number (fields() names the curve)
    // Decisions of 2026-12-08 (proposal §19)
    CurveFamilyTemperatureNotStated,     // a curve-family member states no temperature (conditions.junctionTemperature
                                         // or conditions.temperature), or states two different ones
    CurveFamilyMembersAmbiguous,         // two members of the family state the same temperature
    CurveFamilyTemperatureOutsideRange,  // the request's junction temperature is outside the members' range
    CurveFamilyMembersDoNotOverlap,      // the two neighbouring members share fewer than 2 x values' range
    FitRangeNotCovered,                  // the forward curve does not cover the fit range [0.1 I, I]
    PiecewiseLinearDiodeNotAvailable,    // the request asks PIECEWISE_LINEAR for a diode that has no forward curve
                                         // to fit (an ideal / REQUIREMENTS diode, an optocoupler LED), or for a TVS
                                         // (the S10 atom has no breakdown)
    InvalidRequest,                      // the lowering request is malformed (fields() names the request field)
    JunctionTemperatureNotStated,        // a DATASHEET lowering whose request states no junction temperature (the
                                         // temperature is optional only for REQUIREMENTS lowerings, Alf 2026-12-08)
    InvalidValue,                        // a field is present but not a usable value (not a number, not finite, out
                                         // of its physical range); fields() names it
    // Decision 1 of 2026-12-08 evening (continuous Coss)
    CossModelNotStated,                  // a DATASHEET MOSFET with a Coss curve, lowered with a request that states
                                         // no Coss model (fields() = {"cossModel"})
    CossCapacitanceNotPositive,          // PIECEWISE_LINEAR_CAPACITANCE needs C > 0 at every curve point (the PEAS
                                         // atom's capacitance is > 0); the curve has a zero capacitance
    // Ruling 216 (2026-12-22): SAS mosfet part.gateInterface
    IntegratedDriverNoGate               // the record's part.gateInterface is 'integratedDriver': the gate driver is
                                         // inside the package and the part has no gate pin, so no gate-driven switch
                                         // can be stamped (fields() = {"manufacturerInfo.datasheetInfo.part.
                                         // gateInterface"}); such a part is simulated through the CTAS power stage
};

// ── What a DATASHEET lowering decided, as data the caller reads (never a message) ─────────────────────

// Whether the Coss charge is known from 0 V up. D10: a cossVsVds curve whose first point is above 0 V and at or
// below 1 V is accepted; the charge between 0 V and that first point is not in the datasheet.
enum class CossChargeCoverage {
    FROM_ZERO,                  // the curve starts at 0 V
    UNKNOWN_BELOW_FIRST_POINT   // the charge on [0, firstCurveVoltage] is unknown; timing/ZVS results are flagged
};

// How the Coss model is continued below the curve, down to the body diode's own clamp voltage v_min (D39, decision
// (d) 2026-12-08; decision 2 of 2026-12-08 evening for PIECEWISE_LINEAR_CAPACITANCE).
enum class CossBelowZeroModel {
    LINEAR_FIRST_SEGMENT,               // PIECEWISE_LINEAR_CHARGE, the curve starts at or above 0 V: its first
                                        // segment's capacitance carried down from the first point to v_min
    MEASURED_THEN_LINEAR_FIRST_SEGMENT, // PIECEWISE_LINEAR_CHARGE, the curve goes below 0 V but not down to v_min: the
                                        // measured Q(v) down to its first point, the first segment's capacitance
                                        // carried on to v_min
    MEASURED,                           // the curve reaches v_min or below: the measured curve only, no extension
                                        // (either Coss model)
    FIRST_POINT_CAPACITANCE,            // PIECEWISE_LINEAR_CAPACITANCE, the curve starts at or above 0 V: the first
                                        // measured C carried down from the first point to v_min
    MEASURED_THEN_FIRST_POINT_CAPACITANCE // PIECEWISE_LINEAR_CAPACITANCE, the curve goes below 0 V but not down to
                                        // v_min: the measured C(v) down to its first point, its C carried on to v_min
};

// Which curve a lowering used, out of what the record states.
enum class CurveSource {
    SINGLE_CURVE,         // the slot holds one curve: used as it is
    FAMILY_MEMBER,        // the family member stated at the request's junction temperature
    FAMILY_INTERPOLATED   // linear in temperature between the two neighbouring members
};
struct CurveSelection {
    CurveSource source;
    std::optional<double> temperature;             // SINGLE_CURVE: its stated temperature, if any; else the request's [degC]
    std::optional<double> lowerMemberTemperature;  // FAMILY_INTERPOLATED: the neighbouring members [degC]
    std::optional<double> upperMemberTemperature;
};

// The current that sets a diode's fit range [FIT_RANGE_LOW_FRACTION * I, I].
enum class FitCurrentSource {
    BODY_DIODE_CONTINUOUS_CURRENT,   // MOSFET: electrical.bodyDiodeContinuousCurrent (I_S)
    BODY_DIODE_CURVE_LAST_POINT,     // MOSFET whose record states no bodyDiodeContinuousCurrent (Alf 2026-12-14, ruling
                                     // 146): the last drawn current of curves.bodyDiodeVf. Not a rating: the maker drew the
                                     // curve that far, the model says nothing beyond it
    FORWARD_CURRENT,                 // diode: electrical.forwardCurrent (I_F(AV), per diode)
    RECTIFIED_OUTPUT_CURRENT         // bridge without forwardCurrent: electrical.rectifiedOutputCurrent, the current
                                     // each conducting diode of the bridge carries
};
constexpr double FIT_RANGE_LOW_FRACTION = 0.1;   // the fit range starts at 0.1 * I (decision 2026-12-08)
constexpr size_t FIT_RESAMPLE_POINTS    = 101;   // uniform samples in current over the fit range (both ends included)

// ── The SPICE diode card (decision 10, Alf 2026-12-08 evening; serves decision 5a) ──
// A SPICE_DIODE_CARD lowering fits the card's DC forward law, the Shockley junction plus a series resistance,
//     V(I) = N * Vt * ln(1 + I / IS) + RS * I,
// to the same curve, over the same range [0.1 I, I] and the same FIT_RESAMPLE_POINTS uniform samples as the Vf + Rd
// line, by least squares on V. With I/IS >> 1 over the range the law is linear in (N*Vt, -N*Vt*ln IS, RS), so the
// fit is an ordinary linear least-squares problem, solved under the bounds N in [DIODE_CARD_N_MIN, DIODE_CARD_N_MAX]
// (at the curve's junction temperature) and RS >= 0. A bound the optimum sits on is reported (DiodeCardFit), never
// hidden. Over one decade of current ln(I) and I are nearly collinear, so the unbounded optimum is ill-conditioned
// and leaves the physical range for most power diodes (N = 5 .. 21, IS = mA, on MUR460, C4D10120A, C3M0021120K):
// the bound is what makes N and IS physical; RS then carries the rest of the drop.
//
// N range: the junction ideality factor of a p-n or Schottky junction lies between 1 (diffusion current, ideal
// thermionic emission) and 2 (Sah-Noyce-Shockley depletion-region recombination; high-level injection), S. M. Sze
// and K. K. Ng, Physics of Semiconductor Devices, 3rd ed., Wiley 2007, sec. 2.3.2 (p-n) and 3.3 (Schottky). One range
// for every technology: it is junction physics, not a material constant.
constexpr double DIODE_CARD_N_MIN = 1.0;
constexpr double DIODE_CARD_N_MAX = 2.0;
// Error bound: the card must reproduce the curve within 10 % of V at every sample of the fit range. 10 % is the
// spread between typical and maximum forward voltage a datasheet itself states (C4D10120A: 1.5 V typ, 1.8 V max at
// 10 A, 25 degC: 20 %), so a card inside it is as good as the curve's own typical value claims to be.
constexpr double DIODE_CARD_MAX_RELATIVE_ERROR = 0.10;
// Boltzmann constant over the elementary charge [V/K]: Vt(T) = k/q * T for the curve's junction temperature.
constexpr double BOLTZMANN_OVER_Q = 8.617333262e-5;

// Where the bounded least-squares optimum lies.
enum class DiodeCardEmissionBound {
    INSIDE,           // DIODE_CARD_N_MIN < N < DIODE_CARD_N_MAX: no bound active
    AT_LOWER_BOUND,   // N = DIODE_CARD_N_MIN
    AT_UPPER_BOUND    // N = DIODE_CARD_N_MAX: the unbounded optimum asks for a larger N; RS takes the rest of the drop
};
// The temperature the junction N was bounded at.
enum class DiodeCardTemperatureSource {
    CURVE,     // the selected curve's own temperature (stated, a family member, or the interpolation temperature)
    REQUEST    // a single curve stating no temperature: the request's junction temperature (it is used at that Tj)
};

// The fitted card. The emitted card is IS, N (cardEmissionCoefficient) and RS, simulated at the simulator's
// thermal voltage IDEAL_DIODE_VT (ngspice's 27 degC nominal temperature), so cardEmissionCoefficient * IDEAL_DIODE_VT
// = emissionCoefficient * Vt(curveTemperature): the card reproduces the curve in the simulator.
struct DiodeCardFit {
    double saturationCurrent;          // IS [A]
    double emissionCoefficient;        // N at the curve's junction temperature (the bounded one)
    double cardEmissionCoefficient;    // N of the emitted card (at IDEAL_DIODE_VT)
    double seriesResistance;           // RS [Ohm], >= 0
    DiodeCardEmissionBound emissionBound;
    bool seriesResistanceAtZero;       // the RS >= 0 bound is active
    double curveTemperature;           // [degC]
    DiodeCardTemperatureSource curveTemperatureSource;
    double currentMin;                 // the fit range [A], as the Vf + Rd line's
    double currentMax;
    FitCurrentSource ratedCurrentSource;
    double rmsError;                   // card V minus curve V over the samples [V]
    double maxAbsoluteError;           // [V]
    double maxRelativeError;           // max |card V - curve V| / curve V; <= DIODE_CARD_MAX_RELATIVE_ERROR
    size_t points;                     // FIT_RESAMPLE_POINTS
    CurveSelection curve;
};

// Vf + Rd straight line, V = forwardVoltage + resistance * I, fitted by ordinary least squares over the curve resampled
// at FIT_RESAMPLE_POINTS currents uniformly spaced on [currentMin, currentMax] = [0.1 * ratedCurrent, ratedCurrent]
// (the curve linearly interpolated between its points); rmsResidual over those samples [V].
struct LinearDiodeFit {
    double forwardVoltage;
    double resistance;
    double currentMin;
    double currentMax;
    double ratedCurrent;
    FitCurrentSource ratedCurrentSource;
    double rmsResidual;
    size_t points;          // resampled points the line was fitted to (FIT_RESAMPLE_POINTS)
    size_t curvePoints;     // points of the curve it was resampled from
    CurveSelection curve;
};

// How a DATASHEET MOSFET's Coss curve is lowered (decision 1 of 2026-12-08 evening). Stated by the caller; no default.
enum class CossModel {
    PIECEWISE_LINEAR_CHARGE,       // the PEAS piecewiseLinearCharge atom: the trapezoid Q(v) table, C constant on each
                                   // segment (the segment mean); what Shannon's event engine uses
    PIECEWISE_LINEAR_CAPACITANCE   // the PEAS piecewiseLinearCapacitance atom: the measured C(v) points, C linear
                                   // between them, Q quadratic per segment (needs a consumer that integrates it)
};

struct CossLowering {
    CossModel model;                 // the atom the leaf carries (the request's Coss model)
    CossChargeCoverage coverage;
    double firstCurveVoltage;        // the datasheet curve's first voltage [V]
    double lastCurveVoltage;         // its last voltage [V]: the model is undefined above it
    CossBelowZeroModel belowZeroModel;
    double belowZeroVoltage;         // v_min = -(Vf + Rd * I_S) of the part's own body diode [V]
    std::optional<double> belowZeroCapacitance;  // C carried down to v_min [F]: the first segment's mean
                                                 // (PIECEWISE_LINEAR_CHARGE) or the first measured C
                                                 // (PIECEWISE_LINEAR_CAPACITANCE); absent for MEASURED
    double ratedBodyDiodeCurrent;    // I_S used for v_min [A]: electrical.bodyDiodeContinuousCurrent, or the last drawn
                                     // current of the body-diode curve (SasLowering.bodyDiode->ratedCurrentSource says which)
    CurveSelection curve;
};

// ── DATASHEET TVS diode: the SPICE breakdown-diode model (ruling 25, Alf 2026-12-10) ──

// The forward law of the TVS card (ruling 25 states BV, IBV, CJO and the leakage R only; the forward branch is the CIAS
// diode card's own).
enum class TvsForwardModel {
    RECORD_FORWARD_POINT,   // the record states forwardVoltage at forwardVoltageAt: the CIAS single-point card
    IDEAL_DIODE             // it does not: the ideal diode's forward law (IDEAL_DIODE_IS / _N / _RS)
};

struct TvsLowering {
    double breakdownVoltage;                     // BV = V_BR [V] (electrical.breakdownVoltage, resolved)
    double breakdownCurrent;                     // IBV = I_T [A] (electrical.zenerTestCurrent)
    std::optional<double> junctionCapacitance;   // C_J [F] (electrical.junctionCapacitance, resolved) where printed: the CIAS
                                                 // emitter's CJO (at electrical.junctionCapacitanceVr where stated)
    double standoffVoltage;                      // V_RWM [V]
    std::optional<double> reverseLeakageCurrent; // I_R at V_RWM [A] where printed
    std::optional<double> leakageResistance;     // V_RWM / I_R [Ohm]: the "Rleak" atom, present iff I_R is printed
    TvsForwardModel forward;
};

// ── Stand-ins: a real part simulated from less than its full data ──

// The stand-in the CALLER asks for on one part (SasLoweringRequest::standIn). Not stated, a part without the data its
// model needs is refused. One value per way to model such a part; a new way is a new value.
enum class SemiconductorStandIn {
    DIODE_FORWARD_POINT,    // a diode without a forward curve: its own printed V_F at I_F (DiodePointCard)
    MOSFET_PRINTED_VALUES   // a DATASHEET MOSFET whose channel is a real MOSFET (the VDMOS card) from its printed V_GS(th),
                            // R_DS(on) at V_GS, R_G, C_iss / C_rss, plus a gate-drain capacitor from
                            // its C_rss curve, instead of the ideal switch (PrintedMosfetModel); rulings 142/169/171
};

// The one-point diode card (Alf 2026-12-14, ruling 141): the SPICE junction V(I) = N Vt ln(1 + I / IS) + RS I through the
// record's electrical.forwardVoltage at electrical.forwardVoltageAt. One point gives one parameter, IS. Assumed:
//   N = 1 (IDEAL_DIODE_N), the ideal junction, Vt the simulator's (27 degC);
//   no series resistance: RS = IDEAL_DIODE_RS = 1e-6 Ohm, as the ideal diode's card, so RS adds nothing to the drop;
//   the point is taken as it is: the record does not say whether V_F is typical or a maximum, nor at which temperature.
// Away from the point the drop moves by 60 mV per decade of current only. A real diode's moves more, its series resistance
// being part of the printed V_F: below I_F the card's drop (and loss) is too high, above I_F too low. The record's stored
// modelParams are not used (they are not the printed point).
struct DiodePointCard {
    double forwardVoltage;        // V_F [V] of the record
    double forwardCurrent;        // I_F [A] it is printed at
    double saturationCurrent;     // IS [A] of the emitted card
    double emissionCoefficient;   // N of the emitted card
    double seriesResistance;      // RS [Ohm] of the emitted card
};

// The MOSFET_PRINTED_VALUES stand-in (Alf 2026-12-14 ruling 142, 2026-12-19 rulings 169 and 171): the switch of a
// DATASHEET MOSFET is replaced by the VDMOS card (ngspice's power-MOSFET model, the LTspice one) built from the
// record's printed values, plus its own gate-drain capacitor built from the record's C_rss curve, so the gate has its
// capacitances and the channel conducts gradually above the threshold (an input disconnect switch charged slowly by
// its controller turns on in its saturation region). Everything else of the DATASHEET leaf stays:
//   channel   : square law, VTO = electrical.gateThresholdVoltage (resolved), KP so that the channel resistance at
//               electrical.onResistanceVgs is electrical.onResistance exactly, through the card's own weak-inversion
//               smoothing: KP = 1 / (R_DS(on) * s ln(1 + exp((V_GS - VTO) / s))), s = VDMOS_SUBTHRESHOLD_SLOPE.
//               No channel-length modulation, mobility degradation, drain/source resistance or temperature law
//               (LAMBDA = THETA = RD = RS = MU = TCVTH = 0, MTRIODE = 1): the sheet prints none of them.
//   gate      : RG = electrical.internalGateResistance (resolved, nominal), inside the card. CGS = C_iss - C_rss as
//               printed at electrical.capacitanceMeasurementVds (a constant). The card carries NO gate-drain
//               capacitance (CGDMIN = CGDMAX = 0: ngspice's DevCapVDMOS then gives 0, and vdmosload.c skips a zero
//               capgd): the gate-drain capacitance is its own atom, below.
//   gate-drain: a piecewiseLinearCapacitance (or piecewiseLinearCharge, the request's Coss model) atom from drain
//               (pin 1) to gate (pin 2), v = V_DG, from curves.crssVsVds (measured at V_GS = 0, so V_DG = V_DS): the
//               curve's points as they are; with the gate above the drain (v < 0, no graph) the capacitance holds its
//               value at the curve's first point (which must be at or below 1 V, as for Coss) down to
//               v = -electrical.gateSourceVoltageMax (the gate cannot go further above the drain than its rating
//               with V_DS >= 0); above the curve it holds the last value (the atom's own continuation).
//   drain-src : the Coss atom of the DATASHEET leaf, from curves.cossVsVds less that gate-drain capacitance point by
//               point (C_ds = C_oss - C_gd on the union of both curves' voltages inside the Coss curve, C_gd taken with
//               the same holds as its atom), so C_ds + C_gd is the measured C_oss at every voltage; every point must
//               stay > 0 (InvalidValue naming both curves).
//   body diode: the card fitted to curves.bodyDiodeVf (bodyDiodeCard) inside the VDMOS card (IS, N, RB = RS; BV = V_DSS,
//               IBV = 1e-3 A, the ngspice diode card's own IBV, so it breaks down as the DATASHEET leaf's D card;
//               CJO = TT = 0: its capacitance is the Coss atom's). The separate Dbody atom goes. SPICE_DIODE_CARD only
//               (PiecewiseLinearDiodeNotAvailable otherwise).
//   n-channel only (UnsupportedConfiguration for pChannel). A missing value or curve is MissingField naming it; a
//   value that gives no physical card (C_iss <= C_rss, V_GS <= VTO, R_DS(on) <= 0, C_rss curve point <= 0, first C_rss
//   point above 1 V, C_ds <= 0) is InvalidValue naming it.
inline constexpr double VDMOS_SUBTHRESHOLD_SLOPE = 0.1;   // V: KSUBTHRES of the card, ngspice's VDMOS value (not printed)
inline constexpr double VDMOS_BODY_DIODE_IBV = 1e-3;      // A: the ngspice diode card's own IBV (see above)
struct PrintedMosfetModel {
    double thresholdVoltage;            // VTO [V]: electrical.gateThresholdVoltage, resolved (nominal)
    double onResistance;                // [Ohm]: electrical.onResistance
    double onResistanceVgs;             // [V]: electrical.onResistanceVgs, where the channel gives onResistance exactly
    double transconductance;            // KP [A/V^2]
    double inputCapacitance;            // C_iss [F]: electrical.inputCapacitance
    double reverseTransferCapacitance;  // C_rss [F]: electrical.reverseTransferCapacitance
    double capacitanceMeasurementVds;   // [V]: electrical.capacitanceMeasurementVds, where both are printed
    double gateSourceCapacitance;       // CGS = C_iss - C_rss [F]
    double gateResistance;              // RG [Ohm]: electrical.internalGateResistance, resolved (nominal)
    double subthresholdSlope;           // KSUBTHRES [V] (VDMOS_SUBTHRESHOLD_SLOPE)
    // The gate-drain atom: (V_DG [V], C_gd [F]) as emitted, the first point the gate-above-drain hold at
    // -electrical.gateSourceVoltageMax, then the curve's points.
    std::vector<std::pair<double, double>> gateDrainCapacitance;
    CurveSelection gateDrainCurve;      // which crssVsVds curve was used
    double minimumDrainSourceCapacitance;   // the smallest C_oss - C_gd point of the Coss atom [F] (> 0)
};

// sas_lower: the leaf plus what the lowering decided. sas_to_cias(...) == sas_lower(...).leaf.
struct SasLowering {
    nlohmann::json leaf;
    std::optional<CossLowering> coss;         // DATASHEET MOSFET
    std::optional<LinearDiodeFit> bodyDiode;  // DATASHEET MOSFET: fit to curves.bodyDiodeVf
    std::optional<LinearDiodeFit> diode;      // DATASHEET diode (one per package diode; all equal)
    std::optional<DiodeCardFit> bodyDiodeCard;   // DATASHEET MOSFET, SPICE_DIODE_CARD: the emitted body-diode card
    std::optional<DiodeCardFit> diodeCard;       // DATASHEET diode, SPICE_DIODE_CARD: the emitted card (all equal)
    std::optional<TvsLowering> tvs;              // DATASHEET TVS diode (ruling 25)
    std::optional<DiodePointCard> diodePointCard;   // the DIODE_FORWARD_POINT stand-in: the emitted card (all equal)
    std::optional<PrintedMosfetModel> printedMosfet;   // the MOSFET_PRINTED_VALUES stand-in: the emitted VDMOS card
};

class SasConversionError : public std::runtime_error {
public:
    SasConversionError(SasErrorReason reason, std::vector<std::string> fields, const std::string& message)
        : std::runtime_error(message), reason_(reason), fields_(std::move(fields)) {}
    SasErrorReason reason() const { return reason_; }
    const std::vector<std::string>& fields() const { return fields_; }
private:
    SasErrorReason reason_;
    std::vector<std::string> fields_;
};

// ── The lowering request (decisions of 2026-12-08). Every field is stated by the caller; there is no default.

// How a diode (a discrete diode, a MOSFET body diode) is modelled in the leaf.
enum class DiodeModel {
    PIECEWISE_LINEAR,   // the PEAS behavioral piecewiseLinearDiode atom {Vf, Rd, offState} (S10); what Shannon uses
    SPICE_DIODE_CARD    // a SAS diode atom stating the fitted card modelParams {is, n, rs} (DiodeCardFit), which the CIAS
                        // emitter renders as a SPICE D card; what Kirchhoff uses
};

// What a PIECEWISE_LINEAR diode conducts while off (the S10 atom's offState).
enum class DiodeOffStateKind { OPEN, PARALLEL_CONDUCTANCE };
struct DiodeOffState {
    DiodeOffStateKind kind;
    std::optional<double> conductance;   // [S], > 0; stated for PARALLEL_CONDUCTANCE only
    static DiodeOffState open() { return DiodeOffState{DiodeOffStateKind::OPEN, std::nullopt}; }
    static DiodeOffState parallel_conductance(double g) { return DiodeOffState{DiodeOffStateKind::PARALLEL_CONDUCTANCE, g}; }
};

class SasLoweringRequest {
public:
    // junctionTemperature [degC]: the analysis junction temperature a curve family is lowered at. The caller states
    // it explicitly, as a value or as std::nullopt (no default). A DATASHEET lowering refuses a request without it
    // (JunctionTemperatureNotStated); a REQUIREMENTS (ideal) lowering never reads it and accepts it absent. A stated
    // temperature must be finite (InvalidRequest).
    // cossModel: how a DATASHEET MOSFET's Coss curve is lowered. Stated explicitly, as a value or as std::nullopt (no
    // default). A DATASHEET MOSFET with a Coss curve refuses a request without it (CossModelNotStated); every other
    // lowering never reads it.
    static SasLoweringRequest piecewise_linear_diode(DiodeOffState offState, std::optional<double> junctionTemperature,
                                                     std::optional<CossModel> cossModel);
    static SasLoweringRequest spice_diode_card(std::optional<double> junctionTemperature,
                                               std::optional<CossModel> cossModel);
    // The same request for a part the caller wants simulated with a stand-in. Refused where it does not apply, never
    // ignored: InvalidRequest {"standIn"} for another kind of part, a REQUIREMENTS lowering, or a diode whose record has the
    // curve; MissingField for a record without the printed point; PiecewiseLinearDiodeNotAvailable for PIECEWISE_LINEAR.
    SasLoweringRequest with_stand_in(SemiconductorStandIn standIn) const;
    const std::optional<SemiconductorStandIn>& standIn() const { return standIn_; }
    DiodeModel diodeModel() const { return diodeModel_; }
    const DiodeOffState& offState() const;   // PIECEWISE_LINEAR only; throws InvalidRequest otherwise
    const std::optional<double>& junctionTemperature() const { return junctionTemperature_; }
    const std::optional<CossModel>& cossModel() const { return cossModel_; }
private:
    SasLoweringRequest(DiodeModel m, std::optional<DiodeOffState> o, std::optional<double> tj,
                       std::optional<CossModel> coss)
        : diodeModel_(m), offState_(std::move(o)), junctionTemperature_(tj), cossModel_(coss) {}
    DiodeModel diodeModel_;
    std::optional<DiodeOffState> offState_;
    std::optional<double> junctionTemperature_;
    std::optional<CossModel> cossModel_;
    std::optional<SemiconductorStandIn> standIn_;
};

// The request from JSON (bindings / WASM): {"diodeModel": "PIECEWISE_LINEAR" | "SPICE_DIODE_CARD",
// "junctionTemperature": <degC> (optional: required by DATASHEET lowerings only), "cossModel":
// "PIECEWISE_LINEAR_CHARGE" | "PIECEWISE_LINEAR_CAPACITANCE" (optional: required by DATASHEET MOSFETs with a Coss
// curve only), "standIn": "DIODE_FORWARD_POINT" | "MOSFET_PRINTED_VALUES" (optional), "offState": {"kind": "open"} | {"kind": "parallelConductance", "conductance": <S>}} (offState for
// PIECEWISE_LINEAR only). Anything malformed (including a junctionTemperature that is present but not a number, or a
// cossModel that is present but not one of the two names) throws SasConversionError InvalidRequest.
SasLoweringRequest request_from_json(const nlohmann::json& request);

// The electrical field of a datasheetInfo that holds a SAS continuousCurrentRating (schemas/utils.json).
enum class ContinuousCurrentRatingField {
    MOSFET_CONTINUOUS_DRAIN_CURRENT,        // mosfet electrical.continuousDrainCurrent (I_D)
    MOSFET_BODY_DIODE_CONTINUOUS_CURRENT,   // mosfet electrical.bodyDiodeContinuousCurrent (I_S)
    IGBT_CONTINUOUS_COLLECTOR_CURRENT       // igbt electrical.continuousCollectorCurrent (I_C)
};

// The continuous rating at T_C = 25 C [A, magnitude] that `field` of a datasheetInfo (manufacturerInfo.datasheetInfo
// of a mosfet or igbt record) states: the reader the MOSFET lowering takes its body-diode I_S from. A plain number is
// that rating. A list of currentRatingPoint {value, temperature?, reference?, limitedBy?} yields THE LOWEST
// APPLICABLE FIGURE (Alf 2026-12-31): the smallest magnitude among the list's case points at 25 C (reference absent
// or 'case'; unlabelled, silicon-limited or package-limited) and its package-limited point printed without a
// temperature. onsemi FDB8870, 160 A at T_C = 25 C and "Package current limitation is 80A": 80 A. onsemi
// FDB016N04AL7, 306 A silicon and 160 A package at 25 C: 160 A. AOS AOT1404L, 220 A at 25 C, 157 A at 100 C and a
// 120 A package limit without temperature: 120 A.
// A point without temperature is never a 25 C point by itself: a list without a case point at 25 C (only points
// without temperature, only heatsink / junction points, only other temperatures) is refused InvalidValue, never
// derated or substituted. A heatsink or junction point, a case point at another temperature and an unlabelled or
// silicon-limited point without temperature take no part in the rating and are not an error.
// Throws SasConversionError, fields() naming manufacturerInfo.datasheetInfo.electrical.<field>: MissingField when the
// field is absent, or is a bare number that is zero or of the wrong sign; InvalidValue for a list without a case
// point at 25 C, a point that is not an object with a numeric value, a temperature that is not a number, a reference
// that is not case / heatsink / junction or that stands on a point without temperature, a limitedBy that is not
// silicon / package, two points of one kind (unlabelled, silicon, package) at T_C = 25 C or two of one kind without
// temperature, and a figure taking part in the rating that is zero or of the wrong sign. The sign a MOSFET's figures
// must print follows part.subType (negative on pChannel, positive on nChannel, either when it states neither); an
// IGBT's collector current is positive.
double continuous_current_rating_case_25c(const nlohmann::json& datasheetInfo, ContinuousCurrentRatingField field,
                                          const std::string& name = "semiconductor");

nlohmann::json sas_to_cias(const nlohmann::json& peas,
                           const PEAS::Fidelity& fidelity,
                           const SasLoweringRequest& request,
                           const std::string& name = "semiconductor");

SasLowering sas_lower(const nlohmann::json& peas,
                      const PEAS::Fidelity& fidelity,
                      const SasLoweringRequest& request,
                      const std::string& name = "semiconductor");

// The port names of the leaf sas_to_cias builds for this document (same dispatch).
std::vector<std::string> leaf_ports(const nlohmann::json& peas);

// Map a circuit's pin reference onto a leaf port. A pin that already is a leaf port name is returned as is.
// A package pin designator ('1', '2', '3') is mapped through manufacturerInfo.datasheetInfo.mechanical.pinout
// (pin -> function -> port). Throws SasConversionError: PinoutRequired when the record has no pinout,
// UnknownPin when the pinout has no such pin, PinoutInconsistent when the mapping is not unambiguous.
// Two pins of one function on a dual of IDENTICAL diodes (the two anodes of a commonCathode dual) take
// the numbered ports in ascending pin order (anode1 = the lower designator); the diodes are electrically
// interchangeable, so the order carries no physics.
std::string leaf_port_for_pin(const nlohmann::json& peas, const std::string& pin);

} // namespace SAS
