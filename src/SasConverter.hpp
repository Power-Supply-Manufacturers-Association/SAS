#pragma once

// SasConverter — "generate a CIAS element (leaf) from a SAS part".
//
// A PEAS semiconductor document is double-nested: {"semiconductor": {inputs, mosfet|diode|..,
// outputs}, "inputs": {...}}. sas_to_cias dispatches on the device discriminator:
//   mosfet -> a switch leaf (ports drain/gate/source). The atom carries onResistance +
//             gateThresholdVoltage; the CIAS emitter (P2) builds the `S` element + `.model SW`.
//   diode  -> a diode leaf (ports anode/cathode). The atom carries forwardVoltage; the emitter
//             builds the `D` element + `.model D`.
// Origins: REQUIREMENTS = ideal (idealized switch/diode defaults); DATASHEET = from
// datasheetInfo.electrical (modelParams.vto used for Vth only when allowStoredModelParams);
// MKF_MODEL throws. igbt is deferred (Phase 3).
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
// Alf 2026-12-07):
//   MOSFET Coss  : from curves.cossVsVds (V_DS [V] -> C_oss [F]), lowered as a PEAS behavioral
//                  piecewiseLinearCharge atom "Coss" (pin 1 = drain, pin 2 = source). C(v) is integrated to Q(v)
//                  at the curve's own voltages by the trapezoidal rule, Q(v_1) = 0 and
//                  Q(v_k) = Q(v_k-1) + (C_k-1 + C_k)/2 * (v_k - v_k-1), so each segment's capacitance is the mean
//                  of its end-point capacitances. The single-point outputCapacitance is never used.
//                  D10: first point <= 1 V accepted (above 0 V the charge below it is unknown:
//                  CossLowering.coverage), above 1 V refused. D39: one breakpoint is prepended at
//                  v_min = -(Vf + Rd * I_rated) of the part's own body diode (I_rated =
//                  electrical.bodyDiodeContinuousCurrent), with the first segment's capacitance carried down
//                  (CossBelowZeroModel::LINEAR_FIRST_SEGMENT).
//   Body diode   : from curves.bodyDiodeVf (V_SD [V] -> I_SD [A]); Vf + Rd fitted by least squares (LinearDiodeFit).
//                  The "Dbody" diode atom states forwardVoltage = Vf + Rd * I_rated at forwardVoltageAt = I_rated
//                  (the point v_min is built from) and carries the curve as curves.forwardVoltageVsCurrent
//                  (axes swapped to the diode schema's I_F -> V_F).
//   Diode        : curves.forwardVoltageVsCurrent (I_F [A] -> V_F [V]) required; Vf + Rd fitted the same way; the
//                  curve is carried into each diode atom.
//   A curve FAMILY (PEAS curveOrFamily) is refused: no schema field marks which member to use.

#include <nlohmann/json.hpp>
#include <string>
#include <cmath>
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <vector>
#include "Fidelity.hpp"

namespace SAS {

// ── DIDEAL (MKF) ideal-rectifier reference — the ideal diode's forward characteristic for design-time
// compensation. sas_to_cias lowers an ideal diode to its requirements seed (no electrical block), which the
// CIAS emitter realizes as MKF's DIDEAL, IS = 1e-14 A, i.e. Vf(1 A) = Vt·ln(1e14) = 0.833370 V. These
// constants (IS = I_ref·exp(-Vf_ref/Vt) = 9.989e-15 A) agree with it to 30 µV in the drop. Any consumer
// that must COMPENSATE for the ideal drop at design time (a converter sizing its turns ratio, etc.) uses
// ideal_diode_drop(I) below. ──
constexpr double IDEAL_DIODE_VF_REF = 0.8334;    // forward drop at the reference current (-> IS=1e-14 @ 1 A)
constexpr double IDEAL_DIODE_I_REF  = 1.0;       // reference current the drop is rated at [A]
constexpr double IDEAL_DIODE_VT     = 0.025852;  // thermal voltage kT/q (ngspice 27 °C default == CIAS Vt)

// Forward drop of the DIDEAL rectifier at a given current — Vf(I) = Vf_ref + Vt·ln(I/I_ref).
inline double ideal_diode_drop(double current) {
    return IDEAL_DIODE_VF_REF + IDEAL_DIODE_VT * std::log(std::max(current, 1e-9) / IDEAL_DIODE_I_REF);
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
    CossCurveFamilyNeedsSelection,       // cossVsVds is a curve family and the schema marks no member to use
    CossCurveStartsAbove1V,              // the curve's first point is above 1 V (D10)
    CossCurveInvalid,                    // fewer than 2 points, unequal lengths, voltages not strictly ascending
                                         // from >= 0 V, or a negative / non-finite capacitance
    // DATASHEET body diode of a MOSFET (Alf 2026-12-07: refused until Vsd(Isd) data lands; D39 needs it)
    BodyDiodeCurveMissing,               // no curves.bodyDiodeVf (a scalar bodyDiodeForwardVoltage cannot give Rd)
    BodyDiodeCurveFamilyNeedsSelection,  // bodyDiodeVf is a curve family and the schema marks no member to use
    BodyDiodeCurveInvalid,               // fewer than 2 points, unequal lengths, voltages not strictly ascending,
                                         // or a non-positive / non-finite current
    // DATASHEET discrete diode (D11)
    DiodeCurveMissing,                   // no curves.forwardVoltageVsCurrent: one Vf point cannot give Rd
    DiodeCurveFamilyNeedsSelection,      // forwardVoltageVsCurrent is a family and the schema marks no member
    DiodeCurveInvalid,                   // fewer than 2 points, unequal lengths, currents not strictly ascending
                                         // from > 0 A, or a non-positive / non-finite voltage
    DiodeFitNotPhysical                  // the Vf + Rd least-squares line has Vf <= 0 or Rd <= 0 (fields() names
                                         // the curve it was fitted to)
};

// ── What a DATASHEET lowering decided, as data the caller reads (never a message) ─────────────────────

// Whether the Coss charge is known from 0 V up. D10: a cossVsVds curve whose first point is above 0 V and at or
// below 1 V is accepted; the charge between 0 V and that first point is not in the datasheet.
enum class CossChargeCoverage {
    FROM_ZERO,                  // the curve starts at 0 V
    UNKNOWN_BELOW_FIRST_POINT   // the charge on [0, firstCurveVoltage] is unknown; timing/ZVS results are flagged
};

// How Q(v) is continued below the curve's first voltage, down to the body diode's own clamp voltage (D39).
enum class CossBelowZeroModel {
    LINEAR_FIRST_SEGMENT        // the first curve segment's capacitance carried down to belowZeroVoltage
};

// Vf + Rd straight line fitted by ordinary least squares, V = forwardVoltage + resistance * I, over every point
// of the curve (equal weights, residual in volts). currentMin/Max is the current range of the points.
struct LinearDiodeFit {
    double forwardVoltage;
    double resistance;
    double currentMin;
    double currentMax;
    double rmsResidual;
    size_t points;
};

struct CossLowering {
    CossChargeCoverage coverage;
    double firstCurveVoltage;        // the datasheet curve's first voltage [V]
    double lastCurveVoltage;         // its last voltage [V]: the model is undefined above it
    CossBelowZeroModel belowZeroModel;
    double belowZeroVoltage;         // v_min = -(Vf + Rd * I_rated) of the part's own body diode [V]
    double belowZeroCapacitance;     // C carried down from the first segment [F]
    double ratedBodyDiodeCurrent;    // I_rated used for v_min: electrical.bodyDiodeContinuousCurrent [A]
};

// sas_lower: the leaf plus what the lowering decided. sas_to_cias(...) == sas_lower(...).leaf.
struct SasLowering {
    nlohmann::json leaf;
    std::optional<CossLowering> coss;         // DATASHEET MOSFET
    std::optional<LinearDiodeFit> bodyDiode;  // DATASHEET MOSFET: fit to curves.bodyDiodeVf
    std::optional<LinearDiodeFit> diode;      // DATASHEET diode (one per package diode; all equal)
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

nlohmann::json sas_to_cias(const nlohmann::json& peas,
                           const PEAS::Fidelity& fidelity,
                           const std::string& name = "semiconductor");

SasLowering sas_lower(const nlohmann::json& peas,
                      const PEAS::Fidelity& fidelity,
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
